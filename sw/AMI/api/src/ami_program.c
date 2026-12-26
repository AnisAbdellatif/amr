// SPDX-License-Identifier: GPL-2.0-only
/*
 * ami_program.c - This file contains the implementation of device programming logic.
 *
 * Copyright (c) 2023 - 2026 Advanced Micro Devices, Inc. All rights reserved.
 */

/* Standard includes */
#include <sys/ioctl.h>
#include <fcntl.h>
#include <unistd.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#include <string.h>

/* Public API includes */
#include "ami_program.h"

/* Private API includes */
#include "ami_ioctl.h"
#include "ami_internal.h"
#include "ami_device_internal.h"
#include "md5.h"

/*****************************************************************************/
/* Defines                                                                   */
/*****************************************************************************/

/* Bytes per progress event: the driver's PDI chunk size for each kind of card */
#define PDI_EVENT_BYTES_AMR	(6144 * 1024)
#define PDI_EVENT_BYTES_AVED	(1024 * 1024)

/* How long the AMC of an AVED card may need to finish after the last write */
#define FLASH_SETTLE_MS		(10000)

/*****************************************************************************/
/* Private functions                                                         */
/*****************************************************************************/

/**
 * read_file() - Read an entire file into a byte buffer.
 * @fname: Full path to file.
 * @buf: Pointer to byte buffer.
 * @size: Pointer to variable which will hold buffer size.
 *
 * Note that the caller is responsible for freeing the memory allocated
 * by this function.
 *
 * Return: AMI_STATUS_OK or AMI_STATUS_ERROR.
 */
static int read_file(const char *fname, uint8_t **buf, uint32_t *size)
{
	FILE *fp = NULL;
	long offset = 0;
	size_t len = 0;
	int ret = AMI_STATUS_ERROR;
	uint8_t *buffer = NULL;

	if (!fname || !buf || !size)
		return AMI_API_ERROR(AMI_ERROR_EINVAL);

	fp = fopen(fname, "rb");

	if (fp == NULL)
		return AMI_API_ERROR(AMI_ERROR_EBADF);

	/* Go to end of file. */
	if (fseek(fp, 0L, SEEK_END) != AMI_LINUX_STATUS_OK) {
		ret = AMI_API_ERROR(AMI_ERROR_EIO);
		goto close;
	}

	/* `size` and the driver's payload have 32 bits, do not flash a cut file */
	offset = ftell(fp);
	if ((offset < 0) || ((uint64_t)offset > UINT32_MAX)) {
		ret = AMI_API_ERROR(AMI_ERROR_EIO);
		goto close;
	}

	buffer = (uint8_t*)malloc(sizeof(uint8_t) * (offset + 1));

	if (!buffer) {
		ret = AMI_API_ERROR(AMI_ERROR_ENOMEM);
		goto close;
	}

	/* Go back to the start of the file. */
	if (fseek(fp, 0L, SEEK_SET) != AMI_LINUX_STATUS_OK) {
		ret = AMI_API_ERROR(AMI_ERROR_EIO);
		goto del_buf;
	}

	len = fread(buffer, sizeof(uint8_t), offset, fp);

	if (ferror(fp) == AMI_LINUX_STATUS_OK) {
		*size = (uint32_t)len;
		*buf = buffer;
		ret = AMI_STATUS_OK;
	} else {
		ret = AMI_API_ERROR(AMI_ERROR_EIO);
		free(buffer);
	}
	fclose(fp);
	return ret;

del_buf:
	free(buffer);

close:
	fclose(fp);
	return ret;
}

/**
 * unlock_flash() - Release the lock after writing the flash.
 * @dev: Device handle.
 * @ret: Result of the write.
 *
 * A reset right after the last write has left an AVED card without an image it
 * could boot. So keep the lock until the AMC is done, whatever signal comes.
 */
static void unlock_flash(ami_device *dev, int ret)
{
	sigset_t old;

	ami_block_signals(&old);

	if ((ret == AMI_STATUS_OK) && (dev->base == AMI_BASE_AVED))
		ami_msleep(FLASH_SETTLE_MS);

	ami_pci_unlock();
	pthread_sigmask(SIG_SETMASK, &old, NULL);
}

