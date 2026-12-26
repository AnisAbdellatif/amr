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
#include <signal.h>
#include <sys/file.h>
#include <sys/stat.h>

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

/* How long to wait for another process that resets or flashes a card */
#define LOCK_WAIT_MS			(120000)
#define LOCK_POLL_MS			(500)

/* Only root can write to the directory, so nobody else can hold the lock */
#define LOCK_DIR			"/run/ami"
#define LOCK_FILE			LOCK_DIR "/pci.lock"

#define PCI_PATH_MAX			(256)
#define PCI_BRIDGE_CONTROL		(0x3e)
#define PCI_BRIDGE_CTL_BUS_RESET	(0x40)

#define SYSFS_ENABLE			"1"
#define SYSFS_POWER_ON			"on"
#define SYSFS_PCI_DEVICES		"/sys/bus/pci/devices"
#define SYSFS_PCI_DRIVERS		"/sys/bus/pci/drivers"
#define SYSFS_PCI_RESCAN		"/sys/bus/pci/rescan"

/*****************************************************************************/
/* Local variables                                                           */
/*****************************************************************************/

/* The lock held by this thread; flock() already works between threads. */
static __thread struct {
	int      fd;       /* invalid if the shared lock goes without the file */
	int      depth;
	bool     exclusive;
	sigset_t signals;  /* mask to restore, if exclusive */
	int      port;     /* power control of a port kept awake, or invalid */
	char     port_power[16];  /* what to restore there */
} lock = { .fd = AMI_INVALID_FD, .port = AMI_INVALID_FD };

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
		if (c - str < 4 || sscanf(str, "%8x%n", &domain, &len) != 1 ||
		    str + len != c || domain == AMI_PCI_DOMAIN_ANY)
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
 * Get the sysfs name of a device.
 */
void ami_pci_name(const struct ami_pci_addr *addr, char name[AMI_PCI_NAME_MAX])
{
	snprintf(name, AMI_PCI_NAME_MAX, "%04x:%02x:%02x.%x",
		addr->domain, addr->bus, addr->dev, addr->func);
}

/*
 * Check if a device is in the PCI tree.
 */
bool ami_pci_present(const struct ami_pci_addr *addr)
{
	char name[AMI_PCI_NAME_MAX] = { 0 };
	char path[PCI_PATH_MAX] = { 0 };

	ami_pci_name(addr, name);
	snprintf(path, PCI_PATH_MAX, SYSFS_PCI_DEVICES "/%s", name);

	return access(path, F_OK) == 0;
}

/*
 * Check if a device is bound to a driver.
 */
bool ami_pci_bound(const struct ami_pci_addr *addr, const char *driver)
{
	char name[AMI_PCI_NAME_MAX] = { 0 };
	char path[PCI_PATH_MAX] = { 0 };

	ami_pci_name(addr, name);
	snprintf(path, PCI_PATH_MAX, SYSFS_PCI_DRIVERS "/%s/%s", driver, name);

	return access(path, F_OK) == 0;
}

/*
 * Find out if a device is an AVED or an AMR card.
 */
int ami_pci_base(const struct ami_pci_addr *addr, enum ami_base *base)
{
	char name[AMI_PCI_NAME_MAX] = { 0 };
	char path[PCI_PATH_MAX] = { 0 };
	char buf[16] = { 0 };
	ssize_t len = 0;
	int fd = AMI_INVALID_FD;

	ami_pci_name(addr, name);
	snprintf(path, PCI_PATH_MAX, SYSFS_PCI_DEVICES "/%s/base", name);

	fd = open(path, O_RDONLY);

	if (fd == AMI_INVALID_FD) {
		if (errno != ENOENT)
			return AMI_API_ERROR_M(AMI_ERROR_EBADF, "%s: %s", path, strerror(errno));

		*base = AMI_BASE_AMR;
		return AMI_STATUS_OK;
	}

	len = read(fd, buf, sizeof(buf) - 1);
	close(fd);

	if (len < 0)
		return AMI_API_ERROR_M(AMI_ERROR_EIO, "%s", path);

	if (strcmp(buf, "aved\n") == 0)
		*base = AMI_BASE_AVED;
	else if (strcmp(buf, "amr\n") == 0)
		*base = AMI_BASE_AMR;
	else
		return AMI_API_ERROR_M(AMI_ERROR_EFMT, "%s", path);

	return AMI_STATUS_OK;
}

/*
 * Find devices in the PCI tree.
 */
int ami_pci_find(const struct ami_pci_addr *match, const char *driver,
	struct ami_pci_addr *found, int max, int *n)
{
	int ret = AMI_STATUS_OK;
	DIR *dir = NULL;
	struct dirent *e = NULL;
	struct ami_pci_addr addr = { 0 };

