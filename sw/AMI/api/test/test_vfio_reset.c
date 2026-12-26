// SPDX-License-Identifier: GPL-2.0-only
/*
 * test_vfio_reset.c - This file contains tests for reload, hot reset and boot
 * partition changes of cards bound to vfio-pci.
 *
 * The PCI tree is a directory with fake sysfs files, the card a few stubs.
 *
 * Copyright (c) 2026 Advanced Micro Devices, Inc. All rights reserved.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <stdarg.h>
#include <stddef.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <errno.h>
#include <limits.h>
#include <fcntl.h>
#include <unistd.h>
#include <dirent.h>
#include <ftw.h>
#include <sys/file.h>
#include <sys/stat.h>

#include "cmocka.h"

#include "ami_internal.h"
#include "ami_device.h"
#include "ami_program.h"
#include "ami_device_internal.h"
#include "ami_eeprom_access.h"
#include "ami_sensor_internal.h"
#include "ami_gcq_common.h"
#include "ami_mfg_info.h"
#include "ami_ioctl.h"
#include "ami_sdr.h"
#include "metal_compat.h"

/*****************************************************************************/
/* Fake PCI tree                                                             */
/*****************************************************************************/

#define PORT	"0000:c0:01.0"
#define AMI_PF	"0000:c1:00.0"
#define QDMA_PF	"0000:c1:00.1"
#define VFIO	"vfio-pci"

/**
 * struct fake_func - one PCI function
 * @name: sysfs name
 * @driver: driver it is bound to (or NULL)
 * @probes: driver that takes it after a rescan (or NULL)
 * @override: is its driver_override vfio-pci?
 * @present: is it in the PCI tree?
 * @lost: a rescan does not bring it back
 */
struct fake_func {
	const char *name;
	const char *driver;
	const char *probes;
	bool        override;
	bool        present;
	bool        lost;
};

/* The context of the fake GCQ */
struct gcq_metal_ctx_internal {
	char name[32];
	bool open;
	bool wait;
	bool heartbeat;
};

static struct fake_func funcs[4];
static int n_funcs;
static char root[PATH_MAX];
static char events[2048];      /* what was written to the tree and the card */
static const char *fail_write; /* writes to paths with this fail */
static int n_open;             /* open contexts */
static int n_init;             /* references to the GCQ driver */
static int amc_major;          /* AMC version */
static int amc_minor;
static bool dead;              /* the AMC does not answer */
static bool dies;              /* the AMC does not survive a reset */
static bool aved;                 /* the card is not an AMR card */
static int late;               /* so many times, opening the device times out */
static bool fail_boot;
static bool fail_sensors;
static bool fail_eeprom;
static int fail_chunk;         /* writing this chunk fails */
static uint32_t pdi_pos;       /* position of the PDI in the image */
static int n_commands;         /* sent to the AMC, without IDENTIFY */
static int n_fpt_reads;
static int n_name_reads;
static int n_identify;
static int n_settle;           /* chunks sent with extra time */
static bool fail_mfg;
static long slept;
static bool port_awake;        /* the library keeps the port awake */
static bool port_may_sleep;    /* it did not during a removal or a rescan */

static void event(const char *what, const char *name)
{
	strcat(strcat(strcat(events, events[0] ? " " : ""), what), name);
}

static void make_path(char *path, const char *fmt, ...)
{
	va_list args;
	int n = snprintf(path, PATH_MAX, "%s", root);

	va_start(args, fmt);
	vsnprintf(path + n, PATH_MAX - n, fmt, args);
	va_end(args);
}

static void make_file(const char *dir, const char *name, size_t size)
{
	char path[PATH_MAX] = { 0 };
	FILE *f = NULL;

	make_path(path, "%s/%s", dir, name);
	f = fopen(path, "w");
	assert_non_null(f);
	assert_int_equal(ftruncate(fileno(f), size), 0);
	fclose(f);
}

static void make_dir(const char *dir)
{
	char path[PATH_MAX] = { 0 };

	make_path(path, "%s", dir);
	for (char *c = path + strlen(root) + 1; *c; c++) {
		if (*c != '/')
			continue;
		*c = '\0';
		mkdir(path, 0755);
		*c = '/';
	}
	mkdir(path, 0755);
}

static struct fake_func *get_func(const char *name)
{
	for (int i = 0; i < n_funcs; i++)
		if (!strcmp(funcs[i].name, name))
			return &funcs[i];
	fail_msg("no function %s", name);
	return NULL;
}

static void set_link(bool exists, const char *target, const char *path)
{
	unlink(path);
	if (exists)
		assert_int_equal(symlink(target, path), 0);
}

static void update_tree(void)
{
	static const char *const drivers[] = { VFIO, "qdma" };
	char path[PATH_MAX] = { 0 };
	char target[256] = { 0 };

	for (int i = 0; i < n_funcs; i++) {
		struct fake_func *f = &funcs[i];

		make_path(path, "/sys/bus/pci/devices/%s", f->name);
		snprintf(target, sizeof(target), "../../../devices/" PORT "/%s", f->name);
		set_link(f->present, target, path);

		make_path(path, "/sys/devices/" PORT "/%s/driver", f->name);
		snprintf(target, sizeof(target), "../../../bus/pci/drivers/%s",
			f->driver ? f->driver : "");
		set_link(f->present && f->driver, target, path);

		for (int d = 0; d < 2; d++) {
			make_path(path, "/sys/bus/pci/drivers/%s/%s", drivers[d], f->name);
			snprintf(target, sizeof(target), "../../../../devices/" PORT "/%s", f->name);
			set_link(f->present && f->driver && !strcmp(f->driver, drivers[d]),
				target, path);
		}
	}
}

static void add_func(const char *name, const char *driver)
{
	char dir[256] = { 0 };

	snprintf(dir, sizeof(dir), "/sys/devices/" PORT "/%s", name);
	make_dir(dir);
	make_file(dir, "remove", 0);
	make_file(dir, "driver_override", 0);

	funcs[n_funcs++] = (struct fake_func) { .name = name, .driver = driver, .present = true };
	update_tree();
}

