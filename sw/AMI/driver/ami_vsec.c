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

/* Xilinx VSEC in the PCIe extended configuration space */
#define VSEC_HDR_OFFSET			0x04	/* Length [31:20] */
#define VSEC_TABLE_LOW_OFFSET		0x08	/* Low address [31:4], BAR index [2:0] */
#define VSEC_TABLE_HIGH_OFFSET		0x0C	/* High address, only if the length is 0x10 */
#define VSEC_LEN_WITH_HIGH_OFFSET	0x10

/* Table in the BAR which lists the endpoints */
#define VSEC_TABLE_LEN_OFFSET		0x04	/* Includes the header */
#define VSEC_TABLE_ENTRY_SIZE_OFFSET	0x08	/* Entry size [7:0] */
#define VSEC_TABLE_HDR_SIZE		0x10
#define VSEC_TABLE_MAX_SIZE		0x1000
#define VSEC_ENTRY_MIN_SIZE		0x08
#define VSEC_ENTRY_MAX_SIZE		0x80

/* Endpoint types, the driver doesn't need the others */
#define VSEC_TYPE_UUID_ROM		0x50
#define VSEC_TYPE_GCQ			0x54
#define VSEC_TYPE_GCQ_PAYLOAD		0x55
#define VSEC_TYPE_END_OF_TABLE		0xFF

/* The table only has the start addresses */
#define VSEC_UUID_ROM_LEN		0x1000
#define VSEC_GCQ_LEN			0x1000
#define VSEC_GCQ_PAYLOAD_LEN		0x8000000	/* 128MB */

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

