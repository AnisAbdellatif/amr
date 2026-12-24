// SPDX-License-Identifier: MIT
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
#include <dirent.h>
#include <time.h>
#include <sys/stat.h>

/* Private API includes */
#include "ami_internal.h"
#include "ami_device_internal.h"
#include "ami_sensor_internal.h"
#include "ami_api_version.h"
#include "ami_mem_access.h"
#include "ami_amc_shared_mem.h"
#include "ami_gcq_common.h"
#include "metal_compat.h"
#include "ami_mfg_info.h"
#include "ami_sdr.h"

/* For VFIO mmap support */
#include <sys/mman.h>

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
#define SYSFS_PCI_OVERRIDE		"/sys/bus/pci/devices/%s/driver_override"
#define SYSFS_PCI_UNBIND		"/sys/bus/pci/devices/%s/driver/unbind"

/* The driver a device has to be bound to */
#define VFIO_DRIVER			"vfio-pci"
#define SYSFS_VFIO_DIR			"/sys/bus/pci/drivers/" VFIO_DRIVER

/*****************************************************************************/
/* Local function declarations                                               */
/*****************************************************************************/

static uint64_t ami_monotonic_ms(void);
static void ami_format_logic_uuid(const uint8_t uuid[16], char out[33]);
static void cache_shared_mem_info(ami_device *dev);
static bool amc_version_is_compatible(uint8_t major, uint8_t minor);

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
 * fopen_sysfs() - Open a sysfs node as a stream for reading.
 * @dev: Device handle.
 * @attr: Attribute name.
 *
 * Return: The stream (NULL on error).
 */
static FILE *fopen_sysfs(ami_device *dev, const char *attr);

/**
 * write_sysfs() - Write a string to a sysfs file.
 * @path: Full path of the file.
 * @str: String to write.
 *
 * Return: AMI_STATUS_OK or AMI_STATUS_ERROR.
 */
static int write_sysfs(const char *path, const char *str);

/**
 * discard_handle() - Delete a handle that could not be set up.
 * @dev: Pointer to device handle.
 *
 * The last error stays the one that made the setup fail.
 */
static void discard_handle(ami_device **dev);

/**
 * is_ready() - Check if a device is in the state READY.
 * @dev: Device handle.
 *
 * Return: true if it is; otherwise the last error is set.
 */
static bool is_ready(ami_device *dev);

/**
 * bring_back() - Bring a card back into the PCI tree after it was removed.
 * @dev: Device handle; replaced by a new one if it was deleted (may be NULL).
 * @addr: PCI address of the device.
 * @funcs: All functions of the card.
 * @bound: For each function, was it bound to vfio-pci?
 * @n_funcs: Number of functions.
 * @with_sensors: Did the old handle have sensor data?
 * @ready: Must the device be READY?
 * @ret: Result of the reset so far; if it is an error, it is also the result
 *   of this function, and the last error stays the one that belongs to it.
 *
 * Return: AMI_STATUS_OK or AMI_STATUS_ERROR
 */
static int bring_back(ami_device **dev, const struct ami_pci_addr *addr,
	const struct ami_pci_addr *funcs, const bool *bound, int n_funcs,
	bool with_sensors, bool ready, int ret);

/**
 * find_legacy() - Find the next device attached to the AMI kernel driver.
 * @dev: Pointer to device handle.
 * @b: Device must have this bus number (can be AMI_ANY_DEV)
 * @d: Device must have this device number (can be AMI_ANY_DEV)
 * @f: Device must have this function number (can be AMI_ANY_DEV)
 * @prev: Previous device handle (may be NULL)
 *
 * Return: AMI_STATUS_OK or AMI_STATUS_ERROR.
 */
static int find_legacy(ami_device **dev, int b, int d, int f, ami_device *prev);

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

/**
 * struct amc_compat_entry - a single AMC version entry in the compatibility table.
 * @major: AMC major version.
 * @minor: AMC minor version.
 */
struct amc_compat_entry {
	uint8_t major;
	uint8_t minor;
};

/*
 * Table of AMC firmware versions considered compatible with this AMI build
 * (GIT_TAG_VER_MAJOR.GIT_TAG_VER_MINOR, see ami_api_version.h). Patch version
 * is intentionally not compared.
 *
 * NOTE: Keep this table in sync with the equivalent table in
 * driver/ami_amc_control.c (amc_compat_table).
 */
static const struct amc_compat_entry amc_compat_table[] = {
	{ 3, 1 }, /* AMC 3.1.0 */
	{ 3, 0 }, /* AMC 3.0.0 */
	{ 2, 0 }, /* AMC 2.0.0 */
};

/**
 * amc_version_is_compatible() - look up an AMC version in the compatibility table.
 * @major: the AMC major version number
 * @minor: the AMC minor version number
 *
 * Return: true if the given AMC version is listed as compatible.
 */
static bool amc_version_is_compatible(uint8_t major, uint8_t minor)
{
	size_t i;

	for (i = 0; i < (sizeof(amc_compat_table) / sizeof(amc_compat_table[0])); i++) {
		if ((amc_compat_table[i].major == major) && (amc_compat_table[i].minor == minor))
			return true;
	}

	return false;
}

/*
 * ami_format_logic_uuid() - Format 16-byte AMC UUID for display.
 *
 * AMC shared memory stores the Versal parentUniqueId as a little-endian
 * uint32 in the first four bytes (rest zero).  logic_uuid sysfs and PDI
 * parent UUID use a 32-digit hex string with the ID right-aligned, e.g.
 * 00000000000000000000000059b68233 — not 3382b659000000000000000000000000.
 */
static void ami_format_logic_uuid(const uint8_t uuid[16], char out[33])
{
	int i;
	bool tail_zero = true;

	for (i = 4; i < 16; i++) {
		if (uuid[i] != 0) {
			tail_zero = false;
			break;
		}
	}

	if (tail_zero && (uuid[0] || uuid[1] || uuid[2] || uuid[3])) {
		uint32_t id = (uint32_t)uuid[0] |
			      ((uint32_t)uuid[1] << 8) |
			      ((uint32_t)uuid[2] << 16) |
			      ((uint32_t)uuid[3] << 24);

		snprintf(out, 33, "%032x", id);
	} else {
		for (i = 0; i < 16; i++)
			snprintf(out + (i * 2), 3, "%02x", uuid[i]);
	}
	out[32] = '\0';
}

