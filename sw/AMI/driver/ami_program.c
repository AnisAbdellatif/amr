// SPDX-License-Identifier: GPL-2.0-only
/*
 * ami_program.c - This file contains functions to program (flash) devices.
 *
 * Copyright (c) 2023 - 2026 Advanced Micro Devices, Inc. All rights reserved.
 */

#include <linux/types.h>
#include <linux/delay.h>
#include <linux/pci.h>
#include <linux/eventfd.h>
#include <linux/version.h>

#include "ami_top.h"
#include "ami_program.h"
#include "ami_shared.h"
#include "ami_amc_control.h"
#include "ami_sensor.h"
#include "ami_pcie.h"

/* For invalidating the PDI in case the download fails */
#define INVALID_BOOT_TAG	(0xFFFFFFFF)

/*
 * Up to the last position of a PDI, so that no header of the old image stays,
 * whatever base design it was for. This has to end on a flash sector: the AMC
 * programs full pages, with stale shared memory behind the data.
 */
#define BOOT_TAG_PASS_BYTES \
	ALIGN(PDI_LAST_POSITION + PDI_BOOT_TAG_OFFSET + sizeof(uint32_t), 256 * 1024)


/**
 * do_image_download() - Perform an image download operation.
 * @amc_ctrl_ctxt: Pointer to top level AMC data struct.
 * @buf: Bitstream byte buffer.
 * @size: Size of bitstream buffer.
 * @boot_device: Target boot device.
 * @partition: Partition number to flash.
 * @pdi_md5: MD5 checksum of the PDI file (16 bytes).
 * @pdi_size: Size of the PDI file in bytes.
 * @efd_ctx: eventfd context for reporting progress (optional).
 *
 * If `partition` is equal to `FPT_UPDATE_MAGIC` will update the FPT.
 *
 * Return: 0 or negative error code.
 */
static int do_image_download(struct amc_control_ctxt *amc_ctrl_ctxt, uint8_t *buf, uint32_t size,
	uint8_t boot_device, uint32_t partition, uint8_t *pdi_md5, uint32_t pdi_size,
	struct eventfd_ctx *efd_ctx)
{
	int ret = SUCCESS;
	uint16_t chunk = 0;
	uint8_t  part = 0;
	uint32_t bytes_written = 0;
	uint32_t bytes_to_write = 0;
	uint32_t chunk_bytes = 0;
	uint32_t num_chunks = 0;
	uint32_t tag_chunk = 0;
	uint32_t tag_offset = 0;
	bool rewrite_boot_tag = false;

	if (!size || !amc_ctrl_ctxt || !buf || (boot_device > MAX_DEVICE))
		return -EINVAL;

	/* Round up the total number of chunks */
	chunk_bytes = amc_ctrl_ctxt->base->pdi_chunk_bytes;
	num_chunks = (size - 1) / chunk_bytes + 1;

	if (partition == FPT_UPDATE_MAGIC) {
		part = FPT_UPDATE_FLAG;
	} else if (partition == PDI_PROGRAM_MAGIC) {
		part = PDI_PROGRAM_FLAG;
	} else if (partition == PDI_APU_PROGRAM_MAGIC) {
		part = PDI_APU_PROGRAM_FLAG;
	} else if (partition == PDI_RPU_PROGRAM_MAGIC) {
		part = PDI_RPU_PROGRAM_FLAG;
	} else {
		/* Basic sanity check */
		if (partition > MAX_PARTITION)
			return -EINVAL;

		part = (uint8_t)partition;
	}

	AMI_VDBG(
		amc_ctrl_ctxt,
		"Attempting to download PDI bitstream with image size %d to partition %d num_chunks = %d",
		size, part, num_chunks
	);

	/* Store PDI metadata in context for GCQ command population */
	if (pdi_md5)
		memcpy(amc_ctrl_ctxt->pdi_md5, pdi_md5, sizeof(amc_ctrl_ctxt->pdi_md5));
	else
		memset(amc_ctrl_ctxt->pdi_md5, 0, sizeof(amc_ctrl_ctxt->pdi_md5));
	amc_ctrl_ctxt->pdi_size = pdi_size;

	ami_base_boot_tag(amc_ctrl_ctxt->base, buf, size, &tag_chunk, &tag_offset);

