// SPDX-License-Identifier: GPL-2.0-only
/*
 * ami.c - This file contains the implementation of misc. API functions
 *
 * Copyright (c) 2023-2026 Advanced Micro Devices, Inc. All rights reserved.
 */

/* Standard includes */
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <errno.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <stdarg.h>
#include <ctype.h>
#include <poll.h>
#include <time.h>
#include <sys/eventfd.h>
#include <sys/utsname.h>

/* Private API includes */
#include "ami_internal.h"
#include "ami_api_version.h"
#include "ami_program.h"

/*****************************************************************************/
/* Defines                                                                   */
/*****************************************************************************/

#define VERSION_ATTR_FMT	"%hhd.%hhd.%hhd +%hhd *%hhd"
#define VERSION_ATTR_FIELDS	(5)
#define VERSION_ATTR_SIZE	(16)

#define BDF_DOMAIN_END		(4)
#define AMI_BDF_FORMAT_FULL	"%*04x:" AMI_BDF_FORMAT  /* ignore domain */

#define MAX_ERROR_DEFAULT_STR	(128)
#define MAX_ERROR_CTXT_STR	(256)
#define MAX_ERROR_STR		(MAX_ERROR_DEFAULT_STR + MAX_ERROR_CTXT_STR)

#define EVENT_POLL_FDS		(2)  /* driver events, stop request */
#define EVENT_POLL_TIMEOUT_MS	(1000)

#define MSEC_TO_SEC(msec)	(msec / 1000)
#define MSEC_TO_NSEC(msec)	((msec % 1000) * 1000000)

/*****************************************************************************/
/* Global variables                                                          */
/*****************************************************************************/

volatile __thread enum ami_error ami_last_error = AMI_ERROR_NONE;
static __thread char last_error_str[MAX_ERROR_STR] = { 0 };

/*****************************************************************************/
/* Local function definitions                                                */
/*****************************************************************************/

/**
 * kernel_version_cmp() - Compare with current kernel version.
 * @v: char pointer to version (major.minor.pat)
 *
 * Return: current kernel version - v.
 */
static int kernel_version_cmp(const char *v) {
	struct utsname uts;
	int cmaj, cmin, cpat;
	int vmaj, vmin, vpat;

	uname(&uts);
	sscanf(uts.release, "%d.%d.%d", &cmaj, &cmin, &cpat);
	sscanf(v,           "%d.%d.%d", &vmaj, &vmin, &vpat);
	if (cmaj != vmaj)
		return cmaj - vmaj;
	if (cmin != vmin)
		return cmin - vmin;

	return cpat - vpat;
}

/**
 * ami_event_thread() - Internal event watcher thread.
 * @data: Pointer to `struct ami_event_data`
 *
 * Return: None.
 */
