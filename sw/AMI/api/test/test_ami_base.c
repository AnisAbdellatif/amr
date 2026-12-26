// SPDX-License-Identifier: GPL-2.0-only
/*
 * test_ami_base.c - Unit test file for the AVED/AMR differences of the driver
 *
 * Copyright (c) 2026 Advanced Micro Devices, Inc. All rights reserved.
 *
 * All expected bytes are written by hand from the wire formats of the two AMC
 * firmwares. Don't build them with the structs of the driver.
 */

/* Standard includes */
#include <errno.h>
#include <setjmp.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* External includes */
#include "cmocka.h"

/* Driver includes */
#include "ami_base.h"

#define ARRAY_LEN(a)	(sizeof(a) / sizeof((a)[0]))
#define MIB		(1024ull * 1024)

#define AVED_PAYLOAD	(24)
#define AMR_PAYLOAD	(48)

static const struct ami_base *aved(void)
{
	return ami_base_detect(256 * MIB);
}

static const struct ami_base *amr(void)
{
	return ami_base_detect(8 * MIB);
}

/*****************************************************************************/
/* Detection                                                                 */
/*****************************************************************************/

static void test_detect(void **state)
{
	const uint64_t unknown[] = {
		0, 1, 4 * MIB, 8 * MIB - 1, 8 * MIB + 1, 16 * MIB, 128 * MIB,
		256 * MIB - 1, 256 * MIB + 1, 512 * MIB, (1ull << 32) + 8 * MIB,
		(1ull << 32) + 256 * MIB, UINT64_MAX
	};
	size_t i;

	(void)state;
	assert_non_null(aved());
	assert_non_null(amr());
	assert_string_equal(aved()->name, "aved");
	assert_string_equal(amr()->name, "amr");

	for (i = 0; i < ARRAY_LEN(unknown); i++)
		assert_null(ami_base_detect(unknown[i]));
}

static void test_constants(void **state)
{
	(void)state;
	assert_int_equal(aved()->gcq_major, 1);
	assert_int_equal(aved()->gcq_minor, 1);
	assert_int_equal(aved()->amc_major, 2);
	assert_int_equal(aved()->amc_minor, 4);
	assert_int_equal(aved()->pdi_buffer_bytes, 0);
	assert_int_equal(aved()->pdi_chunk_bytes, 1048576);
	assert_int_equal(aved()->request_timeout_ms, 30000);
	assert_int_equal(aved()->download_timeout_ms, 30000);
	assert_int_equal(aved()->max_empty_sdr, 0);
	assert_true(aved()->has_vsec);
	assert_true(aved()->has_gcq_irq);
	assert_true(aved()->has_gpio_reset);
	assert_false(aved()->has_live_pdi);
	assert_false(aved()->has_set_fpt);

	assert_int_equal(amr()->gcq_major, 1);
	assert_int_equal(amr()->gcq_minor, 0);
	assert_int_equal(amr()->amc_major, 3);
	assert_int_equal(amr()->amc_minor, 1);
	assert_int_equal(amr()->pdi_buffer_bytes, 100663296);
	assert_int_equal(amr()->pdi_chunk_bytes, 6291456);
	assert_int_equal(amr()->request_timeout_ms, 150000);
	assert_int_equal(amr()->download_timeout_ms, 150000);
	assert_int_equal(amr()->max_empty_sdr, 1);
	assert_false(amr()->has_vsec);
	assert_false(amr()->has_gcq_irq);
	assert_false(amr()->has_gpio_reset);
	assert_true(amr()->has_live_pdi);
	assert_true(amr()->has_set_fpt);
}

/* A version is only good for one of the base designs, apart from 2.0 */
static void test_amc_version(void **state)
{
	uint16_t major;
	uint16_t minor;

	(void)state;
	for (major = 0; major < 300; major++) {
		for (minor = 0; minor < 300; minor++) {
			assert_int_equal(ami_base_amc_is_supported(aved(), major, minor),
				(major == 2) && (minor < 5));
			assert_int_equal(ami_base_amc_is_supported(amr(), major, minor),
				((major == 3) && (minor < 2)) || ((major == 2) && (minor == 0)));
		}
	}
}

