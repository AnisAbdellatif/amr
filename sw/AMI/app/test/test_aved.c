// SPDX-License-Identifier: GPL-2.0-only
/*
 * test_aved.c - Unit tests for the commands that behave differently on an AVED card
 */

/* Standard includes */
#include <stdarg.h>
#include <stddef.h>
#include <setjmp.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <unistd.h>
#include <cmocka.h>

/* App includes */
#include "meta.c"  /* Including .c file to test static functions. */
#include "commands.h"

#define MD5	"000102030405060708090a0b0c0d0e0f"
#define OLD_UUID	"0123456789abcdef0123456789abcdef"
#define NEW_UUID	"9cab19bd8c009bef79b1e825f9aa2d7f"

static const char *card_base = "amr";
static int n_open = 0;
static int n_prog = 0;
static const char *running = NULL;  /* UUID of the running image, NULL if it cannot be read */
static const char *booted = NULL;   /* the same after a boot */
static bool fail_boot = false;

static struct app_option options[] = {
	{ .val = 'i' },  /* depends on the command */
	{ .val = 'd', .arg = "c1:00.0" },
	{ .val = 't', .arg = "primary" },
	{ .val = 'p', .arg = "1" },
	{ .val = 'a' },
};

/* Fakes of what the commands call */

struct app_option* find_app_option(const int val, struct app_option *opts)
{
	size_t i = 0;

	for (i = 0; i < ARRAY_SIZE(options); i++)
		if (options[i].val == val)
			return &options[i];

	return NULL;
}

const char *ami_get_last_error(void)
{
	return "";
}

int ami_dev_find(const char *bdf, ami_device **dev)
{
	*dev = (ami_device*)&n_open;
	n_open++;
	return AMI_STATUS_OK;
}

void ami_dev_delete(ami_device **dev)
{
	*dev = NULL;
	n_open--;
}

int ami_dev_get_base(ami_device *dev, const char **name)
{
	*name = card_base;
	return AMI_STATUS_OK;
}

int ami_dev_get_state(ami_device *dev, char buf[AMI_DEV_STATE_SIZE])
{
	strcpy(buf, "READY");
	return AMI_STATUS_OK;
}

int ami_dev_get_pci_bdf(ami_device *dev, uint16_t *bdf)
{
	*bdf = 0xc100;
	return AMI_STATUS_OK;
}

int ami_dev_read_uuid(ami_device *dev, char buf[AMI_LOGIC_UUID_SIZE])
{
	if (!running)
		return AMI_STATUS_ERROR;

	strcpy(buf, running);
	return AMI_STATUS_OK;
}

int ami_prog_download_pdi(ami_device *dev, const char *path, uint8_t boot_device,
	uint32_t partition, ami_event_handler progress_handler)
{
	return AMI_STATUS_OK;
}

int ami_prog_device_boot(ami_device **dev, uint32_t partition)
{
	assert_int_equal(partition, 0);
	running = booted;
	return fail_boot ? AMI_STATUS_ERROR : AMI_STATUS_OK;
}

int ami_prog_get_fpt_partition(ami_device *dev, uint8_t boot_device,
	uint32_t num, struct ami_fpt_partition *partition)
{
	int i = 0;

	n_prog++;
	memset(partition, 0, sizeof(*partition));
	partition->type = (num == 0) ? AMI_FPT_TYPE_PDI_BOOT : AMI_FPT_TYPE_PDI_USER;
	partition->base_addr = 0x1000;
	partition->size = 0x2000;
	partition->pdi_size = 0x300;
	partition->flags = 1;

	for (i = 0; i < 16; i++)
		partition->pdi_md5[i] = i;

	return AMI_STATUS_OK;
}

int ami_prog_set_fpt_partition(ami_device *dev, uint8_t boot_device,
	uint32_t num, struct ami_fpt_partition *partition)
{
	n_prog++;
	return AMI_STATUS_OK;
}

int ami_prog_pdi(ami_device *dev, const char *path, ami_event_handler progress_handler)
{
	n_prog++;
	return AMI_STATUS_OK;
}

int ami_prog_pdi_apu(ami_device *dev, const char *path, ami_event_handler progress_handler)
{
	n_prog++;
	return AMI_STATUS_OK;
}

int ami_prog_pdi_rpu(ami_device *dev, const char *path, ami_event_handler progress_handler)
{
	n_prog++;
	return AMI_STATUS_OK;
}

char print_progress_bar(uint32_t cur, uint32_t max, uint32_t width,
	char left, char right, char fill, char empty, char state)
{
	return state;
}

bool __wrap_confirm_action(const char *prompt, const char yes, int attempts)
{
	n_prog++;
	return true;
}

static void test_unsupported_commands(void **state)
{
	static const struct app_cmd *cmds[] = {
		&cmd_cfgmem_flags_rd, &cmd_cfgmem_flags_wr, &cmd_pdi_program
	};
	size_t i = 0;

	for (i = 0; i < ARRAY_SIZE(cmds); i++) {
		options[0].arg = (cmds[i] == &cmd_pdi_program) ? "/dev/null" : "on";

		/* Refused before the user is asked and before the card is touched */
		card_base = "aved";
		n_prog = 0;
		assert_int_equal(cmds[i]->callback(options, 0, NULL), EXIT_FAILURE);
		assert_int_equal(n_prog, 0);
		assert_int_equal(n_open, 0);

		card_base = "amr";
		assert_int_equal(cmds[i]->callback(options, 0, NULL), EXIT_SUCCESS);
		assert_int_equal(n_prog, 2 - (cmds[i] == &cmd_cfgmem_flags_rd));
		assert_int_equal(n_open, 0);
	}
}

