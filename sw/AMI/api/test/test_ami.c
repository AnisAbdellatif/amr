// SPDX-License-Identifier: GPL-2.0-only
/*
 * test_ami.c -  Unit test file for ami.c
 *
 * Copyright (c) 2023-2025 Advanced Micro Devices, Inc. All rights reserved.
 */

/* Standard includes */
#include <stdarg.h>
#include <stddef.h>
#include <setjmp.h>
#include <stdio.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/resource.h>
#include <sys/eventfd.h>
#include <time.h>
#include <pthread.h>
#include <sys/utsname.h>

/* Test includes */
#include "test_harness.h"

/* External includes */
#include "cmocka.h"

/* AMI API includes */
#include "ami_internal.h"
#include "ami_program.h"

/*****************************************************************************/
/* Defines                                                                   */
/*****************************************************************************/

/* Update this when more error codes are added. */
#define MAX_AMI_ERROR (AMI_ERROR_EVER + 1)

/*****************************************************************************/
/* Global variables                                                          */
/*****************************************************************************/

static struct wrapper w_close  = { REAL, REAL, 0, 0 };
static struct wrapper w_open   = { REAL, REAL, 0, 0 };
static struct wrapper w_read   = { REAL, REAL, 0, 0 };

/*****************************************************************************/
/* Redefinitions/Wrapping                                                    */
/*****************************************************************************/

extern int __real_open(const char *pathname, int flags, int mode);

int __wrap_open(const char *pathname, int flags, int mode)
{
	int ret = AMI_LINUX_STATUS_ERROR;

	switch (w_open.current) {
	case OK:
		ret = AMI_LINUX_STATUS_OK;
		break;

	case REAL:
		ret = __real_open(pathname, flags, mode);
		break;

	default:
		break;
	}

	WRAPPER_DONE(open);
	return ret;
}

extern int __real_close(int fd);

int __wrap_close(int fd)
{
	int ret = AMI_LINUX_STATUS_ERROR;

	switch (w_close.current) {
	case OK:
		ret = AMI_LINUX_STATUS_OK;
		break;

	case REAL:
		ret = __real_close(fd);
		break;

	default:
		break;
	}

	WRAPPER_DONE(close);
	return ret;
}

extern ssize_t __real_read(int fildes, void *buf, size_t nbyte);

ssize_t __wrap_read(int fildes, void *buf, size_t nbyte)
{
	ssize_t ret = AMI_LINUX_STATUS_ERROR;

	switch (w_read.current) {
	case OK:
	{
		/* Must use `will_return` if behaviour is set to `OK` */
		char *str = mock_ptr_type(char*);
		memcpy(buf, str, strlen(str));
		ret = strlen(str);
		break;
	}

	case REAL:
		ret = __real_read(fildes, buf, nbyte);
		break;

	default:
		break;
	}

	WRAPPER_DONE(read);
	return ret;
}

/*****************************************************************************/
/* Tests                                                                     */
/*****************************************************************************/

void test_happy_convert_num(void **state)
{
	long num = 0;

	/* Happy path - correct value returned (base 10) */
	assert_int_equal(
		ami_convert_num("123\n", 10, &num),
		AMI_STATUS_OK
	);
	assert_int_equal(num, 123);

	/* Happy path - correct value returned (base 16) */
	assert_int_equal(
		ami_convert_num("10\n", 16, &num),
		AMI_STATUS_OK
	);
	assert_int_equal(num, 16);

	/* Happy path - correct value returned (automatic base) */
	assert_int_equal(
		ami_convert_num("123\n", 0, &num),
		AMI_STATUS_OK
	);
	assert_int_equal(num, 123);

	/* Happy path - correct value returned (automatic base) */
	assert_int_equal(
		ami_convert_num("0x10\n", 0, &num),
		AMI_STATUS_OK
	);
	assert_int_equal(num, 16);

	/* Happy path - no trailing newline */
	assert_int_equal(
		ami_convert_num("-123", 10, &num),
		AMI_STATUS_OK
	);
	assert_int_equal(num, -123);
}

