// SPDX-License-Identifier: GPL-2.0-only
/*
 * ami_top.c - This file contains the main entry point for the AMI driver.
 *
 * Copyright (C) 2023 - 2026 Advanced Micro Devices, Inc. All rights reserved.
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/kdev_t.h>
#include <linux/string.h>
#include <linux/types.h>
#include <linux/fs.h>
#include <linux/device.h>
#include <linux/cdev.h>
#include <linux/uaccess.h>
#include <linux/slab.h>
#include <linux/errno.h>
#include <linux/pci.h>
#include <uapi/linux/pci_regs.h>
#include <linux/ioport.h>
#include <asm-generic/pci_iomap.h>
#include <uapi/asm-generic/errno-base.h>
#include <linux/delay.h>
#include <linux/idr.h>
#include <linux/kthread.h>
#include <linux/sched/signal.h>

#include "ami.h"
#include "ami_top.h"
#include "ami_sysfs.h"
#include "ami_hwmon.h"
#include "ami_cdev.h"
#include "ami_cdev.h"
#include "ami_pcie.h"
#include "ami_vsec.h"
#include "ami_amc_control.h"

/* RHEL fix */
#ifndef fallthrough
#define fallthrough do {} while (0)  /* fallthrough */
#endif

/* Limits the length of the ami_debug_enabled input*/
#define AMI_DEBUG_INPUT_LIMIT	(2)

/*
 * Sensor discovery immediately following a POR/hot-reset (e.g. triggered by
 * device_boot) can transiently fail if the AMC firmware has not yet finished
 * bringing up its sensor subsystem. Retry the whole discovery pass a bounded
 * number of times before permanently marking the device PF_DEV_STATE_INIT_ERROR.
 */
#define SENSOR_DISCOVERY_RETRY_COUNT      (3)
#define SENSOR_DISCOVERY_RETRY_DELAY_MS   (1000)

static struct drv_cdev_struct driver_dev = { { 0 } };  /* Global device */

/* Declared as extern in ami.h */
bool ami_debug_enabled;
module_param(ami_debug_enabled, bool, 0444);
MODULE_PARM_DESC(ami_debug_enabled, "Print debug messages, also while the cards are probed (default: off)");

/*
 * We need a global device mutex to fetch/delete device handles in situations
 * where we do not already hold a valid device pointer. This can't be embedded
 * inside the pf_dev_struct because any pointer we access may already be invalid
 * by the time we attempt to acquire a lock.
 */
static DEFINE_MUTEX(pf_dev_lock);

/*
 * All devices which have a character device, by minor number. Protected by
 * pf_dev_lock. DEFAULT_CDEV_BASEMINOR belongs to the global device.
 */
static DEFINE_IDR(pf_dev_idr);

int register_driver_kernel(void);
void unregister_driver_kernel(void);

int pcie_device_probe(struct pci_dev *dev, const struct pci_device_id *id);
void pcie_device_remove(struct pci_dev *dev);
int register_driver_pcie(void);


static struct file_operations dev_fops = {
	.owner		= THIS_MODULE,
	.open		= dev_open,
	.release	= dev_close,
	.unlocked_ioctl = dev_unlocked_ioctl,
};

/**
 * release_driver_dev() - Release callback of the global driver device.
 * @dev: The device in `driver_dev`.
 *
 * `driver_dev` is static, so there is nothing to free.
 *
 * Return: None
 */
static void release_driver_dev(struct device *dev)
{
}

int register_driver_kernel(void)
{
	int ret = 0;

	device_initialize(&driver_dev.device);
	driver_dev.device.release = release_driver_dev;

	/* Register the global driver character device. */
	ret = dev_set_name(&driver_dev.device, "%s%u", DEFAULT_DEVICE_NAME,
		DEFAULT_CDEV_BASEMINOR);
	if (!ret)
		ret = create_cdev(DEFAULT_CDEV_BASEMINOR, &driver_dev, &dev_fops);

	if (ret) {
		put_device(&driver_dev.device);
		PR_ERR("Failed to register character device to the kernel");
	}

	return ret;
}

void unregister_driver_kernel(void)
{
	PR_DBG("Delete cdev");

	if (driver_dev.count) {
		cdev_device_del(&driver_dev.cdev, &driver_dev.device);
		put_device(&driver_dev.device);
		class_destroy(driver_dev.dev_class);
		unregister_chrdev_region(driver_dev.cdev_num, driver_dev.count);
	}

	driver_dev.count = 0;
}