	while (bytes_written < size) {
		if (chunk_bytes > (size - bytes_written))
			bytes_to_write = (size - bytes_written);
		else
			bytes_to_write = chunk_bytes;

		/*
		 * Don't invalidate the boot tag if we're loading a live PDI
		 * or if its chunk is the last one anyway.
		 */
		if ((chunk != tag_chunk) || (chunk == (num_chunks - 1)) ||
			(part == PDI_PROGRAM_FLAG) ||
			(part == PDI_APU_PROGRAM_FLAG) || (part == PDI_RPU_PROGRAM_FLAG)) {
			/*
			* This will copy the bitstream buffer into shared memory and submit
			* the sGCQ command. Using `flags` to pass in partition and chunk numbers.
			*/
			ret = submit_gcq_command(amc_ctrl_ctxt, GCQ_SUBMIT_CMD_DOWNLOAD_PDI,
				MK_PDI_FLAGS(boot_device, part, chunk, (!rewrite_boot_tag && (chunk == (num_chunks - 1)))),
				&buf[bytes_written], bytes_to_write);

			if (ret)
				break;

			if (efd_ctx)
				#if LINUX_VERSION_CODE >= KERNEL_VERSION(6,8,0)
					eventfd_signal(efd_ctx);
				#else
					eventfd_signal(efd_ctx, bytes_to_write);
				#endif
		} else {
			/* This isn't the last chunk but a full one, so the tag is within `buf` */
			uint32_t *boot_tag = (uint32_t*)&buf[bytes_written + tag_offset];
			uint32_t valid_boot_tag = *boot_tag;
			uint32_t first_pass = bytes_to_write;

			/*
			 * Only the OSPI is erased before the rewrite. On the eMMC old data
			 * would stay behind the tag until the rewrite reaches it.
			 */
			if (boot_device == AMI_AMC_BOOT_DEVICE_PRIMARY)
				first_pass = min_t(uint32_t, first_pass, BOOT_TAG_PASS_BYTES);

			AMI_VDBG(
				amc_ctrl_ctxt,
				"Invalidating the PDI boot tag"
			);

			/*
			 * If there are chunks behind it we must invalidate the boot
			 * tag and write this chunk again as last. Until then only the
			 * places of a PDI header matter, so send no more than that.
			 * The AMC erases, programs and verifies the length it gets,
			 * and takes the position from the chunk number and size.
			 */
			*boot_tag = INVALID_BOOT_TAG;
			ret = submit_gcq_command(amc_ctrl_ctxt, GCQ_SUBMIT_CMD_DOWNLOAD_PDI,
				MK_PDI_FLAGS(boot_device, part, chunk, false),
				&buf[bytes_written], first_pass);
			*boot_tag = valid_boot_tag;

			/*
			 * Don't signal to the user here but we do increment
			 * the chunk and number of bytes written so we can continue
			 * with the loop as normal.
			 */
			if (ret)
				break;

			rewrite_boot_tag = true;
		}

		AMI_VDBG(
			amc_ctrl_ctxt,
			"Done with chunk %d",
			chunk
		);

		chunk++;
		bytes_written += bytes_to_write;
	}

	/* Check if we need to re-write the chunk with the boot tag */
	if (!ret && rewrite_boot_tag) {
		AMI_VDBG(
			amc_ctrl_ctxt,
			"Rewriting chunk %d",
			tag_chunk
		);

		/*
		 * There are more chunks behind it, so this chunk is guaranteed
		 * to have the full chunk size.
		 */
		ret = submit_gcq_command(amc_ctrl_ctxt, GCQ_SUBMIT_CMD_DOWNLOAD_PDI,
			MK_PDI_FLAGS(boot_device, partition, tag_chunk, true),
			&buf[tag_chunk * chunk_bytes], chunk_bytes);

		if (!ret && efd_ctx) {
			#if LINUX_VERSION_CODE >= KERNEL_VERSION(6,8,0)
				eventfd_signal(efd_ctx);
			#else
				eventfd_signal(efd_ctx, chunk_bytes);
			#endif
		}
	}

	if (ret)
		AMI_ERR(amc_ctrl_ctxt, "Failed to download PDI");

	return ret;
}

/*
 * Download a PDI bitstream.
 */
