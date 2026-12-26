// SPDX-License-Identifier: GPL-2.0-only
/*
 * test_ami_reset.c - Unit test file for device lookup, reload, reset and boot
 *
 * The library runs unchanged against a fake PCI tree in a temporary directory:
 * the wrappers below redirect its paths there and act as the kernel, i.e. a
 * write to a "remove" or "rescan" file takes functions away or brings them back.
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
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <fcntl.h>
#include <unistd.h>
#include <dirent.h>
#include <ftw.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/eventfd.h>
#include <sys/utsname.h>

/* External includes */
#include "cmocka.h"

/* AMI API includes */
#include "ami_internal.h"
#include "ami_device.h"
#include "ami_device_internal.h"
#include "ami_program.h"
#include "ami_pci.h"
#include "ami_sensor_internal.h"
#include "ami_ioctl.h"
#include "ami_api_version.h"

/*****************************************************************************/
/* Fake PCI tree                                                             */
/*****************************************************************************/

/**
 * struct fake_func - one PCI function
 * @name: sysfs name
 * @port: sysfs name of the port above
 * @state: AMI device state, NULL if the function is not bound to the ami driver
 * @present: is it in the PCI tree?
 * @lost: a rescan does not bring it back
 * @unbound: the ami driver does not take it after a rescan
 * @base: content of its "base" file, NULL if the driver does not have one
 */
struct fake_func {
	const char *name;
	const char *port;
	const char *state;
	bool        present;
	bool        lost;
	bool        unbound;
	const char *base;
};

/* power control of a port while no card is being reset */
#define PORT_POWER	"auto\n"

static struct fake_func funcs[6];
static int              n_funcs;
static char             root[PATH_MAX];      /* the fake tree is below this */
static char             events[2048];        /* what the "kernel" was told to do */
static char             cdev_path[PATH_MAX]; /* last device file opened */
static const char      *fail_write;          /* writes to paths containing this fail */
static int              fail_readdir;        /* directory reads until one fails, -1: none */
static int              fail_probes;         /* bound functions coming back without AMC */
static bool             late_ready;          /* ... and with AMC 5 s later */
static bool             fail_sensors;
static unsigned long    fail_ioctl;          /* this request fails */
static int              n_cdev;              /* device files open */
static bool             list_domains;        /* the driver lists domains other than 0 */
static bool             interrupt;           /* the user wants to stop the first removal or pause */
static uint32_t         skip_events;         /* progress events not sent */
static uint32_t         aved_chunk;          /* chunk size of the driver for an AVED card */
static uint64_t         progress_total;      /* bytes reported to the caller */
static bool             port_awake;          /* the library keeps the port awake */
static long             slept;               /* ms */
static int              other_lock = -1;     /* the PCI lock of another process */
static long             other_lock_ms;       /* how long it is held */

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

static void make_file(const char *content, size_t len, const char *path)
{
	FILE *f = NULL;
	char full[PATH_MAX] = { 0 };

	make_path(full, "%s", path);
	f = fopen(full, "w");
	assert_non_null(f);
	assert_int_equal(fwrite(content, 1, len, f), len);
	fclose(f);
}

static void make_dir(const char *fmt, const char *a, const char *b)
{
	char path[PATH_MAX] = { 0 };

	make_path(path, fmt, a, b);
	for (char *c = path + strlen(root) + 1; *c; c++) {
		if (*c != '/')
			continue;
		*c = '\0';
		mkdir(path, 0755);
		*c = '/';
	}
	mkdir(path, 0755);
}

/* Bring links and the driver's device list in line with `funcs`. */
static void update_tree(void)
{
	char link[PATH_MAX] = { 0 };
	char target[256] = { 0 };
	char map[512] = { 0 };
	int n = 0;

	for (int i = 0; i < n_funcs; i++) {
		struct fake_func *f = &funcs[i];

		make_path(link, "/sys/bus/pci/devices/%s", f->name);
		unlink(link);
		snprintf(target, sizeof(target), "../../../devices/%s/%s", f->port, f->name);
		if (f->present)
			assert_int_equal(symlink(target, link), 0);

		make_path(link, "/sys/bus/pci/drivers/ami/%s", f->name);
		unlink(link);

		/* the ami driver adds its attributes when it is bound */
		snprintf(target, sizeof(target), "/sys/devices/%s/%s/base", f->port, f->name);
		make_path(link, "%s", target);
		unlink(link);
		if (!f->present || !f->state)
			continue;
		if (f->base)
			make_file(f->base, strlen(f->base), target);

		make_path(link, "/sys/bus/pci/drivers/ami/%s", f->name);
		snprintf(target, sizeof(target), "../../../../devices/%s/%s", f->port, f->name);
		assert_int_equal(symlink(target, link), 0);

		snprintf(target, sizeof(target), "/sys/devices/%s/%s/dev_state", f->port, f->name);
		make_file(f->state, strlen(f->state), target);

		/* minor i + 1, hwmon i + 11 */
		snprintf(map + strlen(map), sizeof(map) - strlen(map), "%s %d %d\n",
			f->name + ((list_domains && strncmp(f->name, "0000", 4)) ? 0 : 5),
			i + 1, i + 11);
		n++;
	}

	snprintf(target, sizeof(target), "%d\n", n);
	memmove(map + strlen(target), map, strlen(map) + 1);
	memcpy(map, target, strlen(target));
	make_file(map, strlen(map), "/sys/bus/pci/drivers/ami/devices");
}

static void add_func(const char *name, const char *port, const char *state)
{
	char path[PATH_MAX] = { 0 };
	char target[256] = { 0 };
	const char config[256] = { 0 };

	make_dir("/sys/devices/%s/%s", port, name);
	snprintf(path, sizeof(path), "/sys/devices/%s/%s/remove", port, name);
	make_file("", 0, path);
	snprintf(path, sizeof(path), "/sys/devices/%s/config", port);
	make_file(config, sizeof(config), path);
	make_dir("/sys/devices/%s/power", port, "");
	snprintf(path, sizeof(path), "/sys/devices/%s/power/control", port);
	make_file(PORT_POWER, strlen(PORT_POWER), path);
	snprintf(target, sizeof(target), "../../../devices/%s", port);
	make_path(path, "/sys/bus/pci/devices/%s", port);
	unlink(path);
	assert_int_equal(symlink(target, path), 0);

	funcs[n_funcs++] = (struct fake_func) { name, port, state, true, false, false };
	update_tree();
}

static struct fake_func *get_func(const char *name)
{
	for (int i = 0; i < n_funcs; i++)
		if (!strcmp(funcs[i].name, name))
			return &funcs[i];
	return NULL;
}

/* A card with the AMI function and a QDMA function. */
static int setup(void **state)
{
	char dir[] = "test_ami_reset.XXXXXX";

	assert_non_null(mkdtemp(dir));
	assert_non_null(realpath(dir, root));
	n_funcs = 0;
	events[0] = '\0';
	cdev_path[0] = '\0';
	fail_write = NULL;
	fail_readdir = -1;
	fail_probes = 0;
	late_ready = false;
	fail_sensors = false;
	fail_ioctl = 0;
	n_cdev = 0;
	list_domains = false;
	interrupt = false;
	skip_events = 0;
	aved_chunk = 1024 * 1024;
	port_awake = false;
	slept = 0;

	make_dir("/run", "", "");
	make_dir("/sys/bus/pci/devices", "", "");
	make_dir("/sys/bus/pci/drivers/ami", "", "");
	make_file("", 0, "/sys/bus/pci/rescan");

	add_func("0000:c1:00.0", "0000:c0:01.0", "READY\n");
	add_func("0000:c1:00.1", "0000:c0:01.0", NULL);
	return 0;
}

static int remove_entry(const char *path, const struct stat *st, int type, struct FTW *ftw)
{
	return remove(path);
}

static int teardown(void **state)
{
	/* every way out restores the port */
	assert_false(port_awake);

	return nftw(root, remove_entry, 16, FTW_DEPTH | FTW_PHYS);
}

/*****************************************************************************/
/* Redefinitions/Wrapping                                                    */
/*****************************************************************************/