static void amc_event_cb(enum amc_event_id id, void *data)
{
	switch (id) {
	case AMC_EVENT_ID_HEARTBEAT_EXPIRED:
		PR_ERR("AMC Heartbeat expired event received");
		break;

	case AMC_EVENT_ID_HEARTBEAT_VALIDATION:
		PR_ERR("AMC Heartbeat validation event received");
		break;

	/* These events are raised once each time the AMC is lost or answers again */
	case AMC_EVENT_ID_HEARTBEAT_FATAL:
	case AMC_EVENT_ID_HEARTBEAT_RECOVERED:
	{
		struct pci_dev *dev = NULL;
		struct pf_dev_struct *pf_dev = NULL;

		if (id == AMC_EVENT_ID_HEARTBEAT_FATAL)
			PR_ERR("AMC Heartbeat fatal event received, stopping sGCQ until the AMC answers again. "
				"If the AMC was reset, the driver has to be reloaded.");
		else
			PR_INFO("AMC answers heartbeats again, restarting sGCQ");

		if (!data) {
			PR_ERR("AMC Heartbeat callback received invalid data!");
		} else {
			dev = (struct pci_dev*)data;
			pf_dev = pci_get_drvdata(dev);

			if (!pf_dev || !pf_dev->amc_ctrl_ctxt) {
				PR_ERR("AMC Heartbeat callback cannot recover!");
			} else if (id == AMC_EVENT_ID_HEARTBEAT_FATAL) {
				stop_gcq_services(pf_dev->amc_ctrl_ctxt);
				/* Overwrite the device state */
				pf_dev->amc_ctrl_ctxt->halted_dev_state = pf_dev->state;
				pf_dev->state = PF_DEV_STATE_NO_AMC;
			} else {
				resume_gcq_services(pf_dev->amc_ctrl_ctxt);
				pf_dev->state = pf_dev->amc_ctrl_ctxt->halted_dev_state;
			}
		}
	}
	break;

	default:
		break;
	}
}

/* helper functions */

int my_krealloc(void **buf, int old_size, int new_size, gfp_t flags)
{
	void *new_buf = NULL;
	int copy_size = 0;

	if (!buf || (new_size <= 0) || (old_size < 0))
		return -EINVAL;

	if (!(*buf)) {
		*buf = kmalloc(new_size, flags);
		if (!(*buf))
			return -ENOMEM;
		return SUCCESS;
	}

	/* Allocate the new buffer before freeing the old one, so a failed
	 * allocation leaves the caller's original buffer intact. */
	new_buf = kmalloc(new_size, flags);
	if (!new_buf)
		return -ENOMEM;

	copy_size = (old_size < new_size) ? old_size : new_size;
	memcpy(new_buf, *buf, copy_size);

	kfree(*buf);
	*buf = new_buf;

	return SUCCESS;
}

int strconcat(char **dst, char src[], int *size)
{
	int ret = SUCCESS;

	if (!size || !dst || ((*size) < 0))
		return -EINVAL;

	ret = my_krealloc((void **)dst, *size, *size + strlen(src), GFP_KERNEL);
	if (ret)
		return ret;

	if (!(*dst))
		return -ENOMEM;

	memcpy(*dst + *size - 1, src, strlen(src) + 1);
	*size += strlen(src);
	return SUCCESS;
}

/*
 * The below registration will export the pci_device_id structure to userspace
 * to allow the hot-plug and module loading system know what module works with
 * which hardware devices. This information will help hot-plug system to find
 * and load the proper driver when kernel tells the hotplug system that new PCI
 * device is found. The module entry is added to the file -
 * /lib/modules/KERNEL_VERSION/modules.pcimap
 */

static struct pci_device_id device_id[] = {
	{
		PCI_DEVICE(PCIE_VENDOR_ID, PCIE_DEVICE_ID),
		.subvendor = PCIE_SUBVENDOR_ID,
		.subdevice = PCIE_SUBDEVICE_ID,
		.class = PCIE_CLASS_ID,
	},
	{}
};
MODULE_DEVICE_TABLE(pci, device_id);

static struct pci_driver pcie_driver_core = {
	.name		= DEFAULT_DEVICE_NAME,  /* This name appears in /sys/bus/pci/drivers when driver is loaded into kernel */
	.id_table	= device_id,
	.probe		= pcie_device_probe,    /* Kernel calls this when it thinks our device is being inserted */
	.remove		= pcie_device_remove,
};

/**
 * release_pf_dev() - Release callback of the character device of a pf_dev.
 * @dev: The device embedded in the pf_dev.
 *
 * This is called when the last reference is gone, which may be long after the
 * PCI device was removed, so it must not do anything but free the memory.
 *
 * Return: None
 */
static void release_pf_dev(struct device *dev)
{
	kfree(container_of(dev, struct pf_dev_struct, cdev.device));
}

