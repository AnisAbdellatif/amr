// SPDX-License-Identifier: GPL-2.0-only
/*
 * ami_base.c - This file contains the differences between AVED and AMR cards.
 *
 * Copyright (c) 2026 Advanced Micro Devices, Inc. All rights reserved.
 */

#ifdef __KERNEL__
#include <linux/errno.h>
#include <linux/kernel.h>
#include <linux/string.h>
#else
#include <errno.h>
#include <string.h>
#endif

#include "ami_base.h"

#define BOOT_TAG_OFFSET		(0x14)  /* Same as HAL_APC_PDI_BIT_MASK in the AMC */
#define PDI_HEADER_OFFSET	(0x10)
#define PDI_ALIGNMENT		(0x8000)  /* The PMC looks for a PDI at every 32K */
#define PDI_LAST_POSITION	(0x80000)  /* Behind the FPT of an AMR image, AVED: 0x8000 */

/*****************************************************************************/
/* Structs                                                                   */
/*****************************************************************************/

/**
 * struct aved_data_payload - data request payload of the AVED AMC
 *
 * Same fields as &struct amr_data_payload, but no live PDI, no MD5 checksum
 * and other bits for the devices.
 */
struct aved_data_payload {
	uint64_t address;
	uint32_t size;
	uint32_t remain_size;
	uint32_t src_partition:4;
	uint32_t dest_partition:4;
	uint32_t partition_sel:4;
	uint32_t update_fpt:1;
	uint32_t boot_device:1;
	uint32_t src_device:1;
	uint32_t dest_device:1;
	uint32_t partition_resvd:16;
	uint16_t last_chunk:1;
	uint16_t chunk:15;
	uint16_t chunk_size;
};
_Static_assert(sizeof(struct aved_data_payload) == 24, "wrong AVED payload size");
_Static_assert(offsetof(struct aved_data_payload, remain_size) == 12, "wrong AVED offset");
_Static_assert(offsetof(struct aved_data_payload, chunk_size) == 22, "wrong AVED offset");

/**
 * struct amr_data_payload - data request payload of the AMR AMC
 *
 * @address: data that needs to be transferred
 * @size: data size
 * @remain_size: the remaining size
 * @src_partition: partition to copy from (applicable only to copy operation)
 * @dest_partition: partition to copy to (applicable only to copy operation)
 * @partition_sel: partition number to flash (also used for boot select)
 * @update_fpt: 1 to indicate that the image contains an FPT
 * @program_pdi: 1 to indicate a live PDI load
 * @boot_device: target boot device (used for fpt and download operation)
 * @src_device: boot device to copy from (applicable only to copy operation)
 * @dest_device: boot device to copy to (applicable only to copy operation)
 * @program_apu_pdi: 1 to indicate a live APU-targeted PDI load
 * @program_rpu_pdi: 1 to indicate a live RPU-targeted PDI load
 * @partition_resvd: reserved for future use
 * @last_chunk: 1 to indicate that this is the last data chunk
 * @chunk: current chunk (used only for download operation)
 * @chunk_size: chunk size in KB (used for download operation)
 * @pdi_md5: MD5 checksum of the PDI file (16 bytes)
 * @pdi_size: Size of the PDI file in bytes
 */
struct amr_data_payload {
	uint64_t address;
	uint32_t size;
	uint32_t remain_size;
	uint32_t src_partition:4;
	uint32_t dest_partition:4;
	uint32_t partition_sel:4;
	uint32_t update_fpt:1;
	uint32_t program_pdi:1;
	uint32_t boot_device:1;
	uint32_t src_device:1;
	uint32_t dest_device:1;
	uint32_t program_apu_pdi:1;
	uint32_t program_rpu_pdi:1;
	uint32_t partition_resvd:13;
	uint16_t last_chunk:1;
	uint16_t chunk:15;
	uint32_t chunk_size;
	uint8_t  pdi_md5[MD5_SIZE];
	uint32_t pdi_size;
};
_Static_assert(sizeof(struct amr_data_payload) == AMI_DATA_PAYLOAD_MAX, "wrong AMR payload size");
_Static_assert(offsetof(struct amr_data_payload, remain_size) == 12, "wrong AMR offset");
_Static_assert(offsetof(struct amr_data_payload, chunk_size) == 24, "wrong AMR offset");
_Static_assert(offsetof(struct amr_data_payload, pdi_md5) == 28, "wrong AMR offset");
_Static_assert(offsetof(struct amr_data_payload, pdi_size) == 44, "wrong AMR offset");

