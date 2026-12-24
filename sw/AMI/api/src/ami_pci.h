// SPDX-License-Identifier: GPL-2.0-only
/*
 * ami_pci.h - This file contains the private interface for PCI tree operations
 *
 * Copyright (c) 2023-2026 Advanced Micro Devices, Inc. All rights reserved.
 */

#ifndef AMI_PCI_H
#define AMI_PCI_H

/* Standard includes */
#include <stdint.h>

/*****************************************************************************/
/* Defines                                                                   */
/*****************************************************************************/

#define AMI_PCI_DEVICES		"/sys/bus/pci/devices"
#define AMI_PCI_NAME_MAX	(16)  /* DDDD:BB:DD.F + NULL */
#define AMI_PCI_FUNCS_MAX	(8)

/*****************************************************************************/
/* Private API function declarations                                         */
/*****************************************************************************/

/**
 * ami_pci_remove() - Remove a device from the PCI tree.
 * @name: The device's sysfs name, "DDDD:BB:DD.F" (see ami_pci_dev_name()).
 *
 * Note that the device to be removed need not be a device attached to the AMI
 * driver - it can be any generic PCI device.
 *
 * Sudo/root permissions are required.
 *
 * If the provided device is attached to the AMI driver, it must be deleted
 * before calling this function, otherwise a SIGBUS will be sent to the calling
 * application. If this is not handled, the process will be terminated.
 *
 * Return: AMI_STATUS_OK or AMI_STATUS_ERROR.
 */
int ami_pci_remove(const char *name);

/**
 * ami_pci_dev_name() - Find a device's sysfs name, with its real PCI domain.
 * @bdf: Numeric BDF of the device (no domain).
 * @name: Buffer of AMI_PCI_NAME_MAX for "DDDD:BB:DD.F".
 *
 * The numeric BDF carries no domain, so the device is looked up in
 * /sys/bus/pci/devices; if the same bus/device/function exists in more than
 * one domain, the one bound to the ami driver is taken.
 *
 * Return: AMI_STATUS_OK or AMI_STATUS_ERROR.
 */
int ami_pci_dev_name(uint16_t bdf, char name[AMI_PCI_NAME_MAX]);

/**
 * ami_pci_remove_siblings() - Remove every other function of a device.
 * @bdf: Numeric BDF of the device whose sibling functions should be removed.
 * @removed: Names of the functions removed (room for AMI_PCI_FUNCS_MAX).
 * @n_removed: Number of entries filled in @removed.
 *
 * A hot reset reloads the whole card, so every function on it (e.g. the QDMA
 * PF at .1 next to the AMI PF at .0) must be removed first; a function left in
 * the tree keeps a stale driver binding and reads 0xFFFF after the reset.
 * The siblings are the entries of /sys/bus/pci/devices in the device's own
 * domain, bus and device, whatever their function numbers. Their drivers are
 * unbound by the kernel as part of the removal. On error, @removed still
 * lists what was removed, so the caller can bring it back with a rescan.
 *
 * Sudo/root permissions are required.
 *
 * Return: AMI_STATUS_OK or AMI_STATUS_ERROR.
 */
int ami_pci_remove_siblings(uint16_t bdf,
	char (*removed)[AMI_PCI_NAME_MAX], int *n_removed);

/**
 * ami_pci_rescan() - Rescan the PCI tree.
 *
 * Sudo/root permissions are required. This function will not return
 * until any new devices have been fully initialized/probed.
 *
 * Return: AMI_STATUS_OK or AMI_STATUS_ERROR.
 */
int ami_pci_rescan(void);

/**
 * ami_pci_rescan_wait() - Rescan until the given functions are back.
 * @names: Device names ("DDDD:BB:DD.F") that must reappear.
 * @n: Number of names.
 *
 * A device can take a while to answer after a reset, so a single rescan may
 * miss it: rescan, then wait up to RESCAN_WAIT_MS for every name to appear,
 * rescanning again every RESCAN_RETRY_MS.
 *
 * Return: AMI_STATUS_OK or AMI_STATUS_ERROR.
 */
int ami_pci_rescan_wait(char names[][AMI_PCI_NAME_MAX], int n);

/**
 * ami_pci_bus_reset() - Pulse the secondary bus reset of a PCI port.
 * @config: Open file of the port's PCI config space.
 *
 * The functions behind the port must have been removed before. Waits long
 * enough after the reset for the card to be ready for a rescan. On an error,
 * the port is taken out of reset again.
 *
 * Return: AMI_STATUS_OK or AMI_STATUS_ERROR.
 */
int ami_pci_bus_reset(int config);

#endif  /* AMI_PCI_H */
