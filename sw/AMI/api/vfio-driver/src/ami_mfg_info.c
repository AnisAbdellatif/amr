// SPDX-License-Identifier: MIT
/*
 * ami_mfg_info.c - This file contains the public interface for board info logic.
 *
 * Copyright (c) 2026 Advanced Micro Devices, Inc. All rights reserved.
 */

/* Standard includes */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Public API includes */
#include "ami_mfg_info.h"
#include "ami_sdr.h"

/* Private API includes */
#include "ami_internal.h"
#include "ami_device_internal.h"
#include "ami_gcq_common.h"

/*****************************************************************************/
/* Private functions                                                         */
/*****************************************************************************/

/**
 * get_mfg_field_from_gcq() - Get manufacturing field via GCQ (for VFIO driver)
 * @dev: Device handle.
 * @field: Field to retrieve.
 * @buf: Output buffer.
 *
 * Return: AMI_STATUS_OK or AMI_STATUS_ERROR.
 */
static int get_mfg_field_from_gcq(ami_device *dev, enum ami_mfg_field field,
	char buf[AMI_MFG_INFO_MAX_STR]);

/**
 * get_cached_bdinfo() - Return the device's BDINFO board record, fetching it
 *   over GCQ once and caching it for the lifetime of the device handle.
 * @dev: Device handle (userspace GCQ path).
 *
 * Board manufacturing data (serial, part number, MAC, UUID, ...) is static,
 * so a single fetch is reused across every mfg-info field read. This avoids a
 * full BDINFO SDR round-trip to the AMC on every ami_mfg_get_info() call.
 *
 * Return: pointer to the cached bd_info record, or NULL on failure.
 */
static struct bd_info_record *get_cached_bdinfo(ami_device *dev)
{
	struct sdr_repo *repo = NULL;
	int ret = 0;

	if (dev->bdinfo_cache && dev->bdinfo_cache->bd_info)
		return dev->bdinfo_cache->bd_info;

	if (dev->flashing)
		return NULL;

	/* Don't re-attempt a fetch that has just failed — on a card
	 * whose AMC answers IDENTIFY but not SDR reads, each attempt costs a
	 * full GCQ timeout. */
	if (dev->bdinfo_fail_ms &&
	    ((ami_monotonic_ms() - dev->bdinfo_fail_ms) < SDR_REPO_CACHE_TTL_MS))
		return NULL;

	repo = (struct sdr_repo *)calloc(1, sizeof(*repo));
	if (!repo)
		return NULL;

	/* The AMC may be slow here, and three missed heartbeats stop the GCQ */
	gcq_userspace_pause_heartbeat(dev->gcq_ctx, true);
	ret = ami_gcq_get_sdr(dev->gcq_ctx, SDR_TYPE_BDINFO, repo);
	gcq_userspace_pause_heartbeat(dev->gcq_ctx, false);

	if (ret != 0 || !repo->bd_info) {
		ami_free_sdr_repo(repo);
		free(repo);
		dev->bdinfo_fail_ms = ami_monotonic_ms();
		return NULL;
	}

	dev->bdinfo_cache = repo;
	return repo->bd_info;
}

/* Text of a field, with "N/A" for an optional field the card does not have. */
static void format_text(const struct field_info *field, const char *absent,
	char buf[AMI_MFG_INFO_MAX_STR])
{
	if (field->len)
		snprintf(buf, AMI_MFG_INFO_MAX_STR, "%.*s",
			(int)field->len, (const char *)field->bytes);
	else
		snprintf(buf, AMI_MFG_INFO_MAX_STR, "%s", absent);
}

/*
 * The strings are the same as those of the kernel driver (ami_sysfs.c), as
 * the applications parse them.
 */
