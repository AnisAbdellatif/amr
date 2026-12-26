// SPDX-License-Identifier: GPL-2.0-only
/*
 * ami_device.c - This file contains the implementation of device related logic
 *
 * Copyright (c) 2023-2026 Advanced Micro Devices, Inc. All rights reserved.
 */

/* Standard includes */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <fcntl.h>
#include <unistd.h>
#include <string.h>
#include <errno.h>
#include <sys/stat.h>
#include <sys/ioctl.h>

/* Private API includes */
#include "ami_internal.h"
#include "ami_device_internal.h"
#include "ami_sensor_internal.h"
#include "ami_ioctl.h"
#include "ami_api_version.h"
#include "ami_mem_access.h"
#include "ami_pci.h"

/*****************************************************************************/
/* Defines                                                                   */
/*****************************************************************************/

/* Device sysfs attributes */
#define SYSFS_LOGIC_UUID		"logic_uuid"
#define SYSFS_PCI_VENDOR		"vendor"
#define SYSFS_PCI_DEVICE		"device"
#define SYSFS_PCI_NUMA_NODE		"numa_node"
#define SYSFS_PCI_CPULIST		"local_cpulist"
#define SYSFS_DEV_STATE			"dev_state"
#define SYSFS_DEV_NAME			"dev_name"
#define SYSFS_AMC_VERSION		"amc_version"

#define AMC_VERSION_ATTR_FMT	"%hhd.%hhd.%hhd +%hd *%hhd"
#define AMC_VERSION_ATTR_FIELDS	(5)
#define AMC_VERSION_ATTR_SIZE	(16)

/*
 * The AMI driver creates link speed/width attributes because
 * the pre-existing attributes created by the PCIe core return invalid
 * values on some systems.
 */
#define SYSFS_PCI_LINK_SPEED_C	"link_speed_current"
#define SYSFS_PCI_LINK_SPEED_M	"link_speed_max"
#define SYSFS_PCI_LINK_WIDTH_C	"link_width_current"
#define SYSFS_PCI_LINK_WIDTH_M	"link_width_max"

#define SYSFS_PCI_CONFIG		"/sys/bus/pci/devices/%s/config"

/* PMC GPIO of an AVED card: if set, a hot reset loads the selected image */
#define HOT_RESET_GPIO_BAR		(0)
#define HOT_RESET_GPIO_OFFSET	(0x1040000)
#define HOT_RESET_GPIO_ENABLE	(1)

/*****************************************************************************/
/* Local function declarations                                               */
/*****************************************************************************/

/**
 * open_sysfs() - Open a sysfs node for either reading or writing (or both).
 * @dev: Device handle.
 * @attr: Attribute name.
 * @mode: File mode (O_RDONLY, O_WRONLY, O_RDWR).
 *
 * Return: The file descriptor (-1 on error).
 */
static int open_sysfs(ami_device *dev, const char *attr, int mode);

/**
 * discard_handle() - Delete a handle that could not be set up.
 * @dev: Pointer to device handle.
 *
 * The last error stays the one that made the setup fail.
 */
static void discard_handle(ami_device **dev);

/**
 * get_new_device_handle() - Get a fresh handle for a specific device.
 * @new_dev: Variable to store new handle.
 * @addr: PCI address of old handle.
 * @with_sensors: Did the old handle have sensor data?
 *
 * This function is essentially a wrapper for `ami_dev_find_addr` which performs
 * some additional setup to ensure that the new device handle is in the same
 * state as the old handle (i.e., if the old handle had sensor data, an attempt
 * will be made to fetch sensor data for the new handle also).
 *
 * Return: AMI_STATUS_OK or AMI_STATUS_ERROR
 */
static int get_new_device_handle(ami_device **new_dev, const struct ami_pci_addr *addr,
	bool with_sensors);

/**
 * bring_back() - Bring a card back into the PCI tree after it was removed.
 * @dev: Device handle; replaced by a new one if it was deleted (may be NULL).
 * @addr: PCI address of the device.
 * @funcs: All functions of the card.
 * @n_funcs: Number of functions.
 * @with_sensors: Did the old handle have sensor data?
 * @bound: Must the device be bound to the driver again?
 * @ready: Must it be READY too?
 * @ret: Result of the reset so far; if it is an error, it is also the result
 *   of this function, and the last error stays the one that belongs to it.
 *
 * Return: AMI_STATUS_OK or AMI_STATUS_ERROR
 */
static int bring_back(ami_device **dev, const struct ami_pci_addr *addr,
	const struct ami_pci_addr *funcs, int n_funcs, bool with_sensors,
	bool bound, bool ready, int ret);

/**
 * do_app_setup() - Utility function to execute an app setup IOCTL.
 * @dev: Device handle.
 * @arg: Type of setup action to perform.
 *
 * Return: AMI_STATUS_OK or AMI_STATUS_ERROR.
 */
static int do_app_setup(ami_device *dev, enum ami_ioc_app_setup arg);

/**
 * resolve_domain() - Find the domain of a device the driver lists without one.
 * @addr: PCI address of the device, to be completed.
 *
 * Return: AMI_STATUS_OK or AMI_STATUS_ERROR.
 */