/*
 * Read the logic UUID and the AMC status from shared memory. The UUID stays
 * empty if it is not known.
 */
static void cache_shared_mem_info(ami_device *dev)
{
	volatile struct amc_shared_mem *shm;
	volatile uint32_t *status = NULL;
	const uint8_t *uuid = NULL;

	dev->cached_uuid[0] = '\0';
	snprintf(dev->cached_state, sizeof(dev->cached_state), "UNKNOWN");

	shm = gcq_userspace_bar0_at(dev->gcq_ctx, AMC_SHARED_MEM_OFFSET, sizeof(*shm));
	if (!shm)
		return;

	if (shm->uuid.amc_uuid_len == 16)
		uuid = gcq_userspace_bar0_at(dev->gcq_ctx,
			AMC_SHARED_MEM_OFFSET + (uint64_t)shm->uuid.amc_uuid_off, 16);
	if (uuid)
		ami_format_logic_uuid(uuid, dev->cached_uuid);

	status = gcq_userspace_bar0_at(dev->gcq_ctx,
		AMC_SHARED_MEM_OFFSET + (uint64_t)shm->status.amc_status_off, sizeof(*status));
	if (!status)
		return;

	if (*status == AMC_STATUS_READY)
		snprintf(dev->cached_state, sizeof(dev->cached_state), "READY");
	else
		snprintf(dev->cached_state, sizeof(dev->cached_state), "0x%x", *status);
}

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
 * Open a sysfs node as a stream.
 */
static FILE *fopen_sysfs(ami_device *dev, const char *attr)
{
	int file = open_sysfs(dev, attr, O_RDONLY);

	return (file == AMI_INVALID_FD) ? NULL : fdopen(file, "r");
}

/*
 * Write a string to a sysfs file.
 */