/*****************************************************************************/
/* Data payload                                                              */
/*****************************************************************************/

static void check_payload(const struct ami_base *base, const struct ami_data_payload *in,
	const uint8_t *expected, size_t len)
{
	uint8_t out[AMR_PAYLOAD + 8];
	size_t i;

	memset(out, 0xA5, sizeof(out));
	assert_int_equal(ami_base_encode_payload(base, in, out, sizeof(out)), len);
	assert_memory_equal(out, expected, len);
	for (i = len; i < sizeof(out); i++)
		assert_int_equal(out[i], 0xA5);
}

/* Only the 32 bits from byte 16 on are set */
static void check_bits(const struct ami_base *base, const struct ami_data_payload *in,
	uint8_t byte16, uint8_t byte17, uint8_t byte18)
{
	uint8_t expected[AMR_PAYLOAD] = { 0 };

	expected[16] = byte16;
	expected[17] = byte17;
	expected[18] = byte18;
	check_payload(base, in, expected, base == aved() ? AVED_PAYLOAD : AMR_PAYLOAD);
}

/* One field at a time, so that swapped bits can't hide */
static void test_payload_bits(void **state)
{
	const struct ami_data_payload none = { 0 };
	const struct ami_data_payload boot_device = { .boot_device = 1 };
	const struct ami_data_payload src_device = { .src_device = 1 };
	const struct ami_data_payload dest_device = { .dest_device = 1 };
	const struct ami_data_payload src_partition = { .src_partition = 0xF };
	const struct ami_data_payload dest_partition = { .dest_partition = 0xF };
	const struct ami_data_payload partition = { .partition = 0xF };
	const struct ami_data_payload update_fpt = { .update_fpt = true };

	(void)state;
	check_bits(aved(), &none, 0x00, 0x00, 0x00);
	check_bits(aved(), &src_partition, 0x0F, 0x00, 0x00);
	check_bits(aved(), &dest_partition, 0xF0, 0x00, 0x00);
	check_bits(aved(), &partition, 0x00, 0x0F, 0x00);
	check_bits(aved(), &update_fpt, 0x00, 0x10, 0x00);
	check_bits(aved(), &boot_device, 0x00, 0x20, 0x00);
	check_bits(aved(), &src_device, 0x00, 0x40, 0x00);
	check_bits(aved(), &dest_device, 0x00, 0x80, 0x00);

	check_bits(amr(), &none, 0x00, 0x00, 0x00);
	check_bits(amr(), &src_partition, 0x0F, 0x00, 0x00);
	check_bits(amr(), &dest_partition, 0xF0, 0x00, 0x00);
	check_bits(amr(), &partition, 0x00, 0x0F, 0x00);
	check_bits(amr(), &update_fpt, 0x00, 0x10, 0x00);
	check_bits(amr(), &boot_device, 0x00, 0x40, 0x00);
	check_bits(amr(), &src_device, 0x00, 0x80, 0x00);
	check_bits(amr(), &dest_device, 0x00, 0x00, 0x01);
}

static void test_payload_live_pdi(void **state)
{
	const struct ami_data_payload live[] = {
		{ .program_pdi = true },
		{ .program_apu_pdi = true },
		{ .program_rpu_pdi = true },
	};
	uint8_t out[AMR_PAYLOAD];
	size_t i;

	(void)state;
	check_bits(amr(), &live[0], 0x00, 0x20, 0x00);
	check_bits(amr(), &live[1], 0x00, 0x00, 0x02);
	check_bits(amr(), &live[2], 0x00, 0x00, 0x04);

	/* Bit 13 is the boot device on AVED: this would write to flash */
	for (i = 0; i < ARRAY_LEN(live); i++)
		assert_int_equal(ami_base_encode_payload(aved(), &live[i], out, sizeof(out)),
			-EOPNOTSUPP);
}

