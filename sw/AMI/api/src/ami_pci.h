// SPDX-License-Identifier: GPL-2.0-only
/*
 * ami_pci.h - This file contains the private interface for PCI tree operations
 *
 * Copyright (c) 2023-2026 Advanced Micro Devices, Inc. All rights reserved.
 */

#ifndef AMI_PCI_H
#define AMI_PCI_H

/* Standard includes */
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>

/*****************************************************************************/
/* Defines                                                                   */
/*****************************************************************************/

#define AMI_PCI_NAME_MAX	(20)  /* DDDDDDDD:BB:DD.F + NULL, rounded up */
#define AMI_PCI_FUNCS_MAX	(8)

/* Wildcards; an address given without a domain has AMI_PCI_DOMAIN_ANY */
#define AMI_PCI_DOMAIN_ANY	(0xffffffff)
#define AMI_PCI_FUNC_ANY	(0xff)

/*****************************************************************************/
/* Structs                                                                   */
/*****************************************************************************/

/**
 * struct ami_pci_addr - full address of a PCI function
 * @domain: PCI domain (or AMI_PCI_DOMAIN_ANY)
 * @bus: bus number
 * @dev: device number
 * @func: function number (or AMI_PCI_FUNC_ANY)
 */
struct ami_pci_addr {
	uint32_t domain;
	uint8_t  bus;
	uint8_t  dev;
	uint8_t  func;
};

/**
 * enum ami_base - design a card's shell is based on
 * @AMI_BASE_AMR: AMR
 * @AMI_BASE_AVED: AVED
 */
enum ami_base {
	AMI_BASE_AMR = 0,
	AMI_BASE_AVED,
};

/*****************************************************************************/
/* Private API function declarations                                         */
/*****************************************************************************/

/**
 * ami_pci_parse() - Parse a PCI address, "[DDDD:]BB:DD.F".
 * @str: String to parse.
 * @addr: Variable to store the address; without a domain in the string, its
 *   domain is AMI_PCI_DOMAIN_ANY.
 *
 * Unlike ami_parse_bdf(), this accepts nothing but a complete address. The
 * last error is not set.
 *
 * Return: true if the string is a valid address.
 */
bool ami_pci_parse(const char *str, struct ami_pci_addr *addr);

/**
 * ami_pci_name() - Get the sysfs name of a device.
 * @addr: Full address of the device.
 * @name: Buffer for "DDDD:BB:DD.F".
 */
void ami_pci_name(const struct ami_pci_addr *addr, char name[AMI_PCI_NAME_MAX]);

/**
 * ami_pci_present() - Check if a device is in the PCI tree.
 * @addr: Full address of the device.
 *
 * Return: true if it is.
 */
bool ami_pci_present(const struct ami_pci_addr *addr);

/**
 * ami_pci_bound() - Check if a device is bound to a driver.
 * @addr: Full address of the device.
 * @driver: Name of the driver.
 *
 * Return: true if it is.
 */
bool ami_pci_bound(const struct ami_pci_addr *addr, const char *driver);

/**
 * ami_pci_base() - Find out if a device is an AVED or an AMR card.
 * @addr: Full address of the device, which must be bound to the ami driver.
 * @base: Variable to store the base.
 *
 * The driver reports it in the attribute "base". Drivers without the attribute
 * only support AMR cards. Anything but a known base is an error, as a wrong
 * guess would reset the card in the wrong way.
 *
 * Return: AMI_STATUS_OK or AMI_STATUS_ERROR.
 */
int ami_pci_base(const struct ami_pci_addr *addr, enum ami_base *base);

/**
 * ami_pci_find() - Find devices in the PCI tree.
 * @match: Address to look for; domain and function may be wildcards.
 * @driver: Only find devices bound to this driver (may be NULL).
 * @found: Buffer for the addresses found.
 * @max: Size of @found.
 * @n: Number of devices found. May be more than @max, the rest is not stored.
 *
 * Finding nothing is not an error.
 *
 * Return: AMI_STATUS_OK or AMI_STATUS_ERROR.
 */
int ami_pci_find(const struct ami_pci_addr *match, const char *driver,
	struct ami_pci_addr *found, int max, int *n);

/**
 * ami_pci_find_card() - Find a device and all other functions of its card.
 * @addr: Address of the device. A missing domain is filled in; if there are
 *   cards at this address in several domains, that is an error (EINVAL).
 * @funcs: Buffer for all functions of the card, @addr included.
 * @n: Number of functions.
 *
 * The functions are the devices in the PCI tree with the same domain, bus and
 * device number, whatever driver they are bound to.
 *
 * Return: AMI_STATUS_OK or AMI_STATUS_ERROR (ENODEV if @addr is not there).
 */
