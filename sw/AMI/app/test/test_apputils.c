// SPDX-License-Identifier: GPL-2.0-only
/*
 * test_apputils.c - Unit tests for the parsing helpers in apputils.c
 */

#include <stdarg.h>
#include <stddef.h>
#include <setjmp.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>
#include <cmocka.h>

#include "apputils.h"

static const char *card_base = "amr";

/* Referenced by apputils.c but not exercised here. */
struct app_option* find_app_option(const int val, struct app_option *options)
{
	return NULL;
}

int ami_dev_get_state(ami_device *dev, char buf[AMI_DEV_STATE_SIZE])
{
	return AMI_STATUS_ERROR;
}

int ami_dev_get_base(ami_device *dev, const char **name)
{
	*name = card_base;
	return AMI_STATUS_OK;
}

static void test_calc_copy_time(void **state)
{
	ami_device *dev = (ami_device*)&card_base;

	/* For an AMR card: 10396 ms per 4 MiB. */
	card_base = "amr";
	assert_int_equal(calc_copy_time(dev, 0), 1);
	assert_int_equal(calc_copy_time(dev, 1), 11);
	assert_int_equal(calc_copy_time(dev, 4 * 1024 * 1024), 11);
	assert_int_equal(calc_copy_time(dev, 4 * 1024 * 1024 + 1), 21);
	assert_int_equal(calc_copy_time(dev, 128 * 1024 * 1024), 333);

	/* For an AVED card: 800 ms per 32 KiB. */
	card_base = "aved";
	assert_int_equal(calc_copy_time(dev, 0), 1);
	assert_int_equal(calc_copy_time(dev, 32 * 1024), 1);
	assert_int_equal(calc_copy_time(dev, 32 * 1024 + 1), 2);
	assert_int_equal(calc_copy_time(dev, 128 * 1024 * 1024), 3277);
}

static void test_parse_number(void **state)
{
	static const char *bad[] = {
		"", "foo", "1x", "0x", "-1", "+1", " 1", "1 ", "256", "08",
		"18446744073709551616"
	};
	uint64_t value = 7;
	size_t i = 0;

	for (i = 0; i < ARRAY_SIZE(bad); i++) {
		assert_int_equal(parse_number("-p", bad[i], 0, 0, 255, &value),
			EXIT_FAILURE);
		assert_int_equal(value, 7);
	}

	assert_int_equal(parse_number("-l", "0", 0, 1, 255, &value), EXIT_FAILURE);
	assert_int_equal(parse_number("-p", "0xff", 0, 0, 255, &value), EXIT_SUCCESS);
	assert_int_equal(value, 255);
	assert_int_equal(parse_number("-p", "010", 10, 0, 255, &value), EXIT_SUCCESS);
	assert_int_equal(value, 10);
	assert_int_equal(parse_number("-a", "0xffffffffffffffff", 0, 0, UINT64_MAX,
		&value), EXIT_SUCCESS);
	assert_true(value == UINT64_MAX);
}

static int read_lines(const char *content, uint8_t **values, uint32_t *num)
{
	char path[] = "/tmp/test_apputils_XXXXXX";
	int fd = mkstemp(path);
	int ret = EXIT_FAILURE;

	assert_true(fd >= 0);
	assert_int_equal(write(fd, content, strlen(content)), (ssize_t)strlen(content));
	close(fd);
	ret = read_hex_data(path, (void**)values, num, sizeof(uint8_t));
	unlink(path);
	return ret;
}

static void test_read_hex_data(void **state)
{
	uint8_t *values = NULL;
	uint32_t num = 0;

	assert_int_equal(read_lines("0x01\r\n 2 \n0xff", &values, &num), EXIT_SUCCESS);
	assert_int_equal(num, 3);
	assert_int_equal(values[1], 2);
	assert_int_equal(values[2], 0xff);
	free(values);

	assert_int_equal(read_lines("1\nfoo\n", &values, &num), EXIT_FAILURE);
	assert_int_equal(read_lines("1\n\n", &values, &num), EXIT_FAILURE);
	assert_int_equal(read_lines("0x100\n", &values, &num), EXIT_FAILURE);
}