static int setup(void **state)
{
	char dir[] = "test_vfio_reset.XXXXXX";
	char path[PATH_MAX] = { 0 };

	assert_non_null(mkdtemp(dir));
	assert_non_null(realpath(dir, root));
	n_funcs = 0;
	events[0] = '\0';
	fail_write = NULL;
	n_open = 0;
	n_init = 0;
	amc_major = 3;
	amc_minor = 1;
	dead = false;
	dies = false;
	aved = false;
	late = 0;
	fail_boot = false;
	fail_sensors = false;
	fail_eeprom = false;
	fail_chunk = -1;
	pdi_pos = 0;
	n_commands = 0;
	n_name_reads = 0;
	fail_mfg = false;
	slept = 0;
	port_awake = false;
	port_may_sleep = false;

	make_dir("/run");
	make_dir("/sys/bus/pci/devices");
	make_dir("/sys/bus/pci/drivers/" VFIO);
	make_dir("/sys/bus/pci/drivers/qdma");
	make_dir("/sys/devices/" PORT);
	make_file("/sys/bus/pci", "rescan", 0);
	make_file("/sys/bus/pci/drivers/" VFIO, "bind", 0);
	make_file("/sys/bus/pci/drivers/" VFIO, "unbind", 0);
	make_file("/sys/bus/pci/drivers/qdma", "unbind", 0);
	make_file("/sys/devices/" PORT, "config", 256);
	make_dir("/sys/devices/" PORT "/power");
	/* its content does not matter, but there must be some */
	make_file("/sys/devices/" PORT "/power", "control", 5);
	make_path(path, "/sys/bus/pci/devices/" PORT);
	set_link(true, "../../../devices/" PORT, path);

	add_func(AMI_PF, VFIO);
	add_func(QDMA_PF, VFIO);
	return 0;
}

static int remove_entry(const char *path, const struct stat *st, int type, struct FTW *ftw)
{
	(void)st;
	(void)type;
	(void)ftw;
	return remove(path);
}

static int teardown(void **state)
{
	(void)state;
	/* every way out restores the port and closes what it opened */
	assert_false(port_awake);
	assert_int_equal(n_open, 0);
	assert_int_equal(n_init, 0);
	return nftw(root, remove_entry, 16, FTW_DEPTH | FTW_PHYS);
}

/*****************************************************************************/
/* Wrappers                                                                  */
/*****************************************************************************/

static const char *redirect(const char *path, char buf[PATH_MAX])
{
	if (strncmp(path, "/sys/", 5) && strncmp(path, "/run/", 5))
		return path;

	make_path(buf, "%s", path);
	return buf;
}

extern int __real_open(const char *path, int flags, ...);

int __wrap_open(const char *path, int flags, ...)
{
	char buf[PATH_MAX] = { 0 };
	int mode = 0;

	if (flags & O_CREAT) {
		va_list args;

		va_start(args, flags);
		mode = va_arg(args, int);
		va_end(args);
	}

	return __real_open(redirect(path, buf), flags, mode);
}

extern DIR *__real_opendir(const char *path);

DIR *__wrap_opendir(const char *path)
{
	char buf[PATH_MAX] = { 0 };

	return __real_opendir(redirect(path, buf));
}

extern int __real_access(const char *path, int mode);

int __wrap_access(const char *path, int mode)
{
	char buf[PATH_MAX] = { 0 };

	return __real_access(redirect(path, buf), mode);
}

extern ssize_t __real_readlink(const char *path, char *out, size_t size);

ssize_t __wrap_readlink(const char *path, char *out, size_t size)
{
	char buf[PATH_MAX] = { 0 };

	return __real_readlink(redirect(path, buf), out, size);
}

extern int __real_mkdir(const char *path, mode_t mode);

int __wrap_mkdir(const char *path, mode_t mode)
{
	char buf[PATH_MAX] = { 0 };

	return __real_mkdir(redirect(path, buf), mode);
}

/* Would another process get the lock? */
static bool is_locked(int op)
{
	char path[PATH_MAX] = { 0 };
	bool locked = false;
	int fd = -1;

	make_path(path, "/run/ami/pci.lock");
	fd = __real_open(path, O_RDWR);
	if (fd < 0)
		return false;

	locked = flock(fd, op | LOCK_NB) != 0;
	close(fd);
	return locked;
}

extern ssize_t __real_write(int fd, const void *buf, size_t size);

ssize_t __wrap_write(int fd, const void *buf, size_t size)
{
	char link[64] = { 0 };
	char path[PATH_MAX] = { 0 };
	char text[32] = { 0 };
	char *file = NULL;

	snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
	if (__real_readlink(link, path, sizeof(path) - 1) <= 0 ||
	    strncmp(path, root, strlen(root)))
		return __real_write(fd, buf, size);

	if (fail_write && strstr(path, fail_write)) {
		errno = EIO;
		return -1;
	}

	/* nobody else may touch the tree meanwhile */
	assert_true(is_locked(LOCK_SH));

	memcpy(text, buf, size < sizeof(text) ? size : sizeof(text) - 1);
	file = strrchr(path, '/');
	*file++ = '\0';

	if (!strcmp(file, "remove")) {
		struct fake_func *f = get_func(strrchr(path, '/') + 1);

		/* the kernel would wait for the user of the device */
		assert_true(strcmp(f->name, AMI_PF) || n_open == 0);
		event("-", f->name + 11);
		port_may_sleep |= !port_awake;
		f->present = false;
		f->driver = NULL;
		f->override = false;
	} else if (!strcmp(file, "rescan")) {
		event("rescan", "");
		port_may_sleep |= !port_awake;
		for (int i = 0; i < n_funcs; i++) {
			if (funcs[i].present || funcs[i].lost)
				continue;
			funcs[i].present = true;
			funcs[i].driver = funcs[i].probes;
		}
	} else if (!strcmp(file, "driver_override")) {
		get_func(strrchr(path, '/') + 1)->override = !strcmp(text, VFIO);
	} else if (!strcmp(file, "unbind")) {
		event("unbind", text + 11);
		get_func(text)->driver = NULL;
	} else if (!strcmp(file, "bind")) {
		struct fake_func *f = get_func(text);

		if (!f->present || f->driver || !f->override) {
			errno = ENODEV;
			return -1;
		}
		/* without a name: they come in the order of the directory */
		event("bind", "");
		f->driver = VFIO;
	} else if (!strcmp(file, "control")) {
		port_awake = !strcmp(text, "on");
	} else if (!strcmp(file, "config")) {
		/* a port that sleeps would lose the card here */
		assert_true(port_awake);
		event((*(const uint16_t*)buf & 0x40) ? "reset" : "release", "");
		dead = dies;
		return __real_write(fd, buf, size);
	}

	update_tree();
	return size;
}

int __wrap_ami_msleep(long msec)
{
	slept += msec;
	return AMI_STATUS_OK;
}

/*****************************************************************************/
/* The card                                                                  */
/*****************************************************************************/

bool metal_vfio_is_supported(const char *bdf)
{
	return !!strcmp(bdf, "0000:01:00.0");
}

uint32_t gcq_userspace_init(void)
{
	n_init++;
	return GCQ_ERRORS_NONE;
}