static void *ami_event_thread(void *data)
{
	struct ami_event_data *d = NULL;
	struct ami_pdi_progress *p = NULL;

	struct pollfd mypoll[EVENT_POLL_FDS] = { 0 };
	uint64_t efd_ctr = 0;
	bool stop = false;
	int ready = 0;
	uint64_t chunks = 0;
	uint64_t chunks_done = 0;
	uint64_t reported = 0;
	enum ami_event_status status = AMI_EVENT_STATUS_TIMEOUT;

	if (!data)
		return NULL;

	d = (struct ami_event_data*)data;
	p = d->callback_data;

	if (p && d->chunk_bytes)
		chunks = ((uint64_t)p->bytes_to_write + d->chunk_bytes - 1) / d->chunk_bytes;

	/* callback is necessary */
	if (!d->callback)
		return NULL;

	mypoll[0].fd = d->efd;
	mypoll[0].events = POLLIN;
	mypoll[1].fd = d->stop_fd;
	mypoll[1].events = POLLIN;

	while (!stop) {
		ready = poll(mypoll, EVENT_POLL_FDS, EVENT_POLL_TIMEOUT_MS);

		if (ready < 0) {
			if (errno == EINTR)
				continue;
			break;
		}

		stop = (mypoll[1].revents != 0);
		efd_ctr = 0;

		/* The driver may have signalled just before the stop request: read once more */
		if (((mypoll[0].revents & POLLIN) || stop) &&
				(read(d->efd, &efd_ctr, sizeof(uint64_t)) == sizeof(uint64_t))) {
			status = AMI_EVENT_STATUS_OK;
		} else if (stop) {
			break;
		} else if (!ready) {
			status = AMI_EVENT_STATUS_TIMEOUT;
		} else {
			status = AMI_EVENT_STATUS_READ_ERROR;
			stop = true;  /* broken descriptor, polling it again would spin */
		}

		/*
		 * Since 6.8 the driver can only add 1 per chunk, older kernels add
		 * the byte count. An event does not tell which chunk was sent and the
		 * short one is usually not the last, so count all chunks as equal.
		 */
		if (chunks && (kernel_version_cmp("6.8.0") >= 0)) {
			uint64_t total = 0;

			chunks_done += efd_ctr;
			if (chunks_done > chunks)
				chunks_done = chunks;

			total = p->bytes_to_write * chunks_done / chunks;
			efd_ctr = total - reported;
			reported = total;
		}

		d->callback(status, efd_ctr, d->callback_data);
	}

	return NULL;
}

/*****************************************************************************/
/* Private API Definitions                                                   */
/*****************************************************************************/

/*
 * Sleep for the specified number of milliseconds.
 */
int ami_msleep(long msec)
{
	int ret = AMI_LINUX_STATUS_ERROR;
	struct timespec ts = { 0 };

	if (msec < 0)
		return AMI_API_ERROR(AMI_ERROR_EINVAL);

	ts.tv_sec = MSEC_TO_SEC(msec);
	ts.tv_nsec = MSEC_TO_NSEC(msec);

	do {
		ret = nanosleep(&ts, &ts);
	} while (ret && (errno == EINTR));

	if (ret)
		return AMI_API_ERROR(AMI_ERROR_ERET);

	return AMI_STATUS_OK;
}

/*
 * Convert string to a signed long
 */
int ami_convert_num(const char *buf, int base, long *out)
{
	long result = 0;
	char *end = NULL;
	int ret = AMI_STATUS_ERROR;

	if (!out || !buf)
		return AMI_API_ERROR(AMI_ERROR_EINVAL);

	errno = 0;  /* For error checking */
	result = strtol(buf, &end, base);

	if ((errno == 0) && (end != buf)) {
		/* sysfs values end with a newline */
		while (isspace((unsigned char)*end))
			end++;

		if (*end == 0) {
			*out = result;
			ret = AMI_STATUS_OK;
		}
	}

	if (ret != AMI_STATUS_OK)
		ret = AMI_API_ERROR(AMI_ERROR_EFMT);

	return ret;
}

/*
 * Set the last error.
 */