int download_pdi(struct amc_control_ctxt *amc_ctrl_ctxt, uint8_t *buf, uint32_t size,
	uint8_t boot_device, uint32_t partition, uint8_t *pdi_md5, uint32_t pdi_size,
	struct eventfd_ctx *efd_ctx)
{
	if (!amc_ctrl_ctxt || !size || !buf || (partition == FPT_UPDATE_MAGIC))
		return -EINVAL;

	return do_image_download(
		amc_ctrl_ctxt,
		buf,
		size,
		boot_device,
		partition,
		pdi_md5,
		pdi_size,
		efd_ctx
	);
}

/*
 * Update device FPT.
 */
int update_fpt(struct pf_dev_struct *pf_dev, uint8_t *buf, uint32_t size,
	uint8_t boot_device, uint8_t *pdi_md5, uint32_t pdi_size,
	struct eventfd_ctx *efd_ctx)
{
	int ret = 0;

	if (!pf_dev || !size || !buf)
		return -EINVAL;

	ret = do_image_download(
		pf_dev->amc_ctrl_ctxt,
		buf,
		size,
		boot_device,
		FPT_UPDATE_MAGIC,
		pdi_md5,
		pdi_size,
		efd_ctx
	);

	if (ret)
		return ret;

	/* Sensor repos are not discovered in compatibility mode */
	if (pf_dev->amc_ctrl_ctxt->compat_mode)
		return 0;

	/*
	 * Must update FPT SDR. The new FPT is already in flash,
	 * so a failure here is not a programming failure.
	 */
	if (update_sdr(pf_dev, SDR_TYPE_FPT))
		AMI_WARN(
			pf_dev->amc_ctrl_ctxt,
			"FPT was programmed but the FPT SDR could not be updated"
		);
	else
		AMI_DBG(
			pf_dev->amc_ctrl_ctxt,
			"Updated FPT SDR"
		);

	return 0;
}

/*
 * Select a device boot partition.
 */
int device_boot(struct pf_dev_struct *pf_dev, uint32_t partition)
{
	int ret = SUCCESS;

	AMI_VDBG(
		pf_dev->amc_ctrl_ctxt,
		"Attempting to select device boot partition (%d)",
		partition
	);

	/* Basic sanity check */
	if (partition > MAX_PARTITION)
		return -EINVAL;

	ret = submit_gcq_command(pf_dev->amc_ctrl_ctxt, GCQ_SUBMIT_CMD_DEVICE_BOOT,
		partition, NULL, 0);

	if (ret)
		AMI_ERR(pf_dev->amc_ctrl_ctxt, "Failed to select boot partition");

	return ret;
}

/*
 * Copy a device partition.
 */
int copy_partition(struct pf_dev_struct *pf_dev,
	uint32_t src_device, uint32_t src_part,
	uint32_t dest_device, uint32_t dest_part)
{
	int ret = SUCCESS;
	struct fpt_partition src_partition = { 0 };
	struct fpt_partition dest_partition = { 0 };

	AMI_VDBG(
		pf_dev->amc_ctrl_ctxt,
		"Attempting to copy from device %d partition %d to device %d partition %d",
		src_device, src_part, dest_device, dest_part
	);

	/* Basic sanity check */
	if ((src_device  > MAX_DEVICE)    ||
	    (src_part    > MAX_PARTITION) ||
		(dest_device > MAX_DEVICE)    ||
		(dest_part   > MAX_PARTITION))
		return -EINVAL;

	/* Check that the partitions exist. */
	if (read_fpt_partition(pf_dev, src_device, src_part, &src_partition) ||
		read_fpt_partition(pf_dev, dest_device, dest_part, &dest_partition)) {
			AMI_ERR(pf_dev->amc_ctrl_ctxt, "Partition not found");
			return -EINVAL;
	}

	/* Sanity check partition size */
	if (dest_partition.size < src_partition.size) {
		AMI_ERR(pf_dev->amc_ctrl_ctxt, "Destination partition is too small for copy");
		return -EINVAL;
	}

	/*
	 * Using `flags` to pass in source and destination partitions.
	 * No data buffer is given and length is set to the size of the source partition.
	 */
	ret = submit_gcq_command(pf_dev->amc_ctrl_ctxt,
		GCQ_SUBMIT_CMD_COPY_PARTITION,
		MK_PARTITION_FLAGS(src_device, src_part, dest_device, dest_part),
		NULL,
		src_partition.size);

	if (ret)
		AMI_ERR(pf_dev->amc_ctrl_ctxt, "Failed to copy partition");

	return ret;
}