static int resolve_domain(struct ami_pci_addr *addr);

/**
 * find_dev() - Find the next device that matches the specified criteria.
 * @dev: Pointer to device handle.
 * @domain: Device must be in this PCI domain (can be AMI_PCI_DOMAIN_ANY)
 * @b: Device must have this bus number (can be AMI_ANY_DEV)
 * @d: Device must have this device number (can be AMI_ANY_DEV)
 * @f: Device must have this function number (can be AMI_ANY_DEV)
 * @prev: Previous device handle (may be NULL)
 * @unique: Fail if more than one device matches.
 *
 * Return: AMI_STATUS_OK or AMI_STATUS_ERROR.
 */
static int find_dev(ami_device **dev, uint32_t domain, int b, int d, int f,
	ami_device *prev, bool unique);

/*****************************************************************************/
/* Local function definitions                                                */
/*****************************************************************************/

/*
 * Open a sysfs node.
 */
static int open_sysfs(ami_device *dev, const char *attr, int mode)
{
	int file = AMI_INVALID_FD;
	char path[AMI_SYSFS_PATH_MAX] = { 0 };
	char name[AMI_PCI_NAME_MAX] = { 0 };
	struct ami_pci_addr addr = { 0 };

	if (!dev || !attr)
		return file;

	addr = ami_dev_get_addr(dev);
	ami_pci_name(&addr, name);
	snprintf(path, AMI_SYSFS_PATH_MAX, AMI_DEV_SYSFS_NODE, name, attr);

	return open(path, mode);
}

/*
 * Delete a handle that could not be set up.
 */
static void discard_handle(ami_device **dev)
{
	struct ami_error_state err = { 0 };

	ami_save_error(&err);
	ami_dev_delete(dev);
	ami_restore_error(&err);
}

/*
 * Get a fresh handle for a specific device.
 */
static int get_new_device_handle(ami_device **new_dev, const struct ami_pci_addr *addr,
	bool with_sensors)
{
	int ret = AMI_STATUS_ERROR;

	if (!new_dev || (*new_dev))
		return AMI_API_ERROR(AMI_ERROR_EINVAL);

	ret = ami_dev_find_addr(new_dev, addr);

	/* Check if we need to setup sensors. */
	if ((ret == AMI_STATUS_OK) && with_sensors) {
		ret = ami_sensor_discover(*new_dev);

		if (ret != AMI_STATUS_OK)
			discard_handle(new_dev);
	}

	return ret;
}

/*
 * Bring a card back into the PCI tree after it was removed.
 */
static int bring_back(ami_device **dev, const struct ami_pci_addr *addr,
	const struct ami_pci_addr *funcs, int n_funcs, bool with_sensors,
	bool bound, bool ready, int ret)
{
	struct ami_error_state err = { 0 };

	ami_save_error(&err);
	ret = ami_keep_first(ret, ami_pci_rescan_wait(funcs, n_funcs), &err);

	/* being in the PCI tree does not mean that the card works */
	if (bound)
		ret = ami_keep_first(ret, ami_dev_check_state(addr, ready), &err);

	if (dev && !(*dev))
		ret = ami_keep_first(ret, get_new_device_handle(dev, addr, with_sensors), &err);

	return ret;
}

/*
 * Execute a generic IOCTL.
 */
static int do_app_setup(ami_device *dev, enum ami_ioc_app_setup arg)
{
	int ret = AMI_STATUS_ERROR;

	if (!dev)
		return AMI_API_ERROR(AMI_ERROR_EINVAL);

	if (ami_open_cdev(dev) != AMI_STATUS_OK)
		return AMI_STATUS_ERROR;

	if (ioctl(dev->cdev, AMI_IOC_APP_SETUP, arg) == AMI_LINUX_STATUS_ERROR)
		ret = AMI_API_ERROR_M(
			AMI_ERROR_EIO,
			"errno %d (%s)",
			errno,
			strerror(errno)
		);
	else
		ret = AMI_STATUS_OK;

	return ret;
}

/*
 * Find the domain of a device the driver lists without one.
 */
static int resolve_domain(struct ami_pci_addr *addr)
{
	struct ami_pci_addr found = { 0 };
	int n = 0;

	/* domain 0 first: the driver may list only the other domains in full */
	addr->domain = 0;
	if (ami_pci_bound(addr, "ami"))
		return AMI_STATUS_OK;

	addr->domain = AMI_PCI_DOMAIN_ANY;
	if (ami_pci_find(addr, "ami", &found, 1, &n) != AMI_STATUS_OK)
		return AMI_STATUS_ERROR;

	if (n != 1)
		return AMI_API_ERROR_M(
			n ? AMI_ERROR_EINVAL : AMI_ERROR_ENODEV,
			"%d devices %02x:%02x.%x are bound to the ami driver",
			n,
			addr->bus,
			addr->dev,
			addr->func
		);

	addr->domain = found.domain;
	return AMI_STATUS_OK;
}

/*
 * Find the next device that matches the specified criteria.
 */
