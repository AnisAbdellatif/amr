// SPDX-License-Identifier: GPL-2.0-only
/*
 * ami_cdev.c - This file contains logic related to AMI character device files.
 *
 * Copyright (C) 2023 - 2026 Advanced Micro Devices, Inc. All rights reserved.
 */

#include <linux/pci.h>     /* pci_dev */
#include <linux/errno.h>   /* error codes */
#include <linux/kernel.h>  /* container_of */
#include <linux/slab.h>    /* kzalloc... */
#include <linux/string.h>  /* string funcs */
#include <linux/fs.h>      /* file_operations */
#include <linux/types.h>
#include <linux/hwmon.h>
#include <linux/eventfd.h>
#include <linux/version.h>
#include <linux/capability.h>

#include "ami.h"
#include "ami_hwmon.h"
#include "ami_top.h"
#include "ami_cdev.h"
#include "ami_pcie.h"
#include "ami_program.h"

#define READ_WRITE		(0666)

/*
 * Largest PDI image accepted for download. This is the size of the largest OSPI
 * flash supported by the AMC (see FLASH_DEVICE_SIZE_2G in the AMC OSPI driver
 * and HAL_OSPI_RPU_LENGTH in the V80 profile).
 */
#define PDI_MAX_SIZE		(0x10000000)  /* 256MB */

/* The AMC takes 8-bit offsets for both the EEPROM and a module page. */
#define EEPROM_SIZE		(256)
#define MODULE_PAGE_SIZE	(256)


static int dev_major = 0;  /* This will be overriden. */


/**
 * devnode() - Callback to return device permissions.
 * @dev: Pointer to device struct.
 * @mode: Pointer to store permission bits.
 *
 * Return: NULL.
 */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6,2,0)
static char *devnode(const struct device *dev, umode_t *mode)
#elif defined(RHEL_RELEASE_VERSION) && LINUX_VERSION_CODE >= KERNEL_VERSION(5, 14, 0)
    static char *devnode(const struct device *dev, umode_t *mode)
#else
static char *devnode(struct device *dev, umode_t *mode)
#endif
{
	if (mode)
		*mode = READ_WRITE;

	return NULL;
}

/*
 * Open a device file - this increments the pf_dev refcount.
 */
int dev_open(struct inode *inode, struct file *filp)
{
	struct pf_dev_application *app = NULL;

	if (!inode || !filp)
		return -EINVAL;

	app = kzalloc(sizeof(struct pf_dev_application), GFP_KERNEL);

	if (!app)
		return -ENOMEM;

	/* This already checks the minor number */
	app->pf_dev = get_pf_dev_entry((void*)inode, PF_DEV_CACHE_INODE);

	if (!app->pf_dev) {
		kfree(app);
		return -ENODEV;
	}

	filp->private_data = app;
	return 0;
}

/*
 * Close a device file - this drops the registration made through this file
 * and decrements the pf_dev refcount.
 */
int dev_close(struct inode *inode, struct file *filp)
{
	struct pf_dev_application *app = NULL;

	if (!inode || !filp)
		return -EINVAL;

	app = filp->private_data;

	if (app) {
		delete_pf_dev_app(app);
		put_pf_dev_entry(app->pf_dev);
		kfree(app);
	}

	return 0;
}

/**
 * ioctl_needs_admin() - Check if a command is restricted to administrators.
 * @cmd: IOCTL command.
 *
 * The device node is accessible to everyone, so any command which can modify
 * the card or access its registers must be restricted here. Commands are
 * restricted unless they are listed below.
 *
 * Return: true if the caller must have CAP_SYS_ADMIN.
 */
static bool ioctl_needs_admin(unsigned int cmd)
{
	switch (cmd) {
	case AMI_IOC_GET_SENSOR_VALUE:
	case AMI_IOC_GET_FPT_HDR:
	case AMI_IOC_GET_FPT_PARTITION:
	case AMI_IOC_READ_EEPROM:
	case AMI_IOC_READ_MODULE:
	case AMI_IOC_APP_SETUP:
		return false;

	default:
		return true;
	}
}