static void test_payload_all_fields(void **state)
{
	struct ami_data_payload in = {
		.address = 0x1122334455667788ull,
		.size = 0xA1B2C3D4,
		.src_partition = 0x3,
		.dest_partition = 0x5,
		.partition = 0x9,
		.boot_device = 1,
		.src_device = 1,
		.dest_device = 1,
		.update_fpt = true,
		.last_chunk = 1,
		.chunk = 0x1234,
		.chunk_size = 0x8001,
		.pdi_md5 = {
			0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17,
			0x18, 0x19, 0x1A, 0x1B, 0x1C, 0x1D, 0x1E, 0x1F
		},
		.pdi_size = 0xE1E2E3E4,
	};
	const uint8_t aved_bytes[AVED_PAYLOAD] = {
		0x88, 0x77, 0x66, 0x55, 0x44, 0x33, 0x22, 0x11,	/* address */
		0xD4, 0xC3, 0xB2, 0xA1,				/* size */
		0x00, 0x00, 0x00, 0x00,				/* remaining size */
		0x53, 0xF9, 0x00, 0x00,				/* partitions and devices */
		0x69, 0x24,					/* last chunk, chunk */
		0x01, 0x80,					/* chunk size */
	};
	const uint8_t amr_bytes[AMR_PAYLOAD] = {
		0x88, 0x77, 0x66, 0x55, 0x44, 0x33, 0x22, 0x11,
		0xD4, 0xC3, 0xB2, 0xA1,
		0x00, 0x00, 0x00, 0x00,
		0x53, 0xF9, 0x07, 0x00,
		0x69, 0x24, 0x00, 0x00,
		0x01, 0x80, 0x00, 0x00,				/* chunk size */
		0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17,	/* MD5 */
		0x18, 0x19, 0x1A, 0x1B, 0x1C, 0x1D, 0x1E, 0x1F,
		0xE4, 0xE3, 0xE2, 0xE1,				/* PDI size */
	};

	(void)state;
	check_payload(aved(), &in, aved_bytes, sizeof(aved_bytes));

	in.program_pdi = true;
	in.program_apu_pdi = true;
	in.program_rpu_pdi = true;
	check_payload(amr(), &in, amr_bytes, sizeof(amr_bytes));
}

static void test_payload_chunk(void **state)
{
	struct ami_data_payload in = { .chunk = 0x7FFF };
	uint8_t expected[AMR_PAYLOAD] = { 0 };

	(void)state;
	expected[20] = 0xFE;
	expected[21] = 0xFF;
	check_payload(aved(), &in, expected, AVED_PAYLOAD);
	check_payload(amr(), &in, expected, AMR_PAYLOAD);

	in.chunk = 0;
	in.last_chunk = 1;
	expected[20] = 0x01;
	expected[21] = 0x00;
	check_payload(aved(), &in, expected, AVED_PAYLOAD);
	check_payload(amr(), &in, expected, AMR_PAYLOAD);
}

static void test_payload_chunk_size(void **state)
{
	struct ami_data_payload in = { .chunk_size = 0xFFFF };
	uint8_t expected[AMR_PAYLOAD] = { 0 };
	uint8_t out[AMR_PAYLOAD];

	(void)state;
	expected[22] = 0xFF;
	expected[23] = 0xFF;
	check_payload(aved(), &in, expected, AVED_PAYLOAD);

	in.chunk_size = 0x10000;
	assert_int_equal(ami_base_encode_payload(aved(), &in, out, sizeof(out)), -EINVAL);

	memset(expected, 0, sizeof(expected));
	expected[26] = 0x01;
	check_payload(amr(), &in, expected, AMR_PAYLOAD);
}

