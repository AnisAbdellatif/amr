// SPDX-License-Identifier: GPL-2.0-only
/*
 * test_vfio_open.c - Unit test file for opening a card without the kernel driver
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
#include <stdio.h>
#include <string.h>
#include <fcntl.h>
#include <sys/mman.h>

/* External includes */
#include "cmocka.h"

/* VFIO library includes */
#include "metal_compat.h"
#include "ami_gcq_common.h"
/* For the static functions */
#include "gcq_userspace.c"

#define MIB		(1024UL * 1024)

static size_t bar0_size;   /* of the fake card */
static int    bar0_prot;   /* PROT_NONE: every access ends the test */
static int    n_mapped;
static const GCQHeader *ring;  /* set: an AMC is running and has this ring */
static int    n_retries;
static uint32_t amc_wait;  /* s */
static int    boot_polls;  /* the AMC starts after so many looks at it */
static int    ring_polls;  /* and its ring is there after so many */
static int    n_polls;
static void   *bar0_map;

/*****************************************************************************/
/* The card                                                                  */
/*****************************************************************************/

extern void *__real_mmap(void *addr, size_t len, int prot, int flags, int fd, off_t off);
extern int __real_munmap(void *addr, size_t len);

static void start_amc(void *bar0)
{
	struct amc_shared_mem *shared = (void *)((char *)bar0 + AMC_SHARED_MEM_OFFSET);

	shared->amc_magic_no = AMC_MAGIC_NUMBER;
	shared->ring_buf.ring_buf_off = 0x1000;
	shared->status.amc_status_off = 0x800;
	*(uint32_t *)((char *)shared + 0x800) = 1;
}

static void start_ring(void *bar0)
{
	memcpy((char *)bar0 + AMC_SHARED_MEM_OFFSET + 0x1000, ring, sizeof(*ring));
}

static void *map_bar0(size_t len)
{
	void *bar0 = __real_mmap(NULL, len, bar0_prot,
		MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);

	assert_true(bar0 != MAP_FAILED);
	if (ring && !boot_polls) {
		start_amc(bar0);
		if (!ring_polls)
			start_ring(bar0);
	}
	bar0_map = bar0;
	n_mapped++;
	return bar0;
}

int metal_vfio_device_open(const char *bdf, struct metal_io_region *bar0,
	int *device_fd, int *group_fd, int *container_fd)
{
	assert_string_equal(bdf, "0000:c1:00.0");
	bar0->virt = map_bar0(bar0_size);
	bar0->size = bar0_size;
	*device_fd = *group_fd = *container_fd = -1;
	return 0;
}

void metal_vfio_device_close(struct metal_io_region *bar0, int device_fd,
	int group_fd, int container_fd)
{
	(void)device_fd;
	(void)group_fd;
	(void)container_fd;
	assert_int_equal(__real_munmap(bar0->virt, bar0->size), 0);
	n_mapped--;
}

/* The same card behind a UIO driver */

extern int __real_open(const char *path, int flags, ...);

int __wrap_open(const char *path, int flags, ...)
{
	return __real_open(strcmp(path, "/dev/uio7") ? path : "/dev/null", flags, 0);
}

extern FILE *__real_fopen(const char *path, const char *mode);

FILE *__wrap_fopen(const char *path, const char *mode)
{
	FILE *f = NULL;

	if (strcmp(path, "/sys/class/uio/uio7/maps/map0/size"))
		return __real_fopen(path, mode);

	f = tmpfile();
	assert_non_null(f);
	fprintf(f, "0x%zx\n", bar0_size);
	rewind(f);
	return f;
}

void *__wrap_mmap(void *addr, size_t len, int prot, int flags, int fd, off_t off)
{
	(void)addr;
	(void)prot;
	(void)flags;
	(void)fd;
	(void)off;
	return map_bar0(len);
}

int __wrap_munmap(void *addr, size_t len)
{
	n_mapped--;
	return __real_munmap(addr, len);
}

extern int __real_usleep(useconds_t usec);

int __wrap_usleep(useconds_t usec)
{
	if (usec == 100000) {
		if (++n_polls == boot_polls)
			start_amc(bar0_map);
		if (n_polls == ring_polls)
			start_ring(bar0_map);
		return __real_usleep(usec);
	}

	assert_int_equal(usec, 50000);
	n_retries++;
	return 0;
}

/*****************************************************************************/
/* Tests                                                                     */
/*****************************************************************************/