/**
 * do_image_download() - Perform an image download operation.
 * @dev: Device handle.
 * @path: Path to image file.
 * @boot_device: Target boot device.
 * @partition: Partition number to program.
 * @progress_handler: Progress handler callback (optional).
 *
 * Return: AMI_STATUS_OK or AMI_STATUS_ERROR
 */
static int do_image_download(ami_device *dev, const char *path, uint8_t boot_device, uint32_t partition,
	ami_event_handler progress_handler)
{
	uint8_t *img_data = NULL;
	uint32_t img_size = 0;
	int ret = AMI_STATUS_ERROR;
	struct ami_ioc_data_payload payload = { 0 };

	/* For progress tracking */
	struct ami_event_data evt_data = { 0 };
	struct ami_pdi_progress progress = { 0 };

	if (!dev || !path)
		return AMI_API_ERROR(AMI_ERROR_EINVAL);

	if ((dev->base == AMI_BASE_AVED) &&
	    ((partition == AMI_IOC_PDI_PROGRAM_MAGIC) ||
	     (partition == AMI_IOC_PDI_APU_PROGRAM_MAGIC) ||
	     (partition == AMI_IOC_PDI_RPU_PROGRAM_MAGIC)))
		return AMI_API_ERROR_M(
			AMI_ERROR_ENOTSUP,
			"AVED cards cannot program a PDI without flashing it"
		);

	if (ami_open_cdev(dev) != AMI_STATUS_OK)
		return AMI_STATUS_ERROR;  /* last error is set by ami_open_cdev */

	/* No reset of any card while this one is written */
	if (ami_pci_lock(false) != AMI_STATUS_OK)
		return AMI_STATUS_ERROR;

	if (read_file(path, &img_data, &img_size) == AMI_STATUS_OK) {
		/* an AVED card has no use for it, the driver drops it */
		if (dev->base != AMI_BASE_AVED)
			calculate_md5(img_data, img_size, payload.pdi_md5);

		payload.size = img_size;
		payload.addr = (unsigned long)(&img_data[0]);
		payload.pdi_size = img_size;
		payload.cap_override = dev->cap_override;
		payload.boot_device = boot_device;
		payload.partition = partition;
		payload.efd = AMI_INVALID_FD;

		if (progress_handler) {
			progress.bytes_to_write = img_size;
			evt_data.chunk_bytes = (dev->base == AMI_BASE_AVED) ?
				PDI_EVENT_BYTES_AVED : PDI_EVENT_BYTES_AMR;

			if (ami_watch_driver_events(&evt_data, progress_handler, (void*)&progress) == AMI_STATUS_OK)
				payload.efd = evt_data.efd;
		}

		errno = 0;
		if (ioctl(dev->cdev, AMI_IOC_DOWNLOAD_PDI, &payload) == AMI_LINUX_STATUS_ERROR)
			ret = AMI_API_ERROR_M(
				AMI_ERROR_EIO,
				"errno %d (%s)",
				errno,
				strerror(errno)
			);
		else
			ret = AMI_STATUS_OK;

		free(img_data);  /* allocated by `read_file` */

		if (progress_handler && (evt_data.efd != AMI_INVALID_FD))
			ami_stop_watching_events(&evt_data);
	}

	unlock_flash(dev, ret);

	return ret;
}

/**
 * find_ready() - Get a handle for a card that was reset.
 * @dev: Pointer to device handle.
 * @addr: PCI address of the device.
 *
 * Finding the cdev is not sufficient: the kernel driver's probe() binds
 * successfully even when the AMC/GCQ bring-up inside it fails (e.g. because of
 * a transient PCIe re-enumeration race when multiple cards are hot-plugged
 * concurrently), leaving the device in PF_DEV_STATE_NO_AMC while still
 * "present" on the bus. So check the driver-reported state too.
 *
 * Return: AMI_STATUS_OK if the device is READY.
 */
static int find_ready(ami_device **dev, const struct ami_pci_addr *addr)
{
	if (ami_dev_check_state(addr, true) != AMI_STATUS_OK)
		return AMI_STATUS_ERROR;

	return ami_dev_find_addr(dev, addr);
}

/*****************************************************************************/
/* Public API function definitions                                           */
/*****************************************************************************/

/*
 * Program a pdi bitstream onto a device.
 */