static void test_write_hex_data(void **state)
{
	char path[] = "/tmp/test_apputils_XXXXXX";
	uint32_t values[2048] = { 0x12345678, 1 };
	uint32_t *read = NULL;
	uint32_t num = 0;
	int fd = mkstemp(path);

	assert_true(fd >= 0);
	close(fd);
	assert_int_equal(write_hex_data(path, values, 1, sizeof(uint32_t), false),
		EXIT_SUCCESS);
	assert_int_equal(write_hex_data(path, values + 1, 1, sizeof(uint32_t), true),
		EXIT_SUCCESS);
	assert_int_equal(read_hex_data(path, (void**)&read, &num, sizeof(uint32_t)),
		EXIT_SUCCESS);
	assert_int_equal(num, 2);
	assert_memory_equal(read, values, sizeof(uint32_t) * 2);
	free(read);
	unlink(path);

	/* a full disk is noticed when the file is closed, or earlier */
	assert_int_equal(write_hex_data("/dev/full", values, 1, sizeof(uint32_t), false),
		EXIT_FAILURE);
	assert_int_equal(write_hex_data("/dev/full", values, 2048, sizeof(uint32_t), false),
		EXIT_FAILURE);
}

static void test_snapshot_file(void **state)
{
	char path[] = "/tmp/test_apputils_XXXXXX";
	char snapshot[PATH_MAX] = { 0 };
	char buf[8] = { 0 };
	int src = mkstemp(path);
	int copy = -1;
	FILE *fp = NULL;

	assert_true(src >= 0);
	assert_int_equal(write(src, "before", 6), 6);
	copy = snapshot_file(path, snapshot);
	assert_true(copy >= 0);
	assert_int_equal(pwrite(src, "after!", 6, 0), 6);
	close(src);
	unlink(path);

	fp = fopen(snapshot, "rb");
	assert_non_null(fp);
	assert_int_equal(fread(buf, 1, sizeof(buf), fp), 6);
	assert_string_equal(buf, "before");
	fclose(fp);
	close(copy);
}

static int uuid_from_json(const char *json, char uuid[AMI_LOGIC_UUID_SIZE])
{
	char dir[] = "/tmp/test_apputils_XXXXXX";
	char pdi[PATH_MAX] = { 0 };
	char path[PATH_MAX] = { 0 };
	FILE *fp = NULL;
	int ret = EXIT_FAILURE;

	assert_non_null(mkdtemp(dir));
	snprintf(pdi, PATH_MAX, "%s/design.pdi", dir);
	snprintf(path, PATH_MAX, "%s/version.json", dir);
	fp = fopen(path, "w");
	assert_non_null(fp);
	fputs(json, fp);
	fclose(fp);
	ret = find_logic_uuid(pdi, uuid);
	unlink(path);
	rmdir(dir);
	return ret;
}

#define UUID_JSON(value)	"{\"design\": {\"logic_uuid\": " value "}}"
#define UUID_32			"0123456789abcdef0123456789abcdef"

static void test_read_file_too_large(void **state)
{
	char path[] = "/tmp/ami_test_XXXXXX";
	uint8_t *buf = NULL;
	uint32_t size = 0;
	int fd = mkstemp(path);

	/* A sparse file; its size does not fit into 32 bits. */
	assert_true(fd >= 0);
	assert_int_equal(ftruncate(fd, 0x100000014L), 0);
	assert_int_equal(read_file(path, &buf, &size), EXIT_FAILURE);
	close(fd);
	unlink(path);
}

