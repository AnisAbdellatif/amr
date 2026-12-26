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
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* External includes */
#include "cmocka.h"

/* VFIO library includes */
#include "ami_mfg_info.h"
#include "ami_internal.h"
#include "ami_device_internal.h"
#include "gcq_userspace.h"
#include "ami_amc_shared_mem.h"
#include "ami_gcq_common.h"
#include "ami_ioctl.h"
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

/*****************************************************************************/
/* Commands and replies                                                      */
/*****************************************************************************/

#define CTX		((gcq_metal_ctx *)&pending)
#define BAR0_SIZE	(8 * 1024 * 1024)

static struct gcq_pending_queue pending = { .lock = PTHREAD_MUTEX_INITIALIZER };

/* The completion queue of the fake card */
static struct com_queue_entry cq[8];
static int cq_head, cq_tail;

static uint8_t *bar0;
static struct amc_proxy_cmd_request last_request;
static bool auto_reply;
static uint32_t auto_rcode;
static int n_requests;
static bool heartbeat_paused;
static bool shm_locked;
static uint64_t now_ms = 5000;
static long slept_us;

static void post_reply(uint16_t cid, uint32_t rcode)
{
	struct com_queue_entry *entry = &cq[cq_tail++ % ARRAY_LEN(cq)];

	memset(entry, 0, sizeof(*entry));
	entry->hdr.cid = cid;
	entry->hdr.state = 1;
	entry->rcode = rcode;
}

struct gcq_pending_queue *gcq_userspace_pending(gcq_metal_ctx *ctx)
{
	(void)ctx;
	return &pending;
}

uint32_t gcq_userspace_read(gcq_metal_ctx *ctx, uint8_t *data, uint32_t *size, uint32_t timeout_ms)
{
	(void)ctx;
	(void)timeout_ms;

	if (cq_head == cq_tail)
		return GCQ_ERRORS_CONSUMER_NO_DATA_RECEIVED;

	memcpy(data, &cq[cq_head++ % ARRAY_LEN(cq)], sizeof(cq[0]));
	*size = sizeof(cq[0]);
	return GCQ_ERRORS_NONE;
}

uint32_t gcq_userspace_write(gcq_metal_ctx *ctx, const uint8_t *data, uint32_t size, uint32_t timeout_ms)
{
	(void)ctx;
	(void)timeout_ms;

	assert_true(size >= sizeof(last_request));
	memcpy(&last_request, data, sizeof(last_request));
	n_requests++;
	if (auto_reply)
		post_reply(last_request.hdr.cid, auto_rcode);
	return GCQ_ERRORS_NONE;
}

void *gcq_userspace_bar0_at(gcq_metal_ctx *ctx, uint64_t offset, uint64_t len)
{
	(void)ctx;
	if ((offset > BAR0_SIZE) || (len > BAR0_SIZE - offset))
		return NULL;
	return &bar0[offset];
}

bool gcq_userspace_is_quick_open(gcq_metal_ctx *ctx)
{
	(void)ctx;
	return false;
}

uint32_t gcq_userspace_pause_heartbeat(gcq_metal_ctx *ctx, bool pause)
{
	(void)ctx;
	heartbeat_paused = pause;
	return GCQ_ERRORS_NONE;
}

void gcq_userspace_lock_shm(gcq_metal_ctx *ctx)
{
	(void)ctx;
	assert_false(shm_locked);
	shm_locked = true;
}

void gcq_userspace_unlock_shm(gcq_metal_ctx *ctx)
{
	(void)ctx;
	assert_true(shm_locked);
	shm_locked = false;
}

uint64_t ami_monotonic_ms(void)
{
	return now_ms;
}

uint32_t gcq_userspace_wait_idle(gcq_metal_ctx *ctx, uint32_t timeout_ms)
{
	(void)ctx;
	(void)timeout_ms;
	return GCQ_ERRORS_NONE;
}

int __wrap_usleep(useconds_t usec)
{
	slept_us += usec;
	return 0;
}

static int gcq_setup(void **state)
{
	struct amc_shared_mem *shm;

	(void)state;

	pending.count = 0;
	pending.last_cid = 0;
	memset(pending.cid_state, GCQ_CID_FREE, sizeof(pending.cid_state));
	cq_head = cq_tail = 0;
	auto_reply = false;
	auto_rcode = AMC_PROXY_RESULT_SUCCESS;

	bar0 = calloc(1, BAR0_SIZE);
	if (!bar0)
		return -1;

	shm = (struct amc_shared_mem *)&bar0[AMC_SHARED_MEM_OFFSET];
	shm->data.amc_data_start = 0x1000;
	shm->data.amc_data_end = 0x3000;
	return 0;
}