/**
 * delete_pf_dev_data() - Remove all services and drop the initial reference.
 * @pf_dev: Device data struct. `enabled` must be false.
 *
 * This is used by the remove callback and when the probe fails, so any part of
 * the data may be missing. It does not wait for the user to close device files:
 * whoever still has a reference afterwards must not use the PCI device or any
 * data which is released here.
 *
 * Return: None.
 */
static void delete_pf_dev_data(struct pf_dev_struct *pf_dev)
{
	if (!pf_dev)
		return;

	if (pf_dev->cdev.count) {
		/* Don't destroy the class here. */
		cdev_device_del(&pf_dev->cdev.cdev, &pf_dev->cdev.device);
		unregister_chrdev_region(pf_dev->cdev.cdev_num, pf_dev->cdev.count);
	}

	/* These wait for running read and write callbacks, which use the data below. */
	remove_hwmon(pf_dev->hwmon_dev);
	remove_sysfs(&pf_dev->pci->dev);

	/*
	 * Wait for the running commands. Those which come later fail because of the
	 * PF_DEV_STATE_SHUTDOWN state.
	 */
	down_write(&pf_dev->ioctl_sema);
	shutdown_pf_dev_services(pf_dev);
	delete_sensors(pf_dev);
	release_vsec_mem(&pf_dev->endpoints);
	release_pcie_mem(&pf_dev->pcie_config);
	up_write(&pf_dev->ioctl_sema);

	mutex_lock(&pf_dev_lock);
	/* This does nothing if the probe failed before there was a minor number. */
	idr_remove(&pf_dev_idr, MINOR(pf_dev->cdev.cdev_num));
	pci_set_drvdata(pf_dev->pci, NULL);
	mutex_unlock(&pf_dev_lock);

	put_pf_dev_entry(pf_dev);
}

/**
 * create_pf_dev_data() - Create a pf_dev struct and initialize all services.
 * @dev: Parent PCI device struct.
 *
 * This function should only be called from the probe callback.
 *
 * Return: 0 or negative error code.
 */