int ami_pci_find_card(struct ami_pci_addr *addr,
	struct ami_pci_addr funcs[AMI_PCI_FUNCS_MAX], int *n);

/**
 * ami_pci_port() - Find the port above a device.
 * @addr: Full address of the device.
 * @port: Buffer for the sysfs name of the port.
 *
 * Return: AMI_STATUS_OK or AMI_STATUS_ERROR.
 */
int ami_pci_port(const struct ami_pci_addr *addr, char port[AMI_PCI_NAME_MAX]);

/**
 * ami_block_signals() - Hold back SIGINT, SIGTERM and SIGHUP.
 * @old: Returns the mask to restore with pthread_sigmask().
 *
 * This is for the calling thread and for those it creates meanwhile.
 */
static inline void ami_block_signals(sigset_t *old)
{
	sigset_t set;

	sigemptyset(&set);
	sigaddset(&set, SIGINT);
	sigaddset(&set, SIGTERM);
	sigaddset(&set, SIGHUP);
	pthread_sigmask(SIG_BLOCK, &set, old);
}

/**
 * ami_pci_lock() - Take the host-wide lock for resets and flashing.
 * @exclusive: true to remove or reset a card, false to write its flash.
 *
 * A rescan covers the whole bus, so only one process may remove, reset or
 * rescan at a time, and not while a card is being flashed. Several cards can be
 * flashed at the same time. The exclusive lock must be held from the first
 * removal until the functions are back and checked.
 *
 * If somebody else has the lock, this waits up to LOCK_WAIT_MS and then fails.
 * If the lock file cannot be opened, the exclusive lock fails; the shared one
 * is granted anyway, as flashing alone is no worse without it.
 *
 * While the calling thread has the exclusive lock, SIGINT, SIGTERM and SIGHUP
 * are blocked for it, so that they do not end the process with the card out of
 * the PCI tree. They take effect when the lock is released.
 *
 * Calls may be nested within a thread, but not exclusive inside shared.
 *
 * Return: AMI_STATUS_OK or AMI_STATUS_ERROR. Only on success, ami_pci_unlock()
 * must be called.
 */
int ami_pci_lock(bool exclusive);

/**
 * ami_pci_unlock() - Release the lock taken by ami_pci_lock().
 */
void ami_pci_unlock(void);

/**
 * ami_pci_keep_port_awake() - Keep the port above a device awake.
 * @addr: Full address of the device, which must still be in the PCI tree.
 *
 * With every function of a card removed, the kernel may suspend the port above
 * it. The link of a suspended port does not come up again after a reset: the
 * card boots, but stays off the bus. So call this before the first function is
 * removed for a reset. ami_pci_unlock() restores the setting of the port.
 *
 * The exclusive lock must be held. Sudo/root permissions are required.
 *
 * Return: AMI_STATUS_OK or AMI_STATUS_ERROR.
 */
int ami_pci_keep_port_awake(const struct ami_pci_addr *addr);

/**
 * ami_pci_remove() - Remove a device from the PCI tree.
 * @addr: Full address of the device.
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
int ami_pci_remove(const struct ami_pci_addr *addr);

/**
 * ami_pci_remove_siblings() - Remove every other function of a device.
 * @addr: Full address of the device, which stays.
 * @funcs: Functions of the card, from ami_pci_find_card().
 * @n: Number of functions.
 * @n_removed: Number of functions removed.
 *
 * A hot reset reloads the whole card, so every function on it (e.g. the QDMA
 * PF at .1 next to the AMI PF at .0) must be removed first; a function left in
 * the tree keeps a stale driver binding and reads 0xFFFF after the reset.
 * Their drivers are unbound by the kernel as part of the removal. On error,
 * some may be gone already (@n_removed), so the caller has to bring them back
 * with a rescan.
 *
 * Sudo/root permissions are required.
 *
 * Return: AMI_STATUS_OK or AMI_STATUS_ERROR.
 */
int ami_pci_remove_siblings(const struct ami_pci_addr *addr,
	const struct ami_pci_addr *funcs, int n, int *n_removed);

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
 * @funcs: Full addresses of the functions that must reappear.
 * @n: Number of functions.
 *
 * A device can take a while to answer after a reset, so a single rescan may
 * miss it: rescan, then wait up to RESCAN_WAIT_MS for all of them to appear,
 * rescanning again every RESCAN_RETRY_MS. A rescan that fails ends the wait.
 *
 * Return: AMI_STATUS_OK or AMI_STATUS_ERROR.
 */
int ami_pci_rescan_wait(const struct ami_pci_addr *funcs, int n);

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