static int gcq_teardown(void **state)
{
	(void)state;
	assert_false(shm_locked);
	free(bar0);
	return 0;
}

/* Two commands wait at once: each gets its own reply, whoever reads the queue. */
static void test_reply_parked_for_owner(void **state)
{
	struct com_queue_entry resp;
	uint16_t first = ami_gcq_allocate_cid(CTX);
	uint16_t second = ami_gcq_allocate_cid(CTX);

	(void)state;

	post_reply(second, 22);
	post_reply(first, 11);

	assert_int_equal(ami_gcq_wait_response(CTX, first, &resp, 0), 0);
	assert_int_equal(resp.hdr.cid, first);
	assert_int_equal(resp.rcode, 11);
	ami_gcq_free_cid(CTX, first);

	/* Emptying the queue before a command must not lose it either. */
	ami_gcq_collect_replies(CTX);

	assert_int_equal(ami_gcq_wait_response(CTX, second, &resp, 0), 0);
	assert_int_equal(resp.hdr.cid, second);
	assert_int_equal(resp.rcode, 22);
	ami_gcq_free_cid(CTX, second);

	assert_int_equal(pending.count, 0);
	assert_int_equal(pending.cid_state[first], GCQ_CID_FREE);
	assert_int_equal(pending.cid_state[second], GCQ_CID_FREE);
}

/* The command ID uses all 16 bits, skips 0 and IDs that are still in use. */
static void test_cid_wrap(void **state)
{
	struct com_queue_entry resp;
	uint16_t cid;

	(void)state;

	pending.last_cid = 0x7FFF;
	cid = ami_gcq_allocate_cid(CTX);
	assert_int_equal(cid, 0x8000);
	post_reply(cid, 5);
	assert_int_equal(ami_gcq_wait_response(CTX, cid, &resp, 0), 0);
	assert_int_equal(resp.hdr.cid, 0x8000);
	ami_gcq_free_cid(CTX, cid);

	pending.last_cid = 0xFFFE;
	pending.cid_state[1] = GCQ_CID_WAITING;
	assert_int_equal(ami_gcq_allocate_cid(CTX), 0xFFFF);
	assert_int_equal(ami_gcq_allocate_cid(CTX), 2);
}

/* The late reply of a command that gave up reaches nobody. */
static void test_late_reply(void **state)
{
	struct com_queue_entry resp;
	uint16_t cid = ami_gcq_allocate_cid(CTX);

	(void)state;

	assert_int_equal(ami_gcq_wait_response(CTX, cid, &resp, 0), -1);
	ami_gcq_free_cid(CTX, cid);

	/* Not given out again while the reply may still come */
	pending.last_cid = cid - 1;
	assert_int_equal(ami_gcq_allocate_cid(CTX), cid + 1);

	post_reply(cid, 1);
	ami_gcq_collect_replies(CTX);
	assert_int_equal(pending.count, 0);

	pending.last_cid = cid - 1;
	assert_int_equal(ami_gcq_allocate_cid(CTX), cid);
	assert_int_equal(ami_gcq_wait_response(CTX, cid, &resp, 0), -1);
}

/* The callback may send commands of its own, so it must not hold the shared memory. */
static void count_progress(enum ami_event_status status, uint64_t ctr, void *data)
{
	(void)status;
	(void)ctr;
	assert_false(shm_locked);
	(*(int *)data)++;
}

/* Only result code 0 is a flashed chunk. */
static void test_chunk_result(void **state)
{
	const uint8_t md5[MD5_SIZE] = { 0 };
	uint8_t chunk[256];
	uint32_t rcode;
	int n_progress = 0;

	(void)state;

	memset(chunk, 0xA5, sizeof(chunk));
	auto_reply = true;

	for (rcode = 0; rcode <= 6; rcode++) {
		int ret;

		auto_rcode = rcode;
		ret = ami_gcq_pdi_download_chunk(CTX, chunk, sizeof(chunk), 0, 1, true, 0, 0,
			md5, sizeof(chunk), false, count_progress, &n_progress);
		assert_int_equal(ret, rcode ? -1 : 0);
	}
	assert_int_equal(n_progress, 1);

	/* A buffer outside of the BAR is refused before anything is written. */
	((struct amc_shared_mem *)&bar0[AMC_SHARED_MEM_OFFSET])->data.amc_data_end = 0xFFFFFFFF;
	((struct amc_shared_mem *)&bar0[AMC_SHARED_MEM_OFFSET])->data.amc_data_start = 0xFFFFF000;
	auto_rcode = AMC_PROXY_RESULT_SUCCESS;
	assert_int_equal(ami_gcq_pdi_download_chunk(CTX, chunk, sizeof(chunk), 0, 1, true, 0, 0,
		md5, sizeof(chunk), false, NULL, NULL), -1);

	assert_int_equal(last_request.hdr.opcode, AMC_PROXY_CMD_OPCODE_PDI_DOWNLOAD);
	assert_memory_equal(&bar0[AMC_SHARED_MEM_OFFSET + 0x1000], chunk, sizeof(chunk));
}

