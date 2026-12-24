// SPDX-License-Identifier: GPL-2.0-only
/*
 * test_vfio_gcq.c - Unit test file for the userspace (VFIO) command path
 *
 * Copyright (c) 2026 Advanced Micro Devices, Inc. All rights reserved.
 */

/* Standard includes */
#include <stdarg.h>
#include <stddef.h>
#include <setjmp.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>

/* External includes */
#include "cmocka.h"

/* VFIO library includes */
#include "ami_sdr.h"

#define ARRAY_LEN(a)	(sizeof(a) / sizeof((a)[0]))

/*****************************************************************************/
/* SDR replies                                                               */
/*****************************************************************************/

static uint8_t sdr[2048];
static size_t sdr_len;

static void put(const void *data, size_t len)
{
	assert_true(sdr_len + len <= sizeof(sdr));
	memcpy(&sdr[sdr_len], data, len);
	sdr_len += len;
}

static void put_u8(uint8_t val)
{
	put(&val, 1);
}

static void put_header(uint8_t type, uint8_t num_records)
{
	const uint8_t hdr[] = { type, 1, num_records, 0xFF, 0 };

	sdr_len = 0;
	put(hdr, sizeof(hdr));
}

/* A value or limit: @fill in every byte */
static void put_fill(uint8_t fill, size_t len)
{
	while (len--)
		put_u8(fill);
}

/* The order is the one of the firmware (asdm.c): limits, status, average, maximum */
static void put_record(uint8_t id, const char *name, uint8_t value_len, uint8_t thresholds)
{
	int i = 0;

	put_u8(id);
	put_u8((3 << 6) | strlen(name));
	put(name, strlen(name));
	put_u8(value_len);
	put_fill(0x10, value_len);
	put_u8((3 << 6) | 1);
	put("C", 1);
	put_u8((uint8_t)-3);
	put_u8(thresholds);

	/* Lower fatal, critical, warning, then upper fatal, critical, warning */
	for (i = 0; i < 6; i++) {
		static const uint8_t order[] = { 0x20, 0x10, 0x08, 0x04, 0x02, 0x01 };

		if (thresholds & order[i])
			put_fill(order[i], value_len);
	}

	put_u8(1);

	if (thresholds & 0x40)
		put_fill(0x40, value_len);
	if (thresholds & 0x80)
		put_fill(0x80, value_len);
}

static void test_sdr_record(void **state)
{
	static const char long_name[] = "A sensor name of 34 characters....";
	const uint8_t warn[4] = { 0x01, 0x01, 0x01, 0x01 };
	const uint8_t lcrit[4] = { 0x10, 0x10, 0x10, 0x10 };
	const uint8_t none[4] = { 0 };
	struct sdr_repo repo = { 0 };

	(void)state;

	put_header(0xC1, 2);
	put_record(1, long_name, 4, 0x01 | 0x10);
	put_record(2, "next", 2, 0);
	put("END", 3);

	assert_int_equal(ami_parse_sdr(sdr, sdr_len, &repo), 0);
	assert_string_equal((const char *)repo.records[0].name, long_name);
	assert_int_equal(repo.records[0].name_len, strlen(long_name));
	assert_int_equal(repo.records[0].name_type, SDR_VALUE_TYPE_ASCII);
	assert_int_equal(repo.records[0].value_len, 4);
	assert_memory_equal(repo.records[0].upper_warn_limit, warn, 4);
	assert_memory_equal(repo.records[0].lower_crit_limit, lcrit, 4);
	assert_memory_equal(repo.records[0].lower_fatal_limit, none, 4);
	assert_memory_equal(repo.records[0].upper_crit_limit, none, 4);
	assert_int_equal(repo.records[1].id, 2);
	assert_string_equal((const char *)repo.records[1].name, "next");
	assert_int_equal(repo.records[1].sensor_status, 1);

	ami_free_sdr_repo(&repo);
	assert_null(repo.records);
}

/* Longer values than a limit can hold: nothing past the limit is written. */
static void test_sdr_long_value(void **state)
{
	struct sdr_repo repo = { 0 };

	(void)state;

	put_header(0xC4, 2);
	put_record(1, "a", 63, 0xFF);
	put_record(2, "b", 4, 0);
	put("END", 3);

	assert_int_equal(ami_parse_sdr(sdr, sdr_len, &repo), 0);
	assert_int_equal(repo.records[0].value_len, SDR_THRESHOLD_MAX_LEN);
	assert_int_equal(repo.records[0].sensor_status, 1);
	assert_int_equal(repo.records[0].min[0], 0);
	assert_int_equal(repo.records[0].avg[3], 0x40);
	assert_int_equal(repo.records[0].max[3], 0x80);
	assert_int_equal(repo.records[1].id, 2);
	assert_string_equal((const char *)repo.records[1].name, "b");

	ami_free_sdr_repo(&repo);
}

/* Whatever is missing at the end, the reply is refused and nothing is left. */
static void test_sdr_truncated(void **state)
{
	static const uint8_t types[] = { 0xC0, 0xC1, 0xF0 };
	struct sdr_repo repo = { 0 };
	size_t i = 0;
	size_t len = 0;

	(void)state;

	for (i = 0; i < ARRAY_LEN(types); i++) {
		put_header(types[i], 1);

		if (types[i] == 0xC0) {
			put_fill(1, 17 * 3);
		} else if (types[i] == 0xC1) {
			put_record(1, "name", 4, 0xFF);
			put("END", 3);
		} else {
			const uint8_t fpt[] = { 1, 128, 128, 1 };

			put(fpt, sizeof(fpt));
			put_fill(1, 36);
			put(fpt, sizeof(fpt));
			put_fill(1, 36);
		}

		for (len = 0; len < sdr_len; len++) {
			assert_int_equal(ami_parse_sdr(sdr, len, &repo), -1);
			assert_null(repo.records);
			assert_int_equal(repo.num_records, 0);
		}

		assert_int_equal(ami_parse_sdr(sdr, sdr_len, &repo), 0);
		ami_free_sdr_repo(&repo);
	}
}

/* A board info field may be longer than its buffer, the next one still fits. */
static void test_sdr_board_info(void **state)
{
	struct sdr_repo repo = { 0 };
	int i = 0;

	(void)state;

	put_header(0xC0, 1);
	put_u8(3);
	put_u8(200);
	put_fill('x', 200);
	for (i = 1; i < 17; i++) {
		put_u8(3);
		put_u8(1);
		put_u8('a' + i);
	}

	assert_int_equal(ami_parse_sdr(sdr, sdr_len, &repo), 0);
	assert_int_equal(repo.bd_info->eeprom_version.len, SDR_VALUE_MAX_LEN - 1);
	assert_int_equal(repo.bd_info->eeprom_version.bytes[SDR_VALUE_MAX_LEN - 1], 0);
	assert_string_equal((const char *)repo.bd_info->product_name.bytes, "b");
	assert_string_equal((const char *)repo.bd_info->mfg_part_number.bytes, "q");

	ami_free_sdr_repo(&repo);
}

int main(void)
{
	const struct CMUnitTest tests[] = {
		cmocka_unit_test(test_sdr_record),
		cmocka_unit_test(test_sdr_long_value),
		cmocka_unit_test(test_sdr_truncated),
		cmocka_unit_test(test_sdr_board_info),
	};

	return cmocka_run_group_tests(tests, NULL, NULL);
}