/* AMR sends these structs as they are, AVED only a part of them */
_Static_assert(sizeof(struct fpt_partition) == 36, "wrong FPT record size");
_Static_assert(offsetof(struct fpt_partition, pdi_md5) == 12, "wrong FPT record offset");
_Static_assert(sizeof(struct amc_shared_mem) == 48, "wrong shared memory table size");
_Static_assert(offsetof(struct amc_shared_mem, uuid) == 20, "wrong shared memory table offset");
_Static_assert(offsetof(struct amc_shared_mem, log_msg) == 28, "wrong shared memory table offset");

/**
 * struct amc_compat_entry - a single AMC version entry in the compatibility table.
 * @major: AMC major version.
 * @minor: AMC minor version.
 */
struct amc_compat_entry {
	uint16_t major;
	uint16_t minor;
};

/*****************************************************************************/
/* Local Variables                                                           */
/*****************************************************************************/

/*
 * AMC versions of the AMR base design which work with this driver.
 *
 * NOTE: Keep this table in sync with the equivalent table in
 * api/vfio-driver/src/ami_device.c (amc_compat_table).
 */
static const struct amc_compat_entry amc_compat_table[] = {
	{ 3, 1 }, /* AMC 3.1.0 */
	{ 3, 0 }, /* AMC 3.0.0 */
	{ 2, 0 }, /* AMC 2.0.0 */
};

static const struct ami_base aved_base = {
	.name			= "aved",
	.bar0_len		= 256 * 1024 * 1024,
	.gcq_major		= 1,
	.gcq_minor		= 1,
	.amc_major		= 2,
	.amc_minor		= 4,
	.pdi_chunk_bytes	= 32 * 1024,
	.pdi_buffer_bytes	= 0,
	.request_timeout_ms	= 30000,
	.download_timeout_ms	= 30000,
	.data_payload_len	= sizeof(struct aved_data_payload),
	.fpt_record_len		= offsetof(struct fpt_partition, pdi_md5),
	/* No UUID entry */
	.shared_mem_len		= sizeof(struct amc_shared_mem) - sizeof(struct amc_uuid),
	.log_index_offset	= offsetof(struct amc_shared_mem, uuid),
	.max_empty_sdr		= 0,
	.has_vsec		= true,
	.has_gcq_irq		= true,
	.has_gpio_reset		= true,
	.has_live_pdi		= false,
	.has_set_fpt		= false,
};

static const struct ami_base amr_base = {
	.name			= "amr",
	.bar0_len		= 8 * 1024 * 1024,
	.gcq_major		= 1,
	.gcq_minor		= 0,
	.amc_major		= 3,
	.amc_minor		= 1,
	.pdi_chunk_bytes	= 6144 * 1024,
	/* HAL_RPU_MEMORY_BUFFER_BASE, 32 MiB to 128 MiB, not in the shared memory */
	.pdi_buffer_bytes	= 96 * 1024 * 1024,
	.request_timeout_ms	= 150000,
	.download_timeout_ms	= 150000,
	.data_payload_len	= sizeof(struct amr_data_payload),
	.fpt_record_len		= sizeof(struct fpt_partition),
	.shared_mem_len		= sizeof(struct amc_shared_mem),
	.log_index_offset	= offsetof(struct amc_shared_mem, log_msg),
	.max_empty_sdr		= 2,
	.has_vsec		= false,
	.has_gpio_reset		= false,
	.has_live_pdi		= true,
	.has_set_fpt		= true,
};

/*****************************************************************************/
/* Public functions                                                          */
/*****************************************************************************/

/*
 * Find the base design of a card.
 */
const struct ami_base *ami_base_detect(uint64_t bar0_len)
{
	if (bar0_len == aved_base.bar0_len)
		return &aved_base;

	if (bar0_len == amr_base.bar0_len)
		return &amr_base;

	return NULL;
}

/*
 * Check if an AMC version works with this driver. Patch version and dev-commit
 * count are intentionally not compared.
 */
bool ami_base_amc_is_supported(const struct ami_base *base, uint16_t major, uint16_t minor)
{
	size_t i;

	/* Same rule as in the driver of the AVED releases */
	if (base == &aved_base)
		return (major == base->amc_major) && (minor <= base->amc_minor);

	for (i = 0; i < sizeof(amc_compat_table) / sizeof(amc_compat_table[0]); i++) {
		if ((amc_compat_table[i].major == major) && (amc_compat_table[i].minor == minor))
			return true;
	}

	return false;
}

