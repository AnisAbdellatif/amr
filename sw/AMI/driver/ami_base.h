// SPDX-License-Identifier: GPL-2.0-only
/*
 * ami_base.h - This file contains the differences between AVED and AMR cards.
 *
 * Copyright (c) 2026 Advanced Micro Devices, Inc. All rights reserved.
 */

#ifndef AMI_BASE_H
#define AMI_BASE_H

/* No register access in this file: the unit tests build it in user space */
#ifdef __KERNEL__
#include <linux/types.h>
#else
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#endif

#define MD5_SIZE			16
#define AMI_DATA_PAYLOAD_MAX		48	/* Largest data_payload_len */


/******************************************************************************************/
/* Structs                                                                                */
/******************************************************************************************/

/**
 * struct ami_base - What the driver has to know about the base design of a card.
 * @name: Name of the base design, shown in sysfs
 * @bar0_len: Exact size of BAR0, identifies the base design
 * @gcq_major: sGCQ major version of the AMC
 * @gcq_minor: sGCQ minor version of the AMC
 * @amc_major: Newest AMC major version which is supported
 * @amc_minor: Newest AMC minor version which is supported
 * @pdi_chunk_bytes: Size of one PDI download chunk
 * @pdi_buffer_bytes: Size of the AMC memory for a partition copy, 0 if it uses the shared memory
 * @request_timeout_ms: Timeout of a normal request
 * @download_timeout_ms: Timeout of one PDI download chunk
 * @data_payload_len: Length of the data request payload, also the longest payload
 * @fpt_record_len: Length of one partition in the FPT SDR
 * @shared_mem_len: Length of the table at the start of the shared memory
 * @log_index_offset: Offset of the log message index in this table
 * @max_empty_sdr: Number of SDRs which may be empty on a healthy card
 * @has_vsec: The endpoints are listed in the PCIe VSEC table
 * @has_gcq_irq: The sGCQ interrupt must be switched off, because the driver polls
 * @has_gpio_reset: The GPIO which reboots the card on a hot reset must be cleared
 * @has_live_pdi: The AMC can load a PDI without writing it to flash
 * @has_set_fpt: The AMC can change a single FPT partition
 */
struct ami_base {
	const char	*name;
	uint64_t	bar0_len;
	uint8_t		gcq_major;
	uint8_t		gcq_minor;
	uint8_t		amc_major;
	uint8_t		amc_minor;
	uint32_t	pdi_chunk_bytes;
	uint32_t	pdi_buffer_bytes;
	uint32_t	request_timeout_ms;
	uint32_t	download_timeout_ms;
	uint32_t	data_payload_len;
	uint32_t	fpt_record_len;
	uint32_t	shared_mem_len;
	uint32_t	log_index_offset;
	uint8_t		max_empty_sdr;
	bool		has_vsec;
	bool		has_gcq_irq;
	bool		has_gpio_reset;
	bool		has_live_pdi;
	bool		has_set_fpt;
};

/**
 * struct ami_data_payload - The fields of a data request, independent of the base design.
 * @address: Address of the data in the memory of the AMC
 * @size: Data size
 * @src_device: Boot device to copy from
 * @src_partition: Partition to copy from
 * @dest_device: Boot device to copy to
 * @dest_partition: Partition to copy to
 * @boot_device: Target boot device of a download
 * @partition: Partition to flash or to boot
 * @update_fpt: The image contains an FPT
 * @program_pdi: Load the PDI, don't write it to flash
 * @program_apu_pdi: Same, for the APU
 * @program_rpu_pdi: Same, for the RPU
 * @last_chunk: 1 for the last data chunk
 * @chunk: Current chunk
 * @chunk_size: Chunk size in KB
 * @pdi_md5: MD5 checksum of the PDI file
 * @pdi_size: Size of the PDI file in bytes
 */
struct ami_data_payload {
	uint64_t	address;
	uint32_t	size;
	uint32_t	src_device;
	uint32_t	src_partition;
	uint32_t	dest_device;
	uint32_t	dest_partition;
	uint32_t	boot_device;
	uint32_t	partition;
	bool		update_fpt;
	bool		program_pdi;
	bool		program_apu_pdi;
	bool		program_rpu_pdi;
	uint16_t	last_chunk;
	uint16_t	chunk;
	uint32_t	chunk_size;
	uint8_t		pdi_md5[MD5_SIZE];
	uint32_t	pdi_size;
};

/**
 * struct ami_vsec_entry - One endpoint of the VSEC table.
 * @type: Endpoint type
 * @bar: Index of the BAR
 * @addr: Offset in the BAR
 */
struct ami_vsec_entry {
	uint8_t		type;
	uint8_t		bar;
	uint64_t	addr;
};

/**
 * struct fpt_partition - A single flash partition.
 * @type: Partition type
 * @base_addr: Partition base address
 * @size: Partition size
 * @pdi_md5: MD5 checksum of the pdi file
 * @pdi_size: Size of the pdi file
 * @flags: Partition flags
 */
struct fpt_partition {
	uint32_t type;
	uint32_t base_addr;
	uint32_t size;
	uint8_t  pdi_md5[MD5_SIZE];
	uint32_t pdi_size;
	uint32_t flags;
};