static int find_dev(ami_device **dev, uint32_t domain, int b, int d, int f,
	ami_device *prev, bool unique)
{
	int ret = AMI_STATUS_OK;

	/* For reading the device file. */
	FILE *file = NULL;
	char *line = NULL;
	size_t len = 0;
	bool passed_prev = false;
	int previous_dev = 0;
	int current_line = 0;
	struct ami_version driver_ver = { 0 };
	/* The device found. */
	ami_device found = { 0 };
	struct ami_pci_addr found_addr = { 0 };
	bool is_found = false;

	if (!dev || *dev)
		return AMI_API_ERROR(AMI_ERROR_EINVAL);

	/* Check driver version */
	if (ami_get_driver_version(&driver_ver) != AMI_STATUS_ERROR) {
		if ((GIT_TAG_VER_MAJOR != driver_ver.major) || (GIT_TAG_VER_MINOR != driver_ver.minor))
			return AMI_API_ERROR(AMI_ERROR_EVER);
	} else {
		return AMI_STATUS_ERROR;
	}

	file = fopen(AMI_DEVICES_MAP, "r");

	if (!file)
		return AMI_API_ERROR(AMI_ERROR_EBADF);

	while (getline(&line, &len, file) != AMI_LINUX_STATUS_ERROR) {
		/* Parsed values. The name has a domain only if the driver gives one. */
		char name[AMI_PCI_NAME_MAX] = { 0 };
		struct ami_pci_addr addr = { 0 };
		int cdev_num = 0;
		int hwmon_num = 0;

		/* First line is the number of devices. */
		if (0 == current_line++)
			continue;

		if (sscanf(line, "%19s %d %d", name, &cdev_num, &hwmon_num) != 3 ||
		    !ami_pci_parse(name, &addr)) {
			ret = AMI_API_ERROR(AMI_ERROR_EFMT);
			break;
		}

		if (!passed_prev && (!prev || (previous_dev == prev->cdev_num)))
			passed_prev = true;

		previous_dev = cdev_num;

		if (!passed_prev ||
		    ((b != AMI_ANY_DEV) && (addr.bus != b)) ||
		    ((d != AMI_ANY_DEV) && (addr.dev != d)) ||
		    ((f != AMI_ANY_DEV) && (addr.func != f)))
			continue;

		if ((addr.domain == AMI_PCI_DOMAIN_ANY) &&
		    ((ret = resolve_domain(&addr)) != AMI_STATUS_OK))
			break;

		if ((domain != AMI_PCI_DOMAIN_ANY) && (addr.domain != domain))
			continue;

		if (is_found) {
			ret = AMI_API_ERROR_M(
				AMI_ERROR_EINVAL,
				"%02x:%02x.%x exists in several PCI domains, give the domain",
				addr.bus,
				addr.dev,
				addr.func
			);
			break;
		}

		/* Initialise device attributes. */
		is_found = true;
		found.bdf = AMI_MK_BDF(addr.bus, addr.dev, addr.func);
		found.domain = addr.domain;
		found.cdev = AMI_INVALID_FD;
		found.cdev_num = cdev_num;
		found.hwmon_num = hwmon_num;
		snprintf(found.cdev_name, AMI_DEV_NAME_MAX, "ami-bdf-%s", name);

		if (!unique)
			break;
	}

	fclose(file);
	free(line);

	if (ret != AMI_STATUS_OK)
		return ret;

	/* Check if device was found. */
	if (!is_found)
		return AMI_API_ERROR(AMI_ERROR_ENODEV);

	found_addr = ami_dev_get_addr(&found);

	if (ami_pci_base(&found_addr, &found.base) != AMI_STATUS_OK)
		return AMI_STATUS_ERROR;

	*dev = (ami_device*)calloc(1, sizeof(ami_device));

	if (!(*dev))
		return AMI_API_ERROR(AMI_ERROR_ENOMEM);

	**dev = found;
	ret = ami_dev_register(*dev);

	if (ret != AMI_STATUS_OK)
		discard_handle(dev);

	return ret;
}

/*****************************************************************************/
/* Private API function definitions                                          */
/*****************************************************************************/

/*
 * Get the full PCI address of a device.
 */
struct ami_pci_addr ami_dev_get_addr(const ami_device *dev)
{
	return (struct ami_pci_addr) {
		.domain = dev->domain,
		.bus = AMI_PCI_BUS(dev->bdf),
		.dev = AMI_PCI_DEV(dev->bdf),
		.func = AMI_PCI_FUNC(dev->bdf),
	};
}

/*
 * Find the device with exactly this PCI address.
 */
int ami_dev_find_addr(ami_device **dev, const struct ami_pci_addr *addr)
{
	return find_dev(dev, addr->domain, addr->bus, addr->dev, addr->func, NULL, true);
}

/*
 * Check that the driver has a device up and running.
 */
int ami_dev_check_state(const struct ami_pci_addr *addr, bool ready)
{
	ami_device dev = { 0 };
	char name[AMI_PCI_NAME_MAX] = { 0 };
	char state[AMI_DEV_STATE_SIZE] = { 0 };

	dev.bdf = AMI_MK_BDF(addr->bus, addr->dev, addr->func);
	dev.domain = addr->domain;
	ami_pci_name(addr, name);

	if (!ami_pci_bound(addr, "ami"))
		return AMI_API_ERROR_M(AMI_ERROR_ENODEV, "%s is not bound to the ami driver", name);

	if (ami_dev_get_state(&dev, state) != AMI_STATUS_OK)
		return AMI_STATUS_ERROR;

	if (ready && (strcmp(state, AMI_DEV_READY_STR) != 0))
		return AMI_API_ERROR_M(AMI_ERROR_ERET, "%s is in state %s", name, state);

	return AMI_STATUS_OK;
}

