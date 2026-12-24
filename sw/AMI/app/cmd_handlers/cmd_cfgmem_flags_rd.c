// SPDX-License-Identifier: GPL-2.0-only
/*
 * cmd_cfgmem_flags_rd.c - This file contains the implementation for the command "cfgmem_flags_rd"
 *
 * Copyright (c) 2026 Advanced Micro Devices, Inc. All rights reserved.
 */

/* Standard includes */
#include <stdlib.h>
#include <stddef.h>
#include <stdio.h>
#include <stdint.h>
#include <getopt.h>
#include <string.h>
#include <inttypes.h>

/* API include */
#include "ami_module_access.h"
#include "ami.h"
#include "ami_program.h"

/* App includes */
#include "commands.h"
#include "apputils.h"
#include "amiapp.h"
#include "printer.h"

/*****************************************************************************/
/* Function declarations                                                     */
/*****************************************************************************/

/**
 * do_cmd_cfgmem_flags_rd() - "cfgmem_flags_rd" command callback.
 * @options:  Ordered list of options passed in at the command line
 * @num_args:  Number of non-option arguments (excluding command)
 * @args:  List of non-option arguments (excluding command)
 *
 * `args` may be an invalid pointer. It is the function's responsibility
 * to validate the `num_args` parameter.
 *
 * Return: EXIT_SUCCESS or EXIT_FAILURE
 */
static int do_cmd_cfgmem_flags_rd(struct app_option *options, int num_args, char **args);

/*****************************************************************************/
/* Global variables                                                          */
/*****************************************************************************/

/*
 * h: Help
 * d: Device
 * t: Boot device type
 * p: Partition number
 */
static const char short_options[] = "hd:t:p:";

static const struct option long_options[] = {
	{ "help", no_argument, NULL, 'h' },  /* help screen */
	{ },
};

static const char help_msg[] = \
	"cfgmem_flags_rd - Read partition flags\r\n"
	"\r\nUsage:\r\n"
	"\t" APP_NAME " cfgmem_flags_rd -d <bdf> -t <type> -p <n>\r\n"
	"\r\nOptions:\r\n"
	"\t-h --help             Show this screen\r\n"
	"\t-d <b>:[d].[f]        Specify the device BDF\r\n"
	"\t-t <type>             Specify the boot device type (primary or secondary)\r\n"
	"\t-p <partition>        Partition number to read\r\n"
;

struct app_cmd cmd_cfgmem_flags_rd = {
	.callback      = &do_cmd_cfgmem_flags_rd,
	.short_options = short_options,
	.long_options  = long_options,
	.root_required = false,
	.help_msg      = help_msg
};

/*****************************************************************************/
/* Function implementations                                                  */
/*****************************************************************************/

/**
 * "cfgmem_flags_rd" command callback.
 * @options:  Ordered list of options passed in at the command line
 * @num_args:  Number of non-option arguments (excluding command)
 * @args:  List of non-option arguments (excluding command)
 *
 * `args` may be an invalid pointer. It is the function's responsibility
 * to validate the `num_args` parameter.
 *
 * Return: EXIT_SUCCESS or EXIT_FAILURE
 */
static int do_cmd_cfgmem_flags_rd(struct app_option *options, int num_args, char **args)
{
	int ret = AMI_STATUS_ERROR;

	/* Required options */
	struct app_option *device = NULL;
	struct app_option *boot_device_type = NULL;
	struct app_option *partition = NULL;

	/* Required data */
	uint16_t bdf = 0;
	ami_device *dev = NULL;
	int selected_boot_device = 0;
	uint32_t partition_number = 0;
	uint64_t value = 0;
	struct ami_fpt_partition fpt_partition = { 0 };

	/* Must have at least a device, boot device type, and partition number. */
	if (!options) {
		APP_USER_ERROR("not enough options", help_msg);
		return AMI_STATUS_ERROR;
	}

	/* Device, boot device type, and partition number are required. */
	device = find_app_option('d', options);
	boot_device_type = find_app_option('t', options);
	partition = find_app_option('p', options);

	if (!device || !boot_device_type || !partition) {
		APP_USER_ERROR("not enough arguments", help_msg);
		return AMI_STATUS_ERROR;
	}

	/* Boot device type */
	if (strcmp(boot_device_type->arg, "primary") == 0) {
		selected_boot_device = AMI_BOOT_DEVICES_PRIMARY;
	} else if (strcmp(boot_device_type->arg, "secondary") == 0) {
		selected_boot_device = AMI_BOOT_DEVICES_SECONDARY;
	} else {
		APP_USER_ERROR("provided boot device does not exist", help_msg);
		return AMI_STATUS_ERROR;
	}

	/* Parition Number */
	if (parse_number("-p", partition->arg, 0, 0, 2, &value) != EXIT_SUCCESS)
		return AMI_STATUS_ERROR;
	partition_number = (uint32_t)value;

	/* Find device */
	if (ami_dev_find(device->arg, &dev) != AMI_STATUS_OK) {
		APP_API_ERROR("could not find the requested device");
		return AMI_STATUS_ERROR;
	}

	if (is_aved_card(dev)) {
		APP_ERROR("not supported on AVED cards");
		ami_dev_delete(&dev);
		return EXIT_FAILURE;
	}

	ami_dev_get_pci_bdf(dev, &bdf);

	printf(
		"Reading partition flags from (device %02x:%02x.%01x, partition %u)\r\n",
		AMI_PCI_BUS(bdf), AMI_PCI_DEV(bdf), AMI_PCI_FUNC(bdf), partition_number
	);

	if (ami_prog_get_fpt_partition(dev, selected_boot_device, partition_number, &fpt_partition) != AMI_STATUS_OK) {
		APP_API_ERROR("could not read partition flags");
	} else {
		ret = AMI_STATUS_OK;
		printf("Flags: 0x%08x\r\n", fpt_partition.flags);
	}

	if (fpt_partition.type == AMI_FPT_TYPE_PDI_USER) {
		printf("Power-up load: %s\r\n",
			fpt_partition.user.powerup_flag ? "On" : "Off");
	} else {
		printf("Power-up load: %s\r\n", "N/A");
	}

	if (fpt_partition.type == AMI_FPT_TYPE_PDI_USER) {
		if (fpt_partition.user.powerup_error == 0)
			printf("Power-up load status: %s\r\n", "Not Loaded");
		else if (fpt_partition.user.powerup_error == 1)
			printf("Power-up load status: %s\r\n", "Loaded");
		else
			printf("Power-up load status: %s\r\n", "Error");
	} else {
		printf("Power-up load status: %s\r\n", "N/A");
	}

	ami_dev_delete(&dev);
	return ret;
}