static int create_pf_dev_data(struct pci_dev *dev)
{
	int ret = SUCCESS;
	int empty_sdr_count = 0;
	int minor = 0;
	struct pf_dev_struct *pf_dev = NULL;

	if (!dev)
		return -EINVAL;

	/* Allocating and zeroing kernel memory */
	pf_dev = kzalloc(sizeof(struct pf_dev_struct), GFP_KERNEL);

	if (!pf_dev) {
		PR_ERR("Failed to allocate kernel memory for pf_dev_struct");
		ret = -ENOMEM;
		goto fail;
	}

	/* From now on, pf_dev must be freed with `put_device`. */
	device_initialize(&pf_dev->cdev.device);
	pf_dev->cdev.device.release = release_pf_dev;

	pf_dev->pci = dev;
	pf_dev->sensor_refresh = SENSOR_REFRESH_TIMEOUT_MS;
	pf_dev->hwmon_id = -1;
	pf_dev->pcie_config = NULL;
	pf_dev->endpoints = NULL;
	pf_dev->amc_ctrl_ctxt = NULL;
	pf_dev->pcie_bus_num = dev->bus->number;
	pf_dev->pcie_device_num = PCI_SLOT(dev->devfn);
	pf_dev->pcie_function_num = PCI_FUNC(dev->devfn);
	init_rwsem(&pf_dev->ioctl_sema);
	mutex_init(&pf_dev->ioctl_lock);
	mutex_init(&pf_dev->app_lock);
	mutex_init(&pf_dev->sensor_lock);
	INIT_LIST_HEAD(&pf_dev->apps);

	/* The BDF is only unique within a PCI domain, but most systems have just domain 0. */
	if (pci_domain_nr(dev->bus))
		snprintf(pf_dev->bdf_str, sizeof(pf_dev->bdf_str),
			"%04x:%02x:%02x.%1x",
			pci_domain_nr(dev->bus),
			pf_dev->pcie_bus_num,
			pf_dev->pcie_device_num,
			pf_dev->pcie_function_num);
	else
		snprintf(pf_dev->bdf_str, sizeof(pf_dev->bdf_str),
			"%02x:%02x.%1x",
			pf_dev->pcie_bus_num,
			pf_dev->pcie_device_num,
			pf_dev->pcie_function_num);

	DEV_INFO(dev, "PCIE device BDF %s", pf_dev->bdf_str);

	pci_set_drvdata(dev, pf_dev);

	/* Read the configuration registers */
	ret = read_pcie_configuration(dev, &pf_dev->pcie_config);
	if (ret)
		goto delete_data;

	/*
	 * AVED and AMR cards have the same PCI ID but need other registers and
	 * commands, and a wrong command may write to the wrong flash device. So
	 * find out which one this is before any BAR is touched.
	 */
	pf_dev->base = ami_base_detect(pci_resource_len(dev, 0));
	if (!pf_dev->base) {
		DEV_ERR(dev,
			"Unknown base design: BAR0 has 0x%llx bytes, expected 0x10000000 (AVED) or 0x800000 (AMR)",
			(uint64_t)pci_resource_len(dev, 0));
		ret = -ENODEV;
		goto delete_data;
	}
	DEV_INFO(dev, "Base design: %s", pf_dev->base->name);

	/* Setting PCIE Config */
	ret = write_pcie_configuration(dev);
	if (ret)
		goto delete_data;

	/* Read vendor specific information */
	ret = read_vsec(dev, pf_dev->base, &pf_dev->endpoints);
	if (ret)
		goto delete_data;

	/*
	 * The identify command in setup_amc() enables the hot reload, so a GPIO
	 * which is still set would reboot the card. This must come after
	 * read_vsec(), because other cards don't have this register.
	 */
	if (pf_dev->base->has_gpio_reset && (pf_dev->pcie_function_num == 0)) {
		uint32_t gpio_reset = 0;

		ret = write_pcie_bar(dev, PCI_GPIO_RESET_BAR, PCI_GPIO_RESET_OFFSET,
				     1, &gpio_reset);
		if (ret) {
			DEV_ERR(dev, "Failed to clear the reset GPIO: %d", ret);
			goto delete_data;
		}
	}

	/* AMC Setup */
	/*
	 * If this fails, simply set the context to NULL and try to
	 * continue with the probe function as normal.
	 */
	ret = setup_amc(dev,
			pf_dev->base,
			&pf_dev->amc_ctrl_ctxt,
			pf_dev->endpoints->gcq,
			pf_dev->endpoints->gcq_payload,
			amc_event_cb,
			(void*)dev);
	if (ret) {
		pf_dev->amc_ctrl_ctxt = NULL;
		pf_dev->state = PF_DEV_STATE_NO_AMC;
	} else {
		if (pf_dev->amc_ctrl_ctxt->compat_mode)
			pf_dev->state = PF_DEV_STATE_COMPAT;

		/* The AMC has announced itself, the UUID is in place */
		if (!pf_dev->endpoints->uuid_rom.found)
			read_logic_uuid(dev, pf_dev->endpoints, pf_dev->amc_ctrl_ctxt);
	}

	/*
	 * Attempt sensor discovery only if AMC was initialised correctly.
	 * COMPAT MODE: No sensor data and no hwmon entries.
	 */
	if ((pf_dev->pcie_function_num == 0) && pf_dev->amc_ctrl_ctxt &&
	    !(pf_dev->amc_ctrl_ctxt->compat_mode)) {
		/* We don't bail out if the sensor discover fails - the user
		 * should still be able to access the device regardless. We do
		 * bail out, however, if the hwmon init fails as this should not
		 * happen. NOTE: The sensor data uses managed memory so no cleanup
		 * is necessary, but the hwmon device must be unregistered.
		 */
		int discover_attempt = 0;
		int discover_ret = 0;

		for (discover_attempt = 0; discover_attempt < SENSOR_DISCOVERY_RETRY_COUNT;
		     discover_attempt++) {
			empty_sdr_count = 0;
			discover_ret = discover_sensors(pf_dev, &empty_sdr_count);
			if (!discover_ret || is_amc_stuck(discover_ret))
				break;

			if (discover_attempt < (SENSOR_DISCOVERY_RETRY_COUNT - 1)) {
				DEV_INFO(dev,
					"Sensor discovery failed (attempt %d/%d), retrying...",
					discover_attempt + 1, SENSOR_DISCOVERY_RETRY_COUNT);
				msleep(SENSOR_DISCOVERY_RETRY_DELAY_MS);
			}
		}

		if (!discover_ret) {
			ret = register_hwmon(&dev->dev, pf_dev);
			if (ret)
				goto delete_data;
		} else {
			pf_dev->state = PF_DEV_STATE_INIT_ERROR;
		}
	}

	/*
	 * If the heartbeat can't be started, the AMC is not monitored, so don't
	 * use it. The context stays: the hwmon device may already be in use.
	 */
	if (pf_dev->amc_ctrl_ctxt && start_amc_heartbeat(dev, pf_dev->amc_ctrl_ctxt)) {
		stop_gcq_services(pf_dev->amc_ctrl_ctxt);
		pf_dev->state = PF_DEV_STATE_NO_AMC;
	}

	/*
	 * Create extra sysfs attributes.
	 * COMPAT MODE: sysfs allowed.
	 */

	ret = register_sysfs(&dev->dev);
	if (ret)
		goto delete_data;

	/*
	 * Create character device.
	 * COMPAT MODE: cdev allowed but only certain functions will succeed.
	 */
	pf_dev->cdev.dev_class = driver_dev.dev_class;
	strscpy(pf_dev->cdev.drv_cls_str,
		driver_dev.drv_cls_str,
		sizeof(pf_dev->cdev.drv_cls_str));

	ret = dev_set_name(&pf_dev->cdev.device, "ami-bdf-%s", pf_dev->bdf_str);
	if (ret)
		goto delete_data;

	/* The user may open the device file as soon as it is created. */
	if (pf_dev->state == PF_DEV_STATE_INIT) {
		if (empty_sdr_count > pf_dev->base->max_empty_sdr)
			pf_dev->state = PF_DEV_STATE_MISSING_INFO;
		else
			pf_dev->state = PF_DEV_STATE_READY;
	}

	mutex_lock(&pf_dev_lock);
	minor = idr_alloc(&pf_dev_idr, pf_dev, DEFAULT_CDEV_BASEMINOR + 1,
		MINORMASK + 1, GFP_KERNEL);
	if (minor >= 0) {
		/* The 'devices' attribute may show the number from now on. */
		pf_dev->cdev.cdev_num = MKDEV(MAJOR(driver_dev.cdev_num), minor);
		pf_dev->enabled = true;
	}
	mutex_unlock(&pf_dev_lock);

	if (minor < 0) {
		ret = minor;
		goto delete_data;
	}

	ret = create_cdev(minor, &pf_dev->cdev, &dev_fops);
	if (ret) {
		mutex_lock(&pf_dev_lock);
		pf_dev->enabled = false;
		mutex_unlock(&pf_dev_lock);
		goto delete_data;
	}

	DEV_VDBG(dev, "Successfully probed device: 0x%X", dev->device);
	return SUCCESS;

delete_data:
	delete_pf_dev_data(pf_dev);

fail:
	DEV_VDBG(dev, "Failed to create pf_dev data: 0x%X", dev->device);
	return ret;
}