static int get_mfg_field_from_gcq(ami_device *dev, enum ami_mfg_field field,
	char buf[AMI_MFG_INFO_MAX_STR])
{
	struct bd_info_record *bd_info = NULL;
	const uint8_t *b = NULL;
	const char *str = "N/A";

	if (!dev || !buf)
		return AMI_API_ERROR(AMI_ERROR_EINVAL);

	if (!dev->gcq_ctx)
		return AMI_API_ERROR(AMI_ERROR_ENODEV);

	bd_info = get_cached_bdinfo(dev);
	if (!bd_info)
		return AMI_API_ERROR(AMI_ERROR_EIO);

	memset(buf, 0, AMI_MFG_INFO_MAX_STR);

	switch (field) {
	case AMI_MFG_EEPROM_VERSION:
		format_text(&bd_info->eeprom_version, "", buf);
		break;

	case AMI_MFG_PRODUCT_NAME:
		format_text(&bd_info->product_name, "", buf);
		break;

	case AMI_MFG_BOARD_REV:
		format_text(&bd_info->board_rev, "", buf);
		break;

	case AMI_MFG_BOARD_SERIAL:
		format_text(&bd_info->board_serial, "", buf);
		break;

	case AMI_MFG_PART_NUM:
		format_text(&bd_info->part_number, "", buf);
		break;

	case AMI_MFG_MEMORY_SIZE:
		format_text(&bd_info->memory_size, "N/A", buf);
		break;

	case AMI_MFG_M_PART_NUM:
		format_text(&bd_info->mfg_part_number, "N/A", buf);
		break;

	case AMI_MFG_MAC_ADDR_C:
		snprintf(buf, AMI_MFG_INFO_MAX_STR, "%d",
			bd_info->mac_addr_count.bytes[0]);
		break;

	case AMI_MFG_MAC_ADDR:
	case AMI_MFG_MAC_ADDR_N:
	{
		uint8_t count = bd_info->mac_addr_count.bytes[0];
		uint64_t mac = 0;
		int i = 0;

		for (i = 0; i < 6; i++)
			mac = (mac << 8) | bd_info->first_mac_addr.bytes[i];

		/* The first address is already accounted for */
		if (field == AMI_MFG_MAC_ADDR_N)
			mac = count ? mac + count - 1 : 0;

		snprintf(buf, AMI_MFG_INFO_MAX_STR,
			"%02x:%02x:%02x:%02x:%02x:%02x",
			(uint8_t)(mac >> 40), (uint8_t)(mac >> 32),
			(uint8_t)(mac >> 24), (uint8_t)(mac >> 16),
			(uint8_t)(mac >> 8), (uint8_t)mac);
		break;
	}

	case AMI_MFG_ACTIVE_STATE:
		if (bd_info->active_state.bytes[0] == 'A')
			str = "Active";
		else if (bd_info->active_state.bytes[0] == 'P')
			str = "Passive";
		snprintf(buf, AMI_MFG_INFO_MAX_STR, "%s", str);
		break;

	case AMI_MFG_CONFIG_MODE:
		if (bd_info->config_mode.bytes[0] == 7)
			str = "QSPIx4";
		else if (bd_info->config_mode.bytes[0] == 8)
			str = "OSPI";
		snprintf(buf, AMI_MFG_INFO_MAX_STR, "%s", str);
		break;

	case AMI_MFG_M_DATE:
		/* Minutes since 1996-01-01, 3 bytes, least significant first */
		b = bd_info->manufacturing_date.bytes;
		snprintf(buf, AMI_MFG_INFO_MAX_STR, "%d",
			(b[2] << 16) | (b[1] << 8) | b[0]);
		break;

	case AMI_MFG_UUID:
		b = bd_info->uuid.bytes;
		snprintf(buf, AMI_MFG_INFO_MAX_STR,
			"%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
			b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7],
			b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
		break;

	case AMI_MFG_PCIE_ID:
		/* Vendor, device, subsystem vendor, subsystem device */
		b = bd_info->pcie_id.bytes;
		if (bd_info->pcie_id.len)
			snprintf(buf, AMI_MFG_INFO_MAX_STR,
				"%02x%02x, %02x%02x, %02x%02x, %02x%02x",
				b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7]);
		else
			snprintf(buf, AMI_MFG_INFO_MAX_STR, "%s", str);
		break;

	case AMI_MFG_POWER_MODE:
		/* A missing field is not mode 0 */
		if (bd_info->power_mode.len) {
			switch (bd_info->power_mode.bytes[0]) {
			case 0: str = "75W"; break;
			case 1: str = "150W"; break;
			case 2: str = "225W"; break;
			case 3: str = "350W"; break;
			default: break;
			}
		}
		snprintf(buf, AMI_MFG_INFO_MAX_STR, "%s", str);
		break;

	case AMI_MFG_OEM_ID:
		b = bd_info->oem_id.bytes;
		if (bd_info->oem_id.len)
			snprintf(buf, AMI_MFG_INFO_MAX_STR, "0x%02x%02x", b[1], b[0]);
		else
			snprintf(buf, AMI_MFG_INFO_MAX_STR, "%s", str);
		break;

	case AMI_MFG_CAPABILITY:
		b = bd_info->capability.bytes;
		if (bd_info->capability.len)
			snprintf(buf, AMI_MFG_INFO_MAX_STR, "%02x%02x", b[1], b[0]);
		else
			snprintf(buf, AMI_MFG_INFO_MAX_STR, "%s", str);
		break;

	default:
		return AMI_API_ERROR(AMI_ERROR_EINVAL);
	}

	return AMI_STATUS_OK;
}