static void test_payload_buffer_too_small(void **state)
{
	const struct ami_data_payload in = { 0 };
	uint8_t out[AMR_PAYLOAD];

	(void)state;
	assert_int_equal(ami_base_encode_payload(aved(), &in, out, AVED_PAYLOAD - 1), -EINVAL);
	assert_int_equal(ami_base_encode_payload(aved(), &in, out, AVED_PAYLOAD), AVED_PAYLOAD);
	assert_int_equal(ami_base_encode_payload(amr(), &in, out, AMR_PAYLOAD - 1), -EINVAL);
	assert_int_equal(ami_base_encode_payload(amr(), &in, out, AMR_PAYLOAD), AMR_PAYLOAD);
}

/*****************************************************************************/
/* Flash partition table                                                     */
/*****************************************************************************/

static const uint8_t fpt_bytes[36] = {
	0x01, 0x0E, 0x00, 0x00,				/* type */
	0x00, 0x00, 0x02, 0x00,				/* base address */
	0x00, 0x00, 0xFE, 0x07,				/* size */
	0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27,	/* MD5 */
	0x28, 0x29, 0x2A, 0x2B, 0x2C, 0x2D, 0x2E, 0x2F,
	0x44, 0x33, 0x22, 0x11,				/* PDI size */
	0x05, 0x00, 0x00, 0x80,				/* flags */
};

static void test_fpt_record(void **state)
{
	const uint8_t no_md5[MD5_SIZE] = { 0 };
	struct fpt_partition part;

	(void)state;
	assert_int_equal(aved()->fpt_record_len, 12);
	memset(&part, 0xA5, sizeof(part));
	assert_int_equal(ami_base_parse_fpt_record(aved(), fpt_bytes, 12, &part), 0);
	assert_int_equal(part.type, 0xE01);
	assert_int_equal(part.base_addr, 0x20000);
	assert_int_equal(part.size, 0x7FE0000);
	assert_memory_equal(part.pdi_md5, no_md5, MD5_SIZE);
	assert_int_equal(part.pdi_size, 0);
	assert_int_equal(part.flags, 0);

	/* The next record follows directly, it must not end up in this one */
	memset(&part, 0xA5, sizeof(part));
	assert_int_equal(ami_base_parse_fpt_record(aved(), fpt_bytes, 36, &part), 0);
	assert_memory_equal(part.pdi_md5, no_md5, MD5_SIZE);
	assert_int_equal(part.flags, 0);

	assert_int_equal(amr()->fpt_record_len, 36);
	memset(&part, 0xA5, sizeof(part));
	assert_int_equal(ami_base_parse_fpt_record(amr(), fpt_bytes, 36, &part), 0);
	assert_int_equal(part.type, 0xE01);
	assert_int_equal(part.base_addr, 0x20000);
	assert_int_equal(part.size, 0x7FE0000);
	assert_memory_equal(part.pdi_md5, &fpt_bytes[12], MD5_SIZE);
	assert_int_equal(part.pdi_size, 0x11223344);
	assert_int_equal(part.flags, 0x80000005);
}

static void test_fpt_record_too_short(void **state)
{
	struct fpt_partition part;

	(void)state;
	assert_int_equal(ami_base_parse_fpt_record(aved(), fpt_bytes, 0, &part), -EINVAL);
	assert_int_equal(ami_base_parse_fpt_record(aved(), fpt_bytes, 11, &part), -EINVAL);
	assert_int_equal(ami_base_parse_fpt_record(amr(), fpt_bytes, 12, &part), -EINVAL);
	assert_int_equal(ami_base_parse_fpt_record(amr(), fpt_bytes, 35, &part), -EINVAL);
}

/*****************************************************************************/
/* Shared memory table                                                       */
/*****************************************************************************/

/* Every word has its own number; the first is the magic number */
static const uint8_t shared_mem_bytes[48] = {
	0x30, 0x52, 0x4D, 0x56, 0x01, 0, 0, 0, 0x02, 0, 0, 0, 0x03, 0, 0, 0,
	0x04, 0, 0, 0, 0x05, 0, 0, 0, 0x06, 0, 0, 0, 0x07, 0, 0, 0,
	0x08, 0, 0, 0, 0x09, 0, 0, 0, 0x0A, 0, 0, 0, 0x0B, 0, 0, 0,
};