uint32_t gcq_userspace_deinit(void)
{
	n_init--;
	return GCQ_ERRORS_NONE;
}

uint32_t gcq_userspace_create_context(gcq_metal_ctx **ctx, int dev_num, bool use_metal)
{
	(void)dev_num;
	(void)use_metal;
	*ctx = calloc(1, sizeof(**ctx));
	(*ctx)->wait = true;
	return GCQ_ERRORS_NONE;
}

uint32_t gcq_userspace_destroy_context(gcq_metal_ctx *ctx)
{
	assert_false(ctx->open);
	free(ctx);
	return GCQ_ERRORS_NONE;
}

uint32_t gcq_userspace_set_bdf(gcq_metal_ctx *ctx, const char *bdf)
{
	snprintf(ctx->name, sizeof(ctx->name), "%s", bdf);
	return GCQ_ERRORS_NONE;
}

uint32_t gcq_userspace_set_amc_timeout(gcq_metal_ctx *ctx, uint32_t seconds)
{
	ctx->wait = seconds != 0;
	return GCQ_ERRORS_NONE;
}

uint32_t gcq_userspace_open(gcq_metal_ctx *ctx, const GCQCfg *cfg)
{
	(void)cfg;

	/* VFIO opens a device only if its whole IOMMU group is free */
	for (int i = 0; i < n_funcs; i++) {
		if (!strncmp(funcs[i].name, ctx->name, 11) && funcs[i].present &&
		    funcs[i].driver && strcmp(funcs[i].driver, VFIO))
			return GCQ_ERRORS_INVALID_ARG;
	}

	if (aved)
		return GCQ_ERRORS_NOT_SUPPORTED;

	if (ctx->wait && late > 0) {
		late--;
		event("late", "");
		return GCQ_ERRORS_INVALID_ARG;
	}

	ctx->open = true;
	n_open++;
	return GCQ_ERRORS_NONE;
}

uint32_t gcq_userspace_close(gcq_metal_ctx *ctx)
{
	ctx->open = false;
	n_open--;
	return GCQ_ERRORS_NONE;
}

/* Something is written to the flash */
static int flash(const char *what)
{
	/* no removal of any card now, but other cards may be written */
	event(what, (is_locked(LOCK_EX) && !is_locked(LOCK_SH)) ? "" : "-unlocked");
	return 0;
}

uint32_t gcq_userspace_write(gcq_metal_ctx *ctx, const uint8_t *data, uint32_t len, uint32_t timeout)
{
	(void)ctx;
	(void)data;
	(void)len;
	(void)timeout;
	n_commands++;
	if (((const struct amc_proxy_cmd_request *)data)->hdr.opcode == AMC_PROXY_CMD_OPCODE_FPT_FLAGS)
		flash("fpt");
	return GCQ_ERRORS_NONE;
}

void *gcq_userspace_bar0_at(gcq_metal_ctx *ctx, uint64_t offset, uint64_t len)
{
	(void)ctx;
	(void)offset;
	(void)len;
	return NULL;
}

uint32_t gcq_userspace_start_heartbeat(gcq_metal_ctx *ctx)
{
	ctx->heartbeat = true;
	return GCQ_ERRORS_NONE;
}

uint32_t gcq_userspace_pause_heartbeat(gcq_metal_ctx *ctx, bool pause)
{
	(void)ctx;
	(void)pause;
	return GCQ_ERRORS_NONE;
}

uint32_t gcq_userspace_wait_idle(gcq_metal_ctx *ctx, uint32_t timeout_ms)
{
	(void)timeout_ms;
	assert_true(ctx->open);
	return GCQ_ERRORS_NONE;
}

void gcq_userspace_clear_log_index_for_bdf(const char *bdf)
{
	(void)bdf;
}

uint16_t ami_gcq_allocate_cid(gcq_metal_ctx *ctx)
{
	(void)ctx;
	return 1;
}

void ami_gcq_free_cid(gcq_metal_ctx *ctx, uint16_t cid)
{
	(void)ctx;
	(void)cid;
}

int ami_gcq_wait_response(gcq_metal_ctx *ctx, uint16_t cid, struct com_queue_entry *resp, uint32_t timeout)
{
	(void)ctx;
	(void)cid;
	(void)timeout;
	memset(resp, 0, sizeof(*resp));
	return 0;
}

void ami_gcq_collect_replies(gcq_metal_ctx *ctx)
{
	(void)ctx;
}

int ami_gcq_send_identify(gcq_metal_ctx *ctx, uint8_t *major, uint8_t *minor, uint8_t *patch)
{
	assert_true(ctx->open);
	n_identify++;

	if (dead)
		return -1;

	*major = amc_major;
	*minor = amc_minor;
	*patch = 0;
	return 0;
}

int ami_gcq_get_sdr(gcq_metal_ctx *ctx, uint8_t type, struct sdr_repo *repo)
{
	(void)ctx;
	if (type != SDR_TYPE_FPT)
		return -1;

	n_fpt_reads++;
	repo->fpt.hdr_primary.num_entries = 1;
	repo->fpt.partitions_primary = calloc(1, sizeof(*repo->fpt.partitions_primary));
	return 0;
}

void ami_free_sdr_repo(struct sdr_repo *repo)
{
	free(repo->fpt.partitions_primary);
	repo->fpt.partitions_primary = NULL;
}

void ami_dev_free_sensors(ami_device *dev)
{
	if (dev->sensors)
		free(dev->sensors->sensor_data);
	free(dev->sensors);
	dev->sensors = NULL;
}

int ami_gcq_device_boot(gcq_metal_ctx *ctx, uint32_t partition)
{
	/* the handle from ami_dev_find() does not wait for the AMC */
	assert_true(ctx->open && ctx->wait);
	assert_true(is_locked(LOCK_SH));
	assert_true(port_awake);
	if (fail_boot)
		return -1;

	assert_int_equal(partition, 1);
	event("boot", "");
	dead = dies;
	return 0;
}

int ami_gcq_partition_copy(gcq_metal_ctx *ctx, uint32_t src_device, uint32_t src_part,
	uint32_t dest_device, uint32_t dest_part)
{
	(void)src_device;
	(void)src_part;
	(void)dest_device;
	(void)dest_part;
	return flash("copy");
}

int ami_gcq_pdi_download_chunk(gcq_metal_ctx *ctx, const uint8_t *data, uint32_t len,
	uint32_t num, uint32_t size_kb, bool last, uint32_t boot_device, uint32_t partition,
	const uint8_t *md5, uint32_t total, bool settle, ami_event_handler progress, void *cb_data)
{
	char what[64] = { 0 };

	/* number, boot tag, last */
	snprintf(what, sizeof(what), "%u%s%s", num,
		(num > 0) ? "" :
		(*(const uint32_t *)&data[pdi_pos + 0x14] == 0xffffffff) ? "-notag" : "-tag",
		last ? "-last" : "");
	n_settle += settle;
	if (progress)
		progress(AMI_EVENT_STATUS_OK, len, cb_data);
	if (fail_chunk == (int)num)
		return -1;
	return flash(what);
}