/* Move the library's absolute paths below `root`. */
static const char *redirect(const char *path, char buf[PATH_MAX])
{
	if (strncmp(path, "/sys/", 5) && strncmp(path, "/run/", 5))
		return path;

	make_path(buf, "%s", path);
	return buf;
}

extern int __real_open(const char *path, int flags, ...);
extern int __real_close(int fd);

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

	if (!strncmp(path, "/dev/ami", 8)) {
		snprintf(cdev_path, sizeof(cdev_path), "%s", path);
		path = "/dev/null";
		n_cdev++;
	}

	return __real_open(redirect(path, buf), flags, mode);
}

extern FILE *__real_fopen(const char *path, const char *mode);

FILE *__wrap_fopen(const char *path, const char *mode)
{
	char buf[PATH_MAX] = { 0 };

	return __real_fopen(redirect(path, buf), mode);
}

extern DIR *__real_opendir(const char *path);

DIR *__wrap_opendir(const char *path)
{
	char buf[PATH_MAX] = { 0 };

	return __real_opendir(redirect(path, buf));
}

extern struct dirent *__real_readdir(DIR *dir);

struct dirent *__wrap_readdir(DIR *dir)
{
	if (fail_readdir >= 0 && fail_readdir-- == 0) {
		errno = EIO;
		return NULL;
	}