static int write_sysfs(const char *path, const char *str)
{
	int ret = AMI_STATUS_OK;
	int file = open(path, O_WRONLY);

	if (file == AMI_INVALID_FD)
		return AMI_API_ERROR_M(AMI_ERROR_EBADF, "%s: %s", path, strerror(errno));

	if (write(file, str, strlen(str)) == AMI_LINUX_STATUS_ERROR)
		ret = AMI_API_ERROR_M(AMI_ERROR_EIO, "%s: %s", path, strerror(errno));

	close(file);
	return ret;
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
 * Check if a device is in the state READY.
 */
static bool is_ready(ami_device *dev)
{
	char state[AMI_DEV_STATE_SIZE] = { 0 };

	if (ami_dev_get_state(dev, state) != AMI_STATUS_OK)
		return false;

	if (strcmp(state, AMI_DEV_READY_STR) != 0) {
		(void)AMI_API_ERROR_M(AMI_ERROR_ERET, "device is in state %s", state);
		return false;
	}

	return true;
}

/*
 * Bring a card back into the PCI tree after it was removed.
 */
static int bring_back(ami_device **dev, const struct ami_pci_addr *addr,
	const struct ami_pci_addr *funcs, const bool *bound, int n_funcs,
	bool with_sensors, bool ready, int ret)
{
	struct ami_error_state err = { 0 };
	ami_device *new_dev = NULL;
	bool reopen = dev && !(*dev);
	bool was_vfio = false;

	ami_save_error(&err);
	ret = ami_keep_first(ret, ami_pci_rescan_wait(funcs, n_funcs), &err);

	/* all of them: VFIO opens a device only if its whole IOMMU group is free */
	for (int i = 0; i < n_funcs; i++) {
		if (!bound[i])
			continue;

		ret = ami_keep_first(ret, ami_dev_bind_vfio(&funcs[i]), &err);

		was_vfio |= (funcs[i].func == addr->func);
	}

	/* without a handle, only check that the device works */
	if (!reopen && (dev || !was_vfio))
		return ret;

	ret = ami_keep_first(ret, ami_dev_reopen(&new_dev, addr, ready && was_vfio), &err);

	if (!dev) {
		ami_dev_delete(&new_dev);
		ami_restore_error(&err);
		return ret;
	}

	if (new_dev && with_sensors) {
		int step = ami_sensor_discover(new_dev);

		ret = ami_keep_first(ret, step, &err);

		if (step != AMI_STATUS_OK)
			discard_handle(&new_dev);
	}

	*dev = new_dev;
	return ret;
}

/*
 * Allocate a handle that is not open yet.
 */
static ami_device *new_handle(const struct ami_pci_addr *addr, bool wait_for_amc)
{
	ami_device *dev = calloc(1, sizeof(ami_device));

	if (!dev)
		return NULL;

	dev->bdf = AMI_MK_BDF(addr->bus, addr->dev, addr->func);
	dev->domain = addr->domain;
	dev->cdev = AMI_INVALID_FD;
	dev->use_userspace_gcq = true;
	dev->quick_open = !wait_for_amc;
	strcpy(dev->cached_name, "UNKNOWN");
	strcpy(dev->cached_state, "UNKNOWN");
	return dev;
}

/*
 * Find the next device attached to the AMI kernel driver.
 */
static int find_legacy(ami_device **dev, int b, int d, int f, ami_device *prev)
{
	int ret = AMI_STATUS_ERROR;

	/* For reading the device file. */
	FILE *file = NULL;
	char *line = NULL;
	size_t len = 0;
	bool passed_prev = false;
	int previous_dev = 0;
	int current_line = 0;
	struct ami_version driver_ver = { 0 };
	/* Parsed values. */
	int map[AMI_BDF_MAP_MAX] = { 0, 0, 0, AMI_STATUS_ERROR, AMI_STATUS_ERROR };

	/* Check driver version */
	if (ami_get_driver_version(&driver_ver) != AMI_STATUS_ERROR) {
		if ((GIT_TAG_VER_MAJOR != driver_ver.major) || (GIT_TAG_VER_MINOR != driver_ver.minor))
			return AMI_API_ERROR(AMI_ERROR_EVER);
	} else {
		return AMI_STATUS_ERROR;
	}

	file = fopen(AMI_DEVICES_MAP, "r");

	if (file) {
		int nread = 0;
		bool found = false;

		while ((nread = getline(&line, &len, file)) != AMI_LINUX_STATUS_ERROR) {
			/* First line is the number of devices. */
			if (0 == current_line++)
				continue;

			int iScan = sscanf(
				line,
				"%02x:%02x.%1x %d %d",
				&map[AMI_BDF_MAP_BUS],
				&map[AMI_BDF_MAP_DEV],
				&map[AMI_BDF_MAP_FUNC],
				&map[AMI_BDF_MAP_DEVN],
				&map[AMI_BDF_MAP_HWMON]
			);

			if (iScan == AMI_BDF_MAP_MAX) {
				if (!passed_prev && (!prev || (previous_dev == prev->cdev_num))) {
					passed_prev = true;
				}

				if ((passed_prev) &&
					((b == AMI_ANY_DEV) || (map[AMI_BDF_MAP_BUS] == b)) &&
					((d == AMI_ANY_DEV) || (map[AMI_BDF_MAP_DEV] == d)) &&
					((f == AMI_ANY_DEV) || (map[AMI_BDF_MAP_FUNC] == f))) {
					/* Initialise device attributes. */
					found = true;
					*dev = (ami_device*)calloc(1, sizeof(ami_device));

					if (*dev) {
						(*dev)->bdf = AMI_MK_BDF(
							map[AMI_BDF_MAP_BUS],
							map[AMI_BDF_MAP_DEV],
							map[AMI_BDF_MAP_FUNC]
						);
						(*dev)->cdev = AMI_INVALID_FD;
						(*dev)->cdev_num = map[AMI_BDF_MAP_DEVN];
						(*dev)->hwmon_num = map[AMI_BDF_MAP_HWMON];
						ret = ami_dev_register(*dev);
					} else {
						ret = AMI_API_ERROR(AMI_ERROR_ENOMEM);
					}
					break;
				}

				previous_dev = map[AMI_BDF_MAP_DEVN];
			} else {
				ret = AMI_API_ERROR(AMI_ERROR_EFMT);
				break;
			}
		}

		fclose(file);

		if (line)
			free(line);

		/* Check if device was found. */
		if ((nread == AMI_LINUX_STATUS_ERROR) && !found)
			ret = AMI_API_ERROR(AMI_ERROR_ENODEV);
	} else {
		ret = AMI_API_ERROR(AMI_ERROR_EBADF);
	}

	return ret;
}

/*
 * Find the next device that matches the specified criteria.
 */
static int find_dev(ami_device **dev, uint32_t domain, int b, int d, int f,
	ami_device *prev, bool unique)
{
	DIR *dir = NULL;
	struct dirent *entry = NULL;
	struct ami_pci_addr found = { 0 };
	int n = 0;
	/*
	 * Without prev, return the first matching device. Otherwise, skip the
	 * devices up to and including prev, then return the next match.
	 */
	bool passed_prev = (prev == NULL);

	if (!dev || *dev)
		return AMI_API_ERROR(AMI_ERROR_EINVAL);

	/* Without vfio-pci, look for the kernel driver (it lists no domains) */
	if (access(SYSFS_VFIO_DIR, F_OK) != 0)
		return find_legacy(dev, b, d, f, prev);

	dir = opendir(SYSFS_VFIO_DIR);
	if (!dir)
		return AMI_API_ERROR_M(AMI_ERROR_EBADF, SYSFS_VFIO_DIR ": %s", strerror(errno));

	while ((entry = readdir(dir)) != NULL) {
		struct ami_pci_addr addr = { 0 };

		/* Directory entries for bound devices are their PCI addresses */
		if (!ami_pci_parse(entry->d_name, &addr) ||
		    !metal_vfio_is_supported(entry->d_name))
			continue;

		if (!passed_prev) {
			passed_prev = (addr.domain == prev->domain) &&
				(AMI_MK_BDF(addr.bus, addr.dev, addr.func) == prev->bdf);
			continue;
		}

		/* Skip non-zero functions unless asked for: secondary PCIe
		 * functions do not expose the GCQ/AMC interface. */
		if (((domain != AMI_PCI_DOMAIN_ANY) && (addr.domain != domain)) ||
		    ((b != AMI_ANY_DEV) && (addr.bus != b)) ||
		    ((d != AMI_ANY_DEV) && (addr.dev != d)) ||
		    (addr.func != ((f != AMI_ANY_DEV) ? f : 0)))
			continue;

		found = addr;
		n++;

		if (!unique)
			break;
	}

	closedir(dir);

	if (n == 0)
		return AMI_API_ERROR(AMI_ERROR_ENODEV);

	if (n > 1)
		return AMI_API_ERROR_M(
			AMI_ERROR_EINVAL,
			"%02x:%02x.%x exists in several PCI domains, give the domain",
			found.bus,
			found.dev,
			found.func
		);

	*dev = new_handle(&found, false);
	if (!(*dev))
		return AMI_API_ERROR(AMI_ERROR_ENOMEM);

	/* Fill in the cached info (UUID, state, name). Ignore a failure: the
	 * device is still there, even if its firmware is not ready. */
	ami_open_cdev(*dev);
	return AMI_STATUS_OK;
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
 * Bind a device to vfio-pci again after a rescan.
 */
int ami_dev_bind_vfio(const struct ami_pci_addr *addr)
{
	int ret = AMI_STATUS_ERROR;
	char name[AMI_PCI_NAME_MAX] = { 0 };
	char path[AMI_SYSFS_PATH_MAX] = { 0 };

	/* the driver may know the device ID, or a udev rule was faster */
	if (ami_pci_bound(addr, VFIO_DRIVER))
		return AMI_STATUS_OK;

	/* an override set before is gone, it belonged to the removed device */
	ami_pci_name(addr, name);
	snprintf(path, AMI_SYSFS_PATH_MAX, SYSFS_PCI_OVERRIDE, name);
	if (write_sysfs(path, VFIO_DRIVER) != AMI_STATUS_OK)
		return AMI_STATUS_ERROR;

	snprintf(path, AMI_SYSFS_PATH_MAX, SYSFS_PCI_UNBIND, name);
	if ((access(path, F_OK) == 0) && !ami_pci_bound(addr, VFIO_DRIVER))
		write_sysfs(path, name);

	ret = write_sysfs(SYSFS_VFIO_DIR "/bind", name);

	/* the write fails too if the udev rule bound it in the meantime */
	return ami_pci_bound(addr, VFIO_DRIVER) ? AMI_STATUS_OK :
		(ret != AMI_STATUS_OK) ? ret :
		AMI_API_ERROR_M(AMI_ERROR_ENODEV, "%s is not bound to " VFIO_DRIVER, name);
}

/*
 * Get a handle for a card that was reset.
 */
int ami_dev_reopen(ami_device **dev, const struct ami_pci_addr *addr, bool ready)
{
	char name[AMI_PCI_NAME_MAX] = { 0 };

	/* the AMC starts its log again */
	ami_pci_name(addr, name);
	gcq_userspace_clear_log_index_for_bdf(name);

	if (!ready)
		return find_dev(dev, addr->domain, addr->bus, addr->dev, addr->func, NULL, true);

	/* opening it would also work with the ami driver */
	if (!ami_pci_bound(addr, VFIO_DRIVER))
		return AMI_API_ERROR_M(AMI_ERROR_ENODEV, "%s is not bound to " VFIO_DRIVER, name);

	if (ami_dev_open_addr(dev, addr, true) != AMI_STATUS_OK)
		return AMI_STATUS_ERROR;

	if (!is_ready(*dev)) {
		discard_handle(dev);
		return AMI_STATUS_ERROR;
	}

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
	GCQCfg gcq_cfg;
	struct ami_pci_addr addr = { 0 };
	char bdf_str[AMI_PCI_NAME_MAX] = { 0 };
	char product_name_buf[AMI_MFG_INFO_MAX_STR] = {0};

	if (!dev)
		return AMI_API_ERROR(AMI_ERROR_EINVAL);

	if (dev->use_userspace_gcq && dev->gcq_ctx) {
		return AMI_STATUS_OK;
	}

	if (dev->cdev != AMI_INVALID_FD) {
		return AMI_STATUS_OK;  /* Device already opened */
	}

	addr = ami_dev_get_addr(dev);
	ami_pci_name(&addr, bdf_str);

	/* Detect if device is bound to vfio-pci */
	{
		bool vfio_bound = ami_pci_bound(&addr, VFIO_DRIVER);

		if (!vfio_bound) {
			fprintf(stderr,
				"[AMI] Device %s is not bound to vfio-pci.\n"
				"[AMI] Bind it first (IOMMU must be enabled):\n"
				"[AMI]   modprobe vfio vfio-pci\n"
				"[AMI]   echo \"%s\" > /sys/bus/pci/drivers/vfio-pci/bind\n",
				bdf_str, bdf_str);
		}

		if (vfio_bound) {
			bool heartbeat = false;

			dev->use_userspace_gcq = true;

			/* Initialize GCQ userspace */
			ret = gcq_userspace_init();

			if (ret != GCQ_ERRORS_NONE && ret != GCQ_ERRORS_DRIVER_IN_USE) {
				return AMI_STATUS_ERROR;
			}

			/* Create GCQ context (use_metal=true → VFIO backend) */
			ret = gcq_userspace_create_context(&dev->gcq_ctx, 0, true);

			if (ret != GCQ_ERRORS_NONE) {
				return AMI_STATUS_ERROR;
			}

			/* Set the PCI BDF so the VFIO open can locate the device */
			gcq_userspace_set_bdf(dev->gcq_ctx, bdf_str);

			/* If caller requested no-wait (e.g. device enumeration),
			 * override the default 60s AMC magic wait to 0 so overview
			 * never blocks holding the VFIO group fd open. */
			if (dev->quick_open)
				gcq_userspace_set_amc_timeout(dev->gcq_ctx, 0);

			/* Open GCQ — hardware layout discovered automatically */
			memset(&gcq_cfg, 0, sizeof(gcq_cfg));
			ret = gcq_userspace_open(dev->gcq_ctx, &gcq_cfg);

			if (ret != GCQ_ERRORS_NONE) {
				static bool gcq_open_warned;

				if (ret == GCQ_ERRORS_NOT_SUPPORTED) {
					gcq_userspace_destroy_context(dev->gcq_ctx);
					dev->gcq_ctx = NULL;
					gcq_userspace_deinit();
					return AMI_API_ERROR_M(
						AMI_ERROR_ENOTSUP,
						"%s is not an AMR card, AVED cards need the kernel driver",
						bdf_str
					);
				}

				/* Suppress verbose errors for quick_open (overview/enumeration) */
				if (!dev->quick_open && !gcq_open_warned) {
					gcq_open_warned = true;
					fprintf(stderr,
						"[AMI] GCQ open failed (error %u). "
						"cfgmem_program/sensors need AMC VMR0 at BAR0+AMC_SHARED_MEM_OFFSET. "
						"If magic is 0xffffffff, cold-reboot the card and wait ~60s.\n",
						ret);
				}
				gcq_userspace_destroy_context(dev->gcq_ctx);
				dev->gcq_ctx = NULL;
				gcq_userspace_deinit();
				/* For quick_open (enumeration/sensor discovery), return error silently */
				if (dev->quick_open)
					return AMI_STATUS_ERROR;
				return AMI_API_ERROR_M(AMI_ERROR_EIO,
					"GCQ open failed (code %u)", ret);
			}

			if (!dev->quick_open) {
				uint8_t amc_maj = 0, amc_min = 0, amc_pat = 0;

				if (ami_gcq_send_identify(dev->gcq_ctx, &amc_maj,
							  &amc_min, &amc_pat) == 0) {
					/* Cache the result for future calls */
					dev->amc_version_cached = true;
					dev->amc_ver_major = amc_maj;
					dev->amc_ver_minor = amc_min;
					dev->amc_ver_patch = amc_pat;
					dev->amc_ver_cache_ms = ami_monotonic_ms();
					heartbeat = amc_version_is_compatible(amc_maj, amc_min);
				}
			}

			/* ----------------------------------------------------------
			 * Cache device info from BAR0 shared memory.
			 * ---------------------------------------------------------- */
			cache_shared_mem_info(dev);
			dev->info_cached = true;

			/* Mark as opened (fake FD for legacy compat) */
			dev->cdev = 1;

			/*
			 * Read device name from EEPROM product_name.
			 * Must be done AFTER dev->cdev is set, as ami_mfg_get_info() checks it.
			 */
			if (ami_mfg_get_info(dev, AMI_MFG_PRODUCT_NAME, product_name_buf) == AMI_STATUS_OK) {
				strncpy(dev->cached_name, product_name_buf,
					sizeof(dev->cached_name) - 1);
			} else {
				/* If BDINFO read fails, set to UNKNOWN */
				strncpy(dev->cached_name, "UNKNOWN",
					sizeof(dev->cached_name) - 1);
			}

			/*
			 * Last, as three missed heartbeats stop the GCQ for good and
			 * the AMC may be slow while it is asked for the board data.
			 * Only after IDENTIFY and for a version in the compatibility
			 * table (not in compat mode or quick_open enumeration).
			 */
			if (heartbeat)
				(void)gcq_userspace_start_heartbeat(dev->gcq_ctx);

			return AMI_STATUS_OK;
		}
	}

	/* Fallback to old kernel driver (legacy IOCTL path) */
	dev->use_userspace_gcq = false;

	snprintf(dev->cdev_name, AMI_DEV_NAME_MAX, "ami-bdf-%02x:%02x.%x",
		addr.bus, addr.dev, addr.func);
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
	if (!dev)
		return AMI_API_ERROR(AMI_ERROR_EINVAL);

	/* Handle VFIO userspace GCQ path even though cdev is unused. */
	if (dev->use_userspace_gcq) {
		if (dev->gcq_ctx) {
			gcq_userspace_close(dev->gcq_ctx);
			gcq_userspace_destroy_context(dev->gcq_ctx);
			dev->gcq_ctx = NULL;
		}
		gcq_userspace_deinit();
		dev->cdev = AMI_INVALID_FD;
		return AMI_STATUS_OK;
	}

	if (dev->cdev == AMI_INVALID_FD)
		return AMI_STATUS_OK;  /* Device already closed */

	/* Handle legacy kernel driver path */
	if (close(dev->cdev) != AMI_LINUX_STATUS_ERROR)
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


/*****************************************************************************/
/* Public API function definitions                                           */
/*****************************************************************************/

/*
 * Register the current process with a driver device.
 * Note: This is a kernel driver feature. In VFIO userspace mode, this is a no-op.
 */
int ami_dev_register(ami_device *dev)
{
	if (!dev)
		return AMI_API_ERROR(AMI_ERROR_EINVAL);

	/* VFIO userspace mode doesn't need process registration */
	return AMI_STATUS_OK;
}

/*
 * Deregister the current process from a driver device.
 * Note: This is a kernel driver feature. In VFIO userspace mode, this is a no-op.
 */
int ami_dev_deregister(ami_device *dev)
{
	if (!dev)
		return AMI_API_ERROR(AMI_ERROR_EINVAL);

	/* VFIO userspace mode doesn't need process deregistration */
	return AMI_STATUS_OK;
}

/*
 * Find the next supported PCI device bound to vfio-pci.
 */
int ami_dev_find_next(ami_device **dev, int b, int d, int f, ami_device *prev)
{
	return find_dev(dev, AMI_PCI_DOMAIN_ANY, b, d, f, prev, false);
}

/*
 * Open a VFIO device with optional AMC-ready wait.
 */
int ami_dev_open_addr(ami_device **dev, const struct ami_pci_addr *addr, bool wait_for_amc)
{
	if (!dev || *dev)
		return AMI_API_ERROR(AMI_ERROR_EINVAL);

	*dev = new_handle(addr, wait_for_amc);
	if (!*dev)
		return AMI_API_ERROR(AMI_ERROR_ENOMEM);

	if (ami_open_cdev(*dev) != AMI_STATUS_OK) {
		free(*dev);
		*dev = NULL;
		return AMI_STATUS_ERROR;
	}

	return AMI_STATUS_OK;
}

/*
 * Find a PCIe device with a specific BDF.
 */
int ami_dev_find(const char *bdf, ami_device **dev)
{
	struct ami_pci_addr addr = { 0 };

	if (!dev || !ami_pci_parse(bdf, &addr))
		return AMI_API_ERROR(AMI_ERROR_EINVAL);

	return find_dev(dev, addr.domain, addr.bus, addr.dev, addr.func, NULL, true);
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

		/* Free the sensor repos. */
		if ((*dev)->sdr_repos) {
			int i = 0;

			for (i = 0; i < (*dev)->num_sdr_repos; i++)
				ami_free_sdr_repo(&(*dev)->sdr_repos[i]);

			free((*dev)->sdr_repos);
			(*dev)->sdr_repos = NULL;
		}

		/* Free cached BDINFO SDR repo. */
		if ((*dev)->bdinfo_cache) {
			ami_free_sdr_repo((*dev)->bdinfo_cache);
			free((*dev)->bdinfo_cache);
			(*dev)->bdinfo_cache = NULL;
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
	bool bound[AMI_PCI_FUNCS_MAX] = { false };
	int n_funcs = 0;
	int n_removed = 0;
	bool has_sensors = dev && ((*dev)->sensors != NULL);
	bool ready = false;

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

	for (int i = 0; i < n_funcs; i++)
		bound[i] = ami_pci_bound(&funcs[i], VFIO_DRIVER);

	/*
	 * Expect the state it is in now: a card without a running AMC is not
	 * READY, and one without the driver may be here to be recovered.
	 */
	if (dev) {
		ready = is_ready(*dev);
	} else if (ami_pci_bound(&addr, VFIO_DRIVER)) {
		ami_device *old = NULL;

		if (ami_dev_open_addr(&old, &addr, false) == AMI_STATUS_OK)
			ready = is_ready(old);

		/* the removal waits until nobody has the device open */
		ami_dev_delete(&old);
	}

	/* siblings first (e.g. QDMA at .1), so none keeps a stale binding */
	ret = ami_pci_remove_siblings(&addr, funcs, n_funcs, &n_removed);

	if (ret == AMI_STATUS_OK) {
		if (dev)
			ami_dev_delete(dev);

		ret = ami_pci_remove(&addr);
	}

	/* whatever happened, do not leave a function out of the tree */
	return bring_back(dev, &addr, funcs, bound, n_funcs, has_sensors, ready, ret);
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
 *
 * BOOT_SEL is not sent: the bus reset also resets the AMC.
 */
static int hot_reset(ami_device **dev)
{
	int ret = AMI_STATUS_ERROR;
	char config_path[AMI_SYSFS_PATH_MAX] = { 0 };
	int config = AMI_INVALID_FD;
	char port[AMI_PCI_NAME_MAX] = { 0 };

	/* The device itself and its siblings */
	struct ami_pci_addr funcs[AMI_PCI_FUNCS_MAX] = { 0 };
	bool bound[AMI_PCI_FUNCS_MAX] = { false };
	int n_funcs = 0;
	int n_removed = 0;

	/* Store data so we can restore the handle later. */
	struct ami_pci_addr addr = ami_dev_get_addr(*dev);
	bool has_sensors = ((*dev)->sensors != NULL);

	/* As for a reload: a card that was not READY may stay so */
	bool ready = is_ready(*dev);

	/* Need the port so we can write to PCI config space. */
	if (ami_pci_port(&addr, port) != AMI_STATUS_OK)
		return AMI_STATUS_ERROR;

	/* Every function of the card, while it is still there */
	if (ami_pci_find_card(&addr, funcs, &n_funcs) != AMI_STATUS_OK)
		return AMI_STATUS_ERROR;

	for (int i = 0; i < n_funcs; i++)
		bound[i] = ami_pci_bound(&funcs[i], VFIO_DRIVER);

	snprintf(config_path, AMI_SYSFS_PATH_MAX, SYSFS_PCI_CONFIG, port);
	config = open(config_path, O_RDWR | O_SYNC);

	if (config == AMI_INVALID_FD)
		return AMI_API_ERROR(AMI_ERROR_EBADF);

	/* The other functions first, while the card is still up */
	ret = ami_pci_remove_siblings(&addr, funcs, n_funcs, &n_removed);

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

	return bring_back(dev, &addr, funcs, bound, n_funcs, has_sensors, ready, ret);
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
	struct amc_proxy_cmd_request req = {0};
	struct com_queue_entry resp;
	uint16_t cid;
	uint32_t result;

	if (!dev)
		return AMI_API_ERROR(AMI_ERROR_EINVAL);

	if (ami_dev_open_ready(dev) != AMI_STATUS_OK)
		return AMI_STATUS_ERROR;

	cid = ami_gcq_allocate_cid(dev->gcq_ctx);

	/* Build DEBUG_VERBOSITY request */
	req.hdr.opcode = 0x5;  /* AMC_CMD_OPCODE_DEBUG_VERBOSITY_REQ */
	req.hdr.state = 1;
	req.hdr.cid = cid;
	req.hdr.count = 1;  /* Single byte payload */

	/* Debug level as single byte */
	req.raw_payload[0] = (uint8_t)level;

	/* Send command */
	result = gcq_userspace_write(dev->gcq_ctx, (const uint8_t *)&req, 512, 5000);
	if (result != GCQ_ERRORS_NONE) {
		ami_gcq_free_cid(dev->gcq_ctx, cid);
		return AMI_API_ERROR(AMI_ERROR_EIO);
	}

	/* Wait for response */
	if (ami_gcq_wait_response(dev->gcq_ctx, cid, &resp, 5000) != 0) {
		ami_gcq_free_cid(dev->gcq_ctx, cid);
		return AMI_API_ERROR(AMI_ERROR_EIO);
	}

	ami_gcq_free_cid(dev->gcq_ctx, cid);
	return (resp.rcode == 0) ? AMI_STATUS_OK : AMI_API_ERROR(AMI_ERROR_EIO);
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

	/* If using VFIO driver, return cached UUID (from GCQ open) */
	if (dev->use_userspace_gcq) {
		if (!dev->info_cached || !dev->cached_uuid[0])
			return AMI_API_ERROR(AMI_ERROR_EIO);

		snprintf(buf, AMI_LOGIC_UUID_SIZE, "%s", dev->cached_uuid);
		return AMI_STATUS_OK;
	}

	/* Legacy sysfs path */
	if (ami_read_sysfs(dev, SYSFS_LOGIC_UUID, raw_buf) == AMI_STATUS_OK) {
		/* Strip newline */
		raw_buf[strcspn(raw_buf, "\r\n")] = 0;

		/* The driver has no UUID to show if the AMC is not running */
		if (!raw_buf[0])
			return AMI_API_ERROR_M(AMI_ERROR_ERET, "no logic uuid");

		memset(buf, 0x00, AMI_LOGIC_UUID_SIZE);
		strncpy(buf, raw_buf, AMI_LOGIC_UUID_SIZE - 1);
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

	/* Count devices bound to vfio-pci */
	if (access(SYSFS_VFIO_DIR, F_OK) == 0) {
		DIR *vfio_dir = opendir(SYSFS_VFIO_DIR);
		if (vfio_dir) {
			struct dirent *entry;
			int count = 0;

			while ((entry = readdir(vfio_dir)) != NULL) {
				struct ami_pci_addr addr = { 0 };

				if (ami_pci_parse(entry->d_name, &addr) && addr.func == 0 &&
				    metal_vfio_is_supported(entry->d_name))
					count++;
			}
			closedir(vfio_dir);
			*num = count;
			return AMI_STATUS_OK;
		}
		*num = 0;
		return AMI_STATUS_OK;
	}

	/* Legacy kernel driver - read from /proc/ami/devices */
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
	FILE *fp;

	if (!dev || !current || !max)
		return AMI_API_ERROR(AMI_ERROR_EINVAL);

	/* For VFIO driver, read from standard PCI sysfs */
	if (dev->use_userspace_gcq) {
		/* Read current link speed from current_link_speed */
		fp = fopen_sysfs(dev, "current_link_speed");
		if (fp) {
			char speed_str[32];
			if (fscanf(fp, "%s", speed_str) == 1) {
				/* Parse "8.0 GT/s PCIe" -> extract 8.0 and convert to Gen */
				float speed_gts;
				if (sscanf(speed_str, "%f", &speed_gts) == 1) {
					/* 2.5 GT/s = Gen1, 5.0 = Gen2, 8.0 = Gen3, 16.0 = Gen4, 32.0 = Gen5 */
					if (speed_gts >= 30.0) *current = 5;
					else if (speed_gts >= 15.0) *current = 4;
					else if (speed_gts >= 7.0) *current = 3;
					else if (speed_gts >= 4.0) *current = 2;
					else *current = 1;
				}
			}
			fclose(fp);
		}

		/* Read max link speed from max_link_speed */
		fp = fopen_sysfs(dev, "max_link_speed");
		if (fp) {
			char speed_str[32];
			if (fscanf(fp, "%s", speed_str) == 1) {
				float speed_gts;
				if (sscanf(speed_str, "%f", &speed_gts) == 1) {
					if (speed_gts >= 30.0) *max = 5;
					else if (speed_gts >= 15.0) *max = 4;
					else if (speed_gts >= 7.0) *max = 3;
					else if (speed_gts >= 4.0) *max = 2;
					else *max = 1;
					ret = AMI_STATUS_OK;
				}
			}
			fclose(fp);
		}
		return ret;
	}

	/* Legacy kernel driver path */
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
	FILE *fp;

	if (!dev || !current || !max)
		return AMI_API_ERROR(AMI_ERROR_EINVAL);

	/* For VFIO driver, read from standard PCI sysfs */
	if (dev->use_userspace_gcq) {
		/* Read current link width */
		fp = fopen_sysfs(dev, "current_link_width");
		if (fp && fscanf(fp, "%hhd", current) == 1) {
			fclose(fp);
		} else {
			if (fp) fclose(fp);
			*current = 0;
		}

		/* Read max link width */
		fp = fopen_sysfs(dev, "max_link_width");
		if (fp && fscanf(fp, "%hhd", max) == 1) {
			fclose(fp);
			ret = AMI_STATUS_OK;
		} else {
			if (fp) fclose(fp);
			*max = 0;
		}
		return ret;
	}

	/* Legacy kernel driver path */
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
	FILE *fp;

	if (!dev || !vendor)
		return AMI_API_ERROR(AMI_ERROR_EINVAL);

	/* For VFIO driver, read from PCI sysfs directly */
	if (dev->use_userspace_gcq) {
		fp = fopen_sysfs(dev, SYSFS_PCI_VENDOR);
		if (fp && fscanf(fp, "0x%hx", vendor) == 1) {
			ret = AMI_STATUS_OK;
		}
		if (fp) fclose(fp);
		return ret;
	}

	/* Legacy kernel driver path */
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
	FILE *fp;

	if (!dev || !device)
		return AMI_API_ERROR(AMI_ERROR_EINVAL);

	/* For VFIO driver, read from PCI sysfs directly */
	if (dev->use_userspace_gcq) {
		fp = fopen_sysfs(dev, SYSFS_PCI_DEVICE);
		if (fp && fscanf(fp, "0x%hx", device) == 1) {
			ret = AMI_STATUS_OK;
		}
		if (fp) fclose(fp);
		return ret;
	}

	/* Legacy kernel driver path */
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
		strncpy(buf, raw_buf, AMI_PCI_CPULIST_SIZE - 1);
		ret = AMI_STATUS_OK;
	}

	return ret;
}

/*
 * Freshness window for the cached AMC IDENTIFY result. IDENTIFY costs ~1s on
 * some AMC firmware, and a single command (e.g. overview) reads the version
 * from several code paths microseconds apart. Caching within this window lets
 * those share one IDENTIFY, while a longer-lived caller re-probes afterwards
 * so a crashed or updated AMC is still detected.
 */
#define AMC_VERSION_CACHE_TTL_MS	(1000)

/*
 * Monotonic milliseconds (CLOCK_MONOTONIC) for cache-age comparisons.
 */
static uint64_t ami_monotonic_ms(void)
{
	struct timespec ts = { 0 };

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ((uint64_t)ts.tv_sec * 1000) + ((uint64_t)ts.tv_nsec / 1000000);
}

/*
 * True if the cached AMC version is still within the freshness window.
 */
static bool ami_amc_version_cache_fresh(const ami_device *dev)
{
	if (!dev->amc_version_cached)
		return false;

	return (ami_monotonic_ms() - dev->amc_ver_cache_ms) < AMC_VERSION_CACHE_TTL_MS;
}

/*
 * True if a recent IDENTIFY probe failed within the freshness window. Overview
 * probes the AMC from several code paths; without this, a card that no longer
 * answers IDENTIFY would incur a full ~5s timeout on each path. The window is
 * bounded so a card that recovers is re-probed shortly after.
 */
static bool ami_amc_probe_failed_fresh(const ami_device *dev)
{
	if (!dev->amc_probe_failed)
		return false;

	return (ami_monotonic_ms() - dev->amc_probe_fail_ms) < AMC_VERSION_CACHE_TTL_MS;
}

/*
 * Check if AMC is responsive via GCQ IDENTIFY command.
 */
bool ami_dev_is_amc_responsive(ami_device *dev)
{
	uint8_t maj = 0, min = 0, pat = 0;

	if (!dev || !dev->use_userspace_gcq || !dev->gcq_ctx)
		return false;

	/* Use cached version if fresh to avoid the slow IDENTIFY call */
	if (ami_amc_version_cache_fresh(dev)) {
		return true;
	}

	/* A recent probe already failed — don't pay another IDENTIFY timeout */
	if (ami_amc_probe_failed_fresh(dev)) {
		return false;
	}

	/* Try IDENTIFY command with 5 second timeout (same as ami_dev_get_amc_version) */
	if (ami_gcq_send_identify(dev->gcq_ctx, &maj, &min, &pat) == 0) {
		/* Cache the result for future calls */
		dev->amc_version_cached = true;
		dev->amc_ver_major = maj;
		dev->amc_ver_minor = min;
		dev->amc_ver_patch = pat;
		dev->amc_ver_cache_ms = ami_monotonic_ms();
		dev->amc_probe_failed = false;
		return true;
	}

	dev->amc_probe_failed = true;
	dev->amc_probe_fail_ms = ami_monotonic_ms();
	return false;
}

/*
 * Open a device for a command that needs a compatible AMC.
 */
int ami_dev_open_ready(ami_device *dev)
{
	if (ami_open_cdev(dev) != AMI_STATUS_OK)
		return AMI_STATUS_ERROR; /* last error is set by ami_open_cdev */

	/* the kernel driver does this check itself */
	if (!dev->use_userspace_gcq)
		return AMI_STATUS_OK;

	/* The version stays the same as long as the device is open. */
	if (!dev->amc_version_cached && !ami_dev_is_amc_responsive(dev))
		return AMI_API_ERROR_M(AMI_ERROR_EIO, "the AMC does not answer");

	if (!amc_version_is_compatible(dev->amc_ver_major, dev->amc_ver_minor))
		return AMI_API_ERROR_M(
			AMI_ERROR_EVER,
			"not possible with AMC version %d.%d.%d",
			dev->amc_ver_major,
			dev->amc_ver_minor,
			dev->amc_ver_patch
		);

	return AMI_STATUS_OK;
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

	/*
	 * Userspace/VFIO path: report one of three states.
	 *   NO_AMC - AMC does not answer the IDENTIFY probe (no communication)
	 *   COMPAT - AMC answered but its version does not match this AMI build
	 *   READY  - AMC answered and version is compatible
	 *
	 * Freshness is bounded by AMC_VERSION_CACHE_TTL_MS rather than forcing a
	 * fresh IDENTIFY on every call: a crashed AMC is still detected once the
	 * cache window lapses, without paying the ~1s IDENTIFY twice per command.
	 */
	if (dev->use_userspace_gcq) {
		struct amc_version ver = { 0 };
		char serial[AMI_MFG_INFO_MAX_STR] = { 0 };

		memset(buf, 0x00, AMI_DEV_STATE_SIZE);

		/*
		 * Reuse a recently probed AMC version (see AMC_VERSION_CACHE_TTL_MS):
		 * within a single command the responsiveness probe here and the AMC
		 * version column share one IDENTIFY instead of issuing the ~1s call
		 * twice. Once the window expires ami_dev_is_amc_responsive() re-probes,
		 * so a crashed AMC is still reported as NO_AMC.
		 */
		bool responsive = ami_dev_is_amc_responsive(dev);
		int get_ver_ret = ami_dev_get_amc_version(dev, &ver);

		if (!responsive || get_ver_ret != AMI_STATUS_OK) {
			strncpy(buf, "NO_AMC", AMI_DEV_STATE_SIZE - 1);
			return AMI_STATUS_OK;
		}

		/*
		 * Verify basic device functionality by checking if manufacturing
		 * info (serial number) can be read. If this fails, the device is
		 * not fully functional (e.g., broken firmware/FPT) and should show
		 * NO_AMC rather than READY.
		 */
		int serial_ret = ami_mfg_get_info(dev, AMI_MFG_BOARD_SERIAL, serial);
		bool has_serial = (serial_ret == AMI_STATUS_OK && serial[0] != '\0');

		if (!has_serial) {
			strncpy(buf, "NO_AMC", AMI_DEV_STATE_SIZE - 1);
			return AMI_STATUS_OK;
		}

		if (getenv("AMI_DEBUG_STATE")) {
			fprintf(stderr, "[DEBUG] BDF=%02x:%02x.%01x responsive=%d get_ver=%d ver=%u.%u.%u serial_ret=%d has_serial=%d\n",
				(dev->bdf >> 8) & 0xFF, (dev->bdf >> 3) & 0x1F, dev->bdf & 0x7,
				responsive, get_ver_ret,
				ver.major, ver.minor, ver.patch,
				serial_ret, has_serial);
		}

		/*
		 * Determine state based on version compatibility against the
		 * amc_compat_table (major.minor match; patch is ignored).
		 */
		if (amc_version_is_compatible(ver.major, ver.minor)) {
			strncpy(buf, "READY", AMI_DEV_STATE_SIZE - 1);
		} else {
			strncpy(buf, "COMPAT", AMI_DEV_STATE_SIZE - 1);
		}

		return AMI_STATUS_OK;
	}

	/* Legacy sysfs path */
	if (ami_read_sysfs(dev, SYSFS_DEV_STATE, raw_buf) == AMI_STATUS_OK) {
		/* Strip newline */
		raw_buf[strcspn(raw_buf, "\r\n")] = 0;
		memset(buf, 0x00, AMI_DEV_STATE_SIZE);
		strncpy(buf, raw_buf, AMI_DEV_STATE_SIZE - 1);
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

	/* If using VFIO, return cached name (read at device open time) */
	if (dev->use_userspace_gcq) {
		if (dev->info_cached) {
			snprintf(buf, AMI_DEV_NAME_SIZE, "%s", dev->cached_name);
			return AMI_STATUS_OK;
		}
		return AMI_STATUS_ERROR;
	}

	/* Legacy sysfs path */
	if (ami_read_sysfs(dev, SYSFS_DEV_NAME, raw_buf) == AMI_STATUS_OK) {
		/* Strip newline */
		raw_buf[strcspn(raw_buf, "\r\n")] = 0;
		memset(buf, 0x00, AMI_DEV_NAME_SIZE);
		strncpy(buf, raw_buf, AMI_DEV_NAME_SIZE - 1);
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

	/* If using VFIO/userspace GCQ path, query firmware via IDENTIFY */
	if (dev->use_userspace_gcq && dev->gcq_ctx) {
		uint8_t maj = 0, min = 0, pat = 0;

		/* Use cached version if fresh to avoid the slow IDENTIFY call */
		if (ami_amc_version_cache_fresh(dev)) {
			amc_version->major = dev->amc_ver_major;
			amc_version->minor = dev->amc_ver_minor;
			amc_version->patch = dev->amc_ver_patch;
			amc_version->dev_commits = 0;
			amc_version->local_changes = 0;
			return AMI_STATUS_OK;
		}

		/* A recent probe already failed — skip the IDENTIFY timeout and
		 * report zeroes immediately. */
		if (ami_amc_probe_failed_fresh(dev)) {
			amc_version->major = 0;
			amc_version->minor = 0;
			amc_version->patch = 0;
			amc_version->dev_commits = 0;
			amc_version->local_changes = 0;
			return AMI_STATUS_OK;
		}

		/* Query firmware version using IDENTIFY GCQ command.
		 * This is the reliable, authoritative source for the firmware version. */
		if (ami_gcq_send_identify(dev->gcq_ctx, &maj, &min, &pat) == 0) {
			/* Cache the result for future calls */
			dev->amc_version_cached = true;
			dev->amc_ver_major = maj;
			dev->amc_ver_minor = min;
			dev->amc_ver_patch = pat;
			dev->amc_ver_cache_ms = ami_monotonic_ms();
			dev->amc_probe_failed = false;

			amc_version->major = maj;
			amc_version->minor = min;
			amc_version->patch = pat;
			amc_version->dev_commits = 0;
			amc_version->local_changes = 0;
			return AMI_STATUS_OK;
		}

		dev->amc_probe_failed = true;
		dev->amc_probe_fail_ms = ami_monotonic_ms();

		/* IDENTIFY command failed — return zeroes rather than error */
		amc_version->major = 0;
		amc_version->minor = 0;
		amc_version->patch = 0;
		amc_version->dev_commits = 0;
		amc_version->local_changes = 0;
		return AMI_STATUS_OK;
	}

	/* Legacy sysfs path */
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
 * Get the base of the card. Others than AMR cards cannot be opened here.
 */
int ami_dev_get_base(ami_device *dev, const char **name)
{
	if (!dev || !name)
		return AMI_API_ERROR(AMI_ERROR_EINVAL);

	*name = "amr";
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