int ami_gcq_pdi_program_chunk(gcq_metal_ctx *ctx, const uint8_t *data, uint32_t len,
	uint32_t num, uint32_t size_kb, bool last, uint32_t boot_device, uint32_t partition,
	const uint8_t *md5, uint32_t total, bool settle, ami_event_handler progress, void *cb_data)
{
	n_settle += settle;
	return flash("live");
}

int ami_gcq_eeprom_read(gcq_metal_ctx *ctx, uint8_t offset, uint8_t len, uint8_t *data)
{
	memset(data, 0, len);
	n_commands++;
	return 0;
}

int ami_gcq_eeprom_write(gcq_metal_ctx *ctx, uint8_t offset, uint8_t len, uint8_t *data)
{
	n_commands++;
	return fail_eeprom ? -1 : 0;
}

int ami_mfg_get_info(ami_device *dev, enum ami_mfg_field field, char buf[AMI_MFG_INFO_MAX_STR])
{
	if (field == AMI_MFG_PRODUCT_NAME)
		n_name_reads++;
	if (fail_mfg)
		return AMI_STATUS_ERROR;
	strcpy(buf, "ALVEO V80");
	return AMI_STATUS_OK;
}

int ami_sensor_discover(ami_device *dev)
{
	if (fail_sensors)
		return AMI_API_ERROR(AMI_ERROR_ERET);

	dev->sensors = calloc(1, sizeof(struct ami_sensor));
	dev->sensors->sensor_data = calloc(1, sizeof(struct ami_sensor_internal));
	return AMI_STATUS_OK;
}

/*****************************************************************************/
/* Tests                                                                     */
/*****************************************************************************/

static ami_device *find(void)
{
	ami_device *dev = NULL;

	assert_int_equal(ami_dev_find("c1:00.0", &dev), AMI_STATUS_OK);
	assert_non_null(dev);
	return dev;
}

static void test_find(void **state)
{
	ami_device *dev = NULL;
	ami_device *next = NULL;
	uint16_t num = 0;

	/* another card at the same address, and one that is not ours */
	add_func("0001:c1:00.0", VFIO);
	add_func("0000:01:00.0", VFIO);

	assert_int_equal(ami_dev_get_num_devices(&num), AMI_STATUS_OK);
	assert_int_equal(num, 2);

	assert_int_equal(ami_dev_find("c1:00.0", &dev), AMI_STATUS_ERROR);
	assert_int_equal(ami_last_error, AMI_ERROR_EINVAL);
	assert_null(dev);
	assert_int_equal(ami_dev_find("01:00.0", &dev), AMI_STATUS_ERROR);
	assert_int_equal(ami_last_error, AMI_ERROR_ENODEV);
	assert_int_equal(ami_dev_find("c1:00", &dev), AMI_STATUS_ERROR);
	assert_int_equal(ami_last_error, AMI_ERROR_EINVAL);

	assert_int_equal(ami_dev_find("0001:c1:00.0", &dev), AMI_STATUS_OK);
	assert_int_equal(dev->domain, 1);
	assert_string_equal(dev->gcq_ctx->name, "0001:c1:00.0");
	ami_dev_delete(&dev);

	/* one after the other */
	assert_int_equal(ami_dev_find_next(&dev, AMI_ANY_DEV, AMI_ANY_DEV, AMI_ANY_DEV, NULL),
		AMI_STATUS_OK);
	assert_int_equal(ami_dev_find_next(&next, AMI_ANY_DEV, AMI_ANY_DEV, AMI_ANY_DEV, dev),
		AMI_STATUS_OK);
	assert_int_not_equal(dev->domain, next->domain);
	ami_dev_delete(&dev);
	assert_int_equal(ami_dev_find_next(&dev, AMI_ANY_DEV, AMI_ANY_DEV, AMI_ANY_DEV, next),
		AMI_STATUS_ERROR);
	assert_int_equal(ami_last_error, AMI_ERROR_ENODEV);
	ami_dev_delete(&next);
}

static void test_hot_reset(void **state)
{
	ami_device *dev = find();

	/* a card in another domain is left alone */
	add_func("0001:c1:00.0", VFIO);

	assert_int_equal(ami_dev_hot_reset(&dev), AMI_STATUS_OK);
	assert_string_equal(events, "-1 -0 reset release rescan bind bind");
	assert_false(port_may_sleep);
	assert_string_equal(get_func(AMI_PF)->driver, VFIO);
	assert_string_equal(get_func(QDMA_PF)->driver, VFIO);
	assert_non_null(dev);
	assert_null(dev->sensors);
	assert_false(is_locked(LOCK_EX));
	ami_dev_delete(&dev);
}

/* The driver that had a function before gets it back, no matter who is faster */
static void test_rebind(void **state)
{
	ami_device *dev = find();

	get_func(AMI_PF)->probes = "qdma";
	get_func(QDMA_PF)->probes = VFIO;
	assert_int_equal(ami_dev_hot_reset(&dev), AMI_STATUS_OK);
	assert_string_equal(events, "-1 -0 reset release rescan unbind0 bind");
	ami_dev_delete(&dev);

	/* one that had no driver stays without */
	events[0] = '\0';
	get_func(QDMA_PF)->driver = NULL;
	get_func(AMI_PF)->probes = NULL;
	get_func(QDMA_PF)->probes = NULL;
	update_tree();
	dev = find();
	assert_int_equal(ami_dev_hot_reset(&dev), AMI_STATUS_OK);
	assert_string_equal(events, "-1 -0 reset release rescan bind");
	ami_dev_delete(&dev);
}

static void test_hot_reset_keeps_sensors(void **state)
{
	ami_device *dev = NULL;

	assert_int_equal(ami_dev_bringup("0000:c1:00.0", &dev), AMI_STATUS_OK);
	assert_int_equal(ami_dev_hot_reset(&dev), AMI_STATUS_OK);
	assert_non_null(dev->sensors);

	fail_sensors = true;
	assert_int_equal(ami_dev_hot_reset(&dev), AMI_STATUS_ERROR);
	assert_int_equal(ami_last_error, AMI_ERROR_ERET);
	assert_null(dev);

	assert_int_equal(ami_dev_bringup("0000:c1:00.0", &dev), AMI_STATUS_ERROR);
	assert_null(dev);
}