/**
 * ioctl_is_shared() - Check if an IOCTL command may run next to any other.
 * @cmd: IOCTL command.
 *
 * These commands must not wait for a flash, which takes minutes. They only use
 * data which has its own lock: `app_lock` or `sensor_lock`. The hwmon callbacks
 * read the sensors in the same way, and they never waited for a command. A sensor
 * request to the AMC does not use the shared memory of the other requests.
 *
 * Return: true if the command does not need `ioctl_lock`.
 */
static bool ioctl_is_shared(unsigned int cmd)
{
	switch (cmd) {
	case AMI_IOC_APP_SETUP:
	case AMI_IOC_GET_SENSOR_VALUE:
	case AMI_IOC_SET_SENSOR_REFRESH:
		return true;

	default:
		return false;
	}
}

/**
 * check_bar_data() - Check a BAR request before allocating a buffer for it.
 * @dev: PCI device struct.
 * @data: Request passed in from userspace.
 *
 * Return: 0 if the request is valid, negative error code otherwise.
 */
static int check_bar_data(struct pci_dev *dev, const struct ami_ioc_bar_data *data)
{
	uint64_t size = (uint64_t)data->num * sizeof(uint32_t);
	uint64_t bar_len = 0;

	/* The kernel does not support buffers larger than INT_MAX. */
	if ((size == 0) || (size > INT_MAX) || (data->addr == 0) ||
	    (data->bar_idx >= NUM_PCIE_BAR))
		return -EINVAL;

	bar_len = pci_resource_len(dev, data->bar_idx);

	if ((size > bar_len) || (data->offset > bar_len - size))
		return -EFAULT;  /* Bad address */

	return 0;
}

/*
 * This function will be called when we use IOCTL with command on the Device file
 */