int ami_prog_download_pdi(ami_device *dev, const char *path, uint8_t boot_device,
	uint32_t partition, ami_event_handler progress_handler)
{
	if (!dev || !path || (partition == AMI_IOC_FPT_UPDATE_MAGIC))
		return AMI_API_ERROR(AMI_ERROR_EINVAL);

	return do_image_download(
		dev,
		path,
		boot_device,
		partition,
		progress_handler
	);
}

/*
 * Update the device FPT.
 */
int ami_prog_update_fpt(ami_device *dev, const char *path, uint8_t boot_device,
	ami_event_handler progress_handler)
{
	if (!dev || !path)
		return AMI_API_ERROR(AMI_ERROR_EINVAL);

	return do_image_download(
		dev,
		path,
		boot_device,
		AMI_IOC_FPT_UPDATE_MAGIC,
		progress_handler
	);
}

/*
 * Set the device boot partition, with the lock held.
 *
 * On an AVED card the ioctl only selects the partition and a hot reset loads it.
 *
 * On an AMR card, FW triggers a full system POR via XilPM after selecting the
 * partition. The POR brings down the PCIe link, so every PF on the slot must
 * be removed from the PCI tree before the link goes down.  Sequence:
 *   1. Issue the ioctl (tells FW to select partition + trigger POR)
 *   2. Release our device handle (closes cdev fd)
 *   3. Remove all PFs from the PCI tree via sysfs
 *   4. Wait for POR to complete
 *   5. Rescan the PCI bus
 *   6. Re-acquire the device handle
 */
#define POR_RESCAN_DELAY_MS	(15000)
#define POR_POST_RESCAN_MS	(5000)

/*
 * The AMC firmware/PCIe link may occasionally need more time to come back up
 * than the fixed delays above allow for. Rather than giving up after a single
 * rescan attempt, retry the rescan + re-acquire cycle a bounded number of
 * times before reporting failure.
 */
#define POR_REACQUIRE_RETRY_COUNT	(5)
#define POR_REACQUIRE_RETRY_DELAY_MS	(2000)

static int device_boot(struct ami_device **dev, uint32_t partition)
{
	int ret = AMI_STATUS_OK;
	struct ami_ioc_data_payload payload = { 0 };
	struct ami_error_state err = { 0 };
	struct ami_pci_addr addr = { 0 };
	struct ami_pci_addr funcs[AMI_PCI_FUNCS_MAX] = { 0 };
	int n_funcs = 0;
	int attempt = 0;

	if (ami_open_cdev(*dev) != AMI_STATUS_OK)
		return AMI_STATUS_ERROR;

	/* before the POR, while an error can still stop it */
	addr = ami_dev_get_addr(*dev);
	if (ami_pci_find_card(&addr, funcs, &n_funcs) != AMI_STATUS_OK)
		return AMI_STATUS_ERROR;

	if (ami_pci_keep_port_awake(&addr) != AMI_STATUS_OK)
		return AMI_STATUS_ERROR;

	payload.partition = partition;

	errno = 0;
	if (ioctl((*dev)->cdev, AMI_IOC_DEVICE_BOOT, &payload) == AMI_LINUX_STATUS_ERROR)
		return AMI_API_ERROR_M(
			AMI_ERROR_EIO,
			"errno %d (%s)",
			errno,
			strerror(errno)
		);

	/* No POR on an AVED card, the hot reset loads the selected partition */
	if ((*dev)->base == AMI_BASE_AVED)
		return ami_dev_hot_reset(dev);

	/* Ioctl succeeded - POR is imminent. Release our device handle. */
	ami_dev_delete(dev);

	/*
	 * Rescan the PCI bus so the host re-enumerates the device, then try to
	 * re-acquire the device handle. If the device isn't READY yet
	 * (link/firmware not fully up), retry rather than giving up after a
	 * single fixed-length wait.
	 */
	for (attempt = 0; attempt < POR_REACQUIRE_RETRY_COUNT; attempt++) {
		int removed = AMI_STATUS_OK;
		int step = AMI_STATUS_ERROR;

		/*
		 * Remove every PF on the slot: the first time so that no driver is
		 * still bound when the PCIe link drops, later because a rescan
		 * leaves a device alone that is there but not working.
		 */
		for (int i = 0; i < n_funcs; i++) {
			if (!ami_pci_present(&funcs[i]))
				continue;

			step = ami_pci_remove(&funcs[i]);
			ret = ami_keep_first(ret, step, &err);

			if (step != AMI_STATUS_OK)
				removed = step;
		}

		if (attempt == 0)
			ami_msleep(POR_RESCAN_DELAY_MS);

		step = ami_pci_rescan();
		ret = ami_keep_first(ret, step, &err);

		if (step != AMI_STATUS_OK)
			break;

		/* the other functions may differ, this can be another image */
		step = find_ready(dev, &addr);

		if (step != AMI_STATUS_OK) {
			ami_msleep(POR_POST_RESCAN_MS);
			step = find_ready(dev, &addr);
		}

		if ((step == AMI_STATUS_OK) && (removed == AMI_STATUS_OK))
			return AMI_STATUS_OK;

		ret = ami_keep_first(ret, step, &err);
		ami_dev_delete(dev);

		if (attempt < (POR_REACQUIRE_RETRY_COUNT - 1))
			ami_msleep(POR_REACQUIRE_RETRY_DELAY_MS);
	}

	ami_restore_error(&err);
	return ret;
}