static void test_hot_reset_fails(void **state)
{
	ami_device *dev = find();

	/* a function that cannot be removed: the others come back, no reset */
	fail_write = AMI_PF "/remove";
	assert_int_equal(ami_dev_hot_reset(&dev), AMI_STATUS_ERROR);
	assert_int_equal(ami_last_error, AMI_ERROR_EIO);
	assert_string_equal(events, "-1 rescan bind");
	assert_non_null(dev);

	/* nothing removed: the handle is still the old one */
	events[0] = '\0';
	fail_write = QDMA_PF "/remove";
	assert_int_equal(ami_dev_hot_reset(&dev), AMI_STATUS_ERROR);
	assert_string_equal(events, "");
	assert_non_null(dev);

	/* the reset fails: the card comes back, but this is still an error */
	fail_write = "/config";
	assert_int_equal(ami_dev_hot_reset(&dev), AMI_STATUS_ERROR);
	assert_int_equal(ami_last_error, AMI_ERROR_EIO);
	assert_string_equal(events, "-1 -0 rescan bind bind");
	assert_non_null(dev);

	/* it does not come back to the driver */
	fail_write = VFIO "/bind";
	assert_int_equal(ami_dev_hot_reset(&dev), AMI_STATUS_ERROR);
	assert_int_equal(ami_last_error, AMI_ERROR_EIO);
	assert_null(dev);
}

static void test_hot_reset_state(void **state)
{
	ami_device *dev = find();

	/* it was READY and is not any more */
	dies = true;
	assert_int_equal(ami_dev_hot_reset(&dev), AMI_STATUS_ERROR);
	assert_int_equal(ami_last_error, AMI_ERROR_ERET);
	assert_null(dev);

	/* one that is not READY may stay so */
	dev = find();
	assert_int_equal(ami_dev_hot_reset(&dev), AMI_STATUS_OK);
	assert_non_null(dev);
	ami_dev_delete(&dev);
}

static void test_reload(void **state)
{
	ami_device *dev = find();

	assert_int_equal(ami_dev_pci_reload(&dev, NULL), AMI_STATUS_OK);
	assert_string_equal(events, "-1 -0 rescan bind bind");
	assert_non_null(dev);
	ami_dev_delete(&dev);

	/* by address, also if an earlier reset lost it */
	events[0] = '\0';
	assert_int_equal(ami_dev_pci_reload(NULL, "c1:00.0"), AMI_STATUS_OK);
	assert_string_equal(events, "-1 -0 rescan bind bind");

	events[0] = '\0';
	get_func(AMI_PF)->present = false;
	get_func(QDMA_PF)->present = false;
	update_tree();
	assert_int_equal(ami_dev_pci_reload(NULL, "c1:00.0"), AMI_STATUS_OK);
	assert_string_equal(events, "rescan -1 -0 rescan");

	assert_int_equal(ami_dev_pci_reload(NULL, "c1:00"), AMI_STATUS_ERROR);
	assert_int_equal(ami_last_error, AMI_ERROR_EINVAL);
}

static void test_card_lost(void **state)
{
	ami_device *dev = find();

	get_func(AMI_PF)->lost = true;
	assert_int_equal(ami_dev_hot_reset(&dev), AMI_STATUS_ERROR);
	assert_null(dev);
	assert_true(slept >= 60000);
	assert_false(is_locked(LOCK_EX));
	/* the other function is not left without its driver */
	assert_string_equal(get_func(QDMA_PF)->driver, VFIO);
}

/* All functions are removed in the order of the directory */
static const char *any_order(char *str)
{
	for (char *c = str; (c = strchr(c, '-')) != NULL; c++)
		memmove(c + 1, c + 2, strlen(c + 1));
	return str;
}

static void test_device_boot(void **state)
{
	ami_device *dev = find();

	/* the new image has one function less */
	get_func(QDMA_PF)->lost = true;
	assert_int_equal(ami_prog_device_boot(&dev, 1), AMI_STATUS_OK);
	assert_string_equal(any_order(events), "boot - - rescan bind");
	assert_false(port_may_sleep);
	assert_non_null(dev);
	assert_true(dev->gcq_ctx->open);
	/* the time of the POR, and nothing after the rescan */
	assert_int_equal(slept, 1200 + 30000);
	assert_false(is_locked(LOCK_EX));
	ami_dev_delete(&dev);
}

static void test_device_boot_late(void **state)
{
	ami_device *dev = find();

	late = 1;
	/* the one before the boot */
	assert_int_equal(ami_prog_device_boot(&dev, 1), AMI_STATUS_ERROR);
	assert_string_equal(events, "late");
	assert_null(dev);

	/* a handle that is open already is used as it is */
	events[0] = '\0';
	dev = find();
	dev->quick_open = false;
	dev->gcq_ctx->wait = true;
	late = 1;
	slept = 0;
	assert_int_equal(ami_prog_device_boot(&dev, 1), AMI_STATUS_OK);
	assert_string_equal(any_order(events), "boot - - rescan bind bind late");
	assert_int_equal(slept, 1200 + 30000 + 5000);
	assert_non_null(dev);

	/* the second time in a row, it is removed again */
	events[0] = '\0';
	late = 2;
	assert_int_equal(ami_prog_device_boot(&dev, 1), AMI_STATUS_OK);
	assert_string_equal(any_order(events), "boot - - rescan bind bind late late "
		"- - rescan bind bind");
	assert_non_null(dev);
	ami_dev_delete(&dev);
}

static void test_device_boot_fails(void **state)
{
	ami_device *dev = find();

	/* refused: nothing is removed */
	fail_boot = true;
	assert_int_equal(ami_prog_device_boot(&dev, 1), AMI_STATUS_ERROR);
	assert_int_equal(ami_last_error, AMI_ERROR_EIO);
	assert_string_equal(events, "");
	assert_non_null(dev);
	fail_boot = false;

	/* the card is back, but its AMC does not answer */
	dies = true;
	assert_int_equal(ami_prog_device_boot(&dev, 1), AMI_STATUS_ERROR);
	assert_int_equal(ami_last_error, AMI_ERROR_ERET);
	assert_null(dev);
	dead = false;
	dies = false;

	/* a function that cannot be removed: the first error is reported */
	dev = find();
	fail_write = QDMA_PF "/remove";
	assert_int_equal(ami_prog_device_boot(&dev, 1), AMI_STATUS_ERROR);
	assert_int_equal(ami_last_error, AMI_ERROR_EIO);
	assert_null(dev);
	fail_write = NULL;

	/* it does not come back at all */
	dev = find();
	get_func(AMI_PF)->lost = true;
	assert_int_equal(ami_prog_device_boot(&dev, 1), AMI_STATUS_ERROR);
	assert_int_equal(ami_last_error, AMI_ERROR_ENODEV);
	assert_null(dev);
}

