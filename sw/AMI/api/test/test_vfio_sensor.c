// SPDX-License-Identifier: GPL-2.0-only
/*
 * test_vfio_sensor.c - Unit test file for the sensors of a card bound to vfio-pci
 *
 * Copyright (c) 2026 Advanced Micro Devices, Inc. All rights reserved.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

/* Standard includes */
#include <stdarg.h>
#include <stddef.h>
#include <setjmp.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* External includes */
#include "cmocka.h"

/* API includes */
#include "ami_internal.h"
#include "ami_sensor.h"
#include "ami_device_internal.h"
#include "ami_gcq_common.h"
#include "ami_sdr.h"

/*****************************************************************************/
/* The card                                                                  */
/*****************************************************************************/

static int      n_requests[AMC_PROXY_CMD_SENSOR_REPO_ALL];
static bool     amc_fails;
static uint64_t now_ms = 5000;
static int      n_allocs;   /* minus the ones freed again */

extern void *__real_calloc(size_t num, size_t size);
extern void __real_free(void *ptr);

void *__wrap_calloc(size_t num, size_t size)
{
	n_allocs++;
	return __real_calloc(num, size);
}

void __wrap_free(void *ptr)
{
	if (ptr)
		n_allocs--;
	__real_free(ptr);
}

int __wrap_clock_gettime(clockid_t id, struct timespec *ts)
{
	(void)id;
	ts->tv_sec = now_ms / 1000;
	ts->tv_nsec = (now_ms % 1000) * 1000000;
	return 0;
}

int ami_dev_open_ready(ami_device *dev)
{
	(void)dev;
	return AMI_STATUS_OK;
}

uint32_t gcq_userspace_pause_heartbeat(gcq_metal_ctx *ctx, bool pause)
{
	(void)ctx;
	(void)pause;
	return 0;
}

int ami_convert_num(const char *buf, int base, long *out)
{
	(void)buf;
	(void)base;
	(void)out;
	return AMI_STATUS_ERROR;
}

int ami_set_last_error(enum ami_error err, const char *ctxt, ...)
{
	(void)err;
	(void)ctxt;
	return AMI_STATUS_OK;
}

/* Every repository has two records of the same name. */
int ami_gcq_get_sdr(gcq_metal_ctx *ctx, uint8_t repo_type, struct sdr_repo *repo)
{
	(void)ctx;
	n_requests[repo_type]++;

	if (amc_fails)
		return -1;

	repo->repo_type = 0xC0 + repo_type - AMC_PROXY_CMD_SENSOR_REPO_BDINFO;
	repo->num_records = 2;
	repo->records = calloc(2, sizeof(*repo->records));
	assert_non_null(repo->records);

	for (int i = 0; i < 2; i++) {
		repo->records[i].id = i + 1;
		repo->records[i].name_len = strlen("vccint");
		memcpy(repo->records[i].name, "vccint", strlen("vccint"));
		repo->records[i].value_len = 1;
		repo->records[i].value[0] = 40 + i;
		repo->records[i].sensor_status = 1;
	}
	return 0;
}

/*****************************************************************************/
/* Tests                                                                     */
/*****************************************************************************/

static void delete_sensors(ami_device *dev)
{
	ami_dev_free_sensors(dev);
	for (int i = 0; i < dev->num_sdr_repos; i++)
		ami_free_sdr_repo(&dev->sdr_repos[i]);
	free(dev->sdr_repos);
}

/* Neither a second discovery nor a name used twice may lose memory. */
static void test_discover_twice(void **state)
{
	ami_device dev = { .use_userspace_gcq = true };
	enum ami_sensor_status status = AMI_SENSOR_STATUS_INVALID;
	long value = 0;
	int n_first = 0;

	(void)state;
	n_allocs = 0;
	assert_int_equal(ami_sensor_discover(&dev), AMI_STATUS_OK);
	assert_int_equal(dev.num_sensors, 1);
	assert_int_equal(n_requests[AMC_PROXY_CMD_SENSOR_REPO_FPT], 0);
	n_first = n_allocs;

	assert_int_equal(ami_sensor_discover(&dev), AMI_STATUS_OK);
	assert_int_equal(dev.num_sensors, 1);
	assert_int_equal(n_allocs, n_first);

	assert_int_equal(ami_sensor_get_temp_value(&dev, "vccint", &value, &status), AMI_STATUS_OK);
	assert_int_equal(value, 41);

	delete_sensors(&dev);
	assert_null(dev.sensors);
	assert_int_equal(n_allocs, 0);
}

/* The sensors of a repository share one request per second, also if it fails. */
static void test_failed_refresh(void **state)
{
	ami_device dev = { .use_userspace_gcq = true };
	enum ami_sensor_status status = AMI_SENSOR_STATUS_INVALID;
	long value = 0;
	int *n_temp = &n_requests[AMC_PROXY_CMD_SENSOR_REPO_TEMP];

	(void)state;
	assert_int_equal(ami_sensor_discover(&dev), AMI_STATUS_OK);
	*n_temp = 0;

	now_ms += 1000;
	amc_fails = true;
	for (int i = 0; i < 3; i++)
		assert_int_equal(ami_sensor_get_temp_value(&dev, "vccint", &value, &status),
			AMI_STATUS_ERROR);
	assert_int_equal(*n_temp, 1);

	/* Other repositories are not affected */
	amc_fails = false;
	assert_int_equal(ami_sensor_get_voltage_value(&dev, "vccint", &value, &status),
		AMI_STATUS_OK);
	assert_int_equal(ami_sensor_get_temp_value(&dev, "vccint", &value, &status),
		AMI_STATUS_ERROR);

	now_ms += 1000;
	for (int i = 0; i < 3; i++)
		assert_int_equal(ami_sensor_get_temp_value(&dev, "vccint", &value, &status),
			AMI_STATUS_OK);
	assert_int_equal(*n_temp, 2);

	delete_sensors(&dev);
}

int main(void)
{
	const struct CMUnitTest tests[] = {
		cmocka_unit_test(test_discover_twice),
		cmocka_unit_test(test_failed_refresh),
	};

	return cmocka_run_group_tests(tests, NULL, NULL);
}
