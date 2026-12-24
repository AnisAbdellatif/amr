// SPDX-License-Identifier: GPL-2.0-only
/*
 * ami_pci.c - This file contains the operations on the host's PCI tree
 *             (lookup, removal, rescan and bus reset)
 *
 * Copyright (c) 2023-2026 Advanced Micro Devices, Inc. All rights reserved.
 */

/* Standard includes */
#include <stdio.h>
#include <fcntl.h>
#include <unistd.h>
#include <string.h>
#include <errno.h>
#include <libgen.h>
#include <dirent.h>

/* Private API includes */
#include "ami_internal.h"
#include "ami_pci.h"

/*****************************************************************************/
/* Defines                                                                   */
/*****************************************************************************/

/*
 * NOTE: The following delays may need tweaking.
 * It is possible that a device may not show up after a rescan
 * if improper delays are used!
 */
#define HOT_RESET_SBR_SET_DELAY_MS	(2)
#define HOT_RESET_RESCAN_DELAY_MS	(5000)
/*
 * After a rescan, wait this long for the removed functions to come back,
 * rescanning again every RESCAN_RETRY_MS.
 */
#define RESCAN_WAIT_MS			(60000)
#define RESCAN_POLL_MS			(1000)
#define RESCAN_RETRY_MS			(5000)

#define PCI_PATH_MAX			(256)
#define PCI_BRIDGE_CONTROL		(0x3e)
#define PCI_BRIDGE_CTL_BUS_RESET	(0x40)

#define SYSFS_ENABLE			"1"
#define SYSFS_PCI_RESCAN		"/sys/bus/pci/rescan"

/*****************************************************************************/
/* Local function definitions                                                */
/*****************************************************************************/

/*
 * Write the bridge control register of the port above the device.
 */
static int bridge_ctl_access(int config, uint16_t *bridge_ctl, bool write_it)
{
	ssize_t n = 0;

	errno = 0;
	if (lseek(config, PCI_BRIDGE_CONTROL, SEEK_SET) == AMI_LINUX_STATUS_ERROR)
		return AMI_API_ERROR_M(AMI_ERROR_EIO, "errno %d (%s)", errno, strerror(errno));

	errno = 0;
	n = write_it ? write(config, bridge_ctl, sizeof(uint16_t)) :
		       read(config, bridge_ctl, sizeof(uint16_t));
	if (n != sizeof(uint16_t))
		return AMI_API_ERROR_M(AMI_ERROR_EIO, "errno %d (%s)", errno, strerror(errno));

	return AMI_STATUS_OK;
}

/*
 * Get the next entry of a directory. At the end, `e` is NULL.
 */
static int next_entry(DIR *dir, struct dirent **e)
{
	/* NULL means both the end and an error, only errno tells them apart */
	errno = 0;
	*e = readdir(dir);

	if (!*e && errno)
		return AMI_API_ERROR_M(AMI_ERROR_EIO, "errno %d (%s)", errno, strerror(errno));

	return AMI_STATUS_OK;
}

/*****************************************************************************/
/* Private API function definitions                                          */
/*****************************************************************************/

/*
 * Parse a PCI address.
 */
bool ami_pci_parse(const char *str, struct ami_pci_addr *addr)
{
	unsigned int domain = AMI_PCI_DOMAIN_ANY, bus = 0, dev = 0, func = 0;
	const char *bdf = str;
	const char *c = NULL;
	int len = 0;

	if (!str || !addr || !(c = strchr(str, ':')))
		return false;

	/* sscanf alone would also take blanks, signs and "0x" */
	if (str[strspn(str, "0123456789abcdefABCDEF:.")])
		return false;

	/* a second colon: the first field is the domain */
	if (strchr(c + 1, ':')) {
		if (c - str < 4 || c - str > 8 || sscanf(str, "%8x:", &domain) != 1 ||
		    domain == AMI_PCI_DOMAIN_ANY)
			return false;
		bdf = c + 1;
	}

	if (sscanf(bdf, "%2x:%2x.%1x%n", &bus, &dev, &func, &len) != 3 ||
	    bdf[len] || dev > 0x1f || func > 7)
		return false;

	*addr = (struct ami_pci_addr) { domain, bus, dev, func };
	return true;
}