static uint32_t open_card(bool vfio, size_t size, int prot)
{
	gcq_metal_ctx *ctx = NULL;
	const GCQCfg cfg = { 0 };
	uint32_t ret = 0;

	bar0_size = size;
	bar0_prot = prot;
	assert_int_equal(gcq_userspace_create_context(&ctx, 7, vfio), GCQ_ERRORS_NONE);
	assert_int_equal(gcq_userspace_set_bdf(ctx, "0000:c1:00.0"), GCQ_ERRORS_NONE);
	assert_int_equal(gcq_userspace_set_amc_timeout(ctx, amc_wait), GCQ_ERRORS_NONE);

	ret = gcq_userspace_open(ctx, &cfg);
	assert_int_equal(n_mapped, 0);
	assert_int_equal(gcq_userspace_destroy_context(ctx), GCQ_ERRORS_NONE);
	return ret;
}

/* The layout behind BAR0 is only known for an AMR card, which has 8 MiB. */
static void test_bar0_size(void **state)
{
	(void)state;
	assert_int_equal(gcq_userspace_init(), GCQ_ERRORS_NONE);

	for (int vfio = 0; vfio < 2; vfio++) {
		/* AVED */
		assert_int_equal(open_card(vfio, 256 * MIB, PROT_NONE), GCQ_ERRORS_NOT_SUPPORTED);

		assert_int_equal(open_card(vfio, 16 * MIB, PROT_NONE), GCQ_ERRORS_NOT_SUPPORTED);
		assert_int_equal(open_card(vfio, 4 * MIB, PROT_NONE), GCQ_ERRORS_NOT_SUPPORTED);
		assert_int_equal(open_card(vfio, 4096, PROT_NONE), GCQ_ERRORS_NOT_SUPPORTED);

		/* AMR: goes on and finds that no AMC is running */
		assert_int_equal(open_card(vfio, 8 * MIB, PROT_READ | PROT_WRITE),
			GCQ_ERRORS_CONSUMER_NOT_AVAILABLE);
	}

	assert_int_equal(gcq_userspace_deinit(), GCQ_ERRORS_NONE);
}

/* Only a ring which is not there yet is worth another try. */
static void test_attach_retry(void **state)
{
	const GCQHeader good = {
		.ulHdrMagic = GCQ_ALLOC_MAGIC,
		.ulHdrVersion = GCQ_VER_MAJOR << 16,
		.ulHdrNumSlots = 4,
		.ulHdrSQSlotSize = AMC_PROXY_REQUEST_SIZE
	};
	GCQHeader header = good;

	(void)state;
	assert_int_equal(gcq_userspace_init(), GCQ_ERRORS_NONE);
	ring = &header;

	header.ulHdrVersion = (GCQ_VER_MAJOR + 1) << 16;
	assert_int_equal(open_card(true, 8 * MIB, PROT_READ | PROT_WRITE),
		GCQ_ERRORS_INVALID_VERSION);
	header = good;
	header.ulHdrSQSlotSize /= 2;
	assert_int_equal(open_card(true, 8 * MIB, PROT_READ | PROT_WRITE),
		GCQ_ERRORS_INVALID_SLOT_SIZE);
	assert_int_equal(n_retries, 0);

	header = good;
	header.ulHdrMagic = 0;
	assert_int_equal(open_card(true, 8 * MIB, PROT_READ | PROT_WRITE),
		GCQ_ERRORS_CONSUMER_NOT_AVAILABLE);
	assert_int_equal(n_retries, 29);

	ring = NULL;
	assert_int_equal(gcq_userspace_deinit(), GCQ_ERRORS_NONE);
}

/* An AMC that is still starting is seen soon, and its ring may come later. */
static void test_amc_starts(void **state)
{
	/* refused, but only after it was there */
	const GCQHeader header = {
		.ulHdrMagic = GCQ_ALLOC_MAGIC,
		.ulHdrVersion = (GCQ_VER_MAJOR + 1) << 16,
		.ulHdrNumSlots = 4
	};

	(void)state;
	assert_int_equal(gcq_userspace_init(), GCQ_ERRORS_NONE);
	amc_wait = 1;

	ring = &header;
	boot_polls = 2;
	ring_polls = 4;
	assert_int_equal(open_card(true, 8 * MIB, PROT_READ | PROT_WRITE),
		GCQ_ERRORS_INVALID_VERSION);
	assert_int_equal(n_polls, 4);

	/* the table is there from the start, only the ring is late */
	boot_polls = 0;
	ring_polls = 2;
	n_polls = 0;
	assert_int_equal(open_card(true, 8 * MIB, PROT_READ | PROT_WRITE),
		GCQ_ERRORS_INVALID_VERSION);
	assert_int_equal(n_polls, 2);

	/* the ring does not come */
	boot_polls = 2;
	ring_polls = 0;
	n_polls = 0;
	assert_int_equal(open_card(true, 8 * MIB, PROT_READ | PROT_WRITE),
		GCQ_ERRORS_INVALID_NUM_SLOTS);
	assert_int_equal(n_polls, 2 + 10);

	/* nor does the AMC */
	ring = NULL;
	boot_polls = 0;
	n_polls = 0;
	assert_int_equal(open_card(true, 8 * MIB, PROT_READ | PROT_WRITE),
		GCQ_ERRORS_CONSUMER_NOT_AVAILABLE);
	assert_in_range(n_polls, 2, 10);

	amc_wait = 0;
	assert_int_equal(gcq_userspace_deinit(), GCQ_ERRORS_NONE);
}