/* A sysfs file does not end in a NUL and may be longer than the result */
static void test_strings(void **state)
{
	struct ami_device dev = { .bdf = AMI_MK_BDF(0xc1, 0, 0), .cdev = AMI_INVALID_FD };
	char path[PATH_MAX] = { 0 };
	char text[300] = { 0 };
	char buf[AMI_DEV_NAME_SIZE] = { 0 };
	FILE *f = NULL;

	memset(text, 'x', sizeof(text));
	make_path(path, "/sys/devices/" PORT "/" AMI_PF "/dev_name");
	f = fopen(path, "w");
	assert_int_equal(fwrite(text, 1, sizeof(text), f), sizeof(text));
	fclose(f);

	memset(buf, '?', sizeof(buf));
	assert_int_equal(ami_dev_get_name(&dev, buf), AMI_STATUS_OK);
	assert_int_equal(strlen(buf), AMI_DEV_NAME_SIZE - 1);

	dev.use_userspace_gcq = true;
	dev.info_cached = true;
	strcpy(dev.cached_name, "ALVEO V80");
	memset(buf, '?', sizeof(buf));
	assert_int_equal(ami_dev_get_name(&dev, buf), AMI_STATUS_OK);
	assert_string_equal(buf, "ALVEO V80");
}

/* The AMC is asked for the name when somebody wants it, once if it answers */
static void test_name(void **state)
{
	char buf[AMI_DEV_NAME_SIZE] = { 0 };
	ami_device *dev = find();

	assert_int_equal(n_name_reads, 0);
	fail_mfg = true;
	assert_int_equal(ami_dev_get_name(dev, buf), AMI_STATUS_OK);
	assert_string_equal(buf, "UNKNOWN");

	fail_mfg = false;
	for (int i = 0; i < 2; i++) {
		assert_int_equal(ami_dev_get_name(dev, buf), AMI_STATUS_OK);
		assert_string_equal(buf, "ALVEO V80");
	}
	assert_int_equal(n_name_reads, 2);
	ami_dev_delete(&dev);
}

/* The number of a closed file can belong to another one soon */
/* A second close must not drop the reference of another open device */
static void test_close_twice(void **state)
{
	ami_device *dev = find();

	n_init++;	/* the other device */
	assert_int_equal(ami_close_cdev(dev), AMI_STATUS_OK);
	assert_int_equal(ami_close_cdev(dev), AMI_STATUS_OK);
	ami_dev_delete(&dev);
	assert_int_equal(n_init, 1);
	n_init--;
}

static void test_close_legacy(void **state)
{
	struct ami_device dev = { .cdev = dup(STDERR_FILENO) };

	assert_int_not_equal(dev.cdev, AMI_INVALID_FD);
	assert_int_equal(ami_close_cdev(&dev), AMI_STATUS_OK);
	assert_int_equal(dev.cdev, AMI_INVALID_FD);
	assert_int_equal(ami_close_cdev(&dev), AMI_STATUS_OK);
}

/* exported by this library only, no header has it */
int ami_prog_set_fpt_flags(ami_device *dev, uint8_t boot_device, uint32_t num, uint32_t flags);

/* The AMC would get other numbers than the caller asked for */
static void test_out_of_range(void **state)
{
	struct ami_fpt_partition part = { 0 };
	struct ami_fpt_header hdr = { 0 };
	ami_device *dev = find();
	int ret[] = {
		ami_prog_download_pdi(dev, "/dev/null", 2, 0, NULL),
		ami_prog_download_pdi(dev, "/dev/null", 0, 16, NULL),
		ami_prog_update_fpt(dev, "/dev/null", 2, NULL),
		ami_prog_device_boot(&dev, 17),
		ami_prog_copy_partition(dev, 2, 0, 0, 0, NULL),
		ami_prog_copy_partition(dev, 0, 16, 0, 0, NULL),
		ami_prog_copy_partition(dev, 0, 0, 2, 0, NULL),
		ami_prog_copy_partition(dev, 0, 0, 0, 16, NULL),
		ami_prog_get_fpt_header(dev, 2, &hdr),
		ami_prog_get_fpt_partition(dev, 2, 0, &part),
		ami_prog_set_fpt_partition(dev, 2, 0, &part),
		ami_prog_set_fpt_partition(dev, 0, 16, &part),
		ami_prog_set_fpt_flags(dev, 2, 0, 0),
		ami_prog_set_fpt_flags(dev, 0, 16, 0),
	};

	for (size_t i = 0; i < sizeof(ret) / sizeof(ret[0]); i++)
		assert_int_equal(ret[i], AMI_STATUS_ERROR);
	assert_int_equal(ami_last_error, AMI_ERROR_EINVAL);
	assert_string_equal(events, "");

	assert_int_equal(ami_prog_set_fpt_flags(dev, 1, 15, 0), AMI_STATUS_OK);
	assert_int_equal(ami_prog_set_fpt_partition(dev, 1, 15, &part), AMI_STATUS_OK);
	/* with the lock against resets held */
	assert_string_equal(events, "fpt fpt");
	ami_dev_delete(&dev);
}

static void test_eeprom_range(void **state)
{
	uint8_t buf[256] = { 0 };
	ami_device *dev = find();

	assert_int_equal(ami_eeprom_read(dev, 0xf8, 16, buf), AMI_STATUS_ERROR);
	assert_int_equal(ami_last_error, AMI_ERROR_EINVAL);
	assert_int_equal(ami_eeprom_write(dev, 0xff, 2, buf), AMI_STATUS_ERROR);
	assert_int_equal(ami_eeprom_write(dev, 0, 0, buf), AMI_STATUS_ERROR);
	assert_int_equal(n_commands, 0);

	assert_int_equal(ami_eeprom_read(dev, 0xf0, 16, buf), AMI_STATUS_OK);
	assert_int_equal(ami_eeprom_write(dev, 0xff, 1, buf), AMI_STATUS_OK);
	assert_int_equal(ami_eeprom_write(dev, 0, 255, buf), AMI_STATUS_OK);
	assert_int_equal(n_commands, 3);

	fail_eeprom = true;
	assert_int_equal(ami_eeprom_write(dev, 0, 1, buf), AMI_STATUS_ERROR);
	assert_int_equal(ami_last_error, AMI_ERROR_EIO);
	ami_dev_delete(&dev);
}

static uint32_t written;

static void on_progress(enum ami_event_status status, uint64_t ctr, void *data)
{
	(void)status;
	(void)data;
	written += ctr;
}

