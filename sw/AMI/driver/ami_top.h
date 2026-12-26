// SPDX-License-Identifier: GPL-2.0-only
/*
 * ami_top.h - This file contains common AMI driver definitions.
 *
 * Copyright (c) 2023 - 2026 Advanced Micro Devices, Inc. All rights reserved.
 */

#ifndef AMI_TOP_H
#define AMI_TOP_H

#include <linux/pci.h>
#include <linux/pid.h>
#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/rwsem.h>

#include "ami.h"
#include "ami_vsec.h"
#include "ami_pcie.h"
#include "ami_sensor.h"
#include "ami_cdev.h"
#include "ami_amc_control.h"


/*
 * Driver version numbers. 3.1.100 is AMR 3.1.0 with support for AVED cards.
 * The numbers are shown as signed bytes, so the patch number ends at 127.
 */
#define AMI_VER			"3.1.100"
#define AMI_VER_MAJOR	(3)
#define AMI_VER_MINOR	(1)
#define AMI_VER_PATCH	(100)

/**
 * enum pf_dev_state - List of possible device states.
 * @PF_DEV_STATE_INIT: Device is initialising.
 * @PF_DEV_STATE_READY: Device is fully initialised and ready to use.
 * @PF_DEV_STATE_MISSING_INFO: AMC setup and device may be used, but with some missing data.
 * @PF_DEV_STATE_NO_AMC: Device may be used but has no AMC instance.
 * @PF_DEV_STATE_INIT_ERROR: AMC setup and device may be used but with no data.
 * @PF_DEV_STATE_SHUTDOWN: All services have been shutdown.
 * @PF_DEV_STATE_COMPAT: Compatibility mode - most functions unavailable.
 *
 * Note that, currently, PF_DEV_STATE_INIT is only used temporarily within
 * the device probe function so a user is unlikely to ever see this state.
 */
enum pf_dev_state {
	PF_DEV_STATE_INIT = 0,
	PF_DEV_STATE_READY,
	PF_DEV_STATE_MISSING_INFO,
	PF_DEV_STATE_NO_AMC,
	PF_DEV_STATE_INIT_ERROR,
	PF_DEV_STATE_SHUTDOWN,
	PF_DEV_STATE_COMPAT
};

/**
 * struct pf_dev_application - An open device file, stored in its private data.
 * @pf_dev: Device the file belongs to. The open file holds a reference to it.
 * @list: Linked list node, only in use while `pid` is set.
 * @pid: PID struct of the process which registered through this file or NULL -
 *   this is safe to store as it is not reused.
 *
 * A registration belongs to the open file: it ends when the file is closed.
 */
struct pf_dev_application {
	struct pf_dev_struct *pf_dev;
	struct list_head list;
	struct pid *pid;
};

/**
 * enum pf_dev_cache_type() - List of possible pf_dev_struct cache locations
 * @PF_DEV_CACHE_PCI_DEV: pf_dev is looked up by its struct pci_dev, which may be
 *   any PCI device
 * @PF_DEV_CACHE_FILP: pf_dev is stored in the pf_dev_application struct which is
 *   the private data of struct file
 * @PF_DEV_CACHE_INODE: pf_dev is stored inside cdev struct which is inside an inode
 * @PF_DEV_CACHE_DEV: pf_dev is stored inside a generic device struct
 *
 * Pointers to device data structs are often stored, or "cached", for future use.
 * For example, character devices may fetch a pointer to a pf_dev_struct through
 * the inode pointer, however, these pointers are not reference counted and must
 * not be used directly. Instead, `get_pf_dev_entry` should be called to fetch
 * a reference counted pointer and `put_pf_dev_entry` should be called when finished.
 * The cache simply serves as a lookup for the actual pointer that should be used.
 */
enum pf_dev_cache_type {
	PF_DEV_CACHE_PCI_DEV,
	PF_DEV_CACHE_FILP,
	PF_DEV_CACHE_INODE,
	PF_DEV_CACHE_DEV,
};

