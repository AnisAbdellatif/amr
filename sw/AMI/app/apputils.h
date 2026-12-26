// SPDX-License-Identifier: GPL-2.0-only
/*
 * apputils.h - Utility functions for the AMI command line
 *
 * Copyright (c) 2023-2026 Advanced Micro Devices, Inc. All rights reserved.
 */

#ifndef AMI_APP_UTILS_H
#define AMI_APP_UTILS_H

/* Standard includes */
#include <stdint.h>
#include <stdbool.h>
#include <stdarg.h>
#include <linux/limits.h>

/* API includes */
#include "ami.h"
#include "ami_device.h"

/* App includes */
#include "printer.h"
#include "amiapp.h"

/*****************************************************************************/
/* Defines                                                                   */
/*****************************************************************************/

#ifndef ARRAY_SIZE
#define ARRAY_SIZE(array)	(sizeof(array) / sizeof(array[0]))
#endif

#define APP_INVALID_INDEX	(-1)
#define APP_EEPROM_SIZE		(256)
#define APP_CONFIRM_PROMPT	"Are you sure you wish to proceed? [Y/n]: "


/**
 * PDI_IMAGE_TYPE - PDI image type classification.
 * @PDI_IMAGE_TYPE_UNKNOWN: Could not determine the PDI type.
 * @PDI_IMAGE_TYPE_BOOT: Full boot PDI with boot header.
 * @PDI_IMAGE_TYPE_USER: Partial/user PDI without boot header.
 */
typedef enum {
	PDI_IMAGE_TYPE_UNKNOWN = -1,
	PDI_IMAGE_TYPE_BOOT    = 0,
	PDI_IMAGE_TYPE_USER    = 1,
} PDI_IMAGE_TYPE;

/*****************************************************************************/
/* Function declarations                                                     */
/*****************************************************************************/

/**
 * read_file() - Read an entire file into a byte buffer.
 * @fname: Full path to file.
 * @buf: Pointer to byte buffer.
 * @size: Pointer to variable which will hold buffer size.
 *
 * Note that the caller is responsible for freeing the memory allocated
 * by this function.
 *
 * Return: EXIT_SUCCESS or EXIT_FAILURE.
 */
int read_file(const char *fname, uint8_t **buf, uint32_t *size);

/**
 * confirm_action() - Ask the user for confirmation before performing an action.
 * @prompt: Prompt to display to the user.
 * @yes: Valid user response (e.g. 'y', 'Y', etc...)
 * @attempts: Number of times to ask before returning.
 *
 * Note that the user prompt will timeout after 5 minutes if no input is
 * received - this relies on a Linux-only poll API.
 *
 * Return: true if the user accepted, false otherwise.
 */
bool confirm_action(const char *prompt, const char yes, int attempts);

/**
 * find_pdi_image_type() - Determine whether a PDI file is a boot or user PDI.
 * @path: Full path to PDI file.
 *
 * Inspects the PDI boot header: a boot PDI contains a valid width detection
 * word (0xAA995566) at offset 0x10; a user/partial PDI does not.
 *
 * Return: PDI_IMAGE_TYPE_BOOT, PDI_IMAGE_TYPE_USER, or PDI_IMAGE_TYPE_UNKNOWN.
 */
PDI_IMAGE_TYPE find_pdi_image_type(const char *path);

/**
 * find_logic_uuid() - Find the logic UUID of a PDI file.
 * @pdi: Full PDI file path.
 * @uuid: Variable to store UUID.
 *
 * This function expects a file 'version.json' to exist in the same
 * directory as the PDI image - this file must contain the logic UUID.
 *
 * Return: EXIT_SUCCESS or EXIT_FAILURE.
 */
int find_logic_uuid(const char pdi[PATH_MAX], char uuid[AMI_LOGIC_UUID_SIZE]);

/**
 * find_parent_uuid() - Find the logic UUID of a PDI file.
 * @pdi: Full PDI file path.
 * @uuid: Variable to store UUID.
 *
  * Return: EXIT_SUCCESS or EXIT_FAILURE.
 */