/*
 * Build the payload of a data request.
 */
int ami_base_encode_payload(const struct ami_base *base, const struct ami_data_payload *in,
	void *out, size_t out_len)
{
	if (out_len < base->data_payload_len)
		return -EINVAL;

	if (base == &aved_base) {
		struct aved_data_payload wire;

		/* These bits mean something else to this AMC */
		if (in->program_pdi || in->program_apu_pdi || in->program_rpu_pdi)
			return -EOPNOTSUPP;

		if (in->chunk_size > 0xFFFF)
			return -EINVAL;

		memset(&wire, 0, sizeof(wire));
		wire.address = in->address;
		wire.size = in->size;
		wire.src_partition = in->src_partition;
		wire.dest_partition = in->dest_partition;
		wire.partition_sel = in->partition;
		wire.update_fpt = in->update_fpt;
		wire.boot_device = in->boot_device;
		wire.src_device = in->src_device;
		wire.dest_device = in->dest_device;
		wire.last_chunk = in->last_chunk;
		wire.chunk = in->chunk;
		wire.chunk_size = in->chunk_size;
		memcpy(out, &wire, sizeof(wire));
	} else {
		struct amr_data_payload wire;

		memset(&wire, 0, sizeof(wire));
		wire.address = in->address;
		wire.size = in->size;
		wire.src_partition = in->src_partition;
		wire.dest_partition = in->dest_partition;
		wire.partition_sel = in->partition;
		wire.update_fpt = in->update_fpt;
		wire.program_pdi = in->program_pdi;
		wire.boot_device = in->boot_device;
		wire.src_device = in->src_device;
		wire.dest_device = in->dest_device;
		wire.program_apu_pdi = in->program_apu_pdi;
		wire.program_rpu_pdi = in->program_rpu_pdi;
		wire.last_chunk = in->last_chunk;
		wire.chunk = in->chunk;
		wire.chunk_size = in->chunk_size;
		memcpy(wire.pdi_md5, in->pdi_md5, sizeof(wire.pdi_md5));
		wire.pdi_size = in->pdi_size;
		memcpy(out, &wire, sizeof(wire));
	}

	return base->data_payload_len;
}

/*
 * Read one partition of the FPT SDR.
 */
int ami_base_parse_fpt_record(const struct ami_base *base, const uint8_t *rec, size_t len,
	struct fpt_partition *out)
{
	if (len < base->fpt_record_len)
		return -EINVAL;

	memset(out, 0, sizeof(*out));
	memcpy(out, rec, base->fpt_record_len);
	return 0;
}

/*
 * Read the table at the start of the shared memory.
 */
int ami_base_parse_shared_mem(const struct ami_base *base, const uint8_t *raw, size_t len,
	struct amc_shared_mem *out)
{
	if (len < base->shared_mem_len)
		return -EINVAL;

	/* Without the UUID entry, everything behind it moves forward */
	memset(out, 0, sizeof(*out));
	memcpy(out, raw, base->log_index_offset);
	memcpy(&out->log_msg, &raw[base->log_index_offset],
		base->shared_mem_len - base->log_index_offset);
	return 0;
}

/*
 * Get the position of the boot tag in an image.
 */
void ami_base_boot_tag(const struct ami_base *base, const uint8_t *img, uint32_t size,
	uint32_t *chunk, uint32_t *offset)
{
	/* Bus width detection word and the boot tag "XLNX", both little endian */
	static const uint8_t header[] = { 0x66, 0x55, 0x99, 0xAA, 0x58, 0x4E, 0x4C, 0x58 };
	uint32_t tag = BOOT_TAG_OFFSET;
	uint32_t pos;

	for (pos = 0; pos <= PDI_LAST_POSITION; pos += PDI_ALIGNMENT) {
		if (size < pos + PDI_HEADER_OFFSET + sizeof(header))
			break;

		if (memcmp(&img[pos + PDI_HEADER_OFFSET], header, sizeof(header)) == 0) {
			tag = pos + BOOT_TAG_OFFSET;
			break;
		}
	}

	*chunk = tag / base->pdi_chunk_bytes;
	*offset = tag % base->pdi_chunk_bytes;
}

/*
 * Decode one entry of the VSEC table.
 */
void ami_base_parse_vsec_entry(uint32_t row0, uint32_t row1, struct ami_vsec_entry *out)
{
	out->type = row0 & 0xFF;
	out->bar = (row0 >> 13) & 0x07;
	out->addr = ((uint64_t)row1 << 16) | (row0 >> 16);
}