/**
 * pcie_device_probe() - Probe a new device.
 * @dev: PCI device handle.
 * @id: PCI device ID.
 *
 * This probe function gets called (during execution of pci_register_driver() for already
 * existing devices or later if a new pci device gets inserted) for all PCI devices which
 * match the ID table and are not "owned" by the other drivers yet. The probe function
 * always get called from process context, so it can sleep.
 *
 * Return: 0 or negative error code.
 */
int pcie_device_probe(struct pci_dev *dev, const struct pci_device_id *id)
{
	int ret = SUCCESS;

	if (!dev || !id)
		return -EINVAL;

	if (!is_supported_pcie_device_id(dev->device)) {
		DEV_VDBG(dev, "Device ID not supported: 0x%X", dev->device);
		return -ENODEV;
	}

	DEV_VDBG(dev,
		 "Probing PCIE device (vendor id : 0x%X, device id : 0x%X)",
		 dev->vendor,
		 dev->device);

	ret = pci_enable_device(dev);
	if (ret) {
		DEV_ERR(dev, "PCIE device enable failed");
		return ret;
	}
	DEV_VDBG(dev, "Successfully enabled PCIE device");

	ret = create_pf_dev_data(dev);

	if (ret) {
		pci_disable_device(dev);
		DEV_VDBG(dev, "Failed to probe device: 0x%X", dev->device);
	} else {
		DEV_VDBG(dev, "Successfully probed device: 0x%X", dev->device);
	}

	return ret;
}

/*
 * Shutdown all device services but don't delete any other data.
 */
void shutdown_pf_dev_services(struct pf_dev_struct *pf_dev)
{
	if (!pf_dev || (pf_dev->state == PF_DEV_STATE_SHUTDOWN))
		return;

	/* Shutdown AMC. */
	if (pf_dev->amc_ctrl_ctxt) {
		unset_amc(pf_dev->pci, pf_dev->amc_ctrl_ctxt);
		release_amc_mem(&pf_dev->amc_ctrl_ctxt);  /* NOTE: This sets the pointer to NULL. */
	}

	pf_dev->state = PF_DEV_STATE_SHUTDOWN;
}

void pcie_device_remove(struct pci_dev *dev)
{
	struct pf_dev_struct *pf_dev = NULL;

	if (!dev)
		return;

	pf_dev = pci_get_drvdata(dev);

	if (pf_dev) {
		mutex_lock(&pf_dev_lock);
		/*
		 * We can access pf_dev directly because we have a
		 * reference from the probe function - we will set the device
		 * to disabled to prevent any further reference increases.
		 */
		pf_dev->enabled = false;
		mutex_unlock(&pf_dev_lock);

		kill_pf_dev_apps(pf_dev, SIGBUS);               /* Kill any applications that may still be running */
		abort_gcq_commands(pf_dev->amc_ctrl_ctxt);      /* Don't wait for the AMC, it is going away */
		delete_pf_dev_data(pf_dev);
	}

	/* The services need access to the card until they are stopped. */
	pci_disable_device(dev);

	DEV_INFO(dev, "Successfully removed PCIe device");
}