	*n = 0;

	if (!(dir = opendir(SYSFS_PCI_DEVICES)))
		return AMI_API_ERROR(AMI_ERROR_EBADF);

	while ((ret = next_entry(dir, &e)) == AMI_STATUS_OK && e) {
		if (!ami_pci_parse(e->d_name, &addr) ||
		    (match->domain != AMI_PCI_DOMAIN_ANY && addr.domain != match->domain) ||
		    addr.bus != match->bus || addr.dev != match->dev ||
		    (match->func != AMI_PCI_FUNC_ANY && addr.func != match->func) ||
		    (driver && !ami_pci_bound(&addr, driver)))
			continue;

		if (*n < max)
			found[*n] = addr;
		(*n)++;
	}

	closedir(dir);
	return ret;
}

/*
 * Find a device and all other functions of its card.
 */
int ami_pci_find_card(struct ami_pci_addr *addr,
	struct ami_pci_addr funcs[AMI_PCI_FUNCS_MAX], int *n)
{
	struct ami_pci_addr card = *addr;
	bool found = false;

	card.func = AMI_PCI_FUNC_ANY;

	if (ami_pci_find(&card, NULL, funcs, AMI_PCI_FUNCS_MAX, n) != AMI_STATUS_OK)
		return AMI_STATUS_ERROR;

	for (int i = 0; i < *n; i++) {
		/* one card has no more than AMI_PCI_FUNCS_MAX functions */
		if (i == AMI_PCI_FUNCS_MAX || funcs[i].domain != funcs[0].domain)
			return AMI_API_ERROR_M(
				AMI_ERROR_EINVAL,
				"%02x:%02x exists in several PCI domains, give the domain",
				addr->bus,
				addr->dev
			);

		found |= (funcs[i].func == addr->func);
	}

	if (!found)
		return AMI_API_ERROR(AMI_ERROR_ENODEV);

	addr->domain = funcs[0].domain;
	return AMI_STATUS_OK;
}

/*
 * Find the port above a device.
 */
int ami_pci_port(const struct ami_pci_addr *addr, char port[AMI_PCI_NAME_MAX])
{
	char name[AMI_PCI_NAME_MAX] = { 0 };
	char path[PCI_PATH_MAX] = { 0 };
	char link[PCI_PATH_MAX] = { 0 };

	ami_pci_name(addr, name);
	snprintf(path, PCI_PATH_MAX, SYSFS_PCI_DEVICES "/%s", name);

	errno = 0;
	if (readlink(path, link, PCI_PATH_MAX - 1) == AMI_LINUX_STATUS_ERROR)
		return AMI_API_ERROR_M(AMI_ERROR_ERET, "errno %d (%s)", errno, strerror(errno));

	snprintf(port, AMI_PCI_NAME_MAX, "%s", basename(dirname(link)));
	return AMI_STATUS_OK;
}

/*
 * Take the host-wide lock for resets and flashing.
 */
int ami_pci_lock(bool exclusive)
{
	int fd = AMI_INVALID_FD;
	long waited = 0;

	if (lock.depth > 0) {
		if (exclusive && !lock.exclusive)
			return AMI_API_ERROR_M(AMI_ERROR_EINVAL, "no reset while flashing");

		lock.depth++;
		return AMI_STATUS_OK;
	}

	/* it may exist already; if this fails, so does the open */
	mkdir(LOCK_DIR, 0755);

	errno = 0;
	fd = open(LOCK_FILE, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);

	if ((fd == AMI_INVALID_FD) && exclusive)
		return AMI_API_ERROR_M(
			AMI_ERROR_EBADF,
			LOCK_FILE ": errno %d (%s)",
			errno,
			strerror(errno)
		);

	while ((fd != AMI_INVALID_FD) &&
	       (flock(fd, (exclusive ? LOCK_EX : LOCK_SH) | LOCK_NB) == AMI_LINUX_STATUS_ERROR)) {
		int err = errno;

		if (err == EINTR)
			continue;

		if ((err == EWOULDBLOCK) && (waited < LOCK_WAIT_MS)) {
			ami_msleep(LOCK_POLL_MS);
			waited += LOCK_POLL_MS;
			continue;
		}

		close(fd);

		if (err == EWOULDBLOCK)
			return AMI_API_ERROR_M(
				AMI_ERROR_EIO,
				"another process is still resetting or flashing a card"
			);

		if (exclusive)
			return AMI_API_ERROR_M(
				AMI_ERROR_EIO,
				LOCK_FILE ": errno %d (%s)",
				err,
				strerror(err)
			);

		fd = AMI_INVALID_FD;
	}

	lock.fd = fd;
	lock.depth = 1;
	lock.exclusive = exclusive;

	if (exclusive) {
		sigset_t set;

		sigemptyset(&set);
		sigaddset(&set, SIGINT);
		sigaddset(&set, SIGTERM);
		sigaddset(&set, SIGHUP);
		pthread_sigmask(SIG_BLOCK, &set, &lock.signals);
	}

	return AMI_STATUS_OK;
}