/*
 * Open a character device file.
*/
int ami_open_cdev(ami_device *dev)
{
	int ret = AMI_STATUS_ERROR;
	int fd = AMI_INVALID_FD;
	char path[AMI_DEV_NAME_MAX] = { 0 };

	if (!dev)
		return AMI_API_ERROR(AMI_ERROR_EINVAL);

	if (dev->cdev != AMI_INVALID_FD)
		return AMI_STATUS_OK;  /* Device already opened */

	snprintf(path, AMI_DEV_NAME_MAX, "/dev/%.32s", dev->cdev_name);

	fd = open(path, O_RDWR | O_NONBLOCK);

	if (fd != AMI_INVALID_FD) {
		dev->cdev = fd;
		ret = AMI_STATUS_OK;
	} else {
		ret = AMI_API_ERROR(AMI_ERROR_EBADF);
	}

	return ret;
}

/*
 * Close a character device file.
 */
int ami_close_cdev(ami_device *dev)
{
	int fd = AMI_INVALID_FD;

	if (!dev)
		return AMI_API_ERROR(AMI_ERROR_EINVAL);

	if (dev->cdev == AMI_INVALID_FD)
		return AMI_STATUS_OK;  /* Device already closed */

	/* closed even if close() reports an error */
	fd = dev->cdev;
	dev->cdev = AMI_INVALID_FD;

	if (close(fd) != AMI_LINUX_STATUS_ERROR)
		return AMI_STATUS_OK;

	return AMI_API_ERROR(AMI_ERROR_EBADF);
}

/*
 * Read a sysfs attribute.
 */
int ami_read_sysfs(ami_device *dev, const char *attr, char *buf)
{
	int file = AMI_INVALID_FD;
	int ret = AMI_STATUS_ERROR;

	if (!dev || !attr || !buf)
		return AMI_API_ERROR(AMI_ERROR_EINVAL);

	file = open_sysfs(dev, attr, O_RDONLY);

	if (file != AMI_INVALID_FD) {
		ssize_t bytes = read(file, buf, AMI_SYSFS_STR_MAX - 1);

		if (bytes != AMI_LINUX_STATUS_ERROR) {
			buf[bytes] = '\0';
			ret = AMI_STATUS_OK;
		} else {
			ret = AMI_API_ERROR(AMI_ERROR_EIO);
		}

		close(file);
	} else {
		ret = AMI_API_ERROR(AMI_ERROR_EBADF);
	}

	return ret;
}

/*
 * Register the current process with a driver device.
 */
int ami_dev_register(ami_device *dev)
{
	if (!dev)
		return AMI_API_ERROR(AMI_ERROR_EINVAL);

	return do_app_setup(dev, IOC_APP_SETUP_REGISTER);
}

/*
 * Deregister the current process from a driver device.
 */
int ami_dev_deregister(ami_device *dev)
{
	if (!dev)
		return AMI_API_ERROR(AMI_ERROR_EINVAL);

	return do_app_setup(dev, IOC_APP_SETUP_DEREGISTER);
}

/*****************************************************************************/
/* Public API function definitions                                           */
/*****************************************************************************/

/*
 * Find the next PCI device attached to the AMI driver.
 */
int ami_dev_find_next(ami_device **dev, int b, int d, int f, ami_device *prev)
{
	return find_dev(dev, AMI_PCI_DOMAIN_ANY, b, d, f, prev, false);
}

/*
 * Find a PCIe device with a specific BDF.
 */
int ami_dev_find(const char *bdf, ami_device **dev)
{
	struct ami_pci_addr addr = { 0 };

	if (!dev || !ami_pci_parse(bdf, &addr))
		return AMI_API_ERROR(AMI_ERROR_EINVAL);

	return ami_dev_find_addr(dev, &addr);
}

/*
 * Find a device and perform setup logic on it.
 */
int ami_dev_bringup(const char *bdf, ami_device **dev)
{
	int ret = AMI_STATUS_ERROR;

	if (!bdf || !dev)
		return AMI_API_ERROR(AMI_ERROR_EINVAL);

	if (ami_dev_find(bdf, dev) == AMI_STATUS_OK) {
		ret = ami_sensor_discover(*dev);

		if (ret != AMI_STATUS_OK)
			discard_handle(dev);
	}

	return ret;
}

/*
 * Free device memory.
 */
void ami_dev_delete(ami_device **dev)
{
	if (dev && *dev) {
		/* Free sensor data. */
		if ((*dev)->sensors) {
			struct ami_sensor *sensor = (*dev)->sensors;
			struct ami_sensor *next = NULL;

			while (sensor) {
				next = sensor->next;

				/* Free private data. */
				free(sensor->sensor_data->temp);
				free(sensor->sensor_data->power);
				free(sensor->sensor_data->current);
				free(sensor->sensor_data->voltage);
				free(sensor->sensor_data);

				/* Free sensor. */
				free(sensor);
				sensor = next;
			}

			(*dev)->num_sensors = 0;
			(*dev)->num_total_sensors = 0;
			(*dev)->sensors = NULL;
		}

		/* Cleanup device. */
		ami_dev_deregister(*dev);
		ami_close_cdev(*dev);
		free(*dev);
		*dev = NULL;
	}
}