int register_driver_pcie(void)
{
	int ret = 0;

	ret = pci_register_driver(&pcie_driver_core);
	if (ret)
		goto fail;

	PR_DBG("Successfully registered module with PCIE Core");
	return SUCCESS;

fail:
	PR_ERR("Module registration with PCIE Core failed");
	return ret;
}

/*
 * Get a pf_dev_struct pointer and increment the reference count.
 */
struct pf_dev_struct *get_pf_dev_entry(void *cache, enum pf_dev_cache_type cache_type)
{
	struct pf_dev_struct *entry = NULL;

	if (!cache)
		return NULL;

	mutex_lock(&pf_dev_lock);

	switch (cache_type) {
	case PF_DEV_CACHE_PCI_DEV:
	{
		/*
		 * The private data can't be used here because the PCI device
		 * may be bound to another driver.
		 */
		int minor = 0;
		idr_for_each_entry(&pf_dev_idr, entry, minor)
			if (entry->pci == (struct pci_dev*)cache)
				break;
		break;
	}

	case PF_DEV_CACHE_FILP:
	{
		struct file *filp = (struct file*)cache;
		struct pf_dev_application *app = NULL;
		if (iminor(filp->f_inode) != DEFAULT_CDEV_BASEMINOR) {
			app = filp->private_data;
			entry = app ? app->pf_dev : NULL;
		}
		break;
	}

	case PF_DEV_CACHE_INODE:
	{
		struct inode *inode = (struct inode*)cache;
		struct drv_cdev_struct *cdev = NULL;
		if (iminor(inode) != DEFAULT_CDEV_BASEMINOR) {
			cdev = container_of(inode->i_cdev, struct drv_cdev_struct, cdev);
			entry = container_of(cdev, struct pf_dev_struct, cdev);
		}
		break;
	}

	case PF_DEV_CACHE_DEV:
	{
		struct device *dev = (struct device*)cache;
		entry = dev_get_drvdata(dev);
		break;
	}

	default:
		break;
	}

	/* As long as the device is enabled, there is the reference from the probe function. */
	if (entry && entry->enabled)
		get_device(&entry->cdev.device);
	else
		entry = NULL;

	mutex_unlock(&pf_dev_lock);
	return entry;
}

/*
 * Decrement the refcount of a pf_dev_struct.
 */
void put_pf_dev_entry(struct pf_dev_struct *pf_dev)
{
	if (pf_dev)
		put_device(&pf_dev->cdev.device);
}

/*
 * Register a process with the device of an open file.
 */
int add_pf_dev_app(struct pf_dev_application *app, struct task_struct *task)
{
	int ret = 0;
	struct pid *pid = NULL;

	if (!app || !task)
		return -EINVAL;

	pid = get_task_pid(task, PIDTYPE_TGID);

	if (!pid)
		return -EINVAL;

	mutex_lock(&app->pf_dev->app_lock);

	/* The remove callback has sent its signals or is about to do so. */
	if (!app->pf_dev->enabled) {
		put_pid(pid);
		ret = -ENODEV;
		goto done;
	}

	if (app->pid)
		put_pid(app->pid);
	else
		list_add(&app->list, &app->pf_dev->apps);

	app->pid = pid;  /* This keeps the reference from `get_task_pid`. */

done:
	mutex_unlock(&app->pf_dev->app_lock);
	return ret;
}

/**
 * drop_pf_dev_app() - Drop a registration with app_lock held.
 * @app: The open file.
 *
 * Return: None
 */
static void drop_pf_dev_app(struct pf_dev_application *app)
{
	if (!app->pid)
		return;

	list_del(&app->list);
	put_pid(app->pid);
	app->pid = NULL;
}

/*
 * Drop the registration of an open file.
 */
void delete_pf_dev_app(struct pf_dev_application *app)
{
	if (!app)
		return;

	mutex_lock(&app->pf_dev->app_lock);
	drop_pf_dev_app(app);
	mutex_unlock(&app->pf_dev->app_lock);
}

/*
 * Attempt to kill all user applications attached to a device.
 */