/*
 * Find a device's sysfs name, domain included.
 */
int ami_pci_dev_name(uint16_t bdf, char name[AMI_PCI_NAME_MAX])
{
	int ret = AMI_STATUS_OK;
	DIR *dir = NULL;
	struct dirent *e = NULL;
	unsigned int d = 0, b = 0, s = 0, f = 0;
	int found = 0;
	bool found_ami = false;

	if (!(dir = opendir(AMI_PCI_DEVICES)))
		return AMI_API_ERROR(AMI_ERROR_EBADF);

	while ((ret = next_entry(dir, &e)) == AMI_STATUS_OK && e) {
		char link[PCI_PATH_MAX] = { 0 };
		char path[sizeof(AMI_PCI_DEVICES) + sizeof(e->d_name) + 8] = { 0 };
		size_t len = strlen(e->d_name);
		bool ami = false;
		ssize_t n = 0;

		if (len >= AMI_PCI_NAME_MAX ||
		    sscanf(e->d_name, "%x:%x:%x.%x", &d, &b, &s, &f) != 4 ||
		    AMI_MK_BDF(b, s, f) != bdf)
			continue;

		snprintf(path, sizeof(path), AMI_PCI_DEVICES "/%s/driver", e->d_name);
		n = readlink(path, link, sizeof(link) - 1);
		if (n > 0) {
			link[n] = '\0';
			ami = !strcmp(basename(link), "ami");
		}

		/* the ami-bound one wins; two others are ambiguous */
		if (!found || (ami && !found_ami)) {
			memcpy(name, e->d_name, len + 1);
			found_ami = ami;
			found = 1;
		} else if (ami == found_ami) {
			found = 2;
		}
	}

	closedir(dir);

	if (ret)
		return ret;

	if (found != 1)
		return AMI_API_ERROR(found ? AMI_ERROR_EINVAL : AMI_ERROR_ENODEV);

	return AMI_STATUS_OK;
}

/*
 * Remove a device, by sysfs name, from the PCI tree.
 */
int ami_pci_remove(const char *name)
{
	int ret = AMI_STATUS_ERROR;
	int file = AMI_INVALID_FD;
	char path[PCI_PATH_MAX] = { 0 };

	snprintf(path, PCI_PATH_MAX, AMI_PCI_DEVICES "/%s/remove", name);

	if ((file = open(path, O_WRONLY)) != AMI_INVALID_FD) {
		if (write(file, SYSFS_ENABLE, strlen(SYSFS_ENABLE)) != AMI_LINUX_STATUS_ERROR)
			ret = AMI_STATUS_OK;
		else
			ret = AMI_API_ERROR(AMI_ERROR_EIO);

		close(file);
	} else {
		ret = AMI_API_ERROR(AMI_ERROR_EBADF);
	}

	return ret;
}

/*
 * Remove every other function of a device from the PCI tree.
 */
int ami_pci_remove_siblings(uint16_t bdf,
	char (*removed)[AMI_PCI_NAME_MAX], int *n_removed)
{
	int ret = AMI_STATUS_OK;
	char own[AMI_PCI_NAME_MAX] = { 0 };
	char others[AMI_PCI_FUNCS_MAX][AMI_PCI_NAME_MAX] = { { 0 } };
	unsigned int dom = 0, d = 0, b = 0, s = 0, f = 0;
	int n = 0;
	DIR *dir = NULL;
	struct dirent *e = NULL;

	*n_removed = 0;

	if ((ret = ami_pci_dev_name(bdf, own)))
		return ret;

	sscanf(own, "%x:", &dom);

	/* collect first: removing entries while reading the directory is not safe */
	if (!(dir = opendir(AMI_PCI_DEVICES)))
		return AMI_API_ERROR(AMI_ERROR_EBADF);

	while ((ret = next_entry(dir, &e)) == AMI_STATUS_OK && e) {
		size_t len = strlen(e->d_name);

		if (len >= AMI_PCI_NAME_MAX ||
		    sscanf(e->d_name, "%x:%x:%x.%x", &d, &b, &s, &f) != 4 ||
		    d != dom || b != AMI_PCI_BUS(bdf) || s != AMI_PCI_DEV(bdf) ||
		    f == AMI_PCI_FUNC(bdf))
			continue;

		if (n == AMI_PCI_FUNCS_MAX) {
			ret = AMI_API_ERROR(AMI_ERROR_EINVAL);
			break;
		}
		memcpy(others[n++], e->d_name, len + 1);
	}

	closedir(dir);

	if (ret)
		return ret;

	for (int i = 0; i < n; i++) {
		if ((ret = ami_pci_remove(others[i])) != AMI_STATUS_OK)
			break;

		memcpy(removed[(*n_removed)++], others[i], AMI_PCI_NAME_MAX);
	}

	return ret;
}

