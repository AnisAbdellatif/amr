// SPDX-License-Identifier: GPL-2.0-only
/*
 * ami_sensor.h - This file contains sensor-related definitions.
 *
 * Copyright (c) 2023 - 2025 Advanced Micro Devices, Inc. All rights reserved.
 */

#ifndef AMI_SENSOR_H
#define AMI_SENSOR_H

#include <linux/types.h>
#include <linux/pci.h>

#include "ami_amc_control.h"


/*
 * Number of milliseconds before a sensor reading is considered "stale".
 * This is a default value only - the actual value may be configured via hwmon.
 */
#define SENSOR_REFRESH_TIMEOUT_MS 1000

/* Time in jiffies for which a stored FPT is used without reading it again */
#define FPT_MAX_AGE HZ

/* Forward declaration of pf_dev_struct */
struct pf_dev_struct;

/**
 * enum ami_amc_boot_devices - Enumeration of boot devices available
 * @AMI_AMC_BOOT_DEVICE_PRIMARY: primary boot device
 * @AMI_AMC_BOOT_DEVICE_SECONDARY: secondary boot device
 * @AMI_AMC_BOOT_DEVICE_MAX: max boot device
 *
 */
enum ami_amc_boot_devices {
	AMI_AMC_BOOT_DEVICE_PRIMARY = 0,
	AMI_AMC_BOOT_DEVICE_SECONDARY,

	AMI_AMC_BOOT_DEVICE_MAX
};

/**
 * is_amc_stuck() - Check if a command failed because the AMC does not answer.
 * @ret: Return value of the command.
 *
 * A retry would only wait for another timeout: the AMC works on one command after
 * the other, and the shared memory stays in use until it has answered the first.
 *
 * Return: true if this command or an earlier one has timed out.
 */
static inline bool is_amc_stuck(int ret)
{
	return (ret == -ETIMEDOUT) || (ret == -EBUSY);
}

int discover_sensors(struct pf_dev_struct *pf_dev, int *empty_sdr_count);
void delete_sensors(struct pf_dev_struct *pf_dev);
int update_sdr(struct pf_dev_struct *pf_dev, enum gcq_sdr_repo_type repo_type);

/**
 * refresh_fpt() - Make sure that the stored FPT is at most FPT_MAX_AGE old.
 * @pf_dev: The device this FPT belongs to.
 *
 * The caller must hold `ioctl_lock`, as for expire_fpt().
 *
 * Return: 0 or negative error code.
 */
int refresh_fpt(struct pf_dev_struct *pf_dev);

/**
 * expire_fpt() - Mark the stored FPT as outdated.
 * @pf_dev: The device this FPT belongs to.
 *
 * To be called before each command which may change the FPT, as it may
 * have changed it even if it fails.
 */
void expire_fpt(struct pf_dev_struct *pf_dev);

struct sdr_repo *find_sdr_repo(struct sdr_repo *sensor_repos,
	uint8_t num_sensor_repos, enum gcq_sdr_repo_type type);
struct sdr_record *find_sdr_record(struct sdr_repo *sensor_repos,
	uint8_t num_sensor_repos, enum gcq_sdr_repo_type type, int sid);

long make_val(enum sdr_value_type type, uint8_t size, uint8_t *data);
char *convert_sensor_status_name_map(int status);
const char *sdr_repo_type_to_str(enum gcq_sdr_repo_type sdr);

int read_thermal_sensors(struct pf_dev_struct *pf_dev, bool *fresh);
int read_current_sensors(struct pf_dev_struct *pf_dev, bool *fresh);
int read_voltage_sensors(struct pf_dev_struct *pf_dev, bool *fresh);
int read_power_sensors(struct pf_dev_struct *pf_dev, bool *fresh);

int read_fpt_hdr(struct pf_dev_struct *pf_dev, uint8_t boot_device,
		struct fpt_header *hdr);
int read_fpt_partition(struct pf_dev_struct *pf_dev,
		uint32_t boot_device,
		uint32_t partition_id,
		struct fpt_partition *partition);
int read_board_info(struct pf_dev_struct *pf_dev, struct bd_info_record *bd_info);

#endif /* AMI_SENSOR_H */