/* Time after the reply, for an AMC that may reply before the chunk is written */
static void test_chunk_settle(void **state)
{
	const uint8_t md5[MD5_SIZE] = { 0 };
	const uint8_t chunk[256] = { 0 };

	(void)state;

	auto_reply = true;
	auto_rcode = AMC_PROXY_RESULT_SUCCESS;

	for (uint32_t num = 0; num <= 10; num++) {
		slept_us = 0;
		assert_int_equal(ami_gcq_pdi_download_chunk(CTX, chunk, sizeof(chunk), num, 1,
			num == 10, 0, 0, md5, 11 * 1024, false, NULL, NULL), 0);
		assert_int_equal(slept_us, 0);
		assert_int_equal(ami_gcq_pdi_download_chunk(CTX, chunk, sizeof(chunk), num, 1,
			num == 10, 0, 0, md5, 11 * 1024, true, NULL, NULL), 0);
		assert_true(slept_us >= 150000);
	}

	/* a live-loaded image always gets time to start */
	for (int settle = 0; settle <= 1; settle++) {
		slept_us = 0;
		assert_int_equal(ami_gcq_pdi_program_chunk(CTX, chunk, sizeof(chunk), 0, 1, false,
			0, AMI_IOC_PDI_PROGRAM_MAGIC, md5, 2048, settle, NULL, NULL), 0);
		assert_int_equal(slept_us, settle ? 200000 : 0);
		slept_us = 0;
		assert_int_equal(ami_gcq_pdi_program_chunk(CTX, chunk, sizeof(chunk), 1, 1, true,
			0, AMI_IOC_PDI_PROGRAM_MAGIC, md5, 2048, settle, NULL, NULL), 0);
		assert_int_equal(slept_us, 1000000);
	}
}

/* The size sent with a copy is the one of the buffer behind the address. */
static void test_partition_copy(void **state)
{
	(void)state;

	auto_reply = true;
	assert_int_equal(ami_gcq_partition_copy(CTX, 0, 1, 1, 2), 0);
	assert_int_equal(last_request.hdr.opcode, AMC_PROXY_CMD_OPCODE_PARTITION_COPY);
	assert_int_equal(last_request.pdi_payload.address, 0x1000);
	assert_int_equal(last_request.pdi_payload.size, 96 * 1024 * 1024 - 0x1000);
	assert_int_equal(last_request.pdi_payload.src_partition, 1);
	assert_int_equal(last_request.pdi_payload.dest_device, 1);
	assert_int_equal(last_request.pdi_payload.dest_partition, 2);

	auto_rcode = 1;
	assert_int_equal(ami_gcq_partition_copy(CTX, 0, 1, 1, 2), -1);
}

static void test_get_sdr(void **state)
{
	uint8_t *reply = &bar0[AMC_SHARED_MEM_OFFSET + 0x32D4 + SDR_TYPE_FPT * 0x4000];
	struct sdr_repo repo = { 0 };

	(void)state;

	put_header(0xC1, 1);
	put_record(1, "name", 4, 0xFF);
	put("END", 3);
	memcpy(&reply[1], sdr, sdr_len);
	auto_reply = true;

	reply[0] = 1;
	assert_int_equal(ami_gcq_get_sdr(CTX, SDR_TYPE_FPT, &repo), 0);
	assert_int_equal(last_request.sensor_payload.size, SDR_RESP_LEN);
	assert_string_equal((const char *)repo.records[0].name, "name");
	assert_int_equal(pending.cid_state[last_request.hdr.cid], GCQ_CID_FREE);
	ami_free_sdr_repo(&repo);

	/* The command worked, but there is no data */
	reply[0] = 0;
	assert_int_equal(ami_gcq_get_sdr(CTX, SDR_TYPE_FPT, &repo), -1);
	assert_int_equal(pending.cid_state[last_request.hdr.cid], GCQ_CID_FREE);
	assert_null(repo.records);
}