static void read_uuid_words(struct pci_dev *dev, endpoints_struct *endpoints,
			    void __iomem *virt_addr)
{
	int i = 0;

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

void read_logic_uuid(struct pci_dev *dev, endpoints_struct *endpoints,
		     struct amc_control_ctxt *amc_ctrl_ctxt)
{
	uint32_t uuid_off = 0;
	uint32_t uuid_len = 0;
	uint64_t shm_off = 0;
	uint64_t shm_len = 0;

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

	read_uuid_words(dev, endpoints,
			amc_ctrl_ctxt->gcq_payload_base_virt_addr + uuid_off);
}

/*
 * Fill in an endpoint. The addresses come from the card, so check them.
 */
static int set_endpoint(struct pci_dev *dev, endpoint_info_struct *ep,
			const char *name, uint8_t bar_num, uint64_t start_addr,
			uint64_t len)
{
	uint64_t bar_len = 0;

	if (bar_num < NUM_PCIE_BAR)
		bar_len = pci_resource_len(dev, bar_num);

	if ((len > bar_len) || (start_addr > bar_len - len)) {
		DEV_ERR(dev, "%s endpoint at 0x%llx is outside of BAR %u",
			name, start_addr, bar_num);
		return -EINVAL;
	}

	ep->found = true;
	ep->bar_num = bar_num;
	ep->start_addr = start_addr;
	ep->end_addr = start_addr + len - 1;
	ep->bar_len = len;
	strscpy(ep->name, name, sizeof(ep->name));
	print_endpoint_info(dev, *ep);
	return SUCCESS;
}

static void __iomem *map_endpoint(struct pci_dev *dev, const endpoint_info_struct *ep)
{
	void __iomem *virt_addr = NULL;

	if (pci_request_region(dev, ep->bar_num, PCIE_BAR_NAME[ep->bar_num])) {
		DEV_ERR(dev, "Could not request %s region (%s)",
			PCIE_BAR_NAME[ep->bar_num], ep->name);
		return NULL;
	}

	virt_addr = pci_iomap_range(dev, ep->bar_num, ep->start_addr, ep->bar_len);
	if (!virt_addr) {
		DEV_ERR(dev, "Could not map %s endpoint into virtual memory", ep->name);
		pci_release_region(dev, ep->bar_num);
	}

	return virt_addr;
}

static void unmap_endpoint(struct pci_dev *dev, const endpoint_info_struct *ep,
			   void __iomem *virt_addr)
{
	pci_iounmap(dev, virt_addr);
	pci_release_region(dev, ep->bar_num);
}

/*
 * Find the table which lists the endpoints.
 */
static int find_vsec_table(struct pci_dev *dev, endpoint_info_struct *table)
{
	uint16_t pos = 0;
	uint16_t vsec = 0;
	uint32_t hdr = 0;
	uint32_t low = 0;
	uint32_t high = 0;

	/* If there are several, the last one has the table */
	while ((pos = pci_find_next_ext_capability(dev, pos, PCI_EXT_CAP_ID_VNDR)))
		vsec = pos;

	if (!vsec) {
		DEV_ERR(dev, "The card has no VSEC");
		return -ENODEV;
	}

	if (pci_read_config_dword(dev, vsec + VSEC_HDR_OFFSET, &hdr) ||
	    pci_read_config_dword(dev, vsec + VSEC_TABLE_LOW_OFFSET, &low))
		return -EIO;

	if (((hdr >> 20) == VSEC_LEN_WITH_HIGH_OFFSET) &&
	    pci_read_config_dword(dev, vsec + VSEC_TABLE_HIGH_OFFSET, &high))
		return -EIO;

	return set_endpoint(dev, table, "ep_bar_layout_mgmt_00", low & 0x07,
			    ((uint64_t)high << 32) | (low & 0xFFFFFFF0),
			    VSEC_TABLE_MAX_SIZE);
}

/*
 * Read the endpoints from the mapped table.
 */
static int parse_vsec_table(struct pci_dev *dev, void __iomem *table,
			    endpoints_struct *ep)
{
	int ret = 0;
	uint32_t offset = 0;
	uint32_t len = ioread32(table + VSEC_TABLE_LEN_OFFSET);
	uint32_t entry_size = ioread32(table + VSEC_TABLE_ENTRY_SIZE_OFFSET) & 0xFF;
	struct ami_vsec_entry entry = { 0 };

	if ((len < VSEC_TABLE_HDR_SIZE) || (len > VSEC_TABLE_MAX_SIZE) ||
	    (entry_size < VSEC_ENTRY_MIN_SIZE) || (entry_size > VSEC_ENTRY_MAX_SIZE) ||
	    !IS_ALIGNED(entry_size, sizeof(uint32_t)) ||
	    ((len - VSEC_TABLE_HDR_SIZE) % entry_size)) {
		DEV_ERR(dev, "Invalid VSEC table: length 0x%x entry size 0x%x",
			len, entry_size);
		return -EINVAL;
	}

	for (offset = VSEC_TABLE_HDR_SIZE; !ret && (offset < len); offset += entry_size) {
		ami_base_parse_vsec_entry(ioread32(table + offset),
					  ioread32(table + offset + sizeof(uint32_t)),
					  &entry);

		if (entry.type == VSEC_TYPE_END_OF_TABLE)
			break;

		switch (entry.type) {
		case VSEC_TYPE_UUID_ROM:
			ret = set_endpoint(dev, &ep->uuid_rom, "ep_blp_rom_00",
					   entry.bar, entry.addr, VSEC_UUID_ROM_LEN);
			break;

		case VSEC_TYPE_GCQ:
			ret = set_endpoint(dev, &ep->gcq, "ep_gcq_mgmt_to_rpu_sq_pi_00",
					   entry.bar, entry.addr, VSEC_GCQ_LEN);
			break;

		case VSEC_TYPE_GCQ_PAYLOAD:
			ret = set_endpoint(dev, &ep->gcq_payload, "ep_gcq_payload_mgmt_00",
					   entry.bar, entry.addr, VSEC_GCQ_PAYLOAD_LEN);
			break;

		default:
			DEV_VDBG(dev, "Skipping endpoint type 0x%x", entry.type);
			break;
		}
	}

	return ret;
}

/*
 * Find the endpoints with the VSEC table and read the UUID ROM.
 */
static int discover_endpoints(struct pci_dev *dev, endpoints_struct *ep)
{
	int ret = 0;
	void __iomem *virt_addr = NULL;
	endpoint_info_struct table = { 0 };

	ret = find_vsec_table(dev, &table);
	if (ret)
		return ret;

	virt_addr = map_endpoint(dev, &table);
	if (!virt_addr)
		return -EIO;

	ret = parse_vsec_table(dev, virt_addr, ep);
	unmap_endpoint(dev, &table, virt_addr);
	if (ret)
		return ret;

	if (!ep->gcq.found || !ep->gcq_payload.found || !ep->uuid_rom.found) {
		DEV_ERR(dev, "VSEC table without sGCQ, sGCQ payload or UUID ROM");
		return -ENODEV;
	}

	virt_addr = map_endpoint(dev, &ep->uuid_rom);
	if (!virt_addr)
		return -EIO;

	read_uuid_words(dev, ep, virt_addr);
	unmap_endpoint(dev, &ep->uuid_rom, virt_addr);
	return SUCCESS;
}

int read_vsec(struct pci_dev *dev, const struct ami_base *base,
	      endpoints_struct **endpoints)
{
	int ret = 0;
	uint8_t pcie_function_num = 0;
    endpoints_struct *ep = NULL;

	if (!dev || !base || !endpoints)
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

	if (base->has_vsec) {
		ret = discover_endpoints(dev, ep);
		if (ret)
			goto fail;
		goto done;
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

done:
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