int kill_pf_dev_apps(struct pf_dev_struct *pf_dev, int sig)
{
	int ret = 0, r = 0;
	struct pf_dev_application *pos = NULL, *next = NULL, *other = NULL;
	LIST_HEAD(killed);

	if (!pf_dev)
		return -EINVAL;

	mutex_lock(&pf_dev->app_lock);

	list_for_each_entry_safe(pos, next, &pf_dev->apps, list) {
		bool signalled = false;

		/* The process may have registered through several files. */
		list_for_each_entry(other, &killed, list) {
			if (other->pid == pos->pid) {
				signalled = true;
				break;
			}
		}

		if (!signalled && (r = kill_pid(pos->pid, sig, 0))) {
			/* Could not send signal. */
			if (!ret)
				ret = r;
		} else {
			list_move(&pos->list, &killed);
		}
	}

	list_for_each_entry_safe(pos, next, &killed, list)
		drop_pf_dev_app(pos);

	mutex_unlock(&pf_dev->app_lock);
	return ret;
}

/**
 * create_map_str() - Create a device mapping string.
 * @map_str: Output parameter for the string - must be NULL
 * @map_str_sz: Output parameter for the string size - must be 0
 *
 * This function is used to allow the user to see what BDF numbers
 * correspond to which device files. For example, the string:
 *      2
 *      c1:00.0 1 3
 *      21:00.0 2 4
 * ...means that there are two devices attached to the driver;
 * the device c1:00.0 has a character device file at /dev/ami1 and a hwmon tree
 * at /sys/class/hwmon3; the device 21:00.0 has a character device file at
 * /dev/ami2 and a hwmon tree at /sys/class/hwmon4. If the PCI domain of a
 * device is not 0, its number comes first, as in 0001:c1:00.0.
 *
 * Return: 0 or negative error code
 */
static int create_map_str(char **map_str, int *map_str_sz)
{
	int ret = 0;
	int num_entries = 0;
	struct pci_dev *pci = NULL;
	struct pf_dev_struct *pf_dev = NULL;
	char temp[MAP_ENTRY_STR_LEN] = { 0 };
	char *map = NULL;
	int map_sz = 1;

	if (!map_str || !map_str_sz || (*map_str) || (*map_str_sz != 0))
		return -EINVAL;

	map_sz = 1;
	map = kzalloc(map_sz, GFP_KERNEL);

	if (!map) {
		ret = -ENOMEM;
		goto fail;
	}

	while ((pci = pci_get_device(PCIE_VENDOR_ID, PCIE_DEVICE_ID, pci)) != NULL) {
		pf_dev = get_pf_dev_entry(pci, PF_DEV_CACHE_PCI_DEV);

		/* Not our device, or it is being probed or removed. */
		if (!pf_dev)
			continue;

		snprintf(temp,
			sizeof(temp),
			"%s %d %d\n",
			pf_dev->bdf_str,
			MINOR(pf_dev->cdev.cdev_num),
			pf_dev->hwmon_id);
		put_pf_dev_entry(pf_dev);

		if (strconcat(&map, temp, &map_sz)) {
			pci_dev_put(pci);
			ret = -ENOMEM;
			goto fail;
		}
		num_entries++;
	}

	/* Add number of entries to top of map. */
	*map_str_sz = 1;
	*map_str = kzalloc(*map_str_sz, GFP_KERNEL);

	if (!(*map_str)) {
		ret = -ENOMEM;
		goto fail;
	}

	snprintf(temp, sizeof(temp), "%d\n", num_entries);
	if (strconcat(map_str, temp, map_str_sz)) {
		ret = -ENOMEM;
		goto fail;
	}
	if (strconcat(map_str, map, map_str_sz)) {
		ret = -ENOMEM;
		goto fail;
	}
	kfree(map);
	return SUCCESS;

fail:
	if (*map_str) {
		kfree(*map_str);
		*map_str = NULL;
		*map_str_sz = 0;
	}

	if (map)
		kfree(map);

	return ret;
}

/**
 * devices_show() - Sysfs read callback for 'devices' attribute.
 * @drv: Driver that this attribute belongs to.
 * @buf: Output character buffer.
 *
 * Return: Number of bytes written to output buffer.
 */
static ssize_t devices_show(struct device_driver *drv, char *buf)
{
	int ret = 0;
	char *map_str = NULL;
	int map_str_sz = 0;
	int n = 0;

	if (!drv || !buf)
		return 0;

	ret = create_map_str(&map_str, &map_str_sz);

	if (!ret && map_str) {
		n = snprintf(buf, PAGE_SIZE, "%s", map_str);
		if (n >= PAGE_SIZE)
			n = PAGE_SIZE - 1;
		kfree(map_str);
	}

	return n;
}
static DRIVER_ATTR_RO(devices);