/* The firmware takes the address from the first 8 bytes, the request type from the last 4. */
static void test_module_request(void **state)
{
	const uint8_t expected[] = {
		0xD4, 0x32, 0x20, 0, 0, 0, 0, 0,  /* address in the shared memory */
		1, 2, 3, 4,                       /* device, page, offset, length */
		1, 0, 0, 0                        /* write */
	};
	uint8_t data[4] = { 0x11, 0x22, 0x33, 0x44 };
	uint8_t copy[4] = { 0 };

	(void)state;

	auto_reply = true;
	assert_int_equal(ami_gcq_module_write(CTX, 1, 2, 3, 4, data), 0);
	assert_int_equal(last_request.hdr.opcode, AMC_PROXY_CMD_OPCODE_MODULE_READ_WRITE);
	assert_memory_equal(last_request.raw_payload, expected, sizeof(expected));

	assert_int_equal(ami_gcq_module_read(CTX, 1, 2, 3, 4, copy), 0);
	assert_memory_equal(last_request.raw_payload, expected, 12);
	assert_int_equal(last_request.raw_payload[12], 0);
	assert_memory_equal(copy, data, sizeof(data));
}

/* Only a refusal is an error: the card may be gone before its answer is read. */
static void test_device_boot(void **state)
{
	(void)state;

	auto_reply = true;
	assert_int_equal(ami_gcq_device_boot(CTX, 1), 0);
	assert_int_equal(last_request.hdr.opcode, AMC_PROXY_CMD_OPCODE_BOOT_SEL);
	assert_int_equal(last_request.pdi_payload.partition_sel, 1);

	auto_rcode = 1;
	assert_int_equal(ami_gcq_device_boot(CTX, 1), -1);
	assert_int_equal(pending.count, 0);

	auto_reply = false;
	assert_int_equal(ami_gcq_device_boot(CTX, 1), 0);
}

#define gcq_test(f)	cmocka_unit_test_setup_teardown(f, gcq_setup, gcq_teardown)

/*****************************************************************************/
/* Manufacturing data                                                        */
/*****************************************************************************/

int ami_set_last_error(enum ami_error err, const char *ctxt, ...)
{
	(void)err;
	(void)ctxt;
	return AMI_STATUS_ERROR;
}

int ami_read_sysfs(ami_device *dev, const char *attr, char *buf)
{
	(void)dev;
	(void)attr;
	(void)buf;
	return AMI_STATUS_ERROR;
}

static void set_field(struct field_info *field, const void *data, uint8_t len)
{
	memset(field, 0, sizeof(*field));
	field->len = len;
	memcpy(field->bytes, data, len);
}

static void check_mfg(ami_device *dev, enum ami_mfg_field field, const char *expected)
{
	char buf[AMI_MFG_INFO_MAX_STR];

	memset(buf, 'x', sizeof(buf));
	assert_int_equal(ami_mfg_get_info(dev, field, buf), AMI_STATUS_OK);
	assert_string_equal(buf, expected);
}

/* The board data is read once. A failure is not repeated for a second. */
static void test_board_data(void **state)
{
	uint8_t *reply = &bar0[AMC_SHARED_MEM_OFFSET + 0x32D4 + SDR_TYPE_BDINFO * 0x4000];
	struct ami_device dev = { .use_userspace_gcq = true, .gcq_ctx = CTX, .cdev = 1 };
	char buf[AMI_MFG_INFO_MAX_STR];
	int i;

	(void)state;

	put_header(0xC0, 1);
	for (i = 0; i < 17; i++) {
		put_u8(3);
		put_u8(1);
		put_u8('a' + i);
	}
	put("END", 3);
	reply[0] = 1;
	memcpy(&reply[1], sdr, sdr_len);
	auto_reply = true;
	n_requests = 0;

	/* The reply would end up in the image */
	dev.flashing = true;
	assert_int_equal(ami_mfg_get_info(&dev, AMI_MFG_PRODUCT_NAME, buf), AMI_STATUS_ERROR);
	assert_int_equal(n_requests, 0);
	dev.flashing = false;

	auto_rcode = 1;
	for (i = 0; i < 3; i++)
		assert_int_equal(ami_mfg_get_info(&dev, AMI_MFG_PRODUCT_NAME, buf), AMI_STATUS_ERROR);
	assert_int_equal(n_requests, 1);
	assert_false(heartbeat_paused);

	now_ms += 1000;
	auto_rcode = AMC_PROXY_RESULT_SUCCESS;
	check_mfg(&dev, AMI_MFG_PRODUCT_NAME, "b");
	dev.flashing = true;
	check_mfg(&dev, AMI_MFG_PRODUCT_NAME, "b");
	assert_int_equal(n_requests, 2);

	ami_free_sdr_repo(dev.bdinfo_cache);
	free(dev.bdinfo_cache);
}

