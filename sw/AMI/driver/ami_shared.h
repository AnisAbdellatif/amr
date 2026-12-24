// SPDX-License-Identifier: GPL-2.0-only
/*
 * ami_shared.h - This file contains what the driver and the VFIO build of libami
 *                both have to know about the cards.
 *
 * Copyright (c) 2026 Advanced Micro Devices, Inc. All rights reserved.
 */

#ifndef AMI_SHARED_H
#define AMI_SHARED_H

#ifdef __KERNEL__
#include <linux/kernel.h>
#include <linux/string.h>
#include <linux/types.h>
#else
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#endif

/* Newest supported AMC of the AMR base design */
#define AMR_AMC_MAJOR		(3)
#define AMR_AMC_MINOR		(1)

#define PDI_BOOT_TAG_OFFSET	(0x14)  /* Same as HAL_APC_PDI_BIT_MASK in the AMC */
#define PDI_HEADER_OFFSET	(0x10)
#define PDI_ALIGNMENT		(0x8000)  /* The PMC looks for a PDI at every 32K */
#define PDI_LAST_POSITION	(0x80000)  /* Behind the FPT of an AMR image, AVED: 0x8000 */

/**
 * amr_amc_is_supported() - Check if an AMC version of the AMR base design is supported.
 * @major: The AMC major version.
 * @minor: The AMC minor version.
 *
 * Return: true if the AMC version is supported.
 */
static inline bool amr_amc_is_supported(uint16_t major, uint16_t minor)
{
	static const struct {
		uint16_t major;
		uint16_t minor;
	} supported[] = {
		{ AMR_AMC_MAJOR, AMR_AMC_MINOR },
		{ 3, 0 },
		{ 2, 0 },
	};
	size_t i;

	for (i = 0; i < sizeof(supported) / sizeof(supported[0]); i++) {
		if ((supported[i].major == major) && (supported[i].minor == minor))
			return true;
	}

	return false;
}

/**
 * pdi_boot_tag() - Get the offset of the boot tag in an image.
 * @img: The image. With an FPT, it can be for the other base design.
 * @size: Size of the image.
 *
 * Return: The offset, for an image without a bootable PDI that of a PDI at its start.
 */
static inline uint32_t pdi_boot_tag(const uint8_t *img, uint32_t size)
{
	/* Bus width detection word and the boot tag "XLNX", both little endian */
	static const uint8_t header[] = { 0x66, 0x55, 0x99, 0xAA, 0x58, 0x4E, 0x4C, 0x58 };
	uint32_t pos;

	for (pos = 0; pos <= PDI_LAST_POSITION; pos += PDI_ALIGNMENT) {
		if (size < pos + PDI_HEADER_OFFSET + sizeof(header))
			break;

		if (memcmp(&img[pos + PDI_HEADER_OFFSET], header, sizeof(header)) == 0)
			return pos + PDI_BOOT_TAG_OFFSET;
	}

	return PDI_BOOT_TAG_OFFSET;
}

#endif /* AMI_SHARED_H */