/*
 * Set the device boot partition.
 */
int ami_prog_device_boot(struct ami_device **dev, uint32_t partition)
{
	int ret = AMI_STATUS_ERROR;

	if (!dev || !(*dev))
		return AMI_API_ERROR(AMI_ERROR_EINVAL);

	if (ami_pci_lock(true) != AMI_STATUS_OK)
		return AMI_STATUS_ERROR;

	ret = device_boot(dev, partition);
	ami_pci_unlock();

	return ret;
}

/*
 * Copy a device partition.
 */
int ami_prog_copy_partition(ami_device *dev, uint32_t src_device, uint32_t src_part,
	uint32_t dest_device, uint32_t dest_part, ami_event_handler progress_handler)
{
	int ret = AMI_STATUS_ERROR;
	struct ami_ioc_data_payload payload = { 0 };

	/* For progress tracking. */
	struct ami_event_data evt_data = { 0 };

	if (!dev)
		return AMI_API_ERROR(AMI_ERROR_EINVAL);

	if (ami_open_cdev(dev) != AMI_STATUS_OK)
		return AMI_STATUS_ERROR; /* last error is set by ami_open_cdev */

	if (ami_pci_lock(false) != AMI_STATUS_OK)
		return AMI_STATUS_ERROR;

	payload.src_device = src_device;
	payload.src_part = src_part;
	payload.dest_device = dest_device;
	payload.dest_part = dest_part;

	/* NOTE: Progress tracking is currently not implemented driver side. */
	if (progress_handler)
		ami_watch_driver_events(
			&evt_data,
			progress_handler,
			NULL
		);

	if (ioctl(dev->cdev, AMI_IOC_COPY_PARTITION, &payload) == AMI_LINUX_STATUS_ERROR)
		ret = AMI_API_ERROR_M(
			AMI_ERROR_EIO,
			"errno %d (%s)",
			errno,
			strerror(errno)
		);
	else
		ret = AMI_STATUS_OK;

	if (progress_handler && (evt_data.efd != AMI_INVALID_FD))
		ami_stop_watching_events(&evt_data);

	unlock_flash(dev, ret);

	return ret;
}

/*
 * Get the FPT header.
 */
int ami_prog_get_fpt_header(ami_device *dev, uint8_t boot_device,
	struct ami_fpt_header *header)
{
	int ret = AMI_STATUS_ERROR;
	struct ami_ioc_fpt_hdr_value data = { 0 };

	if (!dev || !header)
		return AMI_API_ERROR(AMI_ERROR_EINVAL);

	if (ami_open_cdev(dev) != AMI_STATUS_OK)
		return AMI_STATUS_ERROR; /* last error is set by ami_open_cdev */

	data.boot_device = boot_device;

	errno = 0;
	if (ioctl(dev->cdev, AMI_IOC_GET_FPT_HDR, &data) == AMI_LINUX_STATUS_ERROR) {
		ret = AMI_API_ERROR_M(
			AMI_ERROR_EIO,
			"errno %d (%s)",
			errno,
			strerror(errno)
		);
	} else {
		ret = AMI_STATUS_OK;
		header->version = data.version;
		header->hdr_size = data.hdr_size;
		header->entry_size = data.entry_size;
		header->num_entries = data.num_entries;
	}

	return ret;
}

/*
 * Set FPT partition information.
 */