/* Put the header of a bootable PDI into the image */
static void put_pdi(const char *image, uint32_t pos)
{
	FILE *f = fopen(image, "r+");

	assert_non_null(f);
	assert_int_equal(fseek(f, pos + 0x10, SEEK_SET), 0);
	assert_int_equal(fwrite("\x66\x55\x99\xAA" "XNLX", 1, 8, f), 8);
	fclose(f);
	pdi_pos = pos;
}

/* The boot tag is written last, so that a partial image does not boot */
static void test_flash_order(void **state)
{
	const size_t size = 2 * 1024 * 1024 + 100;
	char image[PATH_MAX] = { 0 };
	ami_device *dev = find();

	make_file("/run", "image", size);
	make_path(image, "/run/image");

	written = 0;
	assert_int_equal(ami_prog_download_pdi(dev, image, 0, 1, on_progress), AMI_STATUS_OK);
	assert_string_equal(events, "0-notag 1 2 0-tag-last");
	assert_int_equal(written, size);

	/* with a table, for this base design and for the other one */
	for (size_t i = 0; i < 2; i++) {
		make_file("/run", "image", size);
		put_pdi(image, i ? 0x8000 : 0x80000);
		events[0] = '\0';
		written = 0;
		assert_int_equal(ami_prog_update_fpt(dev, image, 0, on_progress), AMI_STATUS_OK);
		assert_string_equal(events, "0-notag 1 2 0-tag-last");
		assert_int_equal(written, size);
	}

	events[0] = '\0';
	fail_chunk = 1;
	assert_int_equal(ami_prog_update_fpt(dev, image, 0, NULL), AMI_STATUS_ERROR);
	assert_int_equal(ami_last_error, AMI_ERROR_EIO);
	assert_string_equal(events, "0-notag");
	fail_chunk = -1;

	/* a single chunk is written as it is */
	events[0] = '\0';
	make_file("/run", "image", 1024 * 1024);
	assert_int_equal(ami_prog_update_fpt(dev, image, 0, NULL), AMI_STATUS_OK);
	assert_string_equal(events, "0-tag-last");
	assert_false(is_locked(LOCK_EX));
	ami_dev_delete(&dev);
}

/* Only an AMC that replies when a chunk is written gets the next one at once */
static void test_flash_settle(void **state)
{
	static const struct {
		int major;
		int minor;
		bool dead;
		bool settle;
	} amc[] = {
		{ 3, 1, false, false },
		{ 3, 2, false, false },
		{ 4, 0, false, false },
		{ 3, 0, false, true },
		{ 2, 0, false, true },
		{ 3, 1, true, true },
	};
	char image[PATH_MAX] = { 0 };

	make_file("/run", "image", 1024 * 1024 + 100);
	make_path(image, "/run/image");

	for (size_t i = 0; i < sizeof(amc) / sizeof(amc[0]); i++) {
		amc_major = amc[i].major;
		amc_minor = amc[i].minor;
		dead = amc[i].dead;
		ami_device *dev = find();

		n_settle = 0;
		slept = 0;
		assert_int_equal(ami_prog_download_pdi(dev, image, 0, 1, NULL), AMI_STATUS_OK);
		assert_int_equal(n_settle, amc[i].settle ? 3 : 0);
		assert_int_equal(slept, amc[i].settle ? 300 : 0);
		ami_dev_delete(&dev);
	}
}

/* One request for all partitions, but never an old FPT after a write */
static void test_fpt_cache(void **state)
{
	struct ami_fpt_partition part = { 0 };
	struct ami_fpt_header hdr = { 0 };
	char image[PATH_MAX] = { 0 };
	ami_device *dev = find();

	n_fpt_reads = 0;
	assert_int_equal(ami_prog_get_fpt_header(dev, 0, &hdr), AMI_STATUS_OK);
	assert_int_equal(hdr.num_entries, 1);
	assert_int_equal(ami_prog_get_fpt_partition(dev, 0, 0, &part), AMI_STATUS_OK);
	assert_int_equal(ami_prog_get_fpt_partition(dev, 0, 1, &part), AMI_STATUS_ERROR);
	assert_int_equal(ami_last_error, AMI_ERROR_EINVAL);
	assert_int_equal(n_fpt_reads, 1);

	/* too old */
	dev->fpt_fetch_ms -= SDR_REPO_CACHE_TTL_MS;
	assert_int_equal(ami_prog_get_fpt_partition(dev, 0, 0, &part), AMI_STATUS_OK);
	assert_int_equal(n_fpt_reads, 2);

	assert_int_equal(ami_prog_set_fpt_flags(dev, 0, 0, 0), AMI_STATUS_OK);
	assert_int_equal(ami_prog_get_fpt_partition(dev, 0, 0, &part), AMI_STATUS_OK);
	assert_int_equal(n_fpt_reads, 3);

	assert_int_equal(ami_prog_copy_partition(dev, 0, 0, 0, 1, NULL), AMI_STATUS_OK);
	assert_int_equal(ami_prog_get_fpt_partition(dev, 0, 0, &part), AMI_STATUS_OK);
	assert_int_equal(n_fpt_reads, 4);

	/* also if the write failed */
	make_file("/run", "image", 256);
	make_path(image, "/run/image");
	fail_chunk = 0;
	assert_int_equal(ami_prog_update_fpt(dev, image, 0, NULL), AMI_STATUS_ERROR);
	fail_chunk = -1;
	assert_int_equal(ami_prog_get_fpt_partition(dev, 0, 0, &part), AMI_STATUS_OK);
	assert_int_equal(n_fpt_reads, 5);
	ami_dev_delete(&dev);
}

/* Only a handle that waits for the AMC has a heartbeat */
static void test_heartbeat(void **state)
{
	const struct ami_pci_addr addr = { 0, 0xc1, 0, 0 };
	ami_device *dev = find();

	assert_false(dev->gcq_ctx->heartbeat);
	ami_dev_delete(&dev);

	assert_int_equal(ami_dev_open_addr(&dev, &addr, true), AMI_STATUS_OK);
	assert_true(dev->gcq_ctx->heartbeat);
	ami_dev_delete(&dev);
}