	return __real_readdir(dir);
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

/* Take the PCI lock as another process would, -1 if that is not possible. */
static int try_lock(int op)
{
	char path[PATH_MAX] = { 0 };
	int fd = -1;

	make_path(path, "/run/ami/pci.lock");
	fd = __real_open(path, O_RDWR);
	if (fd >= 0 && flock(fd, op | LOCK_NB)) {
		__real_close(fd);
		fd = -1;
	}

	return fd;
}

static bool is_locked(int op)
{
	int fd = try_lock(op);

	if (fd >= 0)
		__real_close(fd);
	return fd < 0;
}

static void send_signals(void)
{
	if (interrupt) {
		interrupt = false;
		raise(SIGINT);
		raise(SIGTERM);
		raise(SIGHUP);
	}
}

extern ssize_t __real_write(int fd, const void *buf, size_t size);

ssize_t __wrap_write(int fd, const void *buf, size_t size)
{
	char link[64] = { 0 };
	char path[PATH_MAX] = { 0 };
	char *file = NULL;

	snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
	if (__real_readlink(link, path, sizeof(path) - 1) <= 0 ||
	    strncmp(path, root, strlen(root)))
		return __real_write(fd, buf, size);

	if (fail_write && strstr(path, fail_write)) {
		errno = EIO;
		return -1;
	}

	/* nobody else may reset or flash meanwhile */
	assert_true(is_locked(LOCK_SH));

	file = strrchr(path, '/');
	*file++ = '\0';

	if (!strcmp(file, "remove")) {
		struct fake_func *f = get_func(strrchr(path, '/') + 1);

		send_signals();
		event("-", f->name);
		f->present = false;
	} else if (!strcmp(file, "rescan")) {
		event("rescan", "");
		for (int i = 0; i < n_funcs; i++) {
			if (funcs[i].present || funcs[i].lost)
				continue;
			funcs[i].present = true;
			if (funcs[i].unbound)
				funcs[i].state = NULL;
			if (funcs[i].state)
				funcs[i].state = (fail_probes > 0 && fail_probes--) ? "NO_AMC\n" : "READY\n";
		}
	} else if (!strcmp(file, "control")) {
		port_awake = !port_awake;
		assert_int_equal(size, strlen(port_awake ? "on" : PORT_POWER));
		assert_memory_equal(buf, port_awake ? "on" : PORT_POWER, size);
	} else if (!strcmp(file, "config")) {
		/* a port that sleeps would lose the card here */
		assert_true(port_awake);
		event((*(const uint16_t*)buf & 0x40) ? "reset" : "release", "");
		return __real_write(fd, buf, size);
	}

	update_tree();
	return size;
}

int __wrap_close(int fd)
{
	char link[64] = { 0 };
	char path[PATH_MAX] = { 0 };

	snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
	if (__real_readlink(link, path, sizeof(path) - 1) > 0 && !strcmp(path, "/dev/null"))
		n_cdev--;

	return __real_close(fd);
}

/* Report progress as the driver does: once per chunk, whose size depends on the card. */
static void send_progress(const struct ami_ioc_data_payload *payload)
{
	const char *base = get_func("0000:c1:00.0")->base;
	uint32_t chunk = (base && !strcmp(base, "aved\n")) ? aved_chunk : 6144 * 1024;
	struct utsname uts = { 0 };
	int major = 0, minor = 0;
	uint32_t n = 0;

	assert_int_equal(uname(&uts), 0);
	assert_int_equal(sscanf(uts.release, "%d.%d", &major, &minor), 2);

	for (uint32_t done = 0; done < payload->size; done += chunk)
		n++;

	/* before 6.8 an event carries the byte count */
	for (uint32_t i = skip_events; i < n; i++)
		eventfd_write(payload->efd, (major > 6 || (major == 6 && minor >= 8)) ? 1 :
			(i == n - 1) ? payload->size - i * chunk : chunk);
}

int __wrap_ioctl(int fd, unsigned long request, ...)
{
	void *arg = NULL;
	va_list args;

	va_start(args, request);
	arg = va_arg(args, void*);
	va_end(args);

	if (fail_ioctl && request == fail_ioctl) {
		errno = EPERM;
		return -1;
	}

	if (request == AMI_IOC_DEVICE_BOOT) {
		assert_true(port_awake);
		assert_true(is_locked(LOCK_SH));
		event("boot", "");
	}

	if (request == AMI_IOC_WRITE_BAR) {
		const struct ami_ioc_bar_data *bar = arg;

		/* the function with the BAR is still there, and nobody else resets */
		assert_true(get_func("0000:c1:00.0")->present);
		assert_true(is_locked(LOCK_SH));
		assert_int_equal(bar->num, 1);
		event((bar->bar_idx == 0 && bar->offset == 0x1040000 &&
			*(const uint32_t*)(uintptr_t)bar->addr == 1) ? "gpio" : "bar", "");
	}

	if (request == AMI_IOC_DOWNLOAD_PDI || request == AMI_IOC_COPY_PARTITION ||
	    request == AMI_IOC_SET_FPT_PARTITION)
		event("flash", (is_locked(LOCK_EX) && !is_locked(LOCK_SH)) ? "" : "-unlocked");

	if (request == AMI_IOC_DOWNLOAD_PDI) {
		const struct ami_ioc_data_payload *payload = arg;
		const uint8_t no_md5[sizeof(payload->pdi_md5)] = { 0 };
		const char *base = get_func("0000:c1:00.0")->base;

		/* only an AMR card gets the checksum */
		assert_int_equal(!memcmp(payload->pdi_md5, no_md5, sizeof(no_md5)),
			base && !strcmp(base, "aved\n"));

		if (payload->efd != AMI_INVALID_FD)
			send_progress(payload);
	}

	return 0;
}

int __wrap_ami_msleep(long msec)
{
	slept += msec;
	if (msec == 10000) {
		send_signals();
		event("settle", is_locked(LOCK_EX) ? "" : "-unlocked");
	}
	if (late_ready && msec == 5000) {
		funcs[0].state = "READY\n";
		update_tree();
	}
	if (other_lock >= 0 && slept >= other_lock_ms) {
		__real_close(other_lock);
		other_lock = -1;
	}
	return AMI_STATUS_OK;
}

int __wrap_ami_get_driver_version(struct ami_version *ami_version)
{
	ami_version->major = GIT_TAG_VER_MAJOR;
	ami_version->minor = GIT_TAG_VER_MINOR;
	return AMI_STATUS_OK;
}

int __wrap_ami_sensor_discover(ami_device *dev)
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

/* What removing and resetting the default card looks like */
#define REMOVED		"-0000:c1:00.1 -0000:c1:00.0"

static ami_device *find(const char *bdf)
{
	ami_device *dev = NULL;

	assert_int_equal(ami_dev_find(bdf, &dev), AMI_STATUS_OK);
	assert_non_null(dev);
	return dev;
}

void test_parse(void **state)
{
	static const char *const junk[] = {
		"00.1:c1:00.0", "", "c1", "c1:00", "c1:00.", ":00.0", "c1:00.8", "c1:20.0", "1c1:00.0",
		"c1:00.00", "c1:00.0 ", " c1:00.0", "c1:00.0x", "c1:+0.0", "0xc1:00.0",
		"c1:00:0", "zz:00.0", "001:c1:00.0", "000000001:c1:00.0",
		"ffffffff:c1:00.0", ":c1:00.0", "0:0000:c1:00.0", "0000:c1:00.0:", "c1.00.0",
	};
	struct ami_pci_addr addr = { 0 };
	ami_device *dev = NULL;

	assert_true(ami_pci_parse("c1:1f.7", &addr));
	assert_int_equal(addr.domain, AMI_PCI_DOMAIN_ANY);
	assert_int_equal(addr.bus, 0xc1);
	assert_int_equal(addr.dev, 0x1f);
	assert_int_equal(addr.func, 7);

	assert_true(ami_pci_parse("0001:C1:00.0", &addr));
	assert_int_equal(addr.domain, 1);
	assert_int_equal(addr.bus, 0xc1);

	assert_true(ami_pci_parse("10000:01:00.0", &addr));
	assert_int_equal(addr.domain, 0x10000);

	assert_false(ami_pci_parse(NULL, &addr));

	for (size_t i = 0; i < sizeof(junk) / sizeof(junk[0]); i++) {
		if (ami_pci_parse(junk[i], &addr))
			fail_msg("\"%s\" was accepted", junk[i]);

		assert_int_equal(ami_dev_find(junk[i], &dev), AMI_STATUS_ERROR);
		assert_int_equal(ami_last_error, AMI_ERROR_EINVAL);
		assert_int_equal(ami_dev_pci_reload(NULL, junk[i]), AMI_STATUS_ERROR);
		assert_int_equal(ami_last_error, AMI_ERROR_EINVAL);
	}

	assert_null(dev);
	assert_string_equal(events, "");
}

void test_find_next(void **state)
{
	ami_device *dev = NULL;
	ami_device *next = NULL;

	add_func("0000:21:03.0", "0000:20:01.0", "READY\n");

	assert_int_equal(ami_dev_find_next(&dev, AMI_ANY_DEV, AMI_ANY_DEV, AMI_ANY_DEV, NULL), AMI_STATUS_OK);
	assert_int_equal(dev->bdf, AMI_MK_BDF(0xc1, 0, 0));
	assert_int_equal(dev->cdev_num, 1);
	assert_int_equal(dev->hwmon_num, 11);
	assert_string_equal(cdev_path, "/dev/ami-bdf-c1:00.0");

	assert_int_equal(ami_dev_find_next(&next, AMI_ANY_DEV, AMI_ANY_DEV, AMI_ANY_DEV, dev), AMI_STATUS_OK);
	assert_int_equal(next->bdf, AMI_MK_BDF(0x21, 3, 0));
	ami_dev_delete(&dev);
	assert_null(dev);

	assert_int_equal(ami_dev_find_next(&dev, AMI_ANY_DEV, AMI_ANY_DEV, AMI_ANY_DEV, next), AMI_STATUS_ERROR);
	assert_null(dev);
	ami_dev_delete(&next);

	assert_int_equal(ami_dev_find_next(&dev, 0x21, AMI_ANY_DEV, AMI_ANY_DEV, NULL), AMI_STATUS_OK);
	assert_int_equal(dev->bdf, AMI_MK_BDF(0x21, 3, 0));
	ami_dev_delete(&dev);

	assert_int_equal(ami_dev_find_next(&dev, AMI_ANY_DEV, 3, AMI_ANY_DEV, NULL), AMI_STATUS_OK);
	assert_int_equal(dev->bdf, AMI_MK_BDF(0x21, 3, 0));
	ami_dev_delete(&dev);
}

void test_find(void **state)
{
	ami_device *dev = find("c1:00.0");

	assert_int_equal(dev->bdf, AMI_MK_BDF(0xc1, 0, 0));
	ami_dev_delete(&dev);

	assert_int_equal(ami_dev_find("c2:00.0", &dev), AMI_STATUS_ERROR);
	assert_int_equal(ami_last_error, AMI_ERROR_ENODEV);
	assert_null(dev);

	assert_int_equal(ami_dev_bringup("c1:00.0", &dev), AMI_STATUS_OK);
	assert_non_null(dev->sensors);
	ami_dev_delete(&dev);
}

static void set_base(const char *base)
{
	get_func("0000:c1:00.0")->base = base;
	update_tree();
}

void test_base(void **state)
{
	static const char *const junk[] = {
		"", "\n", "junk\n", "ave\n", "avedx\n", "AVED\n", "aved amr\n", "amr\naved\n",
	};
	ami_device *dev = find("c1:00.0");
	const char *name = NULL;
	char path[PATH_MAX] = { 0 };

	/* a driver without the attribute only knows AMR */
	assert_int_equal(dev->base, AMI_BASE_AMR);
	assert_int_equal(ami_dev_get_base(dev, &name), AMI_STATUS_OK);
	assert_string_equal(name, "amr");

	assert_int_equal(ami_dev_get_base(NULL, &name), AMI_STATUS_ERROR);
	assert_int_equal(ami_last_error, AMI_ERROR_EINVAL);
	assert_int_equal(ami_dev_get_base(dev, NULL), AMI_STATUS_ERROR);
	ami_dev_delete(&dev);

	set_base("aved\n");
	dev = find("c1:00.0");
	assert_int_equal(dev->base, AMI_BASE_AVED);
	assert_int_equal(ami_dev_get_base(dev, &name), AMI_STATUS_OK);
	assert_string_equal(name, "aved");
	ami_dev_delete(&dev);

	set_base("amr\n");
	dev = find("c1:00.0");
	assert_int_equal(dev->base, AMI_BASE_AMR);
	ami_dev_delete(&dev);

	/* a wrong guess could reset the card in the wrong way */
	for (size_t i = 0; i < sizeof(junk) / sizeof(junk[0]); i++) {
		set_base(junk[i]);
		if (ami_dev_find("c1:00.0", &dev) != AMI_STATUS_ERROR)
			fail_msg("\"%s\" was accepted", junk[i]);
		assert_int_equal(ami_last_error, AMI_ERROR_EFMT);
		assert_null(dev);
	}

	/* it is there, but cannot be read or opened */
	set_base(NULL);
	make_path(path, "/sys/bus/pci/devices/0000:c1:00.0/base");
	assert_int_equal(mkdir(path, 0755), 0);
	assert_int_equal(ami_dev_find("c1:00.0", &dev), AMI_STATUS_ERROR);
	assert_int_equal(ami_last_error, AMI_ERROR_EIO);
	assert_int_equal(rmdir(path), 0);
	assert_int_equal(symlink("base", path), 0);
	assert_int_equal(ami_dev_find("c1:00.0", &dev), AMI_STATUS_ERROR);
	assert_int_equal(ami_last_error, AMI_ERROR_EBADF);
	assert_null(dev);
	assert_int_equal(n_cdev, 0);
}

/* A handle that cannot be set up is not returned and leaves nothing open. */
void test_setup_error(void **state)
{
	ami_device *dev = NULL;

	fail_ioctl = AMI_IOC_APP_SETUP;
	assert_int_equal(ami_dev_find("c1:00.0", &dev), AMI_STATUS_ERROR);
	assert_int_equal(ami_last_error, AMI_ERROR_EIO);
	assert_null(dev);
	assert_int_equal(n_cdev, 0);

	fail_ioctl = 0;
	fail_sensors = true;
	assert_int_equal(ami_dev_bringup("c1:00.0", &dev), AMI_STATUS_ERROR);
	assert_int_equal(ami_last_error, AMI_ERROR_ERET);
	assert_null(dev);
	assert_int_equal(n_cdev, 0);

	/* the card is back, but the new handle cannot be set up like the old one */
	fail_sensors = false;
	assert_int_equal(ami_dev_bringup("c1:00.0", &dev), AMI_STATUS_OK);
	assert_int_equal(n_cdev, 1);
	fail_sensors = true;
	assert_int_equal(ami_dev_pci_reload(&dev, NULL), AMI_STATUS_ERROR);
	assert_int_equal(ami_last_error, AMI_ERROR_ERET);
	assert_null(dev);
	assert_int_equal(n_cdev, 0);
}

void test_get_pci_port(void **state)
{
	ami_device *dev = find("c1:00.0");
	char port[AMI_DEV_PCI_PORT_SIZE] = { 0 };

	assert_int_equal(ami_dev_get_pci_port(dev, port), AMI_STATUS_OK);
	assert_string_equal(port, "0000:c0:01.0");
	ami_dev_delete(&dev);
}

/* The only card is in another domain than 0. */
void test_domain(void **state)
{
	ami_device *dev = NULL;
	char port[AMI_DEV_PCI_PORT_SIZE] = { 0 };
	char dev_state[AMI_DEV_STATE_SIZE] = { 0 };

	n_funcs = 0;
	add_func("0001:21:00.0", "0001:20:01.0", "READY\n");
	add_func("0001:21:00.1", "0001:20:01.0", NULL);

	assert_int_equal(ami_dev_find("0000:21:00.0", &dev), AMI_STATUS_ERROR);
	assert_int_equal(ami_last_error, AMI_ERROR_ENODEV);

	dev = find("21:00.0");
	assert_int_equal(dev->domain, 1);
	assert_string_equal(cdev_path, "/dev/ami-bdf-21:00.0");
	assert_int_equal(ami_dev_get_state(dev, dev_state), AMI_STATUS_OK);
	assert_string_equal(dev_state, "READY");
	assert_int_equal(ami_dev_get_pci_port(dev, port), AMI_STATUS_OK);
	assert_string_equal(port, "0001:20:01.0");

	assert_int_equal(ami_dev_hot_reset(&dev), AMI_STATUS_OK);
	assert_string_equal(events, "-0001:21:00.1 -0001:21:00.0 reset release rescan");
	assert_int_equal(dev->domain, 1);
	ami_dev_delete(&dev);

	/* the same with a driver that lists the domain */
	list_domains = true;
	update_tree();
	dev = find("21:00.0");
	assert_int_equal(dev->domain, 1);
	assert_string_equal(cdev_path, "/dev/ami-bdf-0001:21:00.0");
	ami_dev_delete(&dev);
}

/* Two cards with the same address in two domains. */
void test_two_domains(void **state)
{
	ami_device *dev = NULL;
	ami_device *next = NULL;

	add_func("0001:c1:00.0", "0001:c0:01.0", NULL);
	add_func("0001:c1:00.1", "0001:c0:01.0", NULL);

	/* only one is bound to the driver, which does not list domains */
	dev = find("c1:00.0");
	assert_int_equal(dev->domain, 0);
	assert_int_equal(ami_dev_find("0001:c1:00.0", &next), AMI_STATUS_ERROR);
	assert_int_equal(ami_last_error, AMI_ERROR_ENODEV);
	assert_int_equal(ami_dev_pci_reload(&dev, NULL), AMI_STATUS_OK);
	assert_string_equal(events, REMOVED " rescan");
	ami_dev_delete(&dev);

	/* a reload by address could mean the unbound one */
	events[0] = '\0';
	assert_int_equal(ami_dev_pci_reload(NULL, "c1:00.0"), AMI_STATUS_ERROR);
	assert_int_equal(ami_last_error, AMI_ERROR_EINVAL);
	assert_string_equal(events, "");
	assert_int_equal(ami_dev_pci_reload(NULL, "0001:c1:00.0"), AMI_STATUS_OK);
	assert_string_equal(events, "-0001:c1:00.1 -0001:c1:00.0 rescan");

	/* both are bound */
	get_func("0001:c1:00.0")->state = "READY\n";
	list_domains = true;
	update_tree();

	assert_int_equal(ami_dev_find("c1:00.0", &dev), AMI_STATUS_ERROR);
	assert_int_equal(ami_last_error, AMI_ERROR_EINVAL);
	assert_null(dev);

	dev = find("0000:c1:00.0");
	assert_int_equal(dev->domain, 0);
	assert_int_equal(dev->cdev_num, 1);
	ami_dev_delete(&dev);

	dev = find("0001:c1:00.0");
	assert_int_equal(dev->domain, 1);
	assert_int_equal(dev->cdev_num, 3);
	events[0] = '\0';
	assert_int_equal(ami_dev_hot_reset(&dev), AMI_STATUS_OK);
	assert_string_equal(events, "-0001:c1:00.1 -0001:c1:00.0 reset release rescan");
	assert_int_equal(dev->domain, 1);
	ami_dev_delete(&dev);

	/* the search without an address gives both */
	assert_int_equal(ami_dev_find_next(&dev, AMI_ANY_DEV, AMI_ANY_DEV, AMI_ANY_DEV, NULL), AMI_STATUS_OK);
	assert_int_equal(ami_dev_find_next(&next, AMI_ANY_DEV, AMI_ANY_DEV, AMI_ANY_DEV, dev), AMI_STATUS_OK);
	assert_int_equal(dev->domain, 0);
	assert_int_equal(next->domain, 1);
	ami_dev_delete(&dev);
	ami_dev_delete(&next);

	/* a driver that does not list domains, with neither card in domain 0 */
	n_funcs = 0;
	add_func("0001:21:00.0", "0001:20:01.0", "READY\n");
	add_func("0002:21:00.0", "0002:20:01.0", "READY\n");
	list_domains = false;
	update_tree();
	assert_int_equal(ami_dev_find("21:00.0", &dev), AMI_STATUS_ERROR);
	assert_int_equal(ami_last_error, AMI_ERROR_EINVAL);
	assert_null(dev);
}

void test_reload(void **state)
{
	ami_device *dev = find("c1:00.0");

	/* Happy path - Device handle given */
	assert_int_equal(ami_dev_pci_reload(&dev, NULL), AMI_STATUS_OK);
	assert_string_equal(events, REMOVED " rescan");
	assert_non_null(dev);
	assert_int_equal(dev->bdf, AMI_MK_BDF(0xc1, 0, 0));
	assert_null(dev->sensors);
	ami_dev_delete(&dev);

	/* Happy path - BDF string given */
	events[0] = '\0';
	assert_int_equal(ami_dev_pci_reload(NULL, "c1:00.0"), AMI_STATUS_OK);
	assert_string_equal(events, REMOVED " rescan");

	/* Failure path - a function cannot be removed */
	events[0] = '\0';
	fail_write = "c1:00.0/remove";
	assert_int_equal(ami_dev_pci_reload(NULL, "c1:00.0"), AMI_STATUS_ERROR);
	assert_int_equal(ami_last_error, AMI_ERROR_EIO);
	assert_string_equal(events, "-0000:c1:00.1 rescan");
}

/* Only the AMI function of an AVED card is removed. */
void test_reload_aved(void **state)
{
	struct fake_func *f = get_func("0000:c1:00.0");
	ami_device *dev = NULL;
	char path[PATH_MAX] = { 0 };

	set_base("aved\n");
	dev = find("c1:00.0");
	assert_int_equal(ami_dev_pci_reload(&dev, NULL), AMI_STATUS_OK);
	assert_string_equal(events, "-0000:c1:00.0 rescan");
	assert_non_null(dev);
	assert_int_equal(dev->base, AMI_BASE_AVED);
	ami_dev_delete(&dev);

	events[0] = '\0';
	assert_int_equal(ami_dev_pci_reload(NULL, "c1:00.0"), AMI_STATUS_OK);
	assert_string_equal(events, "-0000:c1:00.0 rescan");

	/* it does not wait for a function it did not remove */
	events[0] = '\0';
	slept = 0;
	get_func("0000:c1:00.1")->present = false;
	get_func("0000:c1:00.1")->lost = true;
	update_tree();
	assert_int_equal(ami_dev_pci_reload(NULL, "c1:00.0"), AMI_STATUS_OK);
	assert_string_equal(events, "-0000:c1:00.0 rescan");
	get_func("0000:c1:00.1")->lost = false;
	get_func("0000:c1:00.1")->present = true;
	update_tree();

	/* the function cannot be removed */
	events[0] = '\0';
	fail_write = "c1:00.0/remove";
	assert_int_equal(ami_dev_pci_reload(NULL, "c1:00.0"), AMI_STATUS_ERROR);
	assert_int_equal(ami_last_error, AMI_ERROR_EIO);
	assert_string_equal(events, "rescan");
	fail_write = NULL;

	/* nothing is touched as long as the base is not clear */
	events[0] = '\0';
	set_base("junk\n");
	assert_int_equal(ami_dev_pci_reload(NULL, "c1:00.0"), AMI_STATUS_ERROR);
	assert_int_equal(ami_last_error, AMI_ERROR_EFMT);
	assert_string_equal(events, "");

	/* without the driver nobody knows the base: remove everything */
	set_base("aved\n");
	f->state = NULL;
	update_tree();
	assert_int_equal(ami_dev_pci_reload(NULL, "c1:00.0"), AMI_STATUS_OK);
	assert_string_equal(events, REMOVED " rescan");

	/* a file of this name from another driver means nothing */
	events[0] = '\0';
	snprintf(path, sizeof(path), "/sys/devices/%s/%s/base", f->port, f->name);
	make_file("1\n", 2, path);
	assert_int_equal(ami_dev_pci_reload(NULL, "c1:00.0"), AMI_STATUS_OK);
	assert_string_equal(events, REMOVED " rescan");

	/* a driver which reports AMR is the same as one without the attribute */
	events[0] = '\0';
	f->state = "READY\n";
	set_base("amr\n");
	assert_int_equal(ami_dev_pci_reload(NULL, "c1:00.0"), AMI_STATUS_OK);
	assert_string_equal(events, REMOVED " rescan");
}

/* The device is missing from the tree, with or without the other function. */
void test_reload_missing(void **state)
{
	struct fake_func *f = get_func("0000:c1:00.0");

	f->present = false;
	update_tree();
	assert_int_equal(ami_dev_pci_reload(NULL, "c1:00.0"), AMI_STATUS_OK);
	assert_string_equal(events, "rescan " REMOVED " rescan");
	assert_true(f->present);

	events[0] = '\0';
	f->present = false;
	get_func("0000:c1:00.1")->present = false;
	update_tree();
	assert_int_equal(ami_dev_pci_reload(NULL, "c1:00.0"), AMI_STATUS_OK);
	assert_string_equal(events, "rescan " REMOVED " rescan");

	/* it does not come back: the other function is left alone */
	events[0] = '\0';
	f->present = false;
	f->lost = true;
	update_tree();
	assert_int_equal(ami_dev_pci_reload(NULL, "c1:00.0"), AMI_STATUS_ERROR);
	assert_int_equal(ami_last_error, AMI_ERROR_ENODEV);
	assert_string_equal(events, "rescan");
}

/* The card is in the PCI tree again, but not as it should be. */
void test_state_after_reset(void **state)
{
	struct fake_func *f = get_func("0000:c1:00.0");
	ami_device *dev = find("c1:00.0");

	/* it was READY and comes back without AMC */
	fail_probes = 1;
	assert_int_equal(ami_dev_pci_reload(&dev, NULL), AMI_STATUS_ERROR);
	assert_int_equal(ami_last_error, AMI_ERROR_ERET);
	assert_non_null(strstr(ami_get_last_error(), "0000:c1:00.0 is in state NO_AMC"));
	assert_non_null(dev);

	/* that is as good as before */
	fail_probes = 1;
	assert_int_equal(ami_dev_pci_reload(&dev, NULL), AMI_STATUS_OK);
	fail_probes = 1;
	assert_int_equal(ami_dev_hot_reset(&dev), AMI_STATUS_OK);
	assert_non_null(dev);

	/* the same for a hot reset */
	assert_int_equal(ami_dev_hot_reset(&dev), AMI_STATUS_OK);
	assert_string_equal(f->state, "READY\n");
	fail_probes = 1;
	assert_int_equal(ami_dev_hot_reset(&dev), AMI_STATUS_ERROR);
	assert_int_equal(ami_last_error, AMI_ERROR_ERET);
	assert_non_null(dev);
	assert_int_equal(ami_dev_hot_reset(&dev), AMI_STATUS_OK);

	/* a function never comes back */
	slept = 0;
	get_func("0000:c1:00.1")->lost = true;
	assert_int_equal(ami_dev_pci_reload(&dev, NULL), AMI_STATUS_ERROR);
	assert_int_equal(ami_last_error, AMI_ERROR_ENODEV);
	assert_int_equal(slept, 60000);
	assert_non_null(dev);
	get_func("0000:c1:00.1")->lost = false;

	/* the driver does not take the device again */
	assert_int_equal(ami_dev_pci_reload(&dev, NULL), AMI_STATUS_OK);
	f->unbound = true;
	assert_int_equal(ami_dev_pci_reload(&dev, NULL), AMI_STATUS_ERROR);
	assert_int_equal(ami_last_error, AMI_ERROR_ENODEV);
	assert_non_null(strstr(ami_get_last_error(), "not bound"));
	assert_null(dev);

	/* and a reload gets it back */
	f->unbound = false;
	f->state = "READY\n";
	assert_int_equal(ami_dev_pci_reload(NULL, "c1:00.0"), AMI_STATUS_OK);
}

/* Without a rescan nothing comes back, so do not wait for it. */
void test_rescan_error(void **state)
{
	ami_device *dev = find("c1:00.0");

	fail_write = "/rescan";
	assert_int_equal(ami_dev_pci_reload(&dev, NULL), AMI_STATUS_ERROR);
	assert_int_equal(ami_last_error, AMI_ERROR_EIO);
	assert_non_null(strstr(ami_get_last_error(), "ami_pci_rescan"));
	assert_string_equal(events, REMOVED);
	assert_int_equal(slept, 0);
	assert_null(dev);
}

/* A later error does not hide the one that broke the reset. */
void test_first_error(void **state)
{
	ami_device *dev = NULL;

	assert_int_equal(ami_dev_bringup("c1:00.0", &dev), AMI_STATUS_OK);
	fail_write = "/config";
	fail_sensors = true;
	assert_int_equal(ami_dev_hot_reset(&dev), AMI_STATUS_ERROR);
	assert_int_equal(ami_last_error, AMI_ERROR_EIO);
	assert_non_null(strstr(ami_get_last_error(), "bridge_ctl_access"));
	assert_string_equal(events, REMOVED " rescan");
	ami_dev_delete(&dev);
}

/* A scan cut short may have missed a function, so nothing may be removed. */
void test_scan_error(void **state)
{
	for (int n = 0; ; n++) {
		fail_readdir = n;
		events[0] = '\0';

		if (ami_dev_pci_reload(NULL, "c1:00.0") == AMI_STATUS_OK) {
			/* every read has failed once */
			assert_true(fail_readdir >= 0);
			assert_true(n > 0);
			break;
		}

		assert_int_equal(ami_last_error, AMI_ERROR_EIO);
		assert_null(strstr(events, "-"));
	}
}

void test_hot_reset(void **state)
{
	ami_device *dev = NULL;

	assert_int_equal(ami_dev_bringup("c1:00.0", &dev), AMI_STATUS_OK);
	assert_int_equal(ami_dev_hot_reset(&dev), AMI_STATUS_OK);
	assert_string_equal(events, REMOVED " reset release rescan");
	assert_non_null(dev);
	assert_non_null(dev->sensors);
	ami_dev_delete(&dev);
}

/* The port stays awake during a reset, which the fake kernel checks. */
void test_port_power(void **state)
{
	ami_device *dev = find("c1:00.0");
	char control[PATH_MAX] = { 0 };

	/* restored while the lock is held, see __wrap_write() */
	assert_int_equal(ami_dev_hot_reset(&dev), AMI_STATUS_OK);
	assert_false(port_awake);

	/* also if the card does not come back */
	get_func("0000:c1:00.1")->lost = true;
	assert_int_equal(ami_dev_hot_reset(&dev), AMI_STATUS_ERROR);
	assert_false(port_awake);
	get_func("0000:c1:00.1")->lost = false;
	assert_int_equal(ami_dev_pci_reload(&dev, NULL), AMI_STATUS_OK);

	/* it cannot be kept awake: nothing is touched */
	events[0] = '\0';
	fail_write = "/power/control";
	assert_int_equal(ami_dev_hot_reset(&dev), AMI_STATUS_ERROR);
	assert_int_equal(ami_last_error, AMI_ERROR_EIO);
	assert_int_equal(ami_prog_device_boot(&dev, 1), AMI_STATUS_ERROR);
	assert_int_equal(ami_last_error, AMI_ERROR_EIO);
	assert_string_equal(events, "");
	assert_non_null(dev);
	fail_write = NULL;

	/* no power management: nothing to do */
	make_path(control, "/sys/devices/0000:c0:01.0/power/control");
	assert_int_equal(unlink(control), 0);
	port_awake = true;
	assert_int_equal(ami_dev_hot_reset(&dev), AMI_STATUS_OK);
	assert_true(port_awake);
	port_awake = false;
	ami_dev_delete(&dev);
}

void test_hot_reset_errors(void **state)
{
	ami_device *dev = find("c1:00.0");
	char config[PATH_MAX] = { 0 };

	/* a function cannot be removed: no reset */
	fail_write = "c1:00.1/remove";
	assert_int_equal(ami_dev_hot_reset(&dev), AMI_STATUS_ERROR);
	assert_int_equal(ami_last_error, AMI_ERROR_EIO);
	assert_string_equal(events, "");
	assert_non_null(dev);

	fail_write = "c1:00.0/remove";
	assert_int_equal(ami_dev_hot_reset(&dev), AMI_STATUS_ERROR);
	assert_int_equal(ami_last_error, AMI_ERROR_EIO);
	assert_string_equal(events, "-0000:c1:00.1 rescan");
	assert_non_null(dev);

	/* the port cannot be written: everything comes back */
	events[0] = '\0';
	fail_write = "/config";
	assert_int_equal(ami_dev_hot_reset(&dev), AMI_STATUS_ERROR);
	assert_int_equal(ami_last_error, AMI_ERROR_EIO);
	assert_string_equal(events, REMOVED " rescan");
	assert_non_null(dev);

	/* the port cannot be opened: nothing is touched */
	events[0] = '\0';
	make_path(config, "/sys/devices/0000:c0:01.0/config");
	unlink(config);
	assert_int_equal(ami_dev_hot_reset(&dev), AMI_STATUS_ERROR);
	assert_int_equal(ami_last_error, AMI_ERROR_EBADF);
	assert_string_equal(events, "");
	assert_non_null(dev);
	ami_dev_delete(&dev);
}

/* What removing the default card looks like if it is based on AVED */
#define REMOVED_AVED	"-0000:c1:00.1 gpio -0000:c1:00.0"

/* An AVED card only loads the new image if its GPIO is set before the reset. */
void test_hot_reset_aved(void **state)
{
	ami_device *dev = NULL;

	set_base("aved\n");
	assert_int_equal(ami_dev_bringup("c1:00.0", &dev), AMI_STATUS_OK);
	assert_int_equal(ami_dev_hot_reset(&dev), AMI_STATUS_OK);
	assert_string_equal(events, REMOVED_AVED " reset release rescan");
	assert_non_null(dev);
	assert_non_null(dev->sensors);
	assert_int_equal(dev->base, AMI_BASE_AVED);

	/* the GPIO cannot be set: no reset, and the other function comes back */
	events[0] = '\0';
	fail_ioctl = AMI_IOC_WRITE_BAR;
	assert_int_equal(ami_dev_hot_reset(&dev), AMI_STATUS_ERROR);
	assert_int_equal(ami_last_error, AMI_ERROR_EIO);
	assert_non_null(strstr(ami_get_last_error(), "do_bar_transaction"));
	assert_string_equal(events, "-0000:c1:00.1 rescan");
	assert_true(get_func("0000:c1:00.1")->present);
	assert_non_null(dev);

	/* a function cannot be removed: the GPIO is left alone */
	events[0] = '\0';
	fail_ioctl = 0;
	fail_write = "c1:00.1/remove";
	assert_int_equal(ami_dev_hot_reset(&dev), AMI_STATUS_ERROR);
	assert_string_equal(events, "");
	assert_non_null(dev);

	fail_write = "c1:00.0/remove";
	assert_int_equal(ami_dev_hot_reset(&dev), AMI_STATUS_ERROR);
	assert_int_equal(ami_last_error, AMI_ERROR_EIO);
	assert_string_equal(events, "-0000:c1:00.1 gpio rescan");
	assert_non_null(dev);
	ami_dev_delete(&dev);

	/* the caller has removed the other function already */
	events[0] = '\0';
	fail_write = NULL;
	get_func("0000:c1:00.1")->present = false;
	update_tree();
	dev = find("c1:00.0");
	fail_ioctl = AMI_IOC_WRITE_BAR;
	assert_int_equal(ami_dev_hot_reset(&dev), AMI_STATUS_ERROR);
	assert_int_equal(ami_last_error, AMI_ERROR_EIO);
	assert_string_equal(events, "");
	assert_non_null(dev);
	fail_ioctl = 0;
	assert_int_equal(ami_dev_hot_reset(&dev), AMI_STATUS_OK);
	assert_string_equal(events, "gpio -0000:c1:00.0 reset release rescan");
	ami_dev_delete(&dev);

	/* a driver which reports AMR is the same as one without the attribute */
	events[0] = '\0';
	set_base("amr\n");
	dev = find("c1:00.0");
	assert_int_equal(ami_dev_hot_reset(&dev), AMI_STATUS_OK);
	assert_string_equal(events, REMOVED " reset release rescan");
	ami_dev_delete(&dev);
}

/* Check `events`, with the functions of the default card removed in any order. */
static void assert_events(const char *expected)
{
	static const char other[] = "-0000:c1:00.0 -0000:c1:00.1";
	char *p = events;

	while ((p = strstr(p, other)))
		memcpy(p, REMOVED, strlen(REMOVED));

	assert_string_equal(events, expected);
}

void test_boot(void **state)
{
	ami_device *dev = find("c1:00.0");

	assert_int_equal(ami_prog_device_boot(&dev, 1), AMI_STATUS_OK);
	assert_events("boot " REMOVED " rescan");
	assert_non_null(dev);
	assert_int_equal(slept, 15000);

	/* back without AMC twice: removed again each time, or nothing would change */
	events[0] = '\0';
	slept = 0;
	fail_probes = 2;
	assert_int_equal(ami_prog_device_boot(&dev, 1), AMI_STATUS_OK);
	assert_events("boot " REMOVED " rescan " REMOVED " rescan " REMOVED " rescan");
	assert_non_null(dev);
	assert_int_equal(slept, 15000 + 2 * (5000 + 2000));

	/* not ready at once, but without another rescan */
	events[0] = '\0';
	slept = 0;
	fail_probes = 1;
	late_ready = true;
	assert_int_equal(ami_prog_device_boot(&dev, 1), AMI_STATUS_OK);
	assert_events("boot " REMOVED " rescan");
	assert_non_null(dev);
	assert_int_equal(slept, 15000 + 5000);
	ami_dev_delete(&dev);
}

/* An AVED card selects the partition and loads it in a hot reset. */
void test_boot_aved(void **state)
{
	ami_device *dev = NULL;

	set_base("aved\n");
	dev = find("c1:00.0");
	assert_int_equal(ami_prog_device_boot(&dev, 1), AMI_STATUS_OK);
	assert_string_equal(events, "boot " REMOVED_AVED " reset release rescan");
	assert_non_null(dev);
	assert_false(is_locked(LOCK_EX));

	/* the partition cannot be selected: no reset */
	events[0] = '\0';
	fail_ioctl = AMI_IOC_DEVICE_BOOT;
	assert_int_equal(ami_prog_device_boot(&dev, 1), AMI_STATUS_ERROR);
	assert_int_equal(ami_last_error, AMI_ERROR_EIO);
	assert_string_equal(events, "");
	assert_non_null(dev);

	/* the GPIO cannot be set: the card stays up with the old image */
	fail_ioctl = AMI_IOC_WRITE_BAR;
	assert_int_equal(ami_prog_device_boot(&dev, 1), AMI_STATUS_ERROR);
	assert_int_equal(ami_last_error, AMI_ERROR_EIO);
	assert_string_equal(events, "boot -0000:c1:00.1 rescan");
	assert_non_null(dev);
	assert_false(is_locked(LOCK_EX));
	fail_ioctl = 0;
	ami_dev_delete(&dev);

	/* a driver which reports AMR is the same as one without the attribute */
	events[0] = '\0';
	set_base("amr\n");
	dev = find("c1:00.0");
	assert_int_equal(ami_prog_device_boot(&dev, 1), AMI_STATUS_OK);
	assert_events("boot " REMOVED " rescan");
	ami_dev_delete(&dev);
}

void test_boot_errors(void **state)
{
	ami_device *dev = find("c1:00.0");

	/* nothing is touched if the card's functions are not known */
	fail_readdir = 0;
	assert_int_equal(ami_prog_device_boot(&dev, 1), AMI_STATUS_ERROR);
	assert_int_equal(ami_last_error, AMI_ERROR_EIO);
	assert_string_equal(events, "");
	assert_non_null(dev);

	fail_ioctl = AMI_IOC_DEVICE_BOOT;
	assert_int_equal(ami_prog_device_boot(&dev, 1), AMI_STATUS_ERROR);
	assert_int_equal(ami_last_error, AMI_ERROR_EIO);
	assert_string_equal(events, "");
	assert_non_null(dev);
	fail_ioctl = 0;

	/* never ready */
	fail_probes = 100;
	assert_int_equal(ami_prog_device_boot(&dev, 1), AMI_STATUS_ERROR);
	assert_int_equal(ami_last_error, AMI_ERROR_ERET);
	assert_non_null(strstr(ami_get_last_error(), "NO_AMC"));
	assert_null(dev);
	assert_int_equal(n_cdev, 0);

	/* a rescan that fails is not tried again */
	fail_probes = 0;
	assert_int_equal(ami_dev_pci_reload(NULL, "c1:00.0"), AMI_STATUS_OK);
	dev = find("c1:00.0");
	events[0] = '\0';
	fail_write = "/rescan";
	assert_int_equal(ami_prog_device_boot(&dev, 1), AMI_STATUS_ERROR);
	assert_int_equal(ami_last_error, AMI_ERROR_EIO);
	assert_events("boot " REMOVED);
	assert_null(dev);

	/* a function that cannot be removed: not a success, and the first error */
	fail_write = NULL;
	assert_int_equal(ami_dev_pci_reload(NULL, "c1:00.0"), AMI_STATUS_OK);
	dev = find("c1:00.0");
	fail_write = "c1:00.1/remove";
	assert_int_equal(ami_prog_device_boot(&dev, 1), AMI_STATUS_ERROR);
	assert_int_equal(ami_last_error, AMI_ERROR_EIO);
	assert_non_null(strstr(ami_get_last_error(), "ami_pci_remove"));
	assert_null(dev);

	/* the other image does not have the second function */
	fail_write = NULL;
	dev = find("c1:00.0");
	get_func("0000:c1:00.1")->lost = true;
	assert_int_equal(ami_prog_device_boot(&dev, 1), AMI_STATUS_OK);
	assert_non_null(dev);

	/* nor the one for the driver */
	get_func("0000:c1:00.0")->lost = true;
	assert_int_equal(ami_prog_device_boot(&dev, 1), AMI_STATUS_ERROR);
	assert_int_equal(ami_last_error, AMI_ERROR_ENODEV);
	assert_non_null(strstr(ami_get_last_error(), "0000:c1:00.0"));
	assert_null(dev);
	assert_int_equal(n_cdev, 0);
}

static void on_progress(enum ami_event_status status, uint64_t ctr, void *data)
{
	if (status == AMI_EVENT_STATUS_OK)
		progress_total += ctr;
}

/* Flash an image of this size, with some of the driver's events missing. */
static uint64_t flash(ami_device *dev, off_t size, uint32_t skip)
{
	char image[PATH_MAX] = { 0 };

	make_file("", 0, "/image");
	make_path(image, "/image");
	assert_int_equal(truncate(image, size), 0);

	skip_events = skip;
	progress_total = 0;
	assert_int_equal(ami_prog_download_pdi(dev, image, 0, 1, on_progress), AMI_STATUS_OK);
	return progress_total;
}

/* The progress adds up to the image size, whatever the driver's chunk size. */
void test_progress(void **state)
{
	const uint32_t aved = 1024 * 1024;
	const uint32_t amr = 6144 * 1024;
	ami_device *dev = find("c1:00.0");

	assert_int_equal(flash(dev, 2 * amr + 1, 0), 2 * amr + 1);
	assert_int_equal(flash(dev, 100, 0), 100);
	assert_int_equal(flash(dev, 4 * amr, 2), 2 * amr);
	ami_dev_delete(&dev);

	set_base("aved\n");
	dev = find("c1:00.0");
	assert_int_equal(flash(dev, 30 * aved + 1, 0), 30 * aved + 1);
	assert_int_equal(flash(dev, 100, 0), 100);
	assert_int_equal(flash(dev, 4 * aved, 2), 2 * aved);
	assert_int_equal(flash(dev, 4 * amr, 4 * amr / aved - 1), aved);

	/* an older driver sends one event per 32 KiB: more events, but never more than the image */
	aved_chunk = 32 * 1024;
	assert_int_equal(flash(dev, 30 * aved + 1, 0), 30 * aved + 1);
	ami_dev_delete(&dev);
}

/* What an AVED card cannot do does not even reach the driver. */
void test_unsupported_aved(void **state)
{
	static const uint32_t live[] = {
		AMI_IOC_PDI_PROGRAM_MAGIC, AMI_IOC_PDI_APU_PROGRAM_MAGIC, AMI_IOC_PDI_RPU_PROGRAM_MAGIC,
	};
	ami_device *dev = find("c1:00.0");
	struct ami_fpt_partition part = { 0 };
	char image[PATH_MAX] = { 0 };

	make_file("pdi", 3, "/image");
	make_path(image, "/image");

	for (int i = 0; i < 3; i++)
		assert_int_equal(ami_prog_download_pdi(dev, image, 0, live[i], NULL), AMI_STATUS_OK);
	assert_string_equal(events, "flash flash flash");
	ami_dev_delete(&dev);

	events[0] = '\0';
	set_base("aved\n");
	dev = find("c1:00.0");
	for (int i = 0; i < 3; i++) {
		assert_int_equal(ami_prog_download_pdi(dev, image, 0, live[i], NULL), AMI_STATUS_ERROR);
		assert_int_equal(ami_last_error, AMI_ERROR_ENOTSUP);
	}
	assert_int_equal(ami_prog_set_fpt_partition(dev, 0, 1, &part), AMI_STATUS_ERROR);
	assert_int_equal(ami_last_error, AMI_ERROR_ENOTSUP);
	assert_non_null(strstr(ami_get_last_error(), "ENOTSUP: Not supported on this card"));
	assert_string_equal(events, "");
	assert_false(is_locked(LOCK_EX));

	/* the rest works, and gets time to finish before anybody can reset the card */
	assert_int_equal(ami_prog_download_pdi(dev, image, 0, 1, NULL), AMI_STATUS_OK);
	assert_int_equal(ami_prog_update_fpt(dev, image, 0, NULL), AMI_STATUS_OK);
	assert_int_equal(ami_prog_copy_partition(dev, 0, 1, 0, 2, NULL), AMI_STATUS_OK);
	assert_string_equal(events, "flash settle flash settle flash settle");

	/* nothing was written */
	events[0] = '\0';
	fail_ioctl = AMI_IOC_COPY_PARTITION;
	assert_int_equal(ami_prog_copy_partition(dev, 0, 1, 0, 2, NULL), AMI_STATUS_ERROR);
	assert_int_equal(ami_prog_download_pdi(dev, "/nonexistent", 0, 1, NULL), AMI_STATUS_ERROR);
	assert_string_equal(events, "");
	ami_dev_delete(&dev);
}

/* The driver takes a 32 bit size, a larger file would be cut. */
void test_large_image(void **state)
{
	ami_device *dev = find("c1:00.0");
	char image[PATH_MAX] = { 0 };

	make_file("", 0, "/image");
	make_path(image, "/image");
	assert_int_equal(truncate(image, (off_t)UINT32_MAX + 1), 0);
	assert_int_equal(ami_prog_download_pdi(dev, image, 0, 1, NULL), AMI_STATUS_ERROR);
	assert_int_equal(ami_last_error, AMI_ERROR_EIO);
	assert_string_equal(events, "");
	ami_dev_delete(&dev);
}

/* Another process holds the lock for a while. */
static void hold_lock(int op, long msec)
{
	slept = 0;
	events[0] = '\0';
	other_lock_ms = msec;
	other_lock = try_lock(op);
	assert_true(other_lock >= 0);
}

void test_lock(void **state)
{
	ami_device *dev = find("c1:00.0");
	struct ami_fpt_partition part = { 0 };
	char image[PATH_MAX] = { 0 };

	make_file("pdi", 3, "/image");
	make_path(image, "/image");

	/* flashing: with the shared lock */
	assert_int_equal(ami_prog_download_pdi(dev, image, 0, 1, NULL), AMI_STATUS_OK);
	assert_int_equal(ami_prog_update_fpt(dev, image, 0, NULL), AMI_STATUS_OK);
	assert_int_equal(ami_prog_copy_partition(dev, 0, 1, 0, 2, NULL), AMI_STATUS_OK);
	assert_int_equal(ami_prog_set_fpt_partition(dev, 0, 1, &part), AMI_STATUS_OK);
	assert_string_equal(events, "flash flash flash flash");
	assert_false(is_locked(LOCK_EX));

	/* a failed flash releases it too */
	assert_int_equal(ami_prog_download_pdi(dev, "/nonexistent", 0, 1, NULL), AMI_STATUS_ERROR);
	assert_false(is_locked(LOCK_EX));

	/* two cards can be flashed at once */
	hold_lock(LOCK_SH, LONG_MAX);
	assert_int_equal(ami_prog_download_pdi(dev, image, 0, 1, NULL), AMI_STATUS_OK);
	assert_int_equal(slept, 0);

	/* a reset waits for the flashing, but not forever */
	events[0] = '\0';
	assert_int_equal(ami_dev_pci_reload(NULL, "c1:00.0"), AMI_STATUS_ERROR);
	assert_int_equal(ami_last_error, AMI_ERROR_EIO);
	assert_non_null(strstr(ami_get_last_error(), "another process"));
	assert_int_equal(slept, 300000);
	assert_int_equal(ami_dev_pci_reload(&dev, NULL), AMI_STATUS_ERROR);
	assert_int_equal(ami_dev_hot_reset(&dev), AMI_STATUS_ERROR);
	assert_int_equal(ami_prog_device_boot(&dev, 1), AMI_STATUS_ERROR);
	assert_non_null(dev);
	assert_string_equal(events, "");
	__real_close(other_lock);

	hold_lock(LOCK_SH, 3000);
	assert_int_equal(ami_dev_pci_reload(&dev, NULL), AMI_STATUS_OK);
	assert_int_equal(slept, 3000);
	assert_string_equal(events, REMOVED " rescan");
	assert_false(is_locked(LOCK_EX));

	/* flashing waits for a reset */
	hold_lock(LOCK_EX, 3000);
	assert_int_equal(ami_prog_download_pdi(dev, image, 0, 1, NULL), AMI_STATUS_OK);
	assert_int_equal(slept, 3000);

	/* nested */
	assert_int_equal(ami_pci_lock(true), AMI_STATUS_OK);
	assert_int_equal(ami_dev_pci_reload(&dev, NULL), AMI_STATUS_OK);
	assert_true(is_locked(LOCK_SH));
	ami_pci_unlock();
	assert_false(is_locked(LOCK_EX));

	assert_int_equal(ami_pci_lock(false), AMI_STATUS_OK);
	assert_int_equal(ami_dev_pci_reload(&dev, NULL), AMI_STATUS_ERROR);
	assert_int_equal(ami_last_error, AMI_ERROR_EINVAL);
	ami_pci_unlock();
	assert_false(is_locked(LOCK_EX));
	ami_dev_delete(&dev);
}

/* The lock file cannot be created: no reset, but flashing goes on. */
void test_no_lock_file(void **state)
{
	ami_device *dev = find("c1:00.0");
	char path[PATH_MAX] = { 0 };

	make_file("pdi", 3, "/image");
	make_path(path, "/run");
	assert_int_equal(rmdir(path), 0);

	assert_int_equal(ami_dev_pci_reload(&dev, NULL), AMI_STATUS_ERROR);
	assert_int_equal(ami_last_error, AMI_ERROR_EBADF);
	assert_int_equal(ami_dev_hot_reset(&dev), AMI_STATUS_ERROR);
	assert_int_equal(ami_prog_device_boot(&dev, 1), AMI_STATUS_ERROR);
	assert_non_null(dev);
	assert_string_equal(events, "");

	make_path(path, "/image");
	assert_int_equal(ami_prog_download_pdi(dev, path, 0, 1, NULL), AMI_STATUS_OK);
	assert_string_equal(events, "flash-unlocked");
	ami_dev_delete(&dev);
}

static void on_signal(int sig)
{
	event("signal", "");
}

/* A signal has to wait until the card is back, or done with its flash. */
void test_signals(void **state)
{
	static const int signals[] = { SIGINT, SIGTERM, SIGHUP };
	struct sigaction action = { .sa_handler = on_signal };
	struct sigaction old[3];
	sigset_t before, after;
	ami_device *dev = find("c1:00.0");

	for (int i = 0; i < 3; i++)
		sigaction(signals[i], &action, &old[i]);
	pthread_sigmask(SIG_SETMASK, NULL, &before);

	set_base("aved\n");
	ami_dev_delete(&dev);
	dev = find("c1:00.0");
	interrupt = true;
	assert_int_equal(ami_prog_copy_partition(dev, 0, 1, 0, 2, NULL), AMI_STATUS_OK);
	assert_string_equal(events, "flash settle signal signal signal");
	set_base(NULL);
	ami_dev_delete(&dev);
	dev = find("c1:00.0");

	events[0] = '\0';
	interrupt = true;
	assert_int_equal(ami_dev_hot_reset(&dev), AMI_STATUS_OK);
	assert_string_equal(events, REMOVED " reset release rescan signal signal signal");

	events[0] = '\0';
	interrupt = true;
	assert_int_equal(ami_prog_device_boot(&dev, 1), AMI_STATUS_OK);
	assert_events("boot " REMOVED " rescan signal signal signal");

	/* also after an error */
	events[0] = '\0';
	interrupt = true;
	fail_write = "/rescan";
	assert_int_equal(ami_dev_pci_reload(&dev, NULL), AMI_STATUS_ERROR);
	assert_string_equal(events, REMOVED " signal signal signal");

	pthread_sigmask(SIG_SETMASK, NULL, &after);
	for (int i = 0; i < 3; i++) {
		assert_int_equal(sigismember(&after, signals[i]), sigismember(&before, signals[i]));
		sigaction(signals[i], &old[i], NULL);
	}
}

/*****************************************************************************/

#define RESET_TEST(f)	cmocka_unit_test_setup_teardown(f, setup, teardown)

int main(void)
{
	const struct CMUnitTest tests[] = {
		RESET_TEST(test_parse),
		RESET_TEST(test_find_next),
		RESET_TEST(test_find),
		RESET_TEST(test_base),
		RESET_TEST(test_setup_error),
		RESET_TEST(test_get_pci_port),
		RESET_TEST(test_domain),
		RESET_TEST(test_two_domains),
		RESET_TEST(test_reload),
		RESET_TEST(test_reload_aved),
		RESET_TEST(test_reload_missing),
		RESET_TEST(test_state_after_reset),
		RESET_TEST(test_rescan_error),
		RESET_TEST(test_first_error),
		RESET_TEST(test_scan_error),
		RESET_TEST(test_hot_reset),
		RESET_TEST(test_port_power),
		RESET_TEST(test_hot_reset_errors),
		RESET_TEST(test_hot_reset_aved),
		RESET_TEST(test_boot),
		RESET_TEST(test_boot_aved),
		RESET_TEST(test_boot_errors),
		RESET_TEST(test_progress),
		RESET_TEST(test_unsupported_aved),
		RESET_TEST(test_large_image),
		RESET_TEST(test_lock),
		RESET_TEST(test_no_lock_file),
		RESET_TEST(test_signals),
	};

	return cmocka_run_group_tests(tests, NULL, NULL);
}