/* A card which is off the bus reads as all ones, that is not endless data. */
static void test_card_off_the_bus(void **state)
{
	uint32_t produced = 5;
	GCQRing ring = { .ullRingProducedAddr = (uintptr_t)&produced, .ulRingConsumed = 5 };

	(void)state;
	assert_false(gcq_can_consume(&ring, NULL));
	produced = 6;
	assert_true(gcq_can_consume(&ring, NULL));
	produced = UINT32_MAX;
	assert_false(gcq_can_consume(&ring, NULL));
}

/* Entries the firmware has not taken yet are not overwritten. */
static void test_full_queue(void **state)
{
	uint32_t consumed = UINT32_MAX - 1;  /* the counters wrap around */
	GCQRing ring = { .ullRingConsumedAddr = (uintptr_t)&consumed, .ulRingNumSlots = 4 };

	(void)state;
	for (uint32_t used = 0; used < 4; used++) {
		ring.ulRingProduced = consumed + used;
		assert_true(gcq_can_produce(&ring, NULL));
	}
	ring.ulRingProduced = consumed + 4;
	assert_false(gcq_can_produce(&ring, NULL));
	consumed++;
	assert_true(gcq_can_produce(&ring, NULL));
}

/* Sessions start at different command IDs. All 4 are equal once in 2^48 runs. */
static void test_random_first_cid(void **state)
{
	uint16_t cid[4];
	bool differ = false;

	(void)state;
	assert_int_equal(gcq_userspace_init(), GCQ_ERRORS_NONE);

	for (int i = 0; i < 4; i++) {
		gcq_metal_ctx *ctx = NULL;

		assert_int_equal(gcq_userspace_create_context(&ctx, 7, false), GCQ_ERRORS_NONE);
		cid[i] = gcq_userspace_pending(ctx)->last_cid;
		differ |= (cid[i] != cid[0]);
		assert_int_equal(gcq_userspace_destroy_context(ctx), GCQ_ERRORS_NONE);
	}

	assert_true(differ);
	assert_int_equal(gcq_userspace_deinit(), GCQ_ERRORS_NONE);
}

/* An IDENTIFY inside of a flash must not start the heartbeats again. */
static void test_nested_pause(void **state)
{
	gcq_metal_ctx *ctx = NULL;

	(void)state;
	assert_int_equal(gcq_userspace_init(), GCQ_ERRORS_NONE);
	assert_int_equal(gcq_userspace_create_context(&ctx, 7, false), GCQ_ERRORS_NONE);

	gcq_userspace_pause_heartbeat(ctx, true);
	gcq_userspace_pause_heartbeat(ctx, true);
	gcq_userspace_pause_heartbeat(ctx, false);
	assert_int_equal(ctx->hb_paused, 1);
	gcq_userspace_pause_heartbeat(ctx, false);
	assert_int_equal(ctx->hb_paused, 0);

	assert_int_equal(gcq_userspace_destroy_context(ctx), GCQ_ERRORS_NONE);
	assert_int_equal(gcq_userspace_deinit(), GCQ_ERRORS_NONE);
}

static sigset_t thread_mask;

static void *get_mask(void *arg)
{
	pthread_sigmask(SIG_SETMASK, NULL, &thread_mask);
	return arg;
}

/* A reset holds back signals in its own thread, the others must not take them. */
static void test_thread_signals(void **state)
{
	pthread_t thread;
	sigset_t mask;

	(void)state;
	assert_int_equal(start_thread(&thread, get_mask, NULL), 0);
	assert_int_equal(pthread_join(thread, NULL), 0);
	assert_true(sigismember(&thread_mask, SIGINT));
	assert_true(sigismember(&thread_mask, SIGTERM));
	assert_true(sigismember(&thread_mask, SIGHUP));

	pthread_sigmask(SIG_SETMASK, NULL, &mask);
	assert_false(sigismember(&mask, SIGTERM));
}

int main(void)
{
	const struct CMUnitTest tests[] = {
		cmocka_unit_test(test_bar0_size),
		cmocka_unit_test(test_attach_retry),
		cmocka_unit_test(test_amc_starts),
		cmocka_unit_test(test_card_off_the_bus),
		cmocka_unit_test(test_full_queue),
		cmocka_unit_test(test_random_first_cid),
		cmocka_unit_test(test_nested_pause),
		cmocka_unit_test(test_thread_signals),
	};

	return cmocka_run_group_tests(tests, NULL, NULL);
}