/*
 * Request elevated device permissions.
 */
int ami_dev_request_access(ami_device *dev)
{
	if (!dev)
		return AMI_API_ERROR(AMI_ERROR_EINVAL);

	dev->cap_override = true;
	return AMI_STATUS_OK;
}

/*
 * Remove a device from the PCI tree and rescan the bus, with the lock held.
 */
static int pci_reload(ami_device **dev, struct ami_pci_addr addr)
{
	int ret = AMI_STATUS_ERROR;
	struct ami_pci_addr funcs[AMI_PCI_FUNCS_MAX] = { 0 };
	int n_funcs = 0;
	int n_removed = 0;
	bool has_sensors = dev && ((*dev)->sensors != NULL);
	bool bound = false;
	bool ready = false;
	enum ami_base base = AMI_BASE_AMR;

	/* every function of the card, while it is still there */
	ret = ami_pci_find_card(&addr, funcs, &n_funcs);

	/* a device lost by an earlier reset or removal comes back with a rescan */
	if ((ret != AMI_STATUS_OK) && (ami_last_error == AMI_ERROR_ENODEV)) {
		ret = ami_pci_rescan();

		if (ret == AMI_STATUS_OK)
			ret = ami_pci_find_card(&addr, funcs, &n_funcs);
	}

	if (ret != AMI_STATUS_OK)
		return ret;

	/*
	 * Expect the state it is in now: a card without a running AMC is not
	 * READY, and one without the driver may be here to be recovered.
	 */
	bound = ami_pci_bound(&addr, "ami");
	ready = bound && (ami_dev_check_state(&addr, true) == AMI_STATUS_OK);

	/* only the driver knows the base; without it, remove everything */
	if (bound && (ami_pci_base(&addr, &base) != AMI_STATUS_OK))
		return AMI_STATUS_ERROR;

	/* the other functions of an AVED card stay as they are */
	if (base == AMI_BASE_AVED) {
		funcs[0] = addr;
		n_funcs = 1;
	}

	/* siblings first (e.g. QDMA at .1), so none keeps a stale binding */
	ret = ami_pci_remove_siblings(&addr, funcs, n_funcs, &n_removed);

	if (ret == AMI_STATUS_OK) {
		if (dev)
			ami_dev_delete(dev);

		ret = ami_pci_remove(&addr);
	}

	/* whatever happened, do not leave a function out of the tree */
	return bring_back(dev, &addr, funcs, n_funcs, has_sensors, bound, ready, ret);
}

/*
 * Remove a device from the PCI tree and rescan the bus.
 */
int ami_dev_pci_reload(ami_device **dev, const char *bdf)
{
	int ret = AMI_STATUS_ERROR;
	struct ami_pci_addr addr = { 0 };

	/* Only `bdf` or `dev` may be specified (not both); *dev must be non-NULL */
	if ((bdf && dev) || (!dev && !bdf) || (dev && (!(*dev))))
		return AMI_API_ERROR(AMI_ERROR_EINVAL);

	if (dev)
		addr = ami_dev_get_addr(*dev);
	else if (!ami_pci_parse(bdf, &addr))
		return AMI_API_ERROR(AMI_ERROR_EINVAL);

	if (ami_pci_lock(true) != AMI_STATUS_OK)
		return AMI_STATUS_ERROR;

	ret = pci_reload(dev, addr);
	ami_pci_unlock();

	return ret;
}

/*
 * Perform a hot reset on a device, with the lock held.
 *
 * Every function of the card is removed from the PCI tree before the reset
 * and comes back with the rescan after it. Any failure once something has
 * been removed still ends in a rescan (and a fresh handle when possible):
 * a function left out of the tree would otherwise stay gone until a reboot.
 */