void test_fail_convert_num(void **state)
{
	long num = 0;

	/* Failure path - invalid `out` argument */
	assert_int_equal(
		ami_convert_num("0x10\n", 0, NULL),
		AMI_STATUS_ERROR
	);
	assert_int_equal(ami_last_error, AMI_ERROR_EINVAL);

	/* Failure path - invalid `buf` argument */
	assert_int_equal(
		ami_convert_num(NULL, 0, &num),
		AMI_STATUS_ERROR
	);
	assert_int_equal(ami_last_error, AMI_ERROR_EINVAL);
}

void test_fail_convert_num_format(void **state)
{
	const char *bad[] = { "", "\n", "unknown\n", "123junk", "99999999999999999999\n" };
	long num = 7;
	int i = 0;

	/* Failure path - not a number, or out of range */
	for (i = 0; i < (int)(sizeof(bad) / sizeof(bad[0])); i++) {
		ami_set_last_error(AMI_ERROR_NONE, NULL);
		assert_int_equal(ami_convert_num(bad[i], 10, &num), AMI_STATUS_ERROR);
		assert_int_equal(ami_last_error, AMI_ERROR_EFMT);
		assert_int_equal(num, 7);
	}
}

void test_happy_set_last_error(void **state)
{
	int i = AMI_ERROR_NONE;  /* This will hit the default branch (unkown error) */

	/* Happy path - all error codes set correctly */
	for (i = 0; i < MAX_AMI_ERROR; i++) {
		assert_int_equal(
			ami_set_last_error((enum ami_error)i, NULL),
			AMI_STATUS_OK
		);
		assert_int_equal(ami_last_error, i);
	}

	/* Happy path - all error codes set correctly, with additional context */
	for (i = 0; i < MAX_AMI_ERROR; i++) {
		assert_int_equal(
			ami_set_last_error((enum ami_error)i, "%s", "test"),
			AMI_STATUS_OK
		);
		assert_int_equal(ami_last_error, i);
	}
}

void test_happy_ami_get_driver_version(void **state)
{
	struct ami_version ver = { 0 };

	/* Happy path - all values parsed correctly */
	WRAPPER_ACTION(OK, open);
	WRAPPER_ACTION(OK, read);
	WRAPPER_ACTION(OK, close);
	will_return(__wrap_read, "1.2.3 +4 *1");
	assert_int_equal(
		ami_get_driver_version(&ver),
		AMI_STATUS_OK
	);
	assert_int_equal(ver.major, 1);
	assert_int_equal(ver.minor, 2);
	assert_int_equal(ver.patch, 3);
	assert_int_equal(ver.dev_commits, 4);
	assert_int_equal(ver.status, 1);
}

void test_fail_ami_get_driver_version(void **state)
{
	struct ami_version ver = { 0 };

	/* Failure path - invalid `ami_version` argument */
	assert_int_equal(
		ami_get_driver_version(NULL),
		AMI_STATUS_ERROR
	);
	assert_int_equal(ami_last_error, AMI_ERROR_EINVAL);

	/* Failure path - failed to parse version string */
	WRAPPER_ACTION(OK, open);
	WRAPPER_ACTION(OK, read);
	WRAPPER_ACTION(OK, close);
	will_return(__wrap_read, "invalid");
	assert_int_equal(
		ami_get_driver_version(&ver),
		AMI_STATUS_ERROR
	);
	assert_int_equal(ami_last_error, AMI_ERROR_EFMT);

	/* Failure path - read fails */
	WRAPPER_ACTION(OK, open);
	WRAPPER_ACTION(FAIL, read);
	WRAPPER_ACTION(OK, close);
	assert_int_equal(
		ami_get_driver_version(&ver),
		AMI_STATUS_ERROR
	);
	assert_int_equal(ami_last_error, AMI_ERROR_EIO);

	/* Failure path - open fails */
	WRAPPER_ACTION(FAIL, open);
	assert_int_equal(
		ami_get_driver_version(&ver),
		AMI_STATUS_ERROR
	);
	assert_int_equal(ami_last_error, AMI_ERROR_EBADF);
}

void test_happy_ami_get_api_version(void **state)
{
	struct ami_version ver = { 0 };

	/* Happy path - return code OK */
	assert_int_equal(
		ami_get_api_version(&ver),
		AMI_STATUS_OK
	);
}

void test_fail_ami_get_api_version(void **state)
{
	/* Failure path - invalid `ami_version` argument */
	assert_int_equal(
		ami_get_api_version(NULL),
		AMI_STATUS_ERROR
	);
	assert_int_equal(ami_last_error, AMI_ERROR_EINVAL);
}