/**
 * version_show() - Sysfs read callback for 'version' attribute.
 * @drv: Driver that this attribute belongs to.
 * @buf: Output character buffer.
 *
 * Return: Number of bytes written to output buffer.
 */
static ssize_t version_show(struct device_driver *drv, char *buf)
{
	if (!drv || !buf)
		return 0;

	/* Format is MAJOR.MINOR.PATCH +COMMITS *STATUS */
	return sprintf(
		buf,
		"%hhd.%hhd.%hhd +%hhd *%hhd\n",
		AMI_VER_MAJOR,
		AMI_VER_MINOR,
		AMI_VER_PATCH,
		0,
		0
	);
}
static DRIVER_ATTR_RO(version);

/**
 * ami_debug_enabled_store() - Sysfs write callback for 'ami_debug_enabled' attribute.
 * @drv: Driver that this attribute belongs to.
 * @buf: Input character buffer.
 * @count: Number of bytes in input buffer.
 *
 * Return: Number of bytes used from the buffer or negative error code.
 */
static ssize_t ami_debug_enabled_store(struct device_driver *drv, const char *buf, size_t count)
{
	int ret = 0;

	if (!drv || !buf)
		return 0;
	if (count > AMI_DEBUG_INPUT_LIMIT)
		return -EINVAL;

	ret = kstrtobool(buf, &ami_debug_enabled);
	if (ret)
		return ret;

	return count;
}

/**
 * ami_debug_enabled_show() - Sysfs read callback for 'ami_debug_enabled' attribute.
 * @drv: Driver that this attribute belongs to.
 * @buf: Output character buffer.
 *
 * Return: Number of bytes written to output buffer.
 */
static ssize_t ami_debug_enabled_show(struct device_driver *drv, char *buf)
{
	if (!drv || !buf)
		return 0;

	return sprintf(buf, "%hhd\n", ami_debug_enabled);
}
static DRIVER_ATTR_RW(ami_debug_enabled);

static int __init vmc_entry(void)
{
	int ret = 0;

	/* Init FAL for sGCQ */
	ret = gcq_init();
	if (ret != GCQ_ERRORS_NONE)
		goto fail;

	PR_DBG("Loading driver to the kernel");

	/* Register the device driver with the kernel */
	ret = register_driver_kernel();
	if (ret)
		goto fail;

	/* Register the device driver with the PCIE Core */
	ret = register_driver_pcie();
	if (ret)
		goto unreg_drv_krnl_pf0;

	/* Create 'devices' attribute */
	ret = driver_create_file(&pcie_driver_core.driver, &driver_attr_devices);
	if (ret)
		goto unreg_drv_pci;

	/* Create 'version' attribute */
	ret = driver_create_file(&pcie_driver_core.driver, &driver_attr_version);
	if (ret)
		goto remove_device_attr;

	/* Create 'ami_debug_enabled' attribute - the user may write to it at once. */
	ret = driver_create_file(&pcie_driver_core.driver, &driver_attr_ami_debug_enabled);
	if (ret)
		goto remove_version_attr;

	PR_INFO("Successfully loaded driver to the kernel");
	return SUCCESS;

remove_version_attr:
	driver_remove_file(&pcie_driver_core.driver, &driver_attr_version);

remove_device_attr:
	driver_remove_file(&pcie_driver_core.driver, &driver_attr_devices);

unreg_drv_pci:
	pci_unregister_driver(&pcie_driver_core);

unreg_drv_krnl_pf0:
	unregister_driver_kernel();

fail:
	PR_ERR("Failed to load driver to the kernel");
	return ret;
}

/* Module cleanup function
 * __exit will put this in separate section of elf file
 * to enable this code only at module removal time.
 * Note - Do not call this function from anywhere in the code
 */
static void __exit vmc_exit(void)
{
	PR_DBG("Removing driver from the kernel");
	PR_DBG("Unregister driver from PCIE Stack");

	/* Remove attributes */
	driver_remove_file(&pcie_driver_core.driver, &driver_attr_devices);
	driver_remove_file(&pcie_driver_core.driver, &driver_attr_version);
	driver_remove_file(&pcie_driver_core.driver, &driver_attr_ami_debug_enabled);

	/* Unregister driver */
	pci_unregister_driver(&pcie_driver_core);
	unregister_driver_kernel();

	PR_INFO("Successfully removed driver");
}

module_init(vmc_entry);
module_exit(vmc_exit);

MODULE_AUTHOR(MDL_AUTHOR);
MODULE_VERSION(MDL_VERSION);
MODULE_DESCRIPTION(MDL_DESCRIPTION);
MODULE_LICENSE(MDL_LICENSE);

//This should contain the minimum firmware version on versal device for this driver to communicate to Versal over PCIE
//MODULE_FIRMWARE(" ");