long dev_unlocked_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
	int ret = 0;
	struct pf_dev_struct *pf_dev = NULL;
	struct pf_dev_application *app = NULL;
	/* eventfd is used for sending notifications to the user */
	struct eventfd_ctx *efd_ctx = NULL;
	uint32_t eeprom_req_data = 0;

	if (!filp)
		return -EINVAL;

	/*
	 * Extract the type and number bitfields, and don't decode
	 * wrong cmds: return ENOTTY (inappropriate ioctl). Pointer arguments
	 * are checked by copy_from_user() and copy_to_user().
	 */
	if (_IOC_TYPE(cmd) != AMI_IOC_MAGIC)
		return -ENOTTY;

	if (_IOC_NR(cmd) >= AMI_IOC_MAX)
		return -ENOTTY;

	/* Check permissions. */
	if (ioctl_needs_admin(cmd) && !capable(CAP_SYS_ADMIN))
		return -EPERM;

	app = filp->private_data;

	/* Check device data */
	if (!app) {
		PR_ERR("dev_unlocked_ioctl: unable to find card");
		return -ENODEV;
	}

	/* This is is already reference counted  */
	pf_dev = app->pf_dev;

	/* This order lets the device be removed while commands wait, see `ioctl_lock`. */
	if (!ioctl_is_shared(cmd) && mutex_lock_interruptible(&pf_dev->ioctl_lock))
		return -ERESTARTSYS;

	/* This only waits if the device is being removed. */
	ret = down_read_killable(&pf_dev->ioctl_sema);
	if (ret)
		goto unlock;

	/*
	 * Check device state. This must be done with the semaphore held because
	 * the state may change while we wait for another command to finish.
	 */
	if ((pf_dev->state == PF_DEV_STATE_INIT) ||
	    (pf_dev->state == PF_DEV_STATE_SHUTDOWN)) {
		ret = -EPERM;
		goto done;
	}

	switch (cmd) {
		/* READY, MISSING_INFO or COMPAT only */
		case AMI_IOC_DOWNLOAD_PDI:
		case AMI_IOC_DEVICE_BOOT:
			switch (pf_dev->state) {
				case PF_DEV_STATE_COMPAT:
				case PF_DEV_STATE_READY:
				case PF_DEV_STATE_MISSING_INFO:
					break;

				default:
					ret = -EPERM;
					goto done;
			}
			break;

		/* READY or MISSING_INFO only */
		case AMI_IOC_GET_SENSOR_VALUE:
		case AMI_IOC_COPY_PARTITION:
		case AMI_IOC_SET_SENSOR_REFRESH:
		case AMI_IOC_GET_FPT_HDR:
		case AMI_IOC_GET_FPT_PARTITION:
		case AMI_IOC_SET_FPT_PARTITION:
		case AMI_IOC_READ_EEPROM:
		case AMI_IOC_WRITE_EEPROM:
		case AMI_IOC_READ_MODULE:
		case AMI_IOC_WRITE_MODULE:
		case AMI_IOC_DEBUG_VERBOSITY:
			switch (pf_dev->state) {
				case PF_DEV_STATE_READY:
				case PF_DEV_STATE_MISSING_INFO:
					break;

				default:
					ret = -EPERM;
					goto done;
			}
			break;

		/* Any state except INIT and SHUTDOWN */
		default:
			break;
	}

	if (pf_dev->state == PF_DEV_STATE_COMPAT)
		PR_WARN("Performing IOCTL request in compatibility mode - "
			"you may experience issues!");

	/* Handle command */
	switch (cmd) {
	case AMI_IOC_SET_SENSOR_REFRESH:
	{
		/*
		 * This does the same thing as writing to the `update_interval`
		 * hwmon file.
		 */
		if (arg > U16_MAX) {
			ret = -EINVAL;
			goto done;
		}

		pf_dev->sensor_refresh = (uint16_t)arg;
		break;
	}

	case AMI_IOC_DOWNLOAD_PDI:
	{
		/*
		 * `arg` is a pointer to the `ami_ioc_data_payload` struct
		 * This struct contains the address of the actual data buffer.
		 */
		struct ami_ioc_data_payload data = { 0 };
		uint8_t *buf = NULL;

		/* Check PF - currently only PF0 supported for this command. */
		if (pf_dev->pcie_function_num != 0) {
			ret = -ENODEV;
			goto done;
		}

		/* Read data payload from user. */
		if (copy_from_user(&data, (struct ami_ioc_data_payload*)arg, sizeof(data))) {
			ret = -EFAULT; /* Bad address */
			goto done;
		}

		if ((data.size <= 0) || (data.size > PDI_MAX_SIZE) || (data.addr == 0) ||
		    (data.boot_device > MAX_DEVICE)) {
			ret = -EINVAL;
			goto done;
		}

		if (!pf_dev->base->has_live_pdi &&
		    ((data.partition == PDI_PROGRAM_MAGIC) ||
		     (data.partition == PDI_APU_PROGRAM_MAGIC) ||
		     (data.partition == PDI_RPU_PROGRAM_MAGIC))) {
			ret = -EOPNOTSUPP;
			goto done;
		}

		if (data.efd >= 0) {
			efd_ctx = eventfd_ctx_fdget(data.efd);

			if (IS_ERR(efd_ctx)) {
				ret = PTR_ERR(efd_ctx);
				efd_ctx = NULL;
				goto done;
			}
		}

		/*
		 * Using kvzalloc because the PDI buffer will be too large
		 * for kzalloc (around 4-6MB)
		 */
		buf = kvzalloc(data.size, GFP_KERNEL);

		if (!buf) {
			ret = -ENOMEM;
			goto done;
		}

		/* Read actual data buffer. `addr` is a pointer to uint8_t */
		if (!copy_from_user(buf, (uint8_t*)data.addr, data.size)) {
			if (data.partition == AMI_IOC_FPT_UPDATE_MAGIC)
				ret = update_fpt(
					pf_dev,
					buf,
					data.size,
					data.boot_device,
					data.pdi_md5,
					data.pdi_size,
					efd_ctx
				);
			else
				ret = download_pdi(
					pf_dev->amc_ctrl_ctxt,
					buf,
					data.size,
					data.boot_device,
					data.partition,
					data.pdi_md5,
					data.pdi_size,
					efd_ctx
				);
		} else {
			ret = -EFAULT;
		}

		kvfree(buf);
		break;
	}

	case AMI_IOC_DEVICE_BOOT:
	{
		/*
		 * `arg` is a pointer to the `ami_ioc_data_payload` struct.
		 * Only the `partition` field should be populated.
		 */
		struct ami_ioc_data_payload data = { 0 };

		/* Check PF - currently only PF0 supported for this command. */
		if (pf_dev->pcie_function_num != 0) {
			ret = -ENODEV;
			goto done;
		}

		/* Read data payload from user. */
		if (copy_from_user(&data, (struct ami_ioc_data_payload*)arg, sizeof(data))) {
			ret = -EFAULT; /* Bad address */
			goto done;
		}

		if (data.partition > MAX_PARTITION) {
			ret = -EINVAL;
			goto done;
		}

		ret = device_boot(pf_dev, data.partition);

		break;
	}

	case AMI_IOC_COPY_PARTITION:
	{
		/*
		 * `arg` is a pointer to the `ami_ioc_data_payload` struct.
		 * Only the `partition` field should be populated.
		 */
		struct ami_ioc_data_payload data = { 0 };

		/* Check PF - currently only PF0 supported for this command. */
		if (pf_dev->pcie_function_num != 0) {
			ret = -ENODEV;
			goto done;
		}

		/* Read data payload from user. */
		if (copy_from_user(&data, (struct ami_ioc_data_payload*)arg, sizeof(data))) {
			ret = -EFAULT; /* Bad address */
			goto done;
		}

		ret = copy_partition(
			pf_dev,
			data.src_device,
			data.src_part,
			data.dest_device,
			data.dest_part
		);
		break;
	}

	case AMI_IOC_READ_BAR:
	{
		/*
		 * `arg` is a pointer to the `ami_ioc_bar_data` struct.
		 */
		uint32_t *buf = NULL;
		struct ami_ioc_bar_data data = { 0 };

		/* Read data payload. */
		if (copy_from_user(&data, (struct ami_ioc_bar_data*)arg, sizeof(data))) {
			ret = -EFAULT;
			goto done;
		}

		ret = check_bar_data(pf_dev->pci, &data);
		if (ret)
			goto done;

		/* Allocate memory for response buffer. */
		buf = kvzalloc(data.num * sizeof(uint32_t), GFP_KERNEL);

		if (!buf) {
			ret = -ENOMEM;
			goto done;
		}

		/* We will write the response to the userspace address. */
		ret = read_pcie_bar(pf_dev->pci, data.bar_idx,
			data.offset, data.num, buf);

		if (!ret && copy_to_user((uint32_t*)data.addr, buf,
				data.num * sizeof(uint32_t)))
			ret = -EFAULT;

		kvfree(buf);
		break;
	}

	case AMI_IOC_WRITE_BAR:
	{
		/*
		 * `arg` is a pointer to the `ami_ioc_bar_data` struct.
		 */
		uint32_t *buf = NULL;
		struct ami_ioc_bar_data data = { 0 };

		/* Read data payload. */
		if (copy_from_user(&data, (struct ami_ioc_bar_data*)arg, sizeof(data))) {
			ret = -EFAULT;
			goto done;
		}

		ret = check_bar_data(pf_dev->pci, &data);
		if (ret)
			goto done;

		/* Allocate memory for payload buffer. */
		buf = kvzalloc(data.num * sizeof(uint32_t), GFP_KERNEL);

		if (!buf) {
			ret = -ENOMEM;
			goto done;
		}

		/* Copy payload data. */
		if (!copy_from_user(buf, (uint32_t*)data.addr, data.num * sizeof(uint32_t)))
			ret = write_pcie_bar(pf_dev->pci, data.bar_idx,
				data.offset, data.num, buf);
		else
			ret = -EFAULT;

		kvfree(buf);
		break;
	}

	case AMI_IOC_GET_SENSOR_VALUE:
	{
		/* `arg` is a pointer to `struct ami_ioc_sensor_value` */
		struct ami_ioc_sensor_value data = { 0 };
		enum hwmon_sensor_types hwmon_type = 0;
		uint32_t hwmon_attr = 0;

		if (copy_from_user(&data, (struct ami_ioc_sensor_value*)arg, sizeof(data))) {
			ret = -EFAULT;
			goto done;
		}

		/* Currently, only the instant sensor value is supported with this API. */
		switch (data.sensor_type) {
			case IOC_SENSOR_TYPE_TEMP:
				hwmon_type = hwmon_temp;
				hwmon_attr = hwmon_temp_input;
				break;

			case IOC_SENSOR_TYPE_POWER:
				hwmon_type = hwmon_power;
				hwmon_attr = hwmon_power_input;
				break;

			case IOC_SENSOR_TYPE_CURRENT:
				hwmon_type = hwmon_curr;
				hwmon_attr = hwmon_curr_input;
				break;

			case IOC_SENSOR_TYPE_VOLTAGE:
				hwmon_type = hwmon_in;
				hwmon_attr = hwmon_in_input;
				break;

			default:
				ret = -EINVAL;
				break;
		}

		if (ret)
			goto done;

		ret = read_sensor_val(
			pf_dev,
			hwmon_type,
			hwmon_attr,
			data.hwmon_channel,
			&data.val,
			data.status,
			&data.fresh
		);

		if (!ret && copy_to_user((struct ami_ioc_sensor_value*)arg,
				&data, sizeof(data)))
			ret = -EFAULT;

		break;
	}

	case AMI_IOC_GET_FPT_HDR:
	{
		/* `arg` is a pointer to `struct ami_ioc_fpt_hdr_value` */
		struct ami_ioc_fpt_hdr_value data = { 0 };
		struct fpt_header hdr = { 0 };

		/* Read data payload from user. */
		if (copy_from_user(&data, (struct ami_ioc_fpt_hdr_value*)arg, sizeof(data))) {
			ret = -EFAULT;
			goto done;
		}

		ret = read_fpt_hdr(pf_dev, data.boot_device, &hdr);
		if (!ret) {
				data.version = hdr.version;
				data.hdr_size = hdr.header_size;
				data.entry_size = hdr.entry_size;
				data.num_entries = hdr.num_entries;
				if (copy_to_user((struct ami_ioc_fpt_hdr_value*)arg,
						&data, sizeof(data)))
					ret = -EFAULT;
		}
		break;
	}

	case AMI_IOC_GET_FPT_PARTITION:
	{
		/* `arg` is a pointer to `struct ami_ioc_fpt_partition_value` */
		struct ami_ioc_fpt_partition_value data = { 0 };
		struct fpt_partition partition = { 0 };

		if (copy_from_user(&data, (struct ami_ioc_fpt_partition_value*)arg, sizeof(data))) {
			ret = -EFAULT;
			goto done;
		}

		if (data.boot_device > MAX_DEVICE) {
			ret = -EINVAL;
			goto done;
		}

		/* Must update FPT SDR */
		ret = update_sdr(pf_dev, SDR_TYPE_FPT);

		if (ret) {
			AMI_ERR(
				pf_dev->amc_ctrl_ctxt,
				"Could not update FPT SDR"
			);
			goto done;
		}

		AMI_WARN(
			pf_dev->amc_ctrl_ctxt,
			"Updated FPT SDR"
		);

		ret = read_fpt_partition(
			pf_dev,
			data.boot_device,
			data.partition,
			&partition
		);

		if (!ret) {
			data.type = partition.type;
			data.base_addr = partition.base_addr;
			data.size = partition.size;
			memcpy(&data.pdi_md5, &partition.pdi_md5, sizeof(data.pdi_md5));
			data.pdi_size = partition.pdi_size;
			data.flags = partition.flags;
			if (copy_to_user((struct ami_ioc_fpt_partition_value*)arg,
					&data, sizeof(data)))
				ret = -EFAULT;
		}
		break;
	}

	case AMI_IOC_SET_FPT_PARTITION:
	{
		/* `arg` is a pointer to `struct ami_ioc_fpt_partition_value` */
		struct ami_ioc_fpt_partition_value data = { 0 };

		if (!pf_dev->base->has_set_fpt) {
			ret = -EOPNOTSUPP;
			goto done;
		}

		if (copy_from_user(&data, (struct ami_ioc_fpt_partition_value*)arg, sizeof(data))) {
			ret = -EFAULT;
			goto done;
		}

		if ((data.boot_device > MAX_DEVICE) || (data.partition > MAX_PARTITION)) {
			ret = -EINVAL;
			goto done;
		}

		AMI_DBG(pf_dev->amc_ctrl_ctxt, "Set FPT partition 0x%X boot_device 0x%X type 0x%08X, base_addr 0x%08X, size 0x%08X flags 0x%08X",
			data.partition, data.boot_device, data.type, data.base_addr, data.size, data.flags);

		ret = submit_gcq_command(pf_dev->amc_ctrl_ctxt,
				GCQ_SUBMIT_CMD_SET_FPT_PARTITION, 0, (uint8_t*)&data, sizeof(data));
		if (ret)
			AMI_ERR(pf_dev->amc_ctrl_ctxt, "Failed to set FPT partition %d flags 0x%08X", data.partition, data.flags);
		break;
	}

	case AMI_IOC_READ_EEPROM:
	{
		struct ami_ioc_eeprom_payload data = { 0 };
		uint8_t *buf = NULL;

		/* Read data payload. */
		if (copy_from_user(&data, (struct ami_ioc_eeprom_payload*)arg, sizeof(data))) {
				ret = -EFAULT;
				goto done;
		}

		if ((data.len <= 0) || (data.addr == 0) ||
		    (data.offset + data.len > EEPROM_SIZE)) {
			ret = -EINVAL;
			goto done;
		}

		/* Allocate memory for response buffer. */
		buf = kvzalloc(data.len, GFP_KERNEL);

		if (!buf) {
			ret = -ENOMEM;
			goto done;
		}

		AMI_VDBG(
			pf_dev->amc_ctrl_ctxt,
			"Attempting to read EEPROM at offset:%d len:%d",
			data.offset, data.len
			);

		eeprom_req_data = EEPROM_SET_TYPE(AMC_PROXY_CMD_RW_REQUEST_READ);
		eeprom_req_data |= EEPROM_SET_OFFSET(data.offset);
		ret = submit_gcq_command(pf_dev->amc_ctrl_ctxt, GCQ_SUBMIT_CMD_EEPROM_READ_WRITE, eeprom_req_data, buf,
								data.len);

		if (!ret && copy_to_user((uint8_t*)data.addr, buf,
				data.len * sizeof(uint8_t)))
			ret = -EFAULT;
		kvfree(buf);
		break;
	}

	case AMI_IOC_WRITE_EEPROM:
	{
		struct ami_ioc_eeprom_payload data = { 0 };
		uint8_t *buf = NULL;

		/* Read data payload. */
		if (copy_from_user(&data, (struct ami_ioc_eeprom_payload*)arg, sizeof(data))) {
			ret = -EFAULT;
			goto done;
		}

		if ((data.len <= 0) || (data.addr == 0) ||
		    (data.offset + data.len > EEPROM_SIZE)) {
			ret = -EINVAL;
			goto done;
		}

		/* Allocate memory for payload buffer. */
		buf = kvzalloc(data.len, GFP_KERNEL);

		if (!buf) {
			ret = -ENOMEM;
			goto done;
		}

		/* Copy payload data. */
		if (!copy_from_user(buf, (uint8_t*)data.addr, data.len * sizeof(uint8_t))) {
			eeprom_req_data = EEPROM_SET_TYPE(AMC_PROXY_CMD_RW_REQUEST_WRITE);
			eeprom_req_data |= EEPROM_SET_OFFSET(data.offset);
			ret = submit_gcq_command(pf_dev->amc_ctrl_ctxt,
					GCQ_SUBMIT_CMD_EEPROM_READ_WRITE, eeprom_req_data, buf,data.len);
			if (ret)
				AMI_ERR(pf_dev->amc_ctrl_ctxt, "Failed to write EEPROM");

		}
		else {
			ret = -EFAULT;
		}
		kvfree(buf);
		break;
	}

	case AMI_IOC_APP_SETUP:
		switch ((enum ami_ioc_app_setup)arg) {
			case IOC_APP_SETUP_REGISTER:
				ret = add_pf_dev_app(app, get_current());
				break;

			case IOC_APP_SETUP_DEREGISTER:
				delete_pf_dev_app(app);
				break;

			default:
				ret = -EINVAL;
				break;
		}
		break;

	case AMI_IOC_READ_MODULE:
	{
		struct ami_ioc_module_payload data = { 0 };
		uint8_t *buf = NULL;

		/* Read data payload. */
		if (copy_from_user(&data, (struct ami_ioc_module_payload*)arg, sizeof(data))) {
			ret = -EFAULT;
			goto done;
		}

		if ((data.len <= 0) || (data.addr == 0) ||
		    (data.offset + data.len > MODULE_PAGE_SIZE)) {
			ret = -EINVAL;
			goto done;
		}

		/* Allocate memory for response buffer. */
		buf = kvzalloc(data.len, GFP_KERNEL);

		if (!buf) {
			ret = -ENOMEM;
			goto done;
		}

		AMI_VDBG(
			pf_dev->amc_ctrl_ctxt,
			"Attempting to read module %d at offset 0x%02x and page %d",
			data.device_id, data.offset, data.page
		);

		ret = submit_gcq_command(
			pf_dev->amc_ctrl_ctxt,
			GCQ_SUBMIT_CMD_MODULE_READ_WRITE,
			MK_MODULE_RW_FLAGS(AMC_PROXY_CMD_RW_REQUEST_READ, data.device_id, data.page, data.offset),
			buf,
			data.len
		);

		if (!ret && copy_to_user((uint8_t*)data.addr, buf,
				data.len * sizeof(uint8_t)))
			ret = -EFAULT;
		kvfree(buf);
		break;
	}

	case AMI_IOC_WRITE_MODULE:
	{
		struct ami_ioc_module_payload data = { 0 };
		uint8_t *buf = NULL;

		/* Read data payload. */
		if (copy_from_user(&data, (struct ami_ioc_module_payload*)arg, sizeof(data))) {
			ret = -EFAULT;
			goto done;
		}

		if ((data.len <= 0) || (data.addr == 0) ||
		    (data.offset + data.len > MODULE_PAGE_SIZE)) {
			ret = -EINVAL;
			goto done;
		}

		/* Allocate memory for payload buffer. */
		buf = kvzalloc(data.len, GFP_KERNEL);

		if (!buf) {
			ret = -ENOMEM;
			goto done;
		}

		/* Copy payload data. */
		if (!copy_from_user(buf, (uint8_t*)data.addr, data.len * sizeof(uint8_t))) {
			AMI_VDBG(pf_dev->amc_ctrl_ctxt,
				"Attempting to write module %d at offset 0x%02x and page %d",
				data.device_id, data.offset, data.page);

			ret = submit_gcq_command(
				pf_dev->amc_ctrl_ctxt,
				GCQ_SUBMIT_CMD_MODULE_READ_WRITE,
				MK_MODULE_RW_FLAGS(AMC_PROXY_CMD_RW_REQUEST_WRITE, data.device_id, data.page, data.offset),
				buf,
				data.len
				);

		}
		else
			ret = -EFAULT;

		kvfree(buf);
		break;
	}

	case AMI_IOC_DEBUG_VERBOSITY:
		if (arg > U8_MAX) {
			ret = -EINVAL;
			goto done;
		}

		ret = submit_gcq_command(
			pf_dev->amc_ctrl_ctxt,
			GCQ_SUBMIT_CMD_DEBUG_VERBOSITY,
			(uint8_t)arg,
			NULL,
			0
		);
		break;

	default:
		PR_ERR("Unknown command, do nothing");
		ret = -ENOTTY;
		break;
	}