int ami_set_last_error(enum ami_error err, const char *ctxt, ...)
{
	ami_last_error = err;
	char error_ctxt[MAX_ERROR_CTXT_STR] = { 0 };

	if (ctxt != NULL) {
		va_list args;
		va_start(args, ctxt);
		vsnprintf(error_ctxt, MAX_ERROR_CTXT_STR, ctxt, args);
		va_end(args);
	} else {
		/* Default to just the numeric error code. */
		sprintf(error_ctxt, "%d", (int)err);
	}

	memset(last_error_str, 0x00, MAX_ERROR_STR);

	switch (err) {
		case AMI_ERROR_EINVAL:
			snprintf(
				last_error_str,
				MAX_ERROR_STR,
				"EINVAL: Invalid arguments [%s].\r\n",
				error_ctxt
			);
			break;

		case AMI_ERROR_EBADF:
			snprintf(
				last_error_str,
				MAX_ERROR_STR,
				"EBADF: File could not be opened and/or closed [%s].\r\n",
				error_ctxt
			);
			break;

		case AMI_ERROR_EIO:
			snprintf(
				last_error_str,
				MAX_ERROR_STR,
				"EIO: File could not be read or written [%s].\r\n",
				error_ctxt
			);
			break;

		case AMI_ERROR_EFMT:
			snprintf(
				last_error_str,
				MAX_ERROR_STR,
				"EFMT: Bad format; data could not be parsed [%s].\r\n",
				error_ctxt
			);
			break;

		case AMI_ERROR_ENOMEM:
			snprintf(
				last_error_str,
				MAX_ERROR_STR,
				"ENOMEM: Could not allocate memory [%s].\r\n",
				error_ctxt
			);
			break;

		case AMI_ERROR_ERET:
			snprintf(
				last_error_str,
				MAX_ERROR_STR,
				"ERET: Invalid return code from function call [%s].\r\n",
				error_ctxt
			);
			break;

		case AMI_ERROR_ENODEV:
			snprintf(
				last_error_str,
				MAX_ERROR_STR,
				"ENODEV: No such device [%s].\r\n",
				error_ctxt
			);
			break;

		case AMI_ERROR_EVER:
			snprintf(
				last_error_str,
				MAX_ERROR_STR,
				"EVER: Version does not match expected value [%s].\r\n",
				error_ctxt
			);
			break;

		case AMI_ERROR_ENOTSUP:
			snprintf(
				last_error_str,
				MAX_ERROR_STR,
				"ENOTSUP: Not supported on this card [%s].\r\n",
				error_ctxt
			);
			break;

		default:
			sprintf(
				last_error_str,
				"Unknown error (%d).\r\n",
				(int)err
			);
			break;
	}

	return AMI_STATUS_OK;
}

/*****************************************************************************/
/* Public API Definitions                                                    */
/*****************************************************************************/

/*
* Get AMI Driver version info
*/
int ami_get_driver_version(struct ami_version *ami_version)
{
	int ret = AMI_STATUS_ERROR;
	int fd = AMI_INVALID_FD;
	char raw_buf[VERSION_ATTR_SIZE + 1] = { 0 };  /* always NUL terminated */

	if (!ami_version)
		return AMI_API_ERROR(AMI_ERROR_EINVAL);

#ifdef AMI_USERSPACE_DRIVER_ONLY
	/* Check for vfio-pci (pure userspace, no kernel module) */
	if (access("/sys/bus/pci/drivers/vfio-pci", F_OK) == 0) {
		/* VFIO userspace driver - return API version */
		ami_version->major = GIT_TAG_VER_MAJOR;
		ami_version->minor = GIT_TAG_VER_MINOR;
		ami_version->patch = GIT_TAG_VER_PATCH;
		ami_version->dev_commits = GIT_TAG_VER_DEV_COMMITS;
		ami_version->status = GIT_STATUS;
		return AMI_STATUS_OK;
	}
#endif

	/* Try kernel driver version */
	fd = open(AMI_DRIVER_VERSION, O_RDONLY | O_NONBLOCK);

	if (fd != AMI_INVALID_FD) {
		if (read(fd, raw_buf, VERSION_ATTR_SIZE) != AMI_LINUX_STATUS_ERROR) {
			int scan = sscanf(
				raw_buf,
				VERSION_ATTR_FMT,
				&ami_version->major,
				&ami_version->minor,
				&ami_version->patch,
				&ami_version->dev_commits,
				&ami_version->status
			);

			if (scan == VERSION_ATTR_FIELDS)
				ret = AMI_STATUS_OK;
			else
				ret = AMI_API_ERROR(AMI_ERROR_EFMT);
		} else {
			ret = AMI_API_ERROR(AMI_ERROR_EIO);
		}

		close(fd);
	} else {
		ret = AMI_API_ERROR(AMI_ERROR_EBADF);
	}

	return ret;
}