/**
 * struct pf_dev_struct - Top level struct for a PCI device.
 * @state: Current device state.
 * @pci: PCI device struct.
 * @base: Base design of the card, set before anything else touches it.
 * @pcie_config: PCI specific data
 * @endpoints: PCI endpoints (UUID, sGCQ, etc...)
 * @amc_ctrl_ctxt: AMC data struct.
 * @ioctl_sema: Every IOCTL command holds it shared while it runs. The remove
 *   callback takes it exclusively to wait for the running commands.
 * @ioctl_lock: Mutex which allows only one IOCTL command at a time to use the flash,
 *   the BARs, the EEPROM, the modules or the boot settings, see `dev_unlocked_ioctl`.
 *   It is taken before @ioctl_sema: a command which waits here for a long flash
 *   does not hold @ioctl_sema yet, so the remove callback only has to wait for the
 *   commands which run. The remove callback never takes this mutex.
 * @sensor_refresh: Sensor update interval in milliseconds.
 * @num_sensor_repos: Number of discovered sensor repos.
 * @sensor_repos: Discovered sensor repos.
 * @sensor_lock: Mutex protecting the readings and the FPT in @sensor_repos. All
 *   else in there, such as labels, limits and board info, only changes before the
 *   sysfs and hwmon attributes exist and may be read without it. It is held
 *   while a sGCQ command refreshes that data, which may take minutes if the AMC
 *   hangs, so take it with `mutex_lock_killable`. Nothing else may be locked and
 *   no signals may be sent while holding it.
 * @cdev: Character device data. The device in it is what counts the references to
 *   this struct: anybody who wishes to hold a pointer to it must call
 *   `get_pf_dev_entry` and `put_pf_dev_entry`.
 * @hwmon_id: Hwmon number.
 * @pcie_bus_num: Bus number.
 * @pcie_device_num: Device number.
 * @pcie_function_num: Function number.
 * @bdf_str: BDF string, with the PCI domain in front if it is not 0.
 * @hwmon_dev: Hwmon device struct.
 * @apps: List of open files which registered an application.
 * @app_lock: Mutex protecting list of applications and their pid.
 * @enabled: Boolean indicating if this device is enabled - when the top level
 *   remove callback is called, this is set to false and no more device
 *   handles will be given out. Do not modify this directly.
 *
 * A reference only keeps this struct in memory, for example while a device file is
 * open. It does not stop the device from being removed. After that, `state` is
 * PF_DEV_STATE_SHUTDOWN and the PCI device, `pcie_config`, `endpoints`,
 * `amc_ctrl_ctxt` and `sensor_repos` are gone. They may only be used with
 * `ioctl_sema` held and after checking the state, or in a hwmon or sysfs callback,
 * because the remove callback waits for these.
 */
struct pf_dev_struct {
	enum pf_dev_state           state;
	struct pci_dev             *pci;
	const struct ami_base      *base;
	pcie_config_struct         *pcie_config;
	endpoints_struct           *endpoints;
	struct amc_control_ctxt    *amc_ctrl_ctxt;  /* Only applicable for PF0 */
	struct rw_semaphore         ioctl_sema;
	struct mutex                ioctl_lock;
	uint16_t                    sensor_refresh;
	uint8_t                     num_sensor_repos;
	struct sdr_repo            *sensor_repos;
	struct mutex                sensor_lock;
	struct drv_cdev_struct      cdev;  /* Not a pointer so we can use `container_of` */
	int                         hwmon_id;
	uint8_t                     pcie_bus_num;
	uint8_t                     pcie_device_num;
	uint8_t                     pcie_function_num;
	char                        bdf_str[BDF_STR_LEN];
	struct device              *hwmon_dev;
	struct list_head            apps;
	struct mutex                app_lock;
	bool                        enabled;
};

/**
 * shutdown_pf_dev_services() - Shutdown all device services.
 * @pf_dev: Device data struct.
 *
 * This function does not delete any non-service related data.
 * Any services will become unusable after this function call until
 * the device is manually removed and bus rescanned.
 *
 * Return: None.
 */
void shutdown_pf_dev_services(struct pf_dev_struct *pf_dev);

/**
 * kill_pf_dev_apps() - Attempt to stop all applications registered with a device.
 * @pf_dev: The device handle.
 * @sig: Signal to send to applications.
 *
 * Every process gets the signal once, no matter how many files it registered
 * through. Applications which got the signal are no longer registered.
 *
 * Return: 0 if signal sent to all applications, errno otherwise
 */
int kill_pf_dev_apps(struct pf_dev_struct *pf_dev, int sig);

/**
 * add_pf_dev_app() - Register a process with the device of an open file.
 * @app: The open file.
 * @task: Any thread of the process.
 *
 * There is one registration per file: if there already is one, it now belongs
 * to the process of `task`.
 *
 * Return: 0 or negative error code
 */
int add_pf_dev_app(struct pf_dev_application *app, struct task_struct *task);

/**
 * delete_pf_dev_app() - Drop the registration of an open file, if there is one.
 * @app: The open file.
 *
 * Return: None
 */
void delete_pf_dev_app(struct pf_dev_application *app);

/**
 * get_pf_dev_entry() - Request a reference counted pointer to a pf_dev_struct
 * @cache: Data cache in which to lookup the pointer.
 * @cache_type: Type of data cache.
 *
 * Return: Pointer to data struct or NULL if unavailable.
 */
struct pf_dev_struct *get_pf_dev_entry(void *cache, enum pf_dev_cache_type cache_type);

/**
 * put_pf_dev_entry() - Decrement the reference count of a pf_dev_struct
 * @pf_dev: Pointer to data struct.
 *
 * If this is the last pointer reference, the struct will be freed.
 *
 * Return: None
 */
void put_pf_dev_entry(struct pf_dev_struct *pf_dev);

/* helper functions */
int my_krealloc(void **buf, int old_size, int new_size, gfp_t flags);
int strconcat(char **dst, char src[], int *size);

#endif /* AMI_TOP_H */