/**
 * struct amc_ring_buffer - Stores ring buffer information - part of the partition table.
 * @ring_buf_off:    the offset of gcq ring buffer initialized by gcq server
 * @ring_buf_len:    the length of gcq ring buffer initialized by gcq server
 */
struct amc_ring_buffer {
	uint32_t	ring_buf_off;
	uint32_t	ring_buf_len;
};

/**
 * struct amc_status - Stores AMC status information - part of the partition table.
 * @amc_status_off:     the offset of amc device status
 * @amc_status_len:     the length of amc device status
 */
struct amc_status {
	uint32_t	amc_status_off;
	uint32_t	amc_status_len;
};

/**
 * struct amc_uuid - Stores AMC UUID information - part of the partition table.
 * @amc_uuid_off:     the offset of amc device status
 * @amc_uuid_len:     the length of amc device status
 */
struct amc_uuid {
	uint32_t	amc_uuid_off;
	uint32_t	amc_uuid_len;
};

/**
 * struct amc_log_msg - Stores AMC logs and information - part of the partition table.
 * @log_msg_index:      the current index of ring buffer log
 * @log_msg_buf_off:    the offset of dbg log
 * @log_msg_buf_len:    the length of dbg log
 */
struct amc_log_msg {
	uint32_t	log_msg_index;
	uint32_t	log_msg_buf_off;
	uint32_t	log_msg_buf_len;
};

/**
 * struct amc_data - Stores AMC status information - part of the partition table.
 * @amc_data_start:     the offset of data buffer started
 * @amc_data_end:       the offset of data buffer ended
 */
struct amc_data {
	uint32_t	amc_data_start;
	uint32_t	amc_data_end;
};

/**
 * struct amc_shared_mem - sGCQ memory partition table, should be positioned at shared memory offset 0,
 *     and initialized by AMC software on RPU device.
 * We use the memory partition table for sharing info between host and RPU.
 * Including:
 * @amc_magic_no:       magic number.
 * @amc_ring_buf:       ring buffer struct.
 * @amc_status:         amc status struct.
 * @amc_uuid:           amc uuid struct.
 * @amc_log_msg:        amc log struct.
 * @amc_data:           amc data struct.
 */
struct amc_shared_mem {
	uint32_t		amc_magic_no;
	struct amc_ring_buffer	ring_buf;
	struct amc_status	status;
	struct amc_uuid		uuid;
	struct amc_log_msg	log_msg;
	struct amc_data		data;
};


/******************************************************************************************/
/* Public Functions                                                                       */
/******************************************************************************************/

/**
 * ami_base_detect() - Find the base design of a card.
 * @bar0_len: Size of BAR0.
 *
 * The AMC version and the magic number of the shared memory are the same on
 * both, so they can't tell them apart.
 *
 * Return: the base design or NULL if the card is not known.
 */
const struct ami_base *ami_base_detect(uint64_t bar0_len);

/**
 * ami_base_amc_is_supported() - Check if an AMC version works with this driver.
 * @base: The base design.
 * @major: The AMC major version.
 * @minor: The AMC minor version.
 *
 * Return: true if the AMC version is supported.
 */
bool ami_base_amc_is_supported(const struct ami_base *base, uint16_t major, uint16_t minor);

/**
 * ami_base_encode_payload() - Build the payload of a data request.
 * @base: The base design.
 * @in: The fields of the request.
 * @out: Buffer for the payload.
 * @out_len: Size of the buffer.
 *
 * Return: number of payload bytes or negative error code.
 */
int ami_base_encode_payload(const struct ami_base *base, const struct ami_data_payload *in,
	void *out, size_t out_len);

/**
 * ami_base_parse_fpt_record() - Read one partition of the FPT SDR.
 * @base: The base design.
 * @rec: Start of the record.
 * @len: Number of bytes left in the SDR.
 * @out: The partition. Fields which the AMC doesn't send are 0.
 *
 * Return: 0 or negative error code.
 */
int ami_base_parse_fpt_record(const struct ami_base *base, const uint8_t *rec, size_t len,
	struct fpt_partition *out);

/**
 * ami_base_parse_shared_mem() - Read the table at the start of the shared memory.
 * @base: The base design.
 * @raw: Copy of the table.
 * @len: Length of the copy.
 * @out: The table. The UUID entry is 0 on AVED.
 *
 * Return: 0 or negative error code.
 */
int ami_base_parse_shared_mem(const struct ami_base *base, const uint8_t *raw, size_t len,
	struct amc_shared_mem *out);

/**
 * ami_base_boot_tag() - Get the position of the boot tag in an image.
 * @base: The base design of the card.
 * @img: The image. With an FPT, it can be for the other base design.
 * @size: Size of the image.
 * @chunk: Download chunk which contains the tag.
 * @offset: Offset of the tag in this chunk.
 *
 * An image without a bootable PDI gets the position for a PDI at its start.
 *
 * Return: None.
 */
void ami_base_boot_tag(const struct ami_base *base, const uint8_t *img, uint32_t size,
	uint32_t *chunk, uint32_t *offset);

/**
 * ami_base_parse_vsec_entry() - Decode one entry of the VSEC table.
 * @row0: First word of the entry.
 * @row1: Second word of the entry.
 * @out: The decoded entry.
 *
 * Return: None.
 */
void ami_base_parse_vsec_entry(uint32_t row0, uint32_t row1, struct ami_vsec_entry *out);

#endif /* AMI_BASE_H */