static void test_find_logic_uuid(void **state)
{
	char uuid[AMI_LOGIC_UUID_SIZE] = { 0 };

	assert_int_equal(uuid_from_json(UUID_JSON("\"" UUID_32 "\""), uuid),
		EXIT_SUCCESS);
	assert_string_equal(uuid, UUID_32);
	assert_int_equal(uuid_from_json(UUID_JSON("\"" UUID_32 "0\""), uuid),
		EXIT_FAILURE);
	assert_int_equal(uuid_from_json(UUID_JSON("12"), uuid), EXIT_FAILURE);
}

/* Look for the parent UUID in the first `size` bytes of a small PDI. */
static int parent_from_pdi(uint32_t *words, size_t size, char uuid[AMI_LOGIC_UUID_SIZE])
{
	char path[PATH_MAX] = "/tmp/test_apputils_XXXXXX";
	int fd = mkstemp(path);
	int ret = EXIT_FAILURE;

	assert_true(fd >= 0);
	assert_int_equal(write(fd, words, size), (ssize_t)size);
	close(fd);
	ret = find_parent_uuid(path, uuid);
	unlink(path);
	return ret;
}

static void test_find_parent_uuid(void **state)
{
	char uuid[AMI_LOGIC_UUID_SIZE] = { 0 };
	uint32_t words[0x70] = {
		[0x04] = 0xAA995566,        /* boot header: ID, offset of the table */
		[0x31] = 0x100,
		[0x40] = 0x00040000,        /* table: version, offset of the image header */
		[0x42] = 0x180 / 4,
		[0x43] = 1,                 /* one partition */
		[0x6a] = 0x59b68233,        /* image header: parent */
	};

	assert_int_equal(parent_from_pdi(words, sizeof(words), uuid), EXIT_SUCCESS);
	assert_string_equal(uuid, "00000000000000000000000059b68233");

	/* cut off in each of the headers */
	assert_int_equal(parent_from_pdi(words, 0, uuid), EXIT_FAILURE);
	assert_int_equal(parent_from_pdi(words, 0x20, uuid), EXIT_FAILURE);
	assert_int_equal(parent_from_pdi(words, 0x110, uuid), EXIT_FAILURE);
	assert_int_equal(parent_from_pdi(words, 0x1b0, uuid), EXIT_FAILURE);

	/* an offset of more than 32 bits is not the one it wraps to */
	words[0x42] += 0x40000000;
	assert_int_equal(parent_from_pdi(words, sizeof(words), uuid), EXIT_FAILURE);
}

static void test_format_mfg_date(void **state)
{
	char str[64] = { 0 };

	/* Local time skips 02:00 to 03:00 on 7 April 1996, UTC does not. */
	assert_int_equal(setenv("TZ", "EST5EDT,M4.1.0,M10.5.0", 1), 0);
	tzset();
	assert_int_equal(format_mfg_date(1, str, sizeof(str)), EXIT_SUCCESS);
	assert_string_equal(str, "Mon Jan  1 00:01:00 1996");
	assert_int_equal(format_mfg_date(31 * 24 * 60, str, sizeof(str)), EXIT_SUCCESS);
	assert_string_equal(str, "Thu Feb  1 00:00:00 1996");
	assert_int_equal(format_mfg_date((97 * 24 + 2) * 60 + 30, str, sizeof(str)),
		EXIT_SUCCESS);
	assert_string_equal(str, "Sun Apr  7 02:30:00 1996");
}

int main(void)
{
	const struct CMUnitTest tests[] = {
		cmocka_unit_test(test_calc_copy_time),
		cmocka_unit_test(test_parse_number),
		cmocka_unit_test(test_read_hex_data),
		cmocka_unit_test(test_write_hex_data),
		cmocka_unit_test(test_snapshot_file),
		cmocka_unit_test(test_read_file_too_large),
		cmocka_unit_test(test_find_logic_uuid),
		cmocka_unit_test(test_find_parent_uuid),
		cmocka_unit_test(test_format_mfg_date),
	};

	return cmocka_run_group_tests(tests, NULL, NULL);
}