static int hot_reset(ami_device **dev)
{
	int ret = AMI_STATUS_ERROR;
	char config_path[AMI_SYSFS_PATH_MAX] = { 0 };
	int config = AMI_INVALID_FD;
	char port[AMI_PCI_NAME_MAX] = { 0 };

	/* The device itself and its siblings */
	struct ami_pci_addr funcs[AMI_PCI_FUNCS_MAX] = { 0 };
	int n_funcs = 0;
	int n_removed = 0;

	/* Store data so we can restore the handle later. */
	struct ami_pci_addr addr = ami_dev_get_addr(*dev);
	bool has_sensors = ((*dev)->sensors != NULL);

	/* As for a reload: a card that was not READY may stay so */
	bool ready = (ami_dev_check_state(&addr, true) == AMI_STATUS_OK);

	/* Need the port so we can write to PCI config space. */
	ret = ami_pci_port(&addr, port);

	if (ret)
		return ret;

	/* Every function of the card, while it is still there */
	if ((ret = ami_pci_find_card(&addr, funcs, &n_funcs)) != AMI_STATUS_OK)
		return ret;

	if ((ret = ami_pci_keep_port_awake(&addr)) != AMI_STATUS_OK)
		return ret;

	snprintf(
		config_path,
		AMI_SYSFS_PATH_MAX,
		SYSFS_PCI_CONFIG,
		port
	);

	config = open(config_path, O_RDWR | O_SYNC);

	if (config == AMI_INVALID_FD)
		return AMI_API_ERROR(AMI_ERROR_EBADF);

	/*
	 * Remove the card's other functions (e.g. QDMA at .1) while the card is
	 * still up, so their drivers detach cleanly; the rescan below brings them
	 * back with the new image.
	 */
	ret = ami_pci_remove_siblings(&addr, funcs, n_funcs, &n_removed);

	/* Without this, an AVED card keeps its old image through the reset */
	if ((ret == AMI_STATUS_OK) && ((*dev)->base == AMI_BASE_AVED))
		ret = ami_mem_bar_write(
			*dev,
			HOT_RESET_GPIO_BAR,
			HOT_RESET_GPIO_OFFSET,
			HOT_RESET_GPIO_ENABLE
		);

	/* Remove device */
	if (ret == AMI_STATUS_OK) {
		ami_dev_delete(dev);
		ret = ami_pci_remove(&addr);
	}

	/* The PDI reloads here */
	if (ret == AMI_STATUS_OK)
		ret = ami_pci_bus_reset(config);

	/* Finished with the config */
	close(config);

	/* Nothing was touched yet */
	if (*dev && (n_removed == 0))
		return ret;

	return bring_back(dev, &addr, funcs, n_funcs, has_sensors, true, ready, ret);
}

/*
 * Perform a hot reset on a device.
 */
int ami_dev_hot_reset(ami_device **dev)
{
	int ret = AMI_STATUS_ERROR;

	if (!dev || !(*dev))
		return AMI_API_ERROR(AMI_ERROR_EINVAL);

	if (ami_pci_lock(true) != AMI_STATUS_OK)
		return AMI_STATUS_ERROR;

	ret = hot_reset(dev);
	ami_pci_unlock();

	return ret;
}

/*
 * Set the AMC debug verbosity.
 */
int ami_dev_set_amc_debug_level(ami_device *dev, enum ami_amc_debug_level level)
{
	int ret = AMI_STATUS_ERROR;

	if (!dev)
		return AMI_API_ERROR(AMI_ERROR_EINVAL);

	if (ami_open_cdev(dev) != AMI_STATUS_OK)
		return AMI_STATUS_ERROR;

	if (ioctl(dev->cdev, AMI_IOC_DEBUG_VERBOSITY, (uint8_t)level) == AMI_LINUX_STATUS_ERROR)
		ret = AMI_API_ERROR_M(
			AMI_ERROR_EIO,
			"errno %d (%s)",
			errno,
			strerror(errno)
		);
	else
		ret = AMI_STATUS_OK;

	return ret;
}

/*
 * Read the logic uuid of a device.
 */
int ami_dev_read_uuid(ami_device *dev, char buf[AMI_LOGIC_UUID_SIZE])
{
	int ret = AMI_STATUS_ERROR;
	char raw_buf[AMI_SYSFS_STR_MAX] = { 0 };

	if (!dev || !buf)
		return AMI_API_ERROR(AMI_ERROR_EINVAL);

	if (ami_read_sysfs(dev, SYSFS_LOGIC_UUID, raw_buf) == AMI_STATUS_OK) {
		/* Strip newline */
		raw_buf[strcspn(raw_buf, "\r\n")] = 0;

		/* The driver has no UUID to show if the AMC is not running */
		if (!raw_buf[0])
			return AMI_API_ERROR_M(AMI_ERROR_ERET, "no logic uuid");

		memset(buf, 0x00, AMI_LOGIC_UUID_SIZE);
		memcpy(buf, raw_buf, strnlen(raw_buf, AMI_LOGIC_UUID_SIZE - 1));
		ret = AMI_STATUS_OK;
	}

	return ret;
}

/*
 * Get the number of attached PCI devices.
 */
int ami_dev_get_num_devices(uint16_t *num)
{
	int ret = AMI_STATUS_ERROR;

	/* For reading the device file. */
	FILE *file = NULL;
	char *line = NULL;
	size_t len = 0;

	if (!num)
		return AMI_API_ERROR(AMI_ERROR_EINVAL);

	file = fopen(AMI_DEVICES_MAP, "r");

	if (file) {
		if (getline(&line, &len, file) != AMI_LINUX_STATUS_ERROR) {
			int num_devices = 0;

			if (sscanf(line, "%d", &num_devices) == 1) {
				*num = num_devices;
				ret = AMI_STATUS_OK;
			} else {
				ret = AMI_API_ERROR(AMI_ERROR_ERET);
			}
		}

		fclose(file);

		if (line)
			free(line);
	} else {
		ret = AMI_API_ERROR(AMI_ERROR_EBADF);
	}

	return ret;
}

/*
 * Get the PCI link speed.
 */
