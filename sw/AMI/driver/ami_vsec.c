// SPDX-License-Identifier: GPL-2.0-only
/*
 * ami_vsec.c - This file contains logic to parse PCI XILINX VSEC.
 *
 * Copyright (C) 2023 - 2026 Advanced Micro Devices, Inc. All rights reserved.
 */

#include <linux/delay.h>

#include "ami_vsec.h"
#include "ami_pci_dbg.h"
#include "ami_amc_control.h"


/* VSEC is only applicable for xilinx-vendor boards
 * No need to check the vendor ID is PCIE_VENDOR_ID_XILINX here prior to VSEC
 * discovery as only Xilinx card are used in MODULE_DEVICE_TABLE */

/*
 * Immediately after a POR (e.g. triggered by a device_boot partition
 * select), the PCIe link can retrain and get re-enumerated by the kernel's
 * hotplug handler within about a second - well before the AMC firmware has
 * finished bringing up the logic behind this BAR. A readback that lands
 * too early sees all-1s (invalid magic number). setup_amc() only waits for a
 * few hundred milliseconds, so wait here first, mirroring the budget used by
 * gcq_attach_consumer() for the equivalent problem later in bring-up.
 */
#define VSEC_MAGIC_MAX_ATTEMPTS  (30)   /* Roughly 30 seconds */
#define VSEC_MAGIC_RETRY_MS      (1000)

/*
 * Best effort: a card without a running AMC must still probe, so nothing is
 * returned and setup_amc() decides what state the device ends up in.
 */
static void wait_for_amc(struct pci_dev *dev, endpoints_struct *endpoints)
{
	int attempt = 0;
	void __iomem *virt_addr = NULL;

	if (pci_request_region(dev, endpoints->gcq.bar_num,
			PCIE_BAR_NAME[endpoints->gcq.bar_num])) {
		DEV_ERR(dev, "Could not request %s region (%s)",
			PCIE_BAR_NAME[endpoints->gcq.bar_num],
			endpoints->gcq.name);
		return;
	}

	/* The magic number is the first word of the shared memory */
	virt_addr = pci_iomap_range(dev, endpoints->gcq.bar_num,
			endpoints->gcq.start_addr + XILINX_SGCQ_SIZE_BYTES,
			sizeof(uint32_t));
	if (!virt_addr) {
		DEV_ERR(dev, "Could not map "
			"%s endpoint into virtual memory at start address 0x%llx",
			endpoints->gcq.name, endpoints->gcq.start_addr);
		goto release_bar;
	}

	while (ioread32(virt_addr) != AMC_GCQ_MAGIC_NO) {
		attempt++;
		if (attempt >= VSEC_MAGIC_MAX_ATTEMPTS) {
			DEV_ERR(dev, "AMC magic number not found in %s after %d ms",
				endpoints->gcq.name, attempt * VSEC_MAGIC_RETRY_MS);
			break;
		}
		msleep(VSEC_MAGIC_RETRY_MS);
	}

	pci_iounmap(dev, virt_addr);

release_bar:
	pci_release_region(dev, endpoints->gcq.bar_num);
}

void read_logic_uuid(struct pci_dev *dev, endpoints_struct *endpoints,
		     struct amc_control_ctxt *amc_ctrl_ctxt)
{
	int i = 0;
	uint32_t uuid_off = 0;
	uint32_t uuid_len = 0;
	uint64_t shm_off = 0;
	uint64_t shm_len = 0;
	void __iomem *virt_addr = NULL;

	if (!dev || !endpoints || !amc_ctrl_ctxt)
		return;

	uuid_off = amc_ctrl_ctxt->amc_shared_mem.uuid.amc_uuid_off;
	uuid_len = amc_ctrl_ctxt->amc_shared_mem.uuid.amc_uuid_len;

	/* Size of what setup_amc() mapped behind the sGCQ; 0 if the BAR is too small */
	shm_off = endpoints->gcq.start_addr + XILINX_SGCQ_SIZE_BYTES;
	if (pci_resource_len(dev, endpoints->gcq.bar_num) > shm_off)
		shm_len = min_t(uint64_t,
				endpoints->gcq.bar_len - XILINX_SGCQ_SIZE_BYTES,
				pci_resource_len(dev, endpoints->gcq.bar_num) - shm_off);

	if ((uuid_len < XILINX_LOGIC_UUID_SIZE_BYTES) ||
	    (uuid_off > shm_len) || (uuid_len > shm_len - uuid_off)) {
		DEV_ERR(dev, "Failed to read logic UUID: offset 0x%08x length 0x%08x out of range",
			uuid_off, uuid_len);
		return;
	}

	virt_addr = amc_ctrl_ctxt->gcq_payload_base_virt_addr + uuid_off;
	endpoints->logic_uuid_str[0] = '\0';

	for (i = ARRAY_SIZE(endpoints->logic_uuid) - 1; i >= 0; i--) {
		endpoints->logic_uuid[i] = \
			ioread32(virt_addr + sizeof(uint32_t) * i);

		sprintf(endpoints->logic_uuid_str + \
			strlen(endpoints->logic_uuid_str),
			"%08x", endpoints->logic_uuid[i]);
	}

	DEV_INFO(dev, "Logic uuid = %s", endpoints->logic_uuid_str);
}

int read_vsec(struct pci_dev *dev, endpoints_struct **endpoints)
{
	int ret = 0;
	uint8_t pcie_function_num = 0;
    endpoints_struct *ep = NULL;

	if (!dev || !endpoints)
		return -EINVAL;

	pcie_function_num = PCI_FUNC(dev->devfn);

	DEV_VDBG(dev, "Reading vendor specific information for PF %d",
		pcie_function_num);

	ep = kzalloc(sizeof(endpoints_struct), GFP_KERNEL);
	*endpoints = ep;
	if (!ep) {
		DEV_ERR(dev, "Failed to allocate memory for endpoints");
		ret = -ENOMEM;
		goto fail;
	}

	/* sGCQ payload BAR 0: Offset 0 */
	ep->gcq.found = true;
	ep->gcq.bar_num = PCIE_BAR0;
	ep->gcq.start_addr = XILINX_ENDPOINT_BAR_SGCQ_OFFSET;

	ep->gcq.bar_len = XILINX_ENDPOINT_BAR_SGCQ_LEN;
	ep->gcq.end_addr = ep->gcq.start_addr +
						(*endpoints)->gcq.bar_len - 1;

	strcpy(ep->gcq.name, XILINX_ENDPOINT_NAME_SGCQ);
	print_endpoint_info(dev, ep->gcq);

	wait_for_amc(dev, ep);

	DEV_VDBG(dev, "Successfully read Vendor Specific Region (VSEC)");
	return SUCCESS;

fail:
	release_vsec_mem(endpoints);
	DEV_ERR(dev, "Failed to read Vendor Specific Region (VSEC)");
	return ret;
}

void release_endpoints(endpoints_struct **endpoints)
{
	if (endpoints && *endpoints) {
		kfree(*endpoints);
		*endpoints = NULL;
	}
}

void release_vsec_mem(endpoints_struct **endpoints)
{
	release_endpoints(endpoints);
}