void test_happy_ami_get_last_error(void **state)
{
	/* Happy path - correct error string returned */
	ami_set_last_error(AMI_ERROR_EINVAL, "%s", "testing");
	assert_string_equal(
		ami_get_last_error(),
		"EINVAL: Invalid arguments [testing].\r\n"
	);
}

static void *fail_in_thread(void *data)
{
	ami_set_last_error(AMI_ERROR_EIO, NULL);
	return NULL;
}

void test_happy_last_error_per_thread(void **state)
{
	pthread_t thread;

	/* Happy path - another thread's error does not replace ours */
	ami_set_last_error(AMI_ERROR_EINVAL, "%s", "testing");
	assert_int_equal(pthread_create(&thread, NULL, fail_in_thread, NULL), 0);
	assert_int_equal(pthread_join(thread, NULL), 0);
	assert_int_equal(ami_last_error, AMI_ERROR_EINVAL);
	assert_string_equal(ami_get_last_error(), "EINVAL: Invalid arguments [testing].\r\n");
}

void test_happy_ami_parse_bdf(void **state)
{
	/* Happy path - bus only */
	assert_int_equal(
		ami_parse_bdf("c1"),
		AMI_MK_BDF(0xc1, 0x00, 0x00)
	);

	/* Happy path - bus and device */
	assert_int_equal(
		ami_parse_bdf("c1:ab"),
		AMI_MK_BDF(0xc1, 0xab, 0x00)
	);

	/* Happy path - bus, device, and function */
	assert_int_equal(
		ami_parse_bdf("c1:ab.1"),
		AMI_MK_BDF(0xc1, 0xab, 0x01)
	);

	/* Happy path - domain and bus */
	assert_int_equal(
		ami_parse_bdf("0000:c1"),
		AMI_MK_BDF(0xc1, 0x00, 0x00)
	);

	/* Happy path - domain, bus and device */
	assert_int_equal(
		ami_parse_bdf("0000:c1:ab"),
		AMI_MK_BDF(0xc1, 0xab, 0x00)
	);

	/* Happy path - domain, bus, device, and function */
	assert_int_equal(
		ami_parse_bdf("0000:c1:ab.1"),
		AMI_MK_BDF(0xc1, 0xab, 0x01)
	);
}

void test_fail_ami_parse_bdf(void **state)
{
	/* Failure path - invalid `bdf` argument */
	assert_int_equal(
		ami_parse_bdf(NULL),
		0
	);
}

/* Callback calls and counter total; only read after the watcher has been joined */
static int event_calls = 0;
static uint64_t event_total = 0;

static void count_events(enum ami_event_status status, uint64_t ctr, void *data)
{
	event_calls++;

	if (status == AMI_EVENT_STATUS_OK)
		event_total += ctr;
}

void test_fail_ami_watch_driver_events(void **state)
{
	struct ami_event_data evt = { 0 };
	struct rlimit old = { 0 };
	struct rlimit none = { 0 };
	int ret = AMI_STATUS_OK;

	/* Failure path - no descriptor left for the eventfd */
	assert_int_equal(getrlimit(RLIMIT_NOFILE, &old), 0);
	none = old;
	none.rlim_cur = 0;
	assert_int_equal(setrlimit(RLIMIT_NOFILE, &none), 0);
	ret = ami_watch_driver_events(&evt, count_events, NULL);
	assert_int_equal(setrlimit(RLIMIT_NOFILE, &old), 0);

	assert_int_equal(ret, AMI_STATUS_ERROR);
	assert_int_equal(ami_last_error, AMI_ERROR_EBADF);
	assert_int_equal(evt.efd, AMI_INVALID_FD);

	/* Stopping a watcher that never started must not close stdin */
	ret = fcntl(STDIN_FILENO, F_GETFD);
	assert_int_equal(ami_stop_watching_events(&evt), AMI_STATUS_OK);
	assert_int_equal(fcntl(STDIN_FILENO, F_GETFD), ret);
}