/* The strings have to be the ones of the kernel driver. */
static void test_mfg_strings(void **state)
{
	struct bd_info_record info = { 0 };
	struct sdr_repo repo = { 0 };
	struct ami_device dev = { 0 };
	char name[100];

	(void)state;

	repo.bd_info = &info;
	dev.bdinfo_cache = &repo;
	dev.use_userspace_gcq = true;
	dev.gcq_ctx = CTX;
	dev.cdev = 1;

	/* Fields the card does not have */
	check_mfg(&dev, AMI_MFG_BOARD_SERIAL, "");
	check_mfg(&dev, AMI_MFG_MEMORY_SIZE, "N/A");
	check_mfg(&dev, AMI_MFG_M_PART_NUM, "N/A");
	check_mfg(&dev, AMI_MFG_PCIE_ID, "N/A");
	check_mfg(&dev, AMI_MFG_POWER_MODE, "N/A");
	check_mfg(&dev, AMI_MFG_CONFIG_MODE, "N/A");
	check_mfg(&dev, AMI_MFG_ACTIVE_STATE, "N/A");
	check_mfg(&dev, AMI_MFG_OEM_ID, "N/A");
	check_mfg(&dev, AMI_MFG_CAPABILITY, "N/A");

	set_field(&info.first_mac_addr, "\x00\x0a\x35\xff\xff\xfe", 6);
	check_mfg(&dev, AMI_MFG_MAC_ADDR, "00:0a:35:ff:ff:fe");
	check_mfg(&dev, AMI_MFG_MAC_ADDR_N, "00:00:00:00:00:00");
	set_field(&info.mac_addr_count, "\x04", 1);
	check_mfg(&dev, AMI_MFG_MAC_ADDR_C, "4");
	check_mfg(&dev, AMI_MFG_MAC_ADDR_N, "00:0a:36:00:00:01");

	set_field(&info.manufacturing_date, "\x01\x02\x03", 3);
	check_mfg(&dev, AMI_MFG_M_DATE, "197121");
	set_field(&info.pcie_id, "\x10\xee\x50\xb4\x10\xee\x00\x0e", 8);
	check_mfg(&dev, AMI_MFG_PCIE_ID, "10ee, 50b4, 10ee, 000e");
	set_field(&info.oem_id, "\xda\x10", 2);
	check_mfg(&dev, AMI_MFG_OEM_ID, "0x10da");
	set_field(&info.active_state, "P", 1);
	check_mfg(&dev, AMI_MFG_ACTIVE_STATE, "Passive");
	set_field(&info.config_mode, "\x07", 1);
	check_mfg(&dev, AMI_MFG_CONFIG_MODE, "QSPIx4");
	set_field(&info.power_mode, "\x00", 1);
	check_mfg(&dev, AMI_MFG_POWER_MODE, "75W");
	set_field(&info.power_mode, "\x03", 1);
	check_mfg(&dev, AMI_MFG_POWER_MODE, "350W");

	/* Longer than the buffer of the caller */
	memset(name, 'n', sizeof(name));
	set_field(&info.product_name, name, sizeof(name));
	name[AMI_MFG_INFO_MAX_STR - 1] = '\0';
	check_mfg(&dev, AMI_MFG_PRODUCT_NAME, name);
}

int main(void)
{
	const struct CMUnitTest tests[] = {
		cmocka_unit_test(test_sdr_record),
		cmocka_unit_test(test_sdr_long_value),
		cmocka_unit_test(test_sdr_truncated),
		cmocka_unit_test(test_sdr_board_info),
		gcq_test(test_reply_parked_for_owner),
		gcq_test(test_cid_wrap),
		gcq_test(test_late_reply),
		gcq_test(test_chunk_result),
		gcq_test(test_chunk_settle),
		gcq_test(test_partition_copy),
		gcq_test(test_get_sdr),
		gcq_test(test_module_request),
		gcq_test(test_device_boot),
		gcq_test(test_board_data),
		cmocka_unit_test(test_mfg_strings),
	};

	return cmocka_run_group_tests(tests, NULL, NULL);
}