int ami_dev_get_pci_link_speed(ami_device *dev, uint8_t *current, uint8_t *max)
{
	int ret = AMI_STATUS_ERROR;
	char raw_buf_c[AMI_SYSFS_STR_MAX] = { 0 };
	char raw_buf_m[AMI_SYSFS_STR_MAX] = { 0 };

	if (!dev || !current || !max)
		return AMI_API_ERROR(AMI_ERROR_EINVAL);

	if (ami_read_sysfs(dev, SYSFS_PCI_LINK_SPEED_M, raw_buf_m) == AMI_STATUS_OK) {
		if (ami_read_sysfs(dev, SYSFS_PCI_LINK_SPEED_C, raw_buf_c) == AMI_STATUS_OK) {
			uint8_t c = 0, m = 0;

			if (sscanf(raw_buf_c, "%hhd", &c) != 1)
				return AMI_API_ERROR(AMI_ERROR_ERET);

			if (sscanf(raw_buf_m, "%hhd", &m) != 1)
				return AMI_API_ERROR(AMI_ERROR_ERET);

			*current = c;
			*max = m;
			ret = AMI_STATUS_OK;
		}
	}

	return ret;
}

/*
 * Get the PCI link width.
 */
int ami_dev_get_pci_link_width(ami_device *dev, uint8_t *current, uint8_t *max)
{
	int ret = AMI_STATUS_ERROR;
	char raw_buf_c[AMI_SYSFS_STR_MAX] = { 0 };
	char raw_buf_m[AMI_SYSFS_STR_MAX] = { 0 };

	if (!dev || !current || !max)
		return AMI_API_ERROR(AMI_ERROR_EINVAL);

	if (ami_read_sysfs(dev, SYSFS_PCI_LINK_WIDTH_M, raw_buf_m) == AMI_STATUS_OK) {
		if (ami_read_sysfs(dev, SYSFS_PCI_LINK_WIDTH_C, raw_buf_c) == AMI_STATUS_OK) {
			uint8_t c = 0, m = 0;

			if (sscanf(raw_buf_c, "%hhd", &c) != 1)
				return AMI_API_ERROR(AMI_ERROR_ERET);

			if (sscanf(raw_buf_m, "%hhd", &m) != 1)
				return AMI_API_ERROR(AMI_ERROR_ERET);

			*current = c;
			*max = m;
			ret = AMI_STATUS_OK;
		}
	}

	return ret;
}

/*
 * Get the PCI vendor.
 */
int ami_dev_get_pci_vendor(ami_device *dev, uint16_t *vendor)
{
	int ret = AMI_STATUS_ERROR;
	char raw_buf[AMI_SYSFS_STR_MAX] = { 0 };

	if (!dev || !vendor)
		return AMI_API_ERROR(AMI_ERROR_EINVAL);

	if (ami_read_sysfs(dev, SYSFS_PCI_VENDOR, raw_buf) == AMI_STATUS_OK) {
		uint16_t v = 0;

		if (sscanf(raw_buf, "0x%hx", &v) != 1)
			return AMI_API_ERROR(AMI_ERROR_ERET);

		*vendor = v;
		ret = AMI_STATUS_OK;
	}

	return ret;
}

/*
 * Get the PCI device number.
 */
int ami_dev_get_pci_device(ami_device *dev, uint16_t *device)
{
	int ret = AMI_STATUS_ERROR;
	char raw_buf[AMI_SYSFS_STR_MAX] = { 0 };

	if (!dev || !device)
		return AMI_API_ERROR(AMI_ERROR_EINVAL);

	if (ami_read_sysfs(dev, SYSFS_PCI_DEVICE, raw_buf) == AMI_STATUS_OK) {
		uint16_t d = 0;

		if (sscanf(raw_buf, "0x%hx", &d) != 1)
			return AMI_API_ERROR(AMI_ERROR_ERET);

		*device = d;
		ret = AMI_STATUS_OK;
	}

	return ret;
}

/*
 * Get the PCI NUMA node.
 */
int ami_dev_get_pci_numa_node(ami_device *dev, uint8_t *node)
{
	int ret = AMI_STATUS_ERROR;
	char raw_buf[AMI_SYSFS_STR_MAX] = { 0 };

	if (!dev || !node)
		return AMI_API_ERROR(AMI_ERROR_EINVAL);

	if (ami_read_sysfs(dev, SYSFS_PCI_NUMA_NODE, raw_buf) == AMI_STATUS_OK) {
		uint8_t n = 0;

		if (sscanf(raw_buf, "%hhd", &n) != 1)
			return AMI_API_ERROR(AMI_ERROR_ERET);

		*node = n;
		ret = AMI_STATUS_OK;
	}

	return ret;
}

/*
 * Get the PCI CPU affinity.
 */
int ami_dev_get_pci_cpulist(ami_device *dev, char buf[AMI_PCI_CPULIST_SIZE])
{
	int ret = AMI_STATUS_ERROR;
	char raw_buf[AMI_SYSFS_STR_MAX] = { 0 };

	if (!dev || !buf)
		return AMI_API_ERROR(AMI_ERROR_EINVAL);

	if (ami_read_sysfs(dev, SYSFS_PCI_CPULIST, raw_buf) == AMI_STATUS_OK) {
		/* Strip newline */
		raw_buf[strcspn(raw_buf, "\r\n")] = 0;
		memset(buf, 0x00, AMI_PCI_CPULIST_SIZE);
		memcpy(buf, raw_buf, strnlen(raw_buf, AMI_PCI_CPULIST_SIZE - 1));
		ret = AMI_STATUS_OK;
	}

	return ret;
}