/* An AMC that does not answer is not asked again at once, that takes 5 s */
static void test_no_answer(void **state)
{
	const struct ami_pci_addr addr = { 0, 0xc1, 0, 0 };
	char buf[AMI_DEV_STATE_SIZE] = { 0 };
	ami_device *dev = NULL;

	dead = true;
	n_identify = 0;
	assert_int_equal(ami_dev_open_addr(&dev, &addr, true), AMI_STATUS_OK);
	assert_int_equal(ami_dev_get_state(dev, buf), AMI_STATUS_OK);
	assert_string_equal(buf, "NO_AMC");
	assert_int_equal(n_identify, 1);
	ami_dev_delete(&dev);

	/* nor does a version from before the card was closed count */
	dead = false;
	assert_int_equal(ami_dev_open_addr(&dev, &addr, true), AMI_STATUS_OK);
	ami_close_cdev(dev);
	dead = true;
	assert_int_equal(ami_open_cdev(dev), AMI_STATUS_OK);
	assert_int_equal(ami_dev_get_state(dev, buf), AMI_STATUS_OK);
	assert_string_equal(buf, "NO_AMC");
	ami_dev_delete(&dev);
}

/* An AMC of another version: flashing and booting only, as with the kernel driver */
static void test_compat(void **state)
{
	const struct ami_pci_addr addr = { 0, 0xc1, 0, 0 };
	struct ami_fpt_partition part = { 0 };
	struct ami_fpt_header hdr = { 0 };
	uint8_t buf[1] = { 0 };
	char image[PATH_MAX] = { 0 };
	ami_device *dev = NULL;

	assert_int_equal(ami_dev_open_addr(&dev, &addr, true), AMI_STATUS_OK);
	assert_true(dev->gcq_ctx->heartbeat);
	assert_int_equal(ami_eeprom_read(dev, 0, 1, buf), AMI_STATUS_OK);
	assert_int_equal(n_commands, 1);
	ami_dev_delete(&dev);

	amc_major = 1;
	assert_int_equal(ami_dev_open_addr(&dev, &addr, true), AMI_STATUS_OK);
	assert_false(dev->gcq_ctx->heartbeat);
	n_commands = 0;
	assert_int_equal(ami_eeprom_read(dev, 0, 1, buf), AMI_STATUS_ERROR);
	assert_int_equal(ami_last_error, AMI_ERROR_EVER);
	assert_int_equal(ami_eeprom_write(dev, 0, 1, buf), AMI_STATUS_ERROR);
	assert_int_equal(ami_prog_copy_partition(dev, 0, 0, 0, 1, NULL), AMI_STATUS_ERROR);
	assert_int_equal(ami_prog_get_fpt_header(dev, 0, &hdr), AMI_STATUS_ERROR);
	assert_int_equal(ami_prog_get_fpt_partition(dev, 0, 0, &part), AMI_STATUS_ERROR);
	assert_int_equal(ami_prog_set_fpt_partition(dev, 0, 0, &part), AMI_STATUS_ERROR);
	assert_int_equal(ami_dev_set_amc_debug_level(dev, 0), AMI_STATUS_ERROR);
	assert_int_equal(ami_last_error, AMI_ERROR_EVER);
	assert_int_equal(n_commands, 0);
	assert_string_equal(events, "");

	make_file("/run", "image", 256);
	make_path(image, "/run/image");
	assert_int_equal(ami_prog_download_pdi(dev, image, 0, 1, NULL), AMI_STATUS_OK);
	assert_string_equal(events, "0-tag-last");
	ami_dev_delete(&dev);

	/* no answer at all: the command is not sent */
	dead = true;
	dev = find();
	assert_int_equal(ami_eeprom_read(dev, 0, 1, buf), AMI_STATUS_ERROR);
	assert_int_equal(ami_last_error, AMI_ERROR_EIO);
	assert_int_equal(n_commands, 0);
	ami_dev_delete(&dev);
}

/*****************************************************************************/

/* This profile only knows AMR cards and says what to do with another one. */
static void test_base(void **state)
{
	ami_device *dev = find();
	const struct ami_pci_addr addr = ami_dev_get_addr(dev);
	const char *name = NULL;

	(void)state;

	assert_int_equal(ami_dev_get_base(dev, &name), AMI_STATUS_OK);
	assert_string_equal(name, "amr");
	assert_int_equal(ami_dev_get_base(NULL, &name), AMI_STATUS_ERROR);
	assert_int_equal(ami_dev_get_base(dev, NULL), AMI_STATUS_ERROR);
	ami_dev_delete(&dev);

	aved = true;
	for (int wait = 0; wait < 2; wait++) {
		ami_set_last_error(AMI_ERROR_NONE, NULL);
		assert_int_equal(ami_dev_open_addr(&dev, &addr, wait), AMI_STATUS_ERROR);
		assert_int_equal(ami_last_error, AMI_ERROR_ENOTSUP);
		assert_non_null(strstr(ami_get_last_error(), "AVED cards need the kernel driver"));
		assert_null(dev);
	}
}

int main(void)
{
	const struct CMUnitTest tests[] = {
		cmocka_unit_test_setup_teardown(test_find, setup, teardown),
		cmocka_unit_test_setup_teardown(test_base, setup, teardown),
		cmocka_unit_test_setup_teardown(test_hot_reset, setup, teardown),
		cmocka_unit_test_setup_teardown(test_rebind, setup, teardown),
		cmocka_unit_test_setup_teardown(test_hot_reset_keeps_sensors, setup, teardown),
		cmocka_unit_test_setup_teardown(test_hot_reset_fails, setup, teardown),
		cmocka_unit_test_setup_teardown(test_hot_reset_state, setup, teardown),
		cmocka_unit_test_setup_teardown(test_reload, setup, teardown),
		cmocka_unit_test_setup_teardown(test_card_lost, setup, teardown),
		cmocka_unit_test_setup_teardown(test_device_boot, setup, teardown),
		cmocka_unit_test_setup_teardown(test_device_boot_late, setup, teardown),
		cmocka_unit_test_setup_teardown(test_device_boot_fails, setup, teardown),
		cmocka_unit_test_setup_teardown(test_strings, setup, teardown),
		cmocka_unit_test_setup_teardown(test_name, setup, teardown),
		cmocka_unit_test_setup_teardown(test_close_twice, setup, teardown),
		cmocka_unit_test_setup_teardown(test_close_legacy, setup, teardown),
		cmocka_unit_test_setup_teardown(test_out_of_range, setup, teardown),
		cmocka_unit_test_setup_teardown(test_eeprom_range, setup, teardown),
		cmocka_unit_test_setup_teardown(test_flash_order, setup, teardown),
		cmocka_unit_test_setup_teardown(test_flash_settle, setup, teardown),
		cmocka_unit_test_setup_teardown(test_fpt_cache, setup, teardown),
		cmocka_unit_test_setup_teardown(test_heartbeat, setup, teardown),
		cmocka_unit_test_setup_teardown(test_no_answer, setup, teardown),
		cmocka_unit_test_setup_teardown(test_compat, setup, teardown),
	};

	return cmocka_run_group_tests(tests, NULL, NULL);
}