/* Program a boot image and boot it; the card runs `uuid` then. */
static int program(const char *uuid)
{
	running = OLD_UUID;
	booted = uuid;
	return cmd_cfgmem_program.callback(options, 0, NULL);
}

/* It is only a success if the card runs the new image after the reset. */
static void test_program_checks_image(void **state)
{
	const uint32_t header[5] = { 0, 0, 0, 0, 0xAA995566 };
	char dir[] = "/tmp/test_aved_XXXXXX";
	char pdi[PATH_MAX] = { 0 };
	char json[PATH_MAX] = { 0 };
	FILE *fp = NULL;

	assert_non_null(mkdtemp(dir));
	snprintf(pdi, sizeof(pdi), "%s/design.pdi", dir);
	snprintf(json, sizeof(json), "%s/version.json", dir);
	fp = fopen(pdi, "w");
	assert_non_null(fp);
	assert_int_equal(fwrite(header, sizeof(header), 1, fp), 1);
	fclose(fp);

	options[0].arg = pdi;
	options[3].arg = "0";
	card_base = "aved";

	/* it is not known what the image should show */
	assert_int_equal(program(OLD_UUID), EXIT_SUCCESS);

	fp = fopen(json, "w");
	assert_non_null(fp);
	fputs("{\"design\": {\"logic_uuid\": \"" NEW_UUID "\"}}", fp);
	fclose(fp);

	assert_int_equal(program(NEW_UUID), EXIT_SUCCESS);
	assert_int_equal(program("9CAB19BD8C009BEF79B1E825F9AA2D7F"), EXIT_SUCCESS);
	assert_int_equal(program(OLD_UUID), EXIT_FAILURE);
	assert_int_equal(program(NULL), EXIT_FAILURE);

	fail_boot = true;
	assert_int_equal(program(NEW_UUID), EXIT_FAILURE);
	fail_boot = false;

	/* an AMR card does not know the whole UUID */
	card_base = "amr";
	assert_int_equal(program("00000000000000000000000059b68233"), EXIT_SUCCESS);
	fail_boot = true;
	assert_int_equal(program(NEW_UUID), EXIT_FAILURE);
	fail_boot = false;

	assert_int_equal(n_open, 0);
	options[3].arg = "1";
	running = NULL;
	unlink(json);
	unlink(pdi);
	rmdir(dir);
}

static void check_row(char **row, const char *size, const char *md5,
	const char *load, const char *status)
{
	assert_string_equal(row[PARTITION_COL_ADDR], "0x00001000");
	assert_string_equal(row[PARTITION_COL_SIZE], "0x00002000");
	assert_string_equal(row[PARTITION_COL_PDI_SIZE], size);
	assert_string_equal(row[PARTITION_COL_PDI_MD5], md5);
	assert_string_equal(row[PARTITION_COL_LOAD], load);
	assert_string_equal(row[PARTITION_COL_STATUS], status);
}

static void test_partition_table(void **state)
{
	char cells[2][NUM_PARTITION_COLS][64] = { 0 };
	char *cols[2][NUM_PARTITION_COLS] = { 0 };
	char **rows[2] = { cols[0], cols[1] };
	int n_rows = 2;
	int n_fields = NUM_PARTITION_COLS;
	uint8_t boot_device = 0;
	int i = 0;

	for (i = 0; i < 2 * NUM_PARTITION_COLS; i++)
		cols[i / NUM_PARTITION_COLS][i % NUM_PARTITION_COLS] =
			cells[i / NUM_PARTITION_COLS][i % NUM_PARTITION_COLS];

	card_base = "amr";
	assert_int_equal(populate_partition_values((ami_device*)&n_open, rows, &n_rows,
		&n_fields, APP_OUT_FORMAT_TABLE, &boot_device), EXIT_SUCCESS);
	check_row(rows[0], "0x00000300", MD5, "N/A", "In-Active");
	check_row(rows[1], "0x00000300", MD5, "On", "Not Loaded");

	card_base = "aved";
	assert_int_equal(populate_partition_values((ami_device*)&n_open, rows, &n_rows,
		&n_fields, APP_OUT_FORMAT_TABLE, &boot_device), EXIT_SUCCESS);
	check_row(rows[0], "N/A", "N/A", "N/A", "N/A");
	check_row(rows[1], "N/A", "N/A", "N/A", "N/A");
}

static void check_json(const char *base, const char *expected)
{
	JsonNode *parent = json_mkobject();
	int n_rows = 1;
	int n_fields = NUM_PARTITION_COLS;
	uint8_t boot_device = 0;
	char *text = NULL;

	card_base = base;
	assert_int_equal(populate_partition_values((ami_device*)&n_open, parent, &n_rows,
		&n_fields, APP_OUT_FORMAT_JSON, &boot_device), EXIT_SUCCESS);
	text = json_encode(parent);
	assert_string_equal(text, expected);
	free(text);
	json_delete(parent);
}

static void test_partition_json(void **state)
{
	check_json("amr", "{\"0\":{\"type\":\"PDI_BOOT\",\"address\":4096,\"size\":8192,"
		"\"pdi_size\":768,\"pdi_md5\":\"" MD5 "\",\"Power-up Load\":\"N/A\","
		"\"status\":\"In-Active\"}}");
	check_json("aved", "{\"0\":{\"type\":\"PDI_BOOT\",\"address\":4096,\"size\":8192,"
		"\"pdi_size\":null,\"pdi_md5\":null,\"Power-up Load\":null,"
		"\"status\":null}}");
}

int main(void)
{
	const struct CMUnitTest tests[] = {
		cmocka_unit_test(test_unsupported_commands),
		cmocka_unit_test(test_program_checks_image),
		cmocka_unit_test(test_partition_table),
		cmocka_unit_test(test_partition_json),
	};

	return cmocka_run_group_tests(tests, NULL, NULL);
}