int find_parent_uuid(const char pdi[PATH_MAX], char uuid[AMI_LOGIC_UUID_SIZE]);

/**
 * parse_number() - Parse a numeric command line argument.
 * @option: Option name, used in the error message.
 * @str: Option argument.
 * @base: Base as understood by strtoull().
 * @min: Smallest accepted value.
 * @max: Largest accepted value.
 * @value: Variable to store the result, only written on success.
 *
 * The whole string must be a number within the range. An error message is
 * printed otherwise.
 *
 * Return: EXIT_SUCCESS or EXIT_FAILURE.
 */
int parse_number(const char *option, const char *str, int base, uint64_t min,
	uint64_t max, uint64_t *value);

/**
 * read_hex_data() - Read hex data from a file (to be written).
 * @fname: Full path to data file.
 * @values: Buffer to store values read from file.
 * @num_values: Variable to store number of values read.
 * @value_size: Size of a single value in the data buffer.
 *
 * For this function and the `write_hex_data` functions, the file format is that
 * of a single register value per line. The size of a register depends on the
 * value of the `value_size` parameter.
 *
 * Return: EXIT_SUCCESS or EXIT_FAILURE.
 */
int read_hex_data(const char *fname, void **values, uint32_t *num_values,
	size_t value_size);

/**
 * snapshot_file() - Copy a file into an anonymous in-memory file.
 * @fname: File to copy.
 * @path: Variable to store the path under which the copy can be opened.
 *
 * Use this when a file is checked first and passed on by path later.
 *
 * Return: Descriptor of the copy (close it when done) or -1.
 */
int snapshot_file(const char *fname, char path[PATH_MAX]);

/**
 * format_mfg_date() - Format a manufacturing timestamp as a UTC date.
 * @mins: Minutes since 00:00 UTC on 1 January 1996.
 * @str: Output string.
 * @len: Size of the output string.
 *
 * Return: EXIT_SUCCESS or EXIT_FAILURE.
 */
int format_mfg_date(long mins, char *str, size_t len);

/**
 * write_hex_data() - Write hex data to a file.
 * @fname: Full path to data file.
 * @values: Buffer containing values which were read.
 * @num_values: Number of values which were read.
 * @value_size: Size of a single value in the data buffer.
 * @append: Add the values to the end of the file instead of replacing it.
 *
 * Return: EXIT_SUCCESS or EXIT_FAILURE.
 */
int write_hex_data(const char *fname, void *values, uint32_t num_values,
	size_t value_size, bool append);

/**
 * parse_output_options() - Parse output related options.
 * @options: Options to parse.
 * @fmt: Variable to store output format.
 * @verbose: Variable to store verbose flag (optional).
 * @stream: Variable to store parsed output stream.
 * @fmt_given: Boolean indicating if user gave -f option (optional).
 * @output_given: Boolean indicating if user gave -o option (optional).
 *
 * A lot of commands make use of the same output-related options and the logic
 * to parse those options is the same every time, so this is a helper
 * function to simplify the process.
 *
 * Return: EXIT_SUCCESS or EXIT_FAILURE.
 */
int parse_output_options(struct app_option *options, enum app_out_format *fmt,
	bool *verbose, FILE **stream, bool *fmt_given, bool *output_given);

/**
 * warn_compat_mode() - Warn the user if a device is running in compatibility mode.
 * @dev: AMI device handle.
 *
 * Return: true if the device is running in compatibility mode.
 */
bool warn_compat_mode(ami_device *dev);

/**
 * is_aved_card() - Check if a device is an AVED card.
 * @dev: AMI device handle.
 *
 * Return: true for an AVED card, false for an AMR card.
 */
bool is_aved_card(ami_device *dev);

/**
 * calc_copy_time() - Estimate how long it takes to copy a partition.
 * @dev: AMI device handle.
 * @part_size: Size of the source partition in bytes.
 *
 * Return: Estimated duration in seconds.
 */
uint32_t calc_copy_time(ami_device *dev, uint32_t part_size);

#endif /* AMI_APP_UTILS_H */