/**
 * get_name_for_mfg_field() - Get the name of a SYSFS EEPROM node.
 * @field: EEPROM field type to lookup.
 *
 * Return: The SYSFS name or empty string.
 */
static char *get_name_for_mfg_field(enum ami_mfg_field field)
{
	switch (field) {
	case AMI_MFG_EEPROM_VERSION: return "eeprom_version";
	case AMI_MFG_PRODUCT_NAME:   return "product_name";
	case AMI_MFG_BOARD_REV:      return "board_rev";
	case AMI_MFG_BOARD_SERIAL:   return "board_serial";
	case AMI_MFG_MEMORY_SIZE:    return "memory_size";
	case AMI_MFG_PART_NUM:       return "part_num";
	case AMI_MFG_M_PART_NUM:     return "mfg_part_num";
	case AMI_MFG_MAC_ADDR_C:     return "mac_addr_count";
	case AMI_MFG_MAC_ADDR:       return "mac_addr";
	case AMI_MFG_MAC_ADDR_N:     return "mac_addr_n";
	case AMI_MFG_ACTIVE_STATE:   return "active_state";
	case AMI_MFG_CONFIG_MODE:    return "fpga_config_mode";
	case AMI_MFG_M_DATE:         return "mfg_date";
	case AMI_MFG_UUID:           return "mfg_uuid";
	case AMI_MFG_PCIE_ID:        return "pcie_id";
	case AMI_MFG_POWER_MODE:     return "power_mode";
	case AMI_MFG_OEM_ID:         return "oem_id";
	case AMI_MFG_CAPABILITY:     return "mfg_capability";
	default:                     break;
	}

	return "";
}

/*****************************************************************************/
/* Public API function definitions                                           */
/*****************************************************************************/

/*
 * Get the manufacturing info.
 */
int ami_mfg_get_info(ami_device *dev, enum ami_mfg_field field,
	char buf[AMI_MFG_INFO_MAX_STR])
{
	int ret = AMI_STATUS_ERROR;
	char *field_name = NULL;
	char raw_buf[AMI_SYSFS_STR_MAX] = { 0 };

	if (!dev || !buf)
		return AMI_API_ERROR(AMI_ERROR_EINVAL);

	/* Use GCQ path for VFIO driver */
	if (dev->use_userspace_gcq) {
		/*
		 * overview only needs BDF/UUID/state; do not force GCQ open for mfg
		 * fields (avoids stderr spam when AMC is in ERROR after a bad program).
		 */
		if (dev->cdev == AMI_INVALID_FD)
			return AMI_STATUS_ERROR;

		return get_mfg_field_from_gcq(dev, field, buf);
	}

	/* Legacy sysfs path for kernel driver */
	field_name = get_name_for_mfg_field(field);
	if (!field_name || !strlen(field_name))
		return AMI_API_ERROR(AMI_ERROR_EINVAL);

	if (ami_read_sysfs(dev, field_name, raw_buf) == AMI_STATUS_OK) {
		/* Strip newline */
		raw_buf[strcspn(raw_buf, "\r\n")] = 0;
		memset(buf, 0x00, AMI_MFG_INFO_MAX_STR);
		memcpy(buf, raw_buf, strnlen(raw_buf, AMI_MFG_INFO_MAX_STR - 1));
		ret = AMI_STATUS_OK;
	}

	return ret;
}