int ami_prog_set_fpt_partition(ami_device *dev, uint8_t boot_device,
	uint32_t num, struct ami_fpt_partition *partition)
{
	int ret = AMI_STATUS_ERROR;
	struct ami_ioc_fpt_partition_value data = { 0 };

	if (!dev || !partition)
		return AMI_API_ERROR(AMI_ERROR_EINVAL);

	if (dev->base == AMI_BASE_AVED)
		return AMI_API_ERROR_M(
			AMI_ERROR_ENOTSUP,
			"AVED cards cannot change a partition entry"
		);

	if (ami_open_cdev(dev) != AMI_STATUS_OK)
		return AMI_STATUS_ERROR; /* last error is set by ami_open_cdev */

	if (ami_pci_lock(false) != AMI_STATUS_OK)
		return AMI_STATUS_ERROR;

	data.boot_device = boot_device;
	data.partition = num;
	data.type = partition->type;
	data.base_addr = partition->base_addr;
	data.size = partition->size;
	/* Make a copy of the response before removing from the list */
	memcpy(&data.pdi_md5, &partition->pdi_md5,
		sizeof(data.pdi_md5));
	data.pdi_size = partition->pdi_size;
	data.flags = partition->flags;
	errno = 0;
	if (ioctl(dev->cdev, AMI_IOC_SET_FPT_PARTITION, &data) == AMI_LINUX_STATUS_ERROR) {
		ret = AMI_API_ERROR_M(
			AMI_ERROR_EIO,
			"errno %d (%s)",
			errno,
			strerror(errno)
		);
	} else {
		ret = AMI_STATUS_OK;
	}

	ami_pci_unlock();

	return ret;
}

/*
 * Get FPT partition information.
 */
int ami_prog_get_fpt_partition(ami_device *dev, uint8_t boot_device,
	uint32_t num, struct ami_fpt_partition *partition)
{
	int ret = AMI_STATUS_ERROR;
	struct ami_ioc_fpt_partition_value data = { 0 };

	if (!dev || !partition)
		return AMI_API_ERROR(AMI_ERROR_EINVAL);

	if (ami_open_cdev(dev) != AMI_STATUS_OK)
		return AMI_STATUS_ERROR; /* last error is set by ami_open_cdev */

	data.boot_device = boot_device;
	data.partition = num;

	errno = 0;
	if (ioctl(dev->cdev, AMI_IOC_GET_FPT_PARTITION, &data) == AMI_LINUX_STATUS_ERROR) {
		ret = AMI_API_ERROR_M(
			AMI_ERROR_EIO,
			"errno %d (%s)",
			errno,
			strerror(errno)
		);
	} else {
		ret = AMI_STATUS_OK;
		partition->type = (enum ami_fpt_type)data.type;
		partition->base_addr = data.base_addr;
		partition->size = data.size;
		/* Make a copy of the response before removing from the list */
		memcpy(&partition->pdi_md5, &data.pdi_md5,
			sizeof(data.pdi_md5));
		partition->pdi_size = data.pdi_size;
		partition->flags = data.flags;
	}

	return ret;
}

/*
 * Program a pdi bitstream onto a device.
 */
int ami_prog_pdi(ami_device *dev, const char *path,
	ami_event_handler progress_handler)
{
	if (!dev || !path)
		return AMI_API_ERROR(AMI_ERROR_EINVAL);

	return do_image_download(
		dev,
		path,
		0/*boot_device*/,
		AMI_IOC_PDI_PROGRAM_MAGIC,
		progress_handler
	);
}

/*
 * Live-load an APU PDI image onto a device.
 */
int ami_prog_pdi_apu(ami_device *dev, const char *path,
	ami_event_handler progress_handler)
{
	if (!dev || !path)
		return AMI_API_ERROR(AMI_ERROR_EINVAL);

	return do_image_download(
		dev,
		path,
		0/*boot_device*/,
		AMI_IOC_PDI_APU_PROGRAM_MAGIC,
		progress_handler
	);
}

/*
 * Live-load an RPU PDI image onto a device.
 */
int ami_prog_pdi_rpu(ami_device *dev, const char *path,
	ami_event_handler progress_handler)
{
	if (!dev || !path)
		return AMI_API_ERROR(AMI_ERROR_EINVAL);

	return do_image_download(
		dev,
		path,
		0/*boot_device*/,
		AMI_IOC_PDI_RPU_PROGRAM_MAGIC,
		progress_handler
	);
}