static void test_shared_mem(void **state)
{
	struct amc_shared_mem mem;

	(void)state;
	assert_int_equal(aved()->shared_mem_len, 40);
	assert_int_equal(aved()->log_index_offset, 20);
	memset(&mem, 0xA5, sizeof(mem));
	assert_int_equal(ami_base_parse_shared_mem(aved(), shared_mem_bytes, 40, &mem), 0);
	assert_int_equal(mem.amc_magic_no, 0x564D5230);
	assert_int_equal(mem.ring_buf.ring_buf_off, 1);
	assert_int_equal(mem.ring_buf.ring_buf_len, 2);
	assert_int_equal(mem.status.amc_status_off, 3);
	assert_int_equal(mem.status.amc_status_len, 4);
	assert_int_equal(mem.uuid.amc_uuid_off, 0);
	assert_int_equal(mem.uuid.amc_uuid_len, 0);
	assert_int_equal(mem.log_msg.log_msg_index, 5);
	assert_int_equal(mem.log_msg.log_msg_buf_off, 6);
	assert_int_equal(mem.log_msg.log_msg_buf_len, 7);
	assert_int_equal(mem.data.amc_data_start, 8);
	assert_int_equal(mem.data.amc_data_end, 9);

	assert_int_equal(amr()->shared_mem_len, 48);
	assert_int_equal(amr()->log_index_offset, 28);
	memset(&mem, 0xA5, sizeof(mem));
	assert_int_equal(ami_base_parse_shared_mem(amr(), shared_mem_bytes, 48, &mem), 0);
	assert_int_equal(mem.amc_magic_no, 0x564D5230);
	assert_int_equal(mem.ring_buf.ring_buf_off, 1);
	assert_int_equal(mem.ring_buf.ring_buf_len, 2);
	assert_int_equal(mem.status.amc_status_off, 3);
	assert_int_equal(mem.status.amc_status_len, 4);
	assert_int_equal(mem.uuid.amc_uuid_off, 5);
	assert_int_equal(mem.uuid.amc_uuid_len, 6);
	assert_int_equal(mem.log_msg.log_msg_index, 7);
	assert_int_equal(mem.log_msg.log_msg_buf_off, 8);
	assert_int_equal(mem.log_msg.log_msg_buf_len, 9);
	assert_int_equal(mem.data.amc_data_start, 10);
	assert_int_equal(mem.data.amc_data_end, 11);
}

static void test_shared_mem_too_short(void **state)
{
	struct amc_shared_mem mem;

	(void)state;
	assert_int_equal(ami_base_parse_shared_mem(aved(), shared_mem_bytes, 39, &mem), -EINVAL);
	assert_int_equal(ami_base_parse_shared_mem(amr(), shared_mem_bytes, 40, &mem), -EINVAL);
	assert_int_equal(ami_base_parse_shared_mem(amr(), shared_mem_bytes, 47, &mem), -EINVAL);
}

/*****************************************************************************/
/* Boot tag                                                                  */
/*****************************************************************************/

static uint8_t image[0x90000];

static void check_boot_tag(const struct ami_base *base, uint32_t size, uint32_t chunk, uint32_t offset)
{
	uint32_t tag_chunk = 0xA5A5A5A5, tag_offset = 0xA5A5A5A5;

	ami_base_boot_tag(base, image, size, &tag_chunk, &tag_offset);
	assert_int_equal(tag_chunk, chunk);
	assert_int_equal(tag_offset, offset);
}

/* The start of a PDI, as in the images of both base designs */
static void put_pdi(uint32_t pos)
{
	memcpy(&image[pos], "\xDD\0\0\0\x44\x33\x22\x11" "\0\0\0\0\0\0\0\0"
		"\x66\x55\x99\xAA" "XNLX", 24);
}