void test_happy_ami_stop_watching_events(void **state)
{
	struct ami_event_data evt = { 0 };
	struct timespec start = { 0 };
	struct timespec end = { 0 };

	/* Happy path - stops at once and without a callback when nothing happened */
	event_calls = 0;
	event_total = 0;
	assert_int_equal(ami_watch_driver_events(&evt, count_events, NULL), AMI_STATUS_OK);
	clock_gettime(CLOCK_MONOTONIC, &start);
	assert_int_equal(ami_stop_watching_events(&evt), AMI_STATUS_OK);
	clock_gettime(CLOCK_MONOTONIC, &end);
	assert_in_range((end.tv_sec - start.tv_sec) * 1000 +
		(end.tv_nsec - start.tv_nsec) / 1000000, 0, 500);
	assert_int_equal(event_calls, 0);
	assert_int_equal(evt.efd, AMI_INVALID_FD);

	/* Happy path - events signalled just before the stop are still delivered */
	assert_int_equal(ami_watch_driver_events(&evt, count_events, NULL), AMI_STATUS_OK);
	assert_int_equal(eventfd_write(evt.efd, 3), 0);
	assert_int_equal(ami_stop_watching_events(&evt), AMI_STATUS_OK);
	assert_int_equal(event_total, 3);
}

void test_happy_ami_watch_pdi_progress(void **state)
{
	/* One full chunk of the driver (6 MiB) and a short one */
	const uint32_t chunk = 6144 * 1024;
	struct ami_pdi_progress progress = { 0 };
	struct ami_event_data evt = { .chunk_bytes = chunk };
	struct utsname uts = { 0 };
	int major = 0, minor = 0;
	bool counts_events = false;

	assert_int_equal(uname(&uts), 0);
	assert_int_equal(sscanf(uts.release, "%d.%d", &major, &minor), 2);
	counts_events = (major > 6) || ((major == 6) && (minor >= 8));

	/* Happy path - two events read in one go add up to the image size */
	event_total = 0;
	progress.bytes_to_write = chunk + 100;
	assert_int_equal(ami_watch_driver_events(&evt, count_events, &progress), AMI_STATUS_OK);
	assert_int_equal(eventfd_write(evt.efd, counts_events ? 2 : chunk + 100), 0);
	assert_int_equal(ami_stop_watching_events(&evt), AMI_STATUS_OK);
	assert_int_equal(event_total, chunk + 100);

	/* Happy path - one of two full chunks is half of the image */
	event_total = 0;
	progress.bytes_to_write = 2 * chunk;
	assert_int_equal(ami_watch_driver_events(&evt, count_events, &progress), AMI_STATUS_OK);
	assert_int_equal(eventfd_write(evt.efd, counts_events ? 1 : chunk), 0);
	assert_int_equal(ami_stop_watching_events(&evt), AMI_STATUS_OK);
	assert_int_equal(event_total, chunk);

	/* Happy path - the last chunk is not reported before it was written */
	if (counts_events) {
		event_total = 0;
		progress.bytes_to_write = chunk + 100;
		assert_int_equal(ami_watch_driver_events(&evt, count_events, &progress), AMI_STATUS_OK);
		assert_int_equal(eventfd_write(evt.efd, 1), 0);
		assert_int_equal(ami_stop_watching_events(&evt), AMI_STATUS_OK);
		assert_int_equal(event_total, (chunk + 100) / 2);
	}
}

/*****************************************************************************/

int main(void)
{
	const struct CMUnitTest tests[] = {
		cmocka_unit_test(test_happy_convert_num),
		cmocka_unit_test(test_fail_convert_num),
		cmocka_unit_test(test_fail_convert_num_format),
		cmocka_unit_test(test_happy_set_last_error),
		cmocka_unit_test(test_happy_ami_get_driver_version),
		cmocka_unit_test(test_fail_ami_get_driver_version),
		cmocka_unit_test(test_happy_ami_get_api_version),
		cmocka_unit_test(test_fail_ami_get_api_version),
		cmocka_unit_test(test_happy_ami_get_last_error),
		cmocka_unit_test(test_happy_last_error_per_thread),
		cmocka_unit_test(test_happy_ami_parse_bdf),
		cmocka_unit_test(test_fail_ami_parse_bdf),
		cmocka_unit_test(test_fail_ami_watch_driver_events),
		cmocka_unit_test(test_happy_ami_stop_watching_events),
		cmocka_unit_test(test_happy_ami_watch_pdi_progress),
	};

	return cmocka_run_group_tests(tests, NULL, NULL);
}
