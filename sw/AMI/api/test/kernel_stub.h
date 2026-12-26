// SPDX-License-Identifier: GPL-2.0-only
/*
 * kernel_stub.h - The part of the kernel which test_ami_driver needs to build driver
 *                 files in user space. CMake makes every <linux/...> header of the
 *                 driver include this file.
 *
 * Copyright (c) 2026 Advanced Micro Devices, Inc. All rights reserved.
 */

#ifndef KERNEL_STUB_H
#define KERNEL_STUB_H

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>

#define KERNEL_VERSION(a, b, c)	(((a) << 16) + ((b) << 8) + (c))
#define LINUX_VERSION_CODE	KERNEL_VERSION(6, 8, 0)

#define __iomem
#define GFP_KERNEL		(0)
#define ARRAY_SIZE(a)		(sizeof(a) / sizeof((a)[0]))
#define ALIGN(x, a)		(((x) + (a) - 1) / (a) * (a))
#define IS_ALIGNED(x, a)	(((x) % (a)) == 0)
#define min_t(type, a, b)	((type)(a) < (type)(b) ? (type)(a) : (type)(b))
#define kzalloc(size, flags)	calloc(1, size)
#define kfree(ptr)		free(ptr)
#define strscpy(dst, src, size)	snprintf(dst, size, "%s", src)

#define dev_err(dev, ...)	do { } while (0)
#define dev_warn		dev_err
#define dev_info		dev_err
#define dev_dbg			dev_err
#define dev_vdbg		dev_err

#define PCI_ANY_ID		(~0)
#define PCI_EXT_CAP_ID_VNDR	(0x0B)
#define PCI_FUNC(devfn)		((devfn) & 0x07)

typedef unsigned int gfp_t;

struct cdev { int unused; };
struct completion { int unused; };
struct device { int unused; };
struct eventfd_ctx { int count; };
struct list_head { int unused; };
struct mutex { int unused; };
struct rw_semaphore { int unused; };
struct semaphore { int unused; };
struct file;
struct file_operations;
struct inode;
struct task_struct;

struct pci_dev {
	struct device dev;
	unsigned int devfn;
};

/* The test has these */
void eventfd_signal(struct eventfd_ctx *ctx);
uint32_t ioread32(const void *addr);
void msleep(unsigned int msecs);
uint16_t pci_find_next_ext_capability(struct pci_dev *dev, uint16_t pos, int cap);
void *pci_iomap_range(struct pci_dev *dev, int bar, unsigned long offset, unsigned long len);
void pci_iounmap(struct pci_dev *dev, void *addr);
int pci_read_config_dword(struct pci_dev *dev, int pos, uint32_t *val);
void pci_release_region(struct pci_dev *dev, int bar);
int pci_request_region(struct pci_dev *dev, int bar, const char *name);
uint64_t pci_resource_len(struct pci_dev *dev, int bar);

#endif /* KERNEL_STUB_H */