static void test_boot_tag(void **state)
{
	(void)state;
	/* No bootable PDI, for example the PL of an AMR image */
	memset(image, 0, sizeof(image));
	check_boot_tag(aved(), sizeof(image), 0, 0x14);
	check_boot_tag(amr(), sizeof(image), 0, 0x14);
	check_boot_tag(aved(), 1, 0, 0x14);

	/* AMR image with an FPT, on both cards */
	put_pdi(0x80000);
	check_boot_tag(aved(), sizeof(image), 0, 0x80014);
	check_boot_tag(amr(), sizeof(image), 0, 0x80014);
	check_boot_tag(amr(), 0x80018, 0, 0x80014);
	/* Cut off in the header */
	check_boot_tag(amr(), 0x80017, 0, 0x14);

	/* AVED image with an FPT, the PMC takes the first PDI */
	put_pdi(0x8000);
	check_boot_tag(aved(), sizeof(image), 0, 0x8014);
	check_boot_tag(amr(), sizeof(image), 0, 0x8014);

	/* Image without an FPT */
	put_pdi(0);
	check_boot_tag(aved(), sizeof(image), 0, 0x14);
	check_boot_tag(amr(), sizeof(image), 0, 0x14);

	/* Only one of the two words, or not at a position where the PMC looks */
	memset(image, 0, sizeof(image));
	memcpy(&image[0x8014], "XNLX", 4);
	memcpy(&image[0x10010], "\x66\x55\x99\xAA", 4);
	put_pdi(0x4000);
	check_boot_tag(aved(), sizeof(image), 0, 0x14);
}

/*****************************************************************************/
/* VSEC table                                                                */
/*****************************************************************************/

static void check_vsec(uint32_t row0, uint32_t row1, uint8_t type, uint8_t bar, uint64_t addr)
{
	struct ami_vsec_entry entry;

	memset(&entry, 0xA5, sizeof(entry));
	ami_base_parse_vsec_entry(row0, row1, &entry);
	assert_int_equal(entry.type, type);
	assert_int_equal(entry.bar, bar);
	assert_true(entry.addr == addr);
}

static void test_vsec_entry(void **state)
{
	(void)state;
	/* UUID ROM, queue and shared memory as the AVED V80 design has them */
	check_vsec(0x10000050, 0x00000100, 0x50, 0, 0x1001000);
	check_vsec(0x00000054, 0x00000101, 0x54, 0, 0x1010000);
	check_vsec(0x00000055, 0x00000800, 0x55, 0, 0x8000000);
	/* End marker */
	check_vsec(0x000000FF, 0x00000000, 0xFF, 0, 0);
	/* Each field alone, reserved bits are ignored */
	check_vsec(0x0000E000, 0x00000000, 0x00, 7, 0);
	check_vsec(0x00004000, 0x00000000, 0x00, 2, 0);
	check_vsec(0x00001F00, 0x00000000, 0x00, 0, 0);
	check_vsec(0xBEEF0000, 0x00000000, 0x00, 0, 0xBEEF);
	check_vsec(0x00000000, 0xFFFFFFFF, 0x00, 0, 0xFFFFFFFF0000ull);
}

int main(void)
{
	const struct CMUnitTest tests[] = {
		cmocka_unit_test(test_detect),
		cmocka_unit_test(test_constants),
		cmocka_unit_test(test_amc_version),
		cmocka_unit_test(test_payload_bits),
		cmocka_unit_test(test_payload_live_pdi),
		cmocka_unit_test(test_payload_all_fields),
		cmocka_unit_test(test_payload_chunk),
		cmocka_unit_test(test_payload_chunk_size),
		cmocka_unit_test(test_payload_buffer_too_small),
		cmocka_unit_test(test_fpt_record),
		cmocka_unit_test(test_fpt_record_too_short),
		cmocka_unit_test(test_shared_mem),
		cmocka_unit_test(test_shared_mem_too_short),
		cmocka_unit_test(test_boot_tag),
		cmocka_unit_test(test_vsec_entry),
	};

	return cmocka_run_group_tests(tests, NULL, NULL);
}