/*
 * Release the lock.
 */
void ami_pci_unlock(void)
{
	if ((lock.depth == 0) || (--lock.depth > 0))
		return;

	if (lock.port != AMI_INVALID_FD) {
		/* if this fails, the port stays awake, which does no harm */
		(void)!write(lock.port, lock.port_power, strlen(lock.port_power));
		close(lock.port);
		lock.port = AMI_INVALID_FD;
	}

	/* the file stays: removing it would let two processes lock two files */
	if (lock.fd != AMI_INVALID_FD)
		close(lock.fd);

	lock.fd = AMI_INVALID_FD;

	/* last, a pending signal may end the process here */
	if (lock.exclusive)
		pthread_sigmask(SIG_SETMASK, &lock.signals, NULL);
}

/*
 * Keep the port above a device awake.
 */
int ami_pci_keep_port_awake(const struct ami_pci_addr *addr)
{
	char port[AMI_PCI_NAME_MAX] = { 0 };
	char path[PCI_PATH_MAX] = { 0 };
	ssize_t len = 0;
	int fd = AMI_INVALID_FD;

	/* a boot may end in a hot reset of the same card */
	if (lock.port != AMI_INVALID_FD)
		return AMI_STATUS_OK;

	if (ami_pci_port(addr, port) != AMI_STATUS_OK)
		return AMI_STATUS_ERROR;

	snprintf(path, PCI_PATH_MAX, SYSFS_PCI_DEVICES "/%s/power/control", port);
	fd = open(path, O_RDWR | O_CLOEXEC);

	if (fd == AMI_INVALID_FD) {
		/* a kernel without power management does not suspend ports */
		if (errno == ENOENT)
			return AMI_STATUS_OK;

		return AMI_API_ERROR_M(AMI_ERROR_EBADF, "%s: %s", path, strerror(errno));
	}

	errno = 0;
	len = read(fd, lock.port_power, sizeof(lock.port_power) - 1);

	if ((len <= 0) || (write(fd, SYSFS_POWER_ON, strlen(SYSFS_POWER_ON)) < 0)) {
		int err = errno;

		close(fd);
		return AMI_API_ERROR_M(AMI_ERROR_EIO, "%s: %s", path, strerror(err));
	}

	lock.port_power[len] = '\0';
	lock.port = fd;
	return AMI_STATUS_OK;
}

/*
 * Remove a device from the PCI tree.
 */
int ami_pci_remove(const struct ami_pci_addr *addr)
{
	int ret = AMI_STATUS_ERROR;
	int file = AMI_INVALID_FD;
	char name[AMI_PCI_NAME_MAX] = { 0 };
	char path[PCI_PATH_MAX] = { 0 };

	ami_pci_name(addr, name);
	snprintf(path, PCI_PATH_MAX, SYSFS_PCI_DEVICES "/%s/remove", name);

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
int ami_pci_remove_siblings(const struct ami_pci_addr *addr,
	const struct ami_pci_addr *funcs, int n, int *n_removed)
{
	*n_removed = 0;

	for (int i = 0; i < n; i++) {
		if (funcs[i].func == addr->func)
			continue;

		if (ami_pci_remove(&funcs[i]) != AMI_STATUS_OK)
			return AMI_STATUS_ERROR;

		(*n_removed)++;
	}

	return AMI_STATUS_OK;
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
 * Rescan until every given function is back.
 */
int ami_pci_rescan_wait(const struct ami_pci_addr *funcs, int n)
{
	int ret = ami_pci_rescan();
	long waited = 0;

	/* without a rescan nothing comes back, so there is nothing to wait for */
	while (ret == AMI_STATUS_OK) {
		bool all = true;

		for (int i = 0; i < n && all; i++)
			all = ami_pci_present(&funcs[i]);

		if (all)
			return ret;

		if (waited >= RESCAN_WAIT_MS)
			return AMI_API_ERROR(AMI_ERROR_ENODEV);

		ami_msleep(RESCAN_POLL_MS);
		waited += RESCAN_POLL_MS;

		if (waited % RESCAN_RETRY_MS == 0)
			ret = ami_pci_rescan();
	}

	return ret;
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