/*
* Get AMI API version info
*/
int ami_get_api_version(struct ami_version *ami_version)
{
	if (ami_version != NULL) {
		ami_version->major = GIT_TAG_VER_MAJOR;
		ami_version->minor = GIT_TAG_VER_MINOR;
		ami_version->patch = GIT_TAG_VER_PATCH;
		ami_version->dev_commits = GIT_TAG_VER_DEV_COMMITS;
		ami_version->status = (0 == GIT_STATUS) ? (0) : (1);

		return AMI_STATUS_OK;
	}

	return AMI_API_ERROR(AMI_ERROR_EINVAL);
}

/*
 * Get the last error as a string.
 */
const char *ami_get_last_error(void)
{
	return last_error_str;
}

/*
 * Parse a BDF string.
 */
uint16_t ami_parse_bdf(const char *bdf)
{
	uint16_t bdf_num = 0;
	int bus = 0, dev = 0, fn = 0;
	int ret = 0;

	/* Need to determine if the user passed in a PCI domain. */
	const char *c = NULL;

	if (!bdf)
		return ret;

	/* Find position of first colon. */
	c = strchr(bdf, ':');

	if (c && ((size_t)(c - bdf) == BDF_DOMAIN_END))
		ret = sscanf(bdf, AMI_BDF_FORMAT_FULL, &bus, &dev, &fn);
	else
		ret = sscanf(bdf, AMI_BDF_FORMAT, &bus, &dev, &fn);

	if ((ret >= 1) && (ret <= AMI_BDF_FIELDS_NUM))
		bdf_num = AMI_MK_BDF(bus, dev, fn);

	return bdf_num;
}

/*
 * Start the event watcher thread.
 */
int ami_watch_driver_events(struct ami_event_data *event_data,
	ami_event_handler callback, void *data)
{
	int ret = AMI_LINUX_STATUS_ERROR;
	int efd = AMI_INVALID_FD;
	int stop_fd = AMI_INVALID_FD;

	/* callback must be given */
	if (!event_data || !callback)
		return AMI_API_ERROR(AMI_ERROR_EINVAL);

	/* Callers check these even when this function fails */
	event_data->efd = AMI_INVALID_FD;
	event_data->thread_created = false;

	/* Setup eventfd */
	if ((efd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC)) == AMI_INVALID_FD)
		return AMI_API_ERROR(AMI_ERROR_EBADF);

	if ((stop_fd = eventfd(0, EFD_CLOEXEC)) == AMI_INVALID_FD) {
		close(efd);
		return AMI_API_ERROR(AMI_ERROR_EBADF);
	}

	/* Initialise thread data */
	event_data->stop_fd = stop_fd;
	event_data->callback = callback;
	event_data->callback_data = data;
	event_data->efd = efd;

	/* Create thread */
	ret = pthread_create(
		&event_data->event_thread,
		NULL,
		ami_event_thread,
		(void*)event_data
	);

	if (ret) {
		close(efd);
		close(stop_fd);
		event_data->efd = AMI_INVALID_FD;
		return AMI_API_ERROR(AMI_ERROR_ERET);
	}

	event_data->thread_created = true;
	return AMI_STATUS_OK;
}

/*
 * Stop the event watcher thread and cleanup.
 */
int ami_stop_watching_events(struct ami_event_data *event_data)
{
	if (!event_data)
		return AMI_API_ERROR(AMI_ERROR_EINVAL);

	/* The descriptors are only open while the thread exists */
	if (event_data->thread_created) {
		eventfd_write(event_data->stop_fd, 1);
		pthread_join(event_data->event_thread, NULL);
		close(event_data->stop_fd);
		close(event_data->efd);
		event_data->efd = AMI_INVALID_FD;
		event_data->thread_created = false;
	}

	return AMI_STATUS_OK;
}