/*
 * Rescan the PCI bus.
 */
int ami_pci_rescan(void)
{
	int ret = AMI_STATUS_ERROR;
	int file = AMI_INVALID_FD;

	if ((file = open(SYSFS_PCI_RESCAN, O_WRONLY)) != AMI_INVALID_FD) {
		if (write(file, SYSFS_ENABLE, strlen(SYSFS_ENABLE)) != AMI_LINUX_STATUS_ERROR)
			ret = AMI_STATUS_OK;
		else
			ret = AMI_API_ERROR(AMI_ERROR_EIO);

		close(file);
	} else {
		ret = AMI_API_ERROR(AMI_ERROR_EBADF);
	}

	return ret;
}

/*
 * Rescan until every named function is back.
 */
int ami_pci_rescan_wait(char names[][AMI_PCI_NAME_MAX], int n)
{
	int ret = ami_pci_rescan();
	long waited = 0;

	for (;;) {
		bool all = true;

		for (int i = 0; i < n && all; i++) {
			char path[PCI_PATH_MAX] = { 0 };

			snprintf(path, sizeof(path), AMI_PCI_DEVICES "/%s", names[i]);
			all = (access(path, F_OK) == 0);
		}

		if (all)
			return ret;

		if (waited >= RESCAN_WAIT_MS)
			return AMI_API_ERROR(AMI_ERROR_ENODEV);

		ami_msleep(RESCAN_POLL_MS);
		waited += RESCAN_POLL_MS;

		if (waited % RESCAN_RETRY_MS == 0)
			ret = ami_pci_rescan();
	}
}

/*
 * Reset the bus below a port.
 */
int ami_pci_bus_reset(int config)
{
	int ret = AMI_STATUS_ERROR;
	uint16_t bridge_ctl = 0;

	/*
	 * On some systems, the device that is being reset disappears from the host,
	 * forcing a system reboot - adding a delay before setting the SBR seems
	 * to mitigate this issue.
	 */
	ami_msleep(HOT_RESET_SBR_SET_DELAY_MS);

	/* Toggle SBR: read BRIDGE_CONTROL, set SBR (the PDI reloads here) */
	if ((ret = bridge_ctl_access(config, &bridge_ctl, false)) != AMI_STATUS_OK)
		return ret;

	bridge_ctl |= PCI_BRIDGE_CTL_BUS_RESET;
	if ((ret = bridge_ctl_access(config, &bridge_ctl, true)) != AMI_STATUS_OK)
		return ret;

	/* Wait a short while before resetting the SBR */
	ami_msleep(HOT_RESET_SBR_SET_DELAY_MS);

	/* Reset SBR; a bus left in reset would keep the card from coming back */
	bridge_ctl &= ~PCI_BRIDGE_CTL_BUS_RESET;
	if ((ret = bridge_ctl_access(config, &bridge_ctl, true)) != AMI_STATUS_OK)
		bridge_ctl_access(config, &bridge_ctl, true);

	/* Give enough time for the PDI to initialize */
	ami_msleep(HOT_RESET_RESCAN_DELAY_MS);

	return ret;
}