/*
 * Get the device state.
 */
int ami_dev_get_state(ami_device *dev, char buf[AMI_DEV_STATE_SIZE])
{
	int ret = AMI_STATUS_ERROR;
	char raw_buf[AMI_SYSFS_STR_MAX] = { 0 };

	if (!dev || !buf)
		return AMI_API_ERROR(AMI_ERROR_EINVAL);

	if (ami_read_sysfs(dev, SYSFS_DEV_STATE, raw_buf) == AMI_STATUS_OK) {
		/* Strip newline */
		raw_buf[strcspn(raw_buf, "\r\n")] = 0;
		memset(buf, 0x00, AMI_DEV_STATE_SIZE);
		memcpy(buf, raw_buf, strnlen(raw_buf, AMI_DEV_STATE_SIZE - 1));
		ret = AMI_STATUS_OK;
	}

	return ret;
}

/*
 * Get the device name.
 */
int ami_dev_get_name(ami_device *dev, char buf[AMI_DEV_NAME_SIZE])
{
	int ret = AMI_STATUS_ERROR;
	char raw_buf[AMI_SYSFS_STR_MAX] = { 0 };

	if (!dev || !buf)
		return AMI_API_ERROR(AMI_ERROR_EINVAL);

	if (ami_read_sysfs(dev, SYSFS_DEV_NAME, raw_buf) == AMI_STATUS_OK) {
		/* Strip newline */
		raw_buf[strcspn(raw_buf, "\r\n")] = 0;
		memset(buf, 0x00, AMI_DEV_NAME_SIZE);
		memcpy(buf, raw_buf, strnlen(raw_buf, AMI_DEV_NAME_SIZE - 1));
		ret = AMI_STATUS_OK;
	}

	return ret;
}

/*
 * Get AMC version.
 */
int ami_dev_get_amc_version(ami_device *dev, struct amc_version *amc_version)
{
	int ret = AMI_STATUS_ERROR;
	char raw_buf[AMI_SYSFS_STR_MAX] = { 0 };

	if (!dev || !amc_version)
		return AMI_API_ERROR(AMI_ERROR_EINVAL);

	if (ami_read_sysfs(dev, SYSFS_AMC_VERSION, raw_buf) == AMI_STATUS_OK) {
		int scan = sscanf(
			raw_buf,
			AMC_VERSION_ATTR_FMT,
			&amc_version->major,
			&amc_version->minor,
			&amc_version->patch,
			&amc_version->dev_commits,
			&amc_version->local_changes
		);

		if (scan == AMC_VERSION_ATTR_FIELDS)
			ret = AMI_STATUS_OK;
		else
			ret = AMI_API_ERROR(AMI_ERROR_EFMT);
	}

	return ret;
}

/*
 * Get the PCI port of a device.
 */
int ami_dev_get_pci_port(ami_device *dev, char buf[AMI_DEV_PCI_PORT_SIZE])
{
	struct ami_pci_addr addr = { 0 };
	char port[AMI_PCI_NAME_MAX] = { 0 };

	if (!dev || !buf)
		return AMI_API_ERROR(AMI_ERROR_EINVAL);

	addr = ami_dev_get_addr(dev);

	if (ami_pci_port(&addr, port) != AMI_STATUS_OK)
		return AMI_STATUS_ERROR;

	/* a cut name would be another port */
	if (strlen(port) >= AMI_DEV_PCI_PORT_SIZE)
		return AMI_API_ERROR(AMI_ERROR_EFMT);

	strcpy(buf, port);
	return AMI_STATUS_OK;
}

/****************************** Device Getters ********************************/

/*
 * Get device BDF.
 */
int ami_dev_get_pci_bdf(ami_device *dev, uint16_t *bdf)
{
	if (!dev || !bdf)
		return AMI_API_ERROR(AMI_ERROR_EINVAL);

	*bdf = dev->bdf;
	return AMI_STATUS_OK;
}

/*
 * Get the base of the card.
 */
int ami_dev_get_base(ami_device *dev, const char **name)
{
	if (!dev || !name)
		return AMI_API_ERROR(AMI_ERROR_EINVAL);

	*name = (dev->base == AMI_BASE_AVED) ? "aved" : "amr";
	return AMI_STATUS_OK;
}

/*
 * Get cdev number.
 */
int ami_dev_get_cdev_num(ami_device *dev, int *num)
{
	if (!dev || !num)
		return AMI_API_ERROR(AMI_ERROR_EINVAL);

	*num = dev->cdev_num;
	return AMI_STATUS_OK;
}

/*
 * Get hwmon number.
 */
int ami_dev_get_hwmon_num(ami_device *dev, int *num)
{
	if (!dev || !num)
		return AMI_API_ERROR(AMI_ERROR_EINVAL);

	*num = dev->hwmon_num;
	return AMI_STATUS_OK;
}
