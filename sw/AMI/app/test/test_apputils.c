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
#include <unistd.h>
#include <cmocka.h>

#include "apputils.h"

/* Referenced by apputils.c but not exercised here. */
struct app_option* find_app_option(const int val, struct app_option *options)
{
	return NULL;
}

int ami_dev_get_state(ami_device *dev, char buf[AMI_DEV_STATE_SIZE])
{
	return AMI_STATUS_ERROR;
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

int main(void)
{
	const struct CMUnitTest tests[] = {
		cmocka_unit_test(test_parse_number),
		cmocka_unit_test(test_read_hex_data),
		cmocka_unit_test(test_snapshot_file),
	};

	return cmocka_run_group_tests(tests, NULL, NULL);
}