done:
	if (efd_ctx)
		eventfd_ctx_put(efd_ctx);

	up_read(&pf_dev->ioctl_sema);

unlock:
	if (!ioctl_is_shared(cmd))
		mutex_unlock(&pf_dev->ioctl_lock);

	return ret;
}

/*
 * Create a character device.
 */
int create_cdev(unsigned baseminor, struct drv_cdev_struct *drv_cdev,
	const struct file_operations *fops)
{
	int ret = 0;
	bool cls_created = false;

	if (!drv_cdev || !fops) {
		return -EINVAL;
	}

	/* Allocate chrdev region */
	drv_cdev->count = DEFAULT_CDEV_COUNT;
	if (dev_major) {
		drv_cdev->cdev_num = MKDEV(dev_major, baseminor);
		ret = register_chrdev_region(drv_cdev->cdev_num,
			DEFAULT_CDEV_COUNT,
			(const char*)DEFAULT_DEVICE_NAME);
	} else {
		/* This is the first device. */
		ret = alloc_chrdev_region(&(drv_cdev->cdev_num),
			baseminor,
			DEFAULT_CDEV_COUNT,
			(const char*)DEFAULT_DEVICE_NAME);
		dev_major = MAJOR(drv_cdev->cdev_num);
	}

	if (ret)
		goto fail;

	/* If first device, create class. */
	strscpy(drv_cdev->drv_cls_str, DEFAULT_CLS_NAME, sizeof(drv_cdev->drv_cls_str));

	if (!drv_cdev->dev_class) {
		cls_created = true;
		#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 4, 0)
			drv_cdev->dev_class = class_create(drv_cdev->drv_cls_str);
		#elif defined(RHEL_RELEASE_VERSION) && LINUX_VERSION_CODE >= KERNEL_VERSION(5, 14, 0)
			drv_cdev->dev_class = class_create(drv_cdev->drv_cls_str);
		#else
			drv_cdev->dev_class = class_create(THIS_MODULE, drv_cdev->drv_cls_str);
		#endif
		if (IS_ERR(drv_cdev->dev_class)) {
			ret = PTR_ERR(drv_cdev->dev_class);
			PR_ERR("Failed to create class %s. ret : %d",
				drv_cdev->drv_cls_str, ret);
			goto unreg_cdev_reg;
		}
		drv_cdev->dev_class->devnode = devnode;
	}

	/* Initialize the cdev structure */
	cdev_init(&(drv_cdev->cdev), fops);
	drv_cdev->cdev.owner = THIS_MODULE;
	drv_cdev->cdev.ops = fops;

	/*
	 * Register the cdev to the kernel and create the device after that, so
	 * the device file can be opened as soon as it exists. This also makes the
	 * device the parent of the cdev, so it is not freed before the cdev.
	 */
	drv_cdev->device.class = drv_cdev->dev_class;
	drv_cdev->device.devt = drv_cdev->cdev_num;

	ret = cdev_device_add(&drv_cdev->cdev, &drv_cdev->device);
	if (ret) {
		PR_ERR("Failed to create device %s. ret : %d", dev_name(&drv_cdev->device), ret);
		goto del_class;
	}

	return SUCCESS;

del_class:
	if (cls_created)
		class_destroy(drv_cdev->dev_class);

unreg_cdev_reg:
	unregister_chrdev_region(drv_cdev->cdev_num, DEFAULT_CDEV_COUNT);

fail:
	drv_cdev->count = 0;
	return ret;
}
