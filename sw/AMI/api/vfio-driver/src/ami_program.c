// SPDX-License-Identifier: MIT
/*
 * ami_program.c - This file contains the implementation of device programming logic.
 *
 * Copyright (c) 2026 Advanced Micro Devices, Inc. All rights reserved.
 */

/* Standard includes */
#include <fcntl.h>
#include <unistd.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Public API includes */
#include "ami_program.h"

/* Private API includes */
#include "ami_internal.h"
#include "ami_device_internal.h"
#include "ami_sdr.h"
#include "ami_gcq_common.h"
#include "gcq_userspace.h"
#include "md5.h"
#include "ami_mfg_info.h"
#include "ami_ioctl.h"
#include "../../../driver/ami_shared.h"

/*****************************************************************************/
/* Defines                                                                   */
/*****************************************************************************/

/* The AMC takes a boot device in 1 bit and a partition in 4 bits */
#define MAX_DEVICE	(1)
#define MAX_PARTITION	(15)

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

	offset = ftell(fp);
	if (offset == AMI_LINUX_STATUS_ERROR) {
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

/*
 * True if a reply to a chunk means that it is in the flash and verified, or
 * loaded. The firmware does so since 3.1, others may reply earlier.
 */
static bool replies_when_done(ami_device *dev)
{
	return ami_dev_is_amc_responsive(dev) &&
		((dev->amc_ver_major > 3) ||
		 ((dev->amc_ver_major == 3) && (dev->amc_ver_minor >= 1)));
}

/*
 * Let the AMC finish what it was asked for and drop old replies. This always
 * takes @msec with @settle, for an AMC that may reply before it is done.
 */
static void settle_gcq(ami_device *dev, bool settle, uint32_t msec)
{
	if (settle)
		ami_msleep(msec);
	else
		(void)gcq_userspace_wait_idle(dev->gcq_ctx, msec);

	ami_gcq_collect_replies(dev->gcq_ctx);
}

/**
 * do_image_download_vfio() - Perform image download via VFIO/GCQ (chunked transfer)
 * @dev: Device handle.
 * @path: Path to image file.
 * @boot_device: Target boot device.
 * @partition: Partition number to program.
 * @progress_handler: Progress handler callback (optional).
 *
 * This function implements boot tag invalidation for multi-chunk flash programming
 * to prevent device bricking if download fails mid-way. For multi-chunk downloads:
 *   1. Write chunk 0 with PDI boot tag invalidated (at byte offset 0x14 of the PDI)
 *   2. Write chunks 1, 2, 3, ... N
 *   3. Rewrite chunk 0 with valid data (restores boot tag)
 * An FPT image is the table followed by the PDI of partition 0, so it is
 * written in the same way. The table itself is valid from step 1 on.
 *
 * Return: AMI_STATUS_OK or AMI_STATUS_ERROR
 */
static int do_image_download_gcq(ami_device *dev, const char *path, uint8_t boot_device,
	uint32_t partition, ami_event_handler progress_handler)
{
	uint8_t *img_data = NULL;
	uint32_t img_size = 0;
	int ret = AMI_STATUS_ERROR;
	uint8_t pdi_md5[16];
	struct ami_pdi_progress progress = { 0 };

	/*
	 * Chunk parameters for VFIO userspace driver:
	 *
	 * Kernel driver uses 6MB for everything (PDI_CHUNK_SIZE * PDI_CHUNK_MULTIPLIER = 6144 * 1024)
	 * but VFIO userspace driver has different constraints:
	 *
	 * - LIVELOAD (PDI programming): 1MB works reliably, 6MB caused crashes (tested)
	 * - FLASH (FPT updates): Trying 1MB (increased from 256KB which crashed)
	 *
	 * Theory: PDI programming uses firmware DDR buffer which may be smaller than 6MB.
	 * FPT flash writes should tolerate 1MB chunks if live-load does.
	 */
	const uint32_t FLASH_CHUNK_SIZE = 1024 * 1024;     /* 1 MB - same as live-load */
	const uint32_t LIVELOAD_CHUNK_SIZE = 1024 * 1024;  /* 1 MB - tested working */
	uint32_t chunk_size;
	uint32_t num_chunks;
	uint32_t chunk_num;
	uint32_t bytes_sent = 0;
	bool rewrite_boot_tag = false;
	bool settle = false;

	#define INVALID_BOOT_TAG       0xFFFFFFFF
	#define BOOT_TAG_CHUNK          0

	if (!dev || !path)
		return AMI_API_ERROR(AMI_ERROR_EINVAL);

	if (!dev->gcq_ctx)
		return AMI_STATUS_ERROR;

	/* This may send IDENTIFY, which starts the heartbeats again */
	settle = !replies_when_done(dev);

	/* Pause heartbeats — 4-slot CQ must not see HB completions mid-chunk */
	gcq_userspace_pause_heartbeat(dev->gcq_ctx, true);

	/* Brief settle after GCQ open (IDENTIFY optional; rcode 3 is non-fatal on some builds) */
	settle_gcq(dev, settle, 200);

	/* Read entire file */
	if (read_file(path, &img_data, &img_size) != AMI_STATUS_OK) {
		ret = AMI_STATUS_ERROR;
		goto cleanup;
	}

	/* Calculate MD5 for entire file */
	calculate_md5(img_data, img_size, pdi_md5);

	if (progress_handler)
		progress.bytes_to_write = img_size;

	bool is_live_load = (partition == AMI_IOC_PDI_PROGRAM_MAGIC ||
	                     partition == AMI_IOC_PDI_APU_PROGRAM_MAGIC ||
	                     partition == AMI_IOC_PDI_RPU_PROGRAM_MAGIC);

	chunk_size = is_live_load ? LIVELOAD_CHUNK_SIZE : FLASH_CHUNK_SIZE;
	num_chunks = (img_size + chunk_size - 1) / chunk_size;

	/* Determine if we need boot tag invalidation (matches kernel driver logic):
	 * - Only for multi-chunk downloads (num_chunks > 1)
	 * - Only for flash programming (not live-load)
	 */
	rewrite_boot_tag = (!is_live_load && (num_chunks > 1));

	fprintf(stderr,
		"[%s] image=%u bytes, %u chunks (%u KiB stride), boot_tag_rewrite=%d\n",
		is_live_load ? "PDI_PROGRAM" : "PDI_DOWNLOAD",
		img_size, num_chunks, chunk_size / 1024, rewrite_boot_tag ? 1 : 0);

	/* STEP 1: Write first chunk with boot tag invalidated. This one does not
	 * count as progress, it is written again at the end.
	 * APC verifies the full transfer; a 4-byte-only write at flash offset 0 fails
	 * verification and puts the AMI proxy into ERROR (repeated 4-byte attempts).
	 */
	if (rewrite_boot_tag) {
		/* With more than one chunk, the first is full and has the tag */
		uint32_t chunk0_len = chunk_size;
		uint8_t *chunk0_inv = (uint8_t *)malloc(chunk0_len);

		if (!chunk0_inv) {
			ret = AMI_API_ERROR(AMI_ERROR_ENOMEM);
			goto cleanup;
		}

		memcpy(chunk0_inv, img_data, chunk0_len);
		*(uint32_t *)(chunk0_inv + pdi_boot_tag(img_data, img_size)) = INVALID_BOOT_TAG;

		ret = ami_gcq_pdi_download_chunk(
			dev->gcq_ctx,
			chunk0_inv,
			chunk0_len,
			BOOT_TAG_CHUNK,
			chunk_size / 1024,
			false,
			boot_device,
			partition,
			pdi_md5,
			img_size,
			settle,
			NULL,
			NULL
		);

		free(chunk0_inv);

		if (ret != 0) {
			ret = AMI_API_ERROR(AMI_ERROR_EIO);
			goto cleanup;
		}
	}

	/* STEP 2: Write chunks (skip chunk 0 if we need to rewrite it later)
	 * For single-chunk or live-load, write chunk 0 normally.
	 * For multi-chunk flash, write chunks 1, 2, 3, ... N.
	 */
	for (chunk_num = (rewrite_boot_tag ? 1 : 0); chunk_num < num_chunks; chunk_num++) {
		uint32_t chunk_offset;
		uint32_t chunk_len;
		bool is_last;

		chunk_offset = chunk_num * chunk_size;
		chunk_len = (chunk_offset + chunk_size > img_size) ?
		            (img_size - chunk_offset) : chunk_size;
		is_last = (chunk_num == num_chunks - 1);

		/*
		 * Live-load and flash both use AMI_CMD_OPCODE_PDI_DOWNLOAD (0xA).
		 * program_* flags in the GCQ payload select iAPC_PdiProgram() vs flash.
		 */
		ret = is_live_load ?
			ami_gcq_pdi_program_chunk(
				dev->gcq_ctx,
				&img_data[chunk_offset],
				chunk_len,
				chunk_num,
				chunk_size / 1024,
				is_last,
				boot_device,
				partition,
				pdi_md5,
				img_size,
				settle,
				progress_handler,
				progress_handler ? &progress : NULL
			) :
			ami_gcq_pdi_download_chunk(
				dev->gcq_ctx,
				&img_data[chunk_offset],
				chunk_len,
				chunk_num,
				chunk_size / 1024,
				rewrite_boot_tag ? false : is_last,
				boot_device,
				partition,
				pdi_md5,
				img_size,
				settle,
				progress_handler,
				progress_handler ? &progress : NULL
			);

		if (ret != 0) {
			ret = AMI_API_ERROR_M(AMI_ERROR_EIO,
				"Failed to %s chunk %u/%u",
				is_live_load ? "program" : "download",
				chunk_num + 1, num_chunks);
			goto cleanup;
		}

		bytes_sent += chunk_len;
		ret = AMI_STATUS_OK;
	}

	/* STEP 3: Rewrite chunk 0 with valid boot tag and data
	 * This makes the PDI bootable only after all chunks are successfully written.
	 */
	if (rewrite_boot_tag) {
		uint32_t chunk_len = (chunk_size > img_size) ? img_size : chunk_size;

		ret = ami_gcq_pdi_download_chunk(
			dev->gcq_ctx,
			img_data,             /* First chunk of original data */
			chunk_len,
			BOOT_TAG_CHUNK,       /* Chunk 0 */
			chunk_size / 1024,
			true,                 /* This is the LAST chunk */
			boot_device,
			partition,
			pdi_md5,
			img_size,
			settle,
			progress_handler,
			progress_handler ? &progress : NULL
		);

		if (ret != 0) {
			ret = AMI_API_ERROR_M(AMI_ERROR_EIO,
				"Failed to rewrite boot tag chunk");
			goto cleanup;
		}

		bytes_sent += chunk_len;
		ret = AMI_STATUS_OK;
	}

cleanup:
	if (dev->gcq_ctx) {
		gcq_userspace_pause_heartbeat(dev->gcq_ctx, false);

		/* Aggressive cleanup after flash to ensure clean state for subsequent BOOT_SEL */
		settle_gcq(dev, settle, 100);

		fprintf(stderr, "[FLASH] Cleanup complete - GCQ state reset\n");
	}
	free(img_data);
	return ret;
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
	int ret = AMI_STATUS_ERROR;

	if (!dev || !path || (boot_device > MAX_DEVICE))
		return AMI_API_ERROR(AMI_ERROR_EINVAL);

	if ((partition > MAX_PARTITION) && (partition != AMI_IOC_FPT_UPDATE_MAGIC) &&
	    (partition != AMI_IOC_PDI_PROGRAM_MAGIC) &&
	    (partition != AMI_IOC_PDI_APU_PROGRAM_MAGIC) &&
	    (partition != AMI_IOC_PDI_RPU_PROGRAM_MAGIC))
		return AMI_API_ERROR(AMI_ERROR_EINVAL);

	/* No reset of any card while this one is written */
	if (ami_pci_lock(false) != AMI_STATUS_OK)
		return AMI_STATUS_ERROR;

	/* VFIO: always reopen GCQ so a prior partial program or FPT probe cannot leave a bad session.
	 * The reopened device gets a fresh gcq_ctx (per-context CID/pending state), so there is no
	 * global session to reset here. */
	ami_close_cdev(dev);

	/* last error is set by ami_open_cdev */
	if (ami_open_cdev(dev) == AMI_STATUS_OK) {
		dev->flashing = true;
		ret = do_image_download_gcq(dev, path, boot_device, partition, progress_handler);
		dev->flashing = false;
	}

	ami_dev_drop_fpt(dev);
	ami_pci_unlock();
	return ret;
}

/**
 * send_fpt_update() - Send a request that changes the FPT.
 * @dev: Device handle.
 * @req: Request, complete except for its CID.
 *
 * Return: AMI_STATUS_OK or AMI_STATUS_ERROR
 */
static int send_fpt_update(ami_device *dev, struct amc_proxy_cmd_request *req)
{
	int ret = AMI_STATUS_ERROR;
	struct com_queue_entry resp;
	uint16_t cid = 0;

	/* No reset of any card while this one is written */
	if (ami_pci_lock(false) != AMI_STATUS_OK)
		return AMI_STATUS_ERROR;

	cid = ami_gcq_allocate_cid(dev->gcq_ctx);
	req->hdr.cid = cid;

	if ((gcq_userspace_write(dev->gcq_ctx, (const uint8_t *)req, 512, 5000) != GCQ_ERRORS_NONE) ||
	    (ami_gcq_wait_response(dev->gcq_ctx, cid, &resp, 10000) != 0)) {
		ret = AMI_API_ERROR(AMI_ERROR_EIO);
	} else if (resp.rcode != AMC_PROXY_RESULT_SUCCESS) {
		fprintf(stderr, "[FPT_FLAGS_WR] ERROR: Firmware returned rcode=%u\n", resp.rcode);
		ret = AMI_API_ERROR(AMI_ERROR_EIO);
	} else {
		ret = AMI_STATUS_OK;
	}

	ami_gcq_free_cid(dev->gcq_ctx, cid);
	ami_dev_drop_fpt(dev);
	ami_pci_unlock();
	return ret;
}

/**
 * get_fpt() - Get the FPT, from the AMC if there is no recent copy.
 * @dev: Device handle, open.
 *
 * Return: the FPT, which belongs to the handle, or NULL.
 */
static struct sdr_repo *get_fpt(ami_device *dev)
{
	if (dev->fpt_cache && ((ami_monotonic_ms() - dev->fpt_fetch_ms) < SDR_REPO_CACHE_TTL_MS))
		return dev->fpt_cache;

	ami_dev_drop_fpt(dev);
	dev->fpt_cache = calloc(1, sizeof(*dev->fpt_cache));
	if (!dev->fpt_cache) {
		(void)AMI_API_ERROR(AMI_ERROR_ENOMEM);
		return NULL;
	}

	if (ami_gcq_get_sdr(dev->gcq_ctx, SDR_TYPE_FPT, dev->fpt_cache) != 0) {
		ami_dev_drop_fpt(dev);
		(void)AMI_API_ERROR(AMI_ERROR_EIO);
		return NULL;
	}

	dev->fpt_fetch_ms = ami_monotonic_ms();
	return dev->fpt_cache;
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
 * FW triggers a full system POR via XilPM after selecting the partition.
 * The POR brings down the PCIe link, so every PF on the slot must be
 * removed from the PCI tree before the link goes down.  Sequence:
 *   1. Send BOOT_SEL (tells FW to select partition + trigger POR)
 *   2. Release our device handle, which stops its threads
 *   3. Remove all PFs from the PCI tree via sysfs
 *   4. Wait for POR to complete
 *   5. Rescan the PCI bus and bind the PFs to vfio-pci again
 *   6. Re-acquire the device handle, which waits for the AMC
 *
 * If the card is not back and READY then, bind and open it once more after a
 * while. If that fails too, start again at step 3.
 */
#define POR_AMC_DELAY_MS		(1200)   /* Wait after BOOT_SEL before recovery */
#define POR_OSPI_WAIT_MS		(30000)  /* Wait for OSPI boot and firmware init */
#define POR_POST_RESCAN_MS		(5000)   /* Wait before the second try to open */
#define POR_REACQUIRE_RETRY_COUNT	(3)
#define POR_REACQUIRE_RETRY_DELAY_MS	(2000)

static int device_boot(struct ami_device **dev, uint32_t partition)
{
	int ret = AMI_STATUS_OK;
	struct ami_error_state err = { 0 };
	struct ami_pci_addr addr = ami_dev_get_addr(*dev);
	struct ami_pci_addr funcs[AMI_PCI_FUNCS_MAX] = { 0 };
	bool bound[AMI_PCI_FUNCS_MAX] = { false };
	int n_funcs = 0;

	/* before the POR, while an error can still stop it */
	if (ami_pci_find_card(&addr, funcs, &n_funcs) != AMI_STATUS_OK)
		return AMI_STATUS_ERROR;

	if (ami_pci_keep_port_awake(&addr) != AMI_STATUS_OK)
		return AMI_STATUS_ERROR;

	for (int i = 0; i < n_funcs; i++)
		bound[i] = ami_pci_bound(&funcs[i], "vfio-pci");

	/*
	 * BOOT_SEL must run on a full GCQ session (not quick_open enumeration).
	 * Handles from ami_dev_find() are quick_open.
	 */
	if ((*dev)->use_userspace_gcq &&
	    (!(*dev)->gcq_ctx || (*dev)->quick_open)) {
		ami_dev_delete(dev);
		if (ami_dev_open_addr(dev, &addr, true) != AMI_STATUS_OK)
			return AMI_STATUS_ERROR;
	} else if (ami_open_cdev(*dev) != AMI_STATUS_OK) {
		return AMI_STATUS_ERROR;
	}

	/* Drop any orphaned responses from the PDI download before BOOT_SEL */
	settle_gcq(*dev, !replies_when_done(*dev), 100);

	if (ami_gcq_device_boot((*dev)->gcq_ctx, partition) != 0)
		return AMI_API_ERROR(AMI_ERROR_EIO);

	/* POR is imminent. Stop background threads before the link drops. */
	ami_dev_delete(dev);
	ami_msleep(POR_AMC_DELAY_MS);

	for (int attempt = 0; attempt < POR_REACQUIRE_RETRY_COUNT; attempt++) {
		int removed = AMI_STATUS_OK;
		int step = AMI_STATUS_ERROR;

		/* again after a failure: a rescan leaves a device alone that is there */
		for (int i = 0; i < n_funcs; i++) {
			if (!ami_pci_present(&funcs[i]))
				continue;

			step = ami_pci_remove(&funcs[i]);
			ret = ami_keep_first(ret, step, &err);

			if (step != AMI_STATUS_OK)
				removed = step;
		}

		if (attempt == 0) {
			fprintf(stderr, "Waiting for firmware to boot...\n");
			ami_msleep(POR_OSPI_WAIT_MS);
		}

		step = ami_pci_rescan();
		ret = ami_keep_first(ret, step, &err);

		if (step != AMI_STATUS_OK)
			break;

		for (int try = 0; try < 2; try++) {
			if (try > 0) {
				ami_dev_delete(dev);
				ami_msleep(POR_POST_RESCAN_MS);
			}

			/*
			 * The other functions may differ, this can be another image. If
			 * one that is there cannot be bound, opening the device shows
			 * whether that matters.
			 */
			for (int i = 0; i < n_funcs; i++) {
				if (bound[i] && ami_pci_present(&funcs[i]))
					ami_dev_bind_vfio(&funcs[i]);
			}

			step = ami_dev_reopen(dev, &addr, true);

			if (step == AMI_STATUS_OK)
				break;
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

	if (!dev || !(*dev) || (partition > MAX_PARTITION))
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
	struct ami_fpt_partition src_partition_info = {0};

	if (!dev || (src_device > MAX_DEVICE) || (src_part > MAX_PARTITION) ||
	    (dest_device > MAX_DEVICE) || (dest_part > MAX_PARTITION))
		return AMI_API_ERROR(AMI_ERROR_EINVAL);

	if (ami_dev_open_ready(dev) != AMI_STATUS_OK)
		return AMI_STATUS_ERROR; /* last error is set by ami_dev_open_ready */

	/* Check that the source partition exists */
	ret = ami_prog_get_fpt_partition(dev, src_device, src_part, &src_partition_info);
	if (ret != AMI_STATUS_OK) {
		return AMI_API_ERROR(AMI_ERROR_EIO);
	}

	if (ami_pci_lock(false) != AMI_STATUS_OK)
		return AMI_STATUS_ERROR;

	ret = ami_gcq_partition_copy(dev->gcq_ctx, src_device, src_part, dest_device, dest_part);
	ami_dev_drop_fpt(dev);
	ami_pci_unlock();

	return (ret == 0) ? AMI_STATUS_OK : AMI_API_ERROR(AMI_ERROR_EIO);
}

/*
 * Get the FPT header.
 */
int ami_prog_get_fpt_header(ami_device *dev, uint8_t boot_device,
	struct ami_fpt_header *header)
{
	if (!dev || !header || (boot_device > MAX_DEVICE))
		return AMI_API_ERROR(AMI_ERROR_EINVAL);

	if (ami_dev_open_ready(dev) != AMI_STATUS_OK)
		return AMI_STATUS_ERROR; /* last error is set by ami_dev_open_ready */

	struct sdr_repo *fpt_repo = get_fpt(dev);

	if (!fpt_repo)
		return AMI_STATUS_ERROR; /* last error is set by get_fpt */

	/* Copy the appropriate FPT header */
	struct fpt_header *src_hdr = (boot_device == AMI_BOOT_DEVICES_PRIMARY) ?
	                              &fpt_repo->fpt.hdr_primary :
	                              &fpt_repo->fpt.hdr_secondary;

	header->version = src_hdr->version;
	header->hdr_size = src_hdr->header_size;
	header->entry_size = src_hdr->entry_size;
	header->num_entries = src_hdr->num_entries;

	return AMI_STATUS_OK;
}

/*
 * Set FPT partition information.
 */
int ami_prog_set_fpt_partition(ami_device *dev, uint8_t boot_device,
	uint32_t num, struct ami_fpt_partition *partition)
{
	if (!dev || !partition || (boot_device > MAX_DEVICE) || (num > MAX_PARTITION))
		return AMI_API_ERROR(AMI_ERROR_EINVAL);

	if (ami_dev_open_ready(dev) != AMI_STATUS_OK)
		return AMI_STATUS_ERROR; /* last error is set by ami_dev_open_ready */

	struct amc_proxy_cmd_request req = {0};

	/* Build SET_FPT_PARTITION request */
	req.hdr.opcode = AMC_PROXY_CMD_OPCODE_FPT_FLAGS;  /* 0x6 */
	req.hdr.state = 1;
	req.hdr.count = sizeof(req.fpt_partition_payload);

	/* Fill FPT partition payload */
	req.fpt_partition_payload.req_type = 1;  /* Write */
	req.fpt_partition_payload.boot_device = boot_device;
	req.fpt_partition_payload.partition = num;
	req.fpt_partition_payload.type = partition->type;
	req.fpt_partition_payload.base_addr = partition->base_addr;
	req.fpt_partition_payload.size = partition->size;
	memcpy(req.fpt_partition_payload.pdi_md5, partition->pdi_md5, MD5_SIZE);
	req.fpt_partition_payload.pdi_size = partition->pdi_size;
	req.fpt_partition_payload.flags = partition->flags;

	return send_fpt_update(dev, &req);
}

/*
 * Set FPT partition flags only.
 */
int ami_prog_set_fpt_flags(ami_device *dev, uint8_t boot_device,
	uint32_t num, uint32_t flags)
{
	if (!dev || (boot_device > MAX_DEVICE) || (num > MAX_PARTITION))
		return AMI_API_ERROR(AMI_ERROR_EINVAL);

	if (ami_dev_open_ready(dev) != AMI_STATUS_OK)
		return AMI_STATUS_ERROR; /* last error is set by ami_dev_open_ready */

	struct amc_proxy_cmd_request req = {0};

	/* Build FPT FLAGS update request - minimal payload approach
	 * Only populate the essential fields needed for a flags-only update.
	 * Leave type, base_addr, size, MD5, and pdi_size as zero to avoid
	 * validation conflicts with existing partition data in firmware.
	 */
	req.hdr.opcode = AMC_PROXY_CMD_OPCODE_FPT_FLAGS;  /* 0x6 */
	req.hdr.state = 1;
	req.hdr.count = sizeof(req.fpt_partition_payload);

	/* Fill minimal FPT partition payload - flags update only */
	req.fpt_partition_payload.req_type = 1;  /* Write */
	req.fpt_partition_payload.boot_device = boot_device;
	req.fpt_partition_payload.partition = num;
	req.fpt_partition_payload.type = 0;       /* Zero - not updating type */
	req.fpt_partition_payload.base_addr = 0;  /* Zero - not updating address */
	req.fpt_partition_payload.size = 0;       /* Zero - not updating size */
	memset(req.fpt_partition_payload.pdi_md5, 0, MD5_SIZE); /* Zero - not updating MD5 */
	req.fpt_partition_payload.pdi_size = 0;   /* Zero - not updating PDI size */
	req.fpt_partition_payload.flags = flags;  /* Only this field matters */

	return send_fpt_update(dev, &req);
}

/*
 * Get FPT partition information.
 */
int ami_prog_get_fpt_partition(ami_device *dev, uint8_t boot_device,
	uint32_t num, struct ami_fpt_partition *partition)
{
	if (!dev || !partition || (boot_device > MAX_DEVICE))
		return AMI_API_ERROR(AMI_ERROR_EINVAL);

	if (ami_dev_open_ready(dev) != AMI_STATUS_OK)
		return AMI_STATUS_ERROR; /* last error is set by ami_dev_open_ready */

	struct sdr_repo *fpt_repo = get_fpt(dev);

	if (!fpt_repo)
		return AMI_STATUS_ERROR; /* last error is set by get_fpt */

	/* Get partition entries based on boot device */
	struct fpt_partition_entry *partitions = (boot_device == AMI_BOOT_DEVICES_PRIMARY) ?
	                                          fpt_repo->fpt.partitions_primary :
	                                          fpt_repo->fpt.partitions_secondary;
	uint8_t num_entries = (boot_device == AMI_BOOT_DEVICES_PRIMARY) ?
	                       fpt_repo->fpt.hdr_primary.num_entries :
	                       fpt_repo->fpt.hdr_secondary.num_entries;

	if (!partitions || num >= num_entries)
		return AMI_API_ERROR(AMI_ERROR_EINVAL);

	/* Copy partition data */
	partition->type = (enum ami_fpt_type)partitions[num].type;
	partition->base_addr = partitions[num].base_addr;
	partition->size = partitions[num].size;
	partition->pdi_size = partitions[num].pdi_size;
	partition->flags = partitions[num].flags;
	memcpy(&partition->pdi_md5, partitions[num].md5, sizeof(partition->pdi_md5));

	return AMI_STATUS_OK;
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
