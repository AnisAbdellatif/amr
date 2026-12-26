// SPDX-License-Identifier: GPL-2.0-only
/*
 * test_cmds.c - Unit tests for commands that read or write a card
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

/* API includes */
#include "ami_device.h"
#include "ami_eeprom_access.h"
#include "ami_mem_access.h"
#include "ami_program.h"
#include "ami_sensor.h"

/* App includes */
#include "commands.h"
#include "apputils.h"
#include "printer.h"

#define PIECE		(256 * 1024)
#define BAR_WORDS	(2 * PIECE + 6)
#define ADDR		0x1000

static int n_open;
static uint32_t bar[BAR_WORDS];     /* registers from ADDR on */
static uint32_t max_read;           /* most registers read at once */
static uint32_t n_written;
static uint32_t n_asked;            /* questions to the user */
static struct ami_sensor card_sensors[3] = {
	{ .name = "12V_AUX1", .next = &card_sensors[1] },
	{ .name = "pcb", .next = &card_sensors[2] },
	{ .name = "vccint" },
};
static char dir[] = "/tmp/test_cmds_XXXXXX";
static char out_path[PATH_MAX];     /* stdout of a command */
static char file_path[PATH_MAX];

/* Fakes of what the commands call */

struct app_option* find_app_option(const int val, struct app_option *opt)
{
	while (opt && (opt->val != val))
		opt = opt->next;

	return opt;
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

int ami_dev_get_pci_bdf(ami_device *dev, uint16_t *bdf)
{
	*bdf = 0xc100;
	return AMI_STATUS_OK;
}

int ami_mem_bar_read_range(ami_device *dev, uint8_t idx, uint64_t offset,
	uint32_t num, uint32_t *val)
{
	uint64_t first = (offset - ADDR) / sizeof(uint32_t);

	if (num > max_read)
		max_read = num;

	if (first + num > BAR_WORDS)
		return AMI_STATUS_ERROR;

	memcpy(val, &bar[first], num * sizeof(uint32_t));
	return AMI_STATUS_OK;
}

int ami_mem_bar_read(ami_device *dev, uint8_t idx, uint64_t offset, uint32_t *val)
{
	return ami_mem_bar_read_range(dev, idx, offset, 1, val);
}

int ami_mem_bar_write_range(ami_device *dev, uint8_t idx, uint64_t offset,
	uint32_t num, uint32_t *val)
{
	assert_int_equal(offset, ADDR);
	assert_memory_equal(val, bar, num * sizeof(uint32_t));
	n_written += num;
	return AMI_STATUS_OK;
}

int ami_mem_bar_write(ami_device *dev, uint8_t idx, uint64_t offset, uint32_t val)
{
	n_written++;
	return AMI_STATUS_OK;
}

int ami_eeprom_write(ami_device *dev, uint8_t offset, uint8_t num, uint8_t *val)
{
	return AMI_STATUS_OK;
}

int ami_dev_get_base(ami_device *dev, const char **name)
{
	*name = "amr";
	return AMI_STATUS_OK;
}

int ami_dev_get_state(ami_device *dev, char buf[AMI_DEV_STATE_SIZE])
{
	strcpy(buf, "READY");
	return AMI_STATUS_OK;
}

int ami_dev_read_uuid(ami_device *dev, char buf[AMI_LOGIC_UUID_SIZE])
{
	return AMI_STATUS_ERROR;
}

int ami_prog_get_fpt_partition(ami_device *dev, uint8_t boot_device,
	uint32_t num, struct ami_fpt_partition *partition)
{
	return AMI_STATUS_ERROR;
}

int ami_prog_copy_partition(ami_device *dev, uint32_t src_device, uint32_t src_part,
	uint32_t dest_device, uint32_t dest_part, ami_event_handler progress_handler)
{
	return AMI_STATUS_ERROR;
}

int ami_prog_pdi(ami_device *dev, const char *path, ami_event_handler progress_handler)
{
	n_written++;
	return AMI_STATUS_OK;
}

int ami_prog_pdi_apu(ami_device *dev, const char *path, ami_event_handler progress_handler)
{
	return ami_prog_pdi(dev, path, progress_handler);
}

int ami_prog_pdi_rpu(ami_device *dev, const char *path, ami_event_handler progress_handler)
{
	return ami_prog_pdi(dev, path, progress_handler);
}

int ami_dev_find_next(ami_device **dev, int b, int d, int f, ami_device *prev)
{
	return AMI_STATUS_ERROR;
}

int ami_sensor_discover(ami_device *dev)
{
	return AMI_STATUS_OK;
}

int ami_sensor_get_num_total(ami_device *dev, int *num)
{
	*num = 4;
	return AMI_STATUS_OK;
}

int ami_sensor_get_sensors(ami_device *dev, struct ami_sensor **sensors, int *num)
{
	*sensors = card_sensors;
	*num = ARRAY_SIZE(card_sensors);
	return AMI_STATUS_OK;
}

int ami_sensor_get_type(ami_device *dev, const char *sensor_name, uint32_t *type)
{
	*type = !strcmp(sensor_name, "pcb") ? AMI_SENSOR_TYPE_TEMP :
		!strcmp(sensor_name, "vccint") ? (AMI_SENSOR_TYPE_VOLTAGE | AMI_SENSOR_TYPE_CURRENT) :
		AMI_SENSOR_TYPE_VOLTAGE;
	return AMI_STATUS_OK;
}

/* Every sensor shows 12, an average of 11, no maximum and three limits. */
#define FAKE_SENSOR(type) \
int ami_sensor_get_##type##_value(ami_device *dev, const char *name, long *val, \
	enum ami_sensor_status *status) \
{ \
	*val = 12000; \
	*status = AMI_SENSOR_STATUS_OK; \
	return AMI_STATUS_OK; \
} \
int ami_sensor_get_##type##_unit_mod(ami_device *dev, const char *name, \
	enum ami_sensor_unit_mod *mod) \
{ \
	*mod = AMI_SENSOR_UNIT_MOD_MILLI; \
	return AMI_STATUS_OK; \
} \
int ami_sensor_get_##type##_uptime_max(ami_device *dev, const char *name, long *val) \
{ \
	return AMI_STATUS_ERROR; \
} \
int ami_sensor_get_##type##_uptime_average(ami_device *dev, const char *name, long *val) \
{ \
	*val = 11000; \
	return AMI_STATUS_OK; \
} \
int ami_sensor_get_##type##_limit(ami_device *dev, const char *name, \
	enum ami_sensor_limit limit, long *val) \
{ \
	*val = (limit == AMI_SENSOR_LIMIT_WARN) ? 1234567890 : 85000; \
	return AMI_STATUS_OK; \
}

FAKE_SENSOR(temp)
FAKE_SENSOR(power)
FAKE_SENSOR(current)
FAKE_SENSOR(voltage)

bool __wrap_confirm_action(const char *prompt, const char yes, int attempts)
{
	n_asked++;
	return true;
}

/* Send stdout to a file until end_capture() returns what was written. */
static int start_capture(void)
{
	int saved = -1;

	fflush(stdout);
	saved = dup(STDOUT_FILENO);
	assert_true(saved >= 0);
	assert_non_null(freopen(out_path, "w", stdout));
	return saved;
}

static char *read_text(const char *path)
{
	uint8_t *buf = NULL;
	uint32_t size = 0;
	char *text = NULL;

	assert_int_equal(read_file(path, &buf, &size), EXIT_SUCCESS);
	text = calloc(1, (size_t)size + 1);
	assert_non_null(text);
	memcpy(text, buf, size);
	free(buf);
	return text;
}

static char *end_capture(int saved)
{
	fflush(stdout);
	assert_true(dup2(saved, STDOUT_FILENO) >= 0);
	close(saved);
	return read_text(out_path);
}

/* Run a command as main() does; the caller frees its output. */
static int run(const struct app_cmd *cmd, const char *cmd_line, char **out)
{
	struct app_option options[16] = { 0 };
	char *argv[32] = { "ami_tool" };
	char *text = strdup(cmd_line);
	char *arg = NULL;
	int argc = 1;
	int n = 0;
	int saved = -1;
	int ret = EXIT_FAILURE;

	for (arg = strtok(text, " "); arg; arg = strtok(NULL, " "))
		argv[argc++] = arg;

	optind = 0;
	while ((options[n].val = getopt_long(argc, argv, cmd->short_options,
			cmd->long_options, NULL)) != -1) {
		assert_int_not_equal(options[n].val, '?');
		options[n].arg = optarg;
		if (n)
			options[n - 1].next = &options[n];
		n++;
	}

	saved = start_capture();
	ret = cmd->callback(options, 0, NULL);
	*out = end_capture(saved);
	free(text);
	assert_int_equal(n_open, 0);
	return ret;
}

static int setup(void **state)
{
	uint32_t i = 0;

	for (i = 0; i < BAR_WORDS; i++)
		bar[i] = i * 0x9e3779b9;

	if (!mkdtemp(dir))
		return -1;

	snprintf(out_path, sizeof(out_path), "%s/stdout", dir);
	snprintf(file_path, sizeof(file_path), "%s/file", dir);
	return 0;
}

static int teardown(void **state)
{
	unlink(out_path);
	unlink(file_path);
	return rmdir(dir);
}

/* A long read is done in pieces, which must not show. */
static void test_bar_rd(void **state)
{
	char cmd_line[PATH_MAX + 64] = { 0 };
	char *out = NULL;
	char *expected = NULL;
	int saved = -1;

	max_read = 0;
	snprintf(cmd_line, sizeof(cmd_line), "-d c1:00.0 -b 0 -a 0x1000 -l %u", BAR_WORDS);
	assert_int_equal(run(&cmd_bar_rd, cmd_line, &out), EXIT_SUCCESS);
	assert_int_equal(max_read, PIECE);
	saved = start_capture();
	print_hexdump(ADDR, bar, BAR_WORDS, APP_HEXDUMP_GROUPS_32, sizeof(uint32_t));
	expected = end_capture(saved);
	assert_non_null(strchr(out, '['));
	assert_true(strcmp(strchr(out, '['), expected) == 0);
	free(expected);
	free(out);

	assert_int_equal(write_hex_data(file_path, bar, BAR_WORDS, sizeof(uint32_t), false),
		EXIT_SUCCESS);
	expected = read_text(file_path);
	unlink(file_path);
	snprintf(cmd_line, sizeof(cmd_line), "-d c1:00.0 -b 0 -a 0x1000 -l %u -o %s",
		BAR_WORDS, file_path);
	assert_int_equal(run(&cmd_bar_rd, cmd_line, &out), EXIT_SUCCESS);
	assert_non_null(strstr(out, "Data written"));
	free(out);
	out = read_text(file_path);
	assert_true(strcmp(out, expected) == 0);
	free(expected);
	free(out);
	unlink(file_path);

	/* the last piece fails: no file that looks complete */
	snprintf(cmd_line, sizeof(cmd_line), "-d c1:00.0 -b 0 -a 0x1000 -l %u -o %s",
		BAR_WORDS + 1, file_path);
	assert_int_equal(run(&cmd_bar_rd, cmd_line, &out), EXIT_FAILURE);
	assert_null(strstr(out, "Data written"));
	assert_int_not_equal(access(file_path, F_OK), 0);
	free(out);

	assert_int_equal(run(&cmd_bar_rd, "-d c1:00.0 -b 0 -a 0x1004", &out), EXIT_SUCCESS);
	assert_non_null(strstr(out, "[ 0x0000000000001004 ]\t 9e3779b9\r\n"));
	free(out);
}

static void test_bar_wr(void **state)
{
	char cmd_line[PATH_MAX + 64] = { 0 };
	char *out = NULL;

	/* what is left out of a long list is counted */
	snprintf(cmd_line, sizeof(cmd_line), "-d c1:00.0 -b 0 -a 0x1000 -I %s", file_path);
	assert_int_equal(write_hex_data(file_path, bar, 1000, sizeof(uint32_t), false),
		EXIT_SUCCESS);
	n_written = 0;
	n_asked = 0;
	assert_int_equal(run(&cmd_bar_wr, cmd_line, &out), EXIT_SUCCESS);
	assert_int_equal(n_written, 1000);
	assert_int_equal(n_asked, 1);
	assert_non_null(strstr(out, "[ 0x00000000000013f0 ]"));
	assert_null(strstr(out, "[ 0x0000000000001400 ]"));
	assert_non_null(strstr(out, "... and 744 more register(s)\r\n"));
	free(out);

	assert_int_equal(write_hex_data(file_path, bar, 256, sizeof(uint32_t), false),
		EXIT_SUCCESS);
	assert_int_equal(run(&cmd_bar_wr, cmd_line, &out), EXIT_SUCCESS);
	assert_null(strstr(out, "more register(s)"));
	free(out);
	unlink(file_path);

	/* no question with -F */
	n_asked = 0;
	assert_int_equal(run(&cmd_bar_wr, "-d c1:00.0 -b 0 -a 0x1000 -i 5 -F", &out), EXIT_SUCCESS);
	free(out);
	assert_int_equal(run(&cmd_eeprom_wr, "-d c1:00.0 -a 0 -i 5 -F", &out), EXIT_SUCCESS);
	free(out);
	assert_int_equal(n_asked, 0);
}

static void test_sensors(void **state)
{
	char cmd_line[PATH_MAX + 64] = { 0 };
	char *table = NULL;
	char *out = NULL;

	/* no maximum does not mean no average, and a long limit is not cut */
	assert_int_equal(run(&cmd_sensors, "-d c1:00.0 -v", &table), EXIT_SUCCESS);
	assert_non_null(strstr(table, "# of 12V_AUX cables connected |        1 | valid"));
	assert_non_null(strstr(table, "| 12.000 C | valid  | N/A | 11.000 C | 1234567.890,  85.000,  85.000\r\n"));
	assert_non_null(strstr(table, "\r\nvccint "));
	assert_non_null(strstr(table, "| 12.000 V | valid  | N/A | 11.000 V | 1234567.890,  85.000,  85.000\r\n\r\n"));

	/* the table is the same if there is a file too */
	snprintf(cmd_line, sizeof(cmd_line), "-d c1:00.0 -v -f json -o %s", file_path);
	assert_int_equal(run(&cmd_sensors, cmd_line, &out), EXIT_SUCCESS);
	assert_int_equal(strncmp(out, table, strlen(table)), 0);
	free(out);
	free(table);
	out = read_text(file_path);
	assert_non_null(strstr(out, "\"aux_cable_count\""));
	assert_non_null(strstr(out, "\"vccint\""));
	free(out);
	unlink(file_path);

	/* a card without AUX cables has no row for them, not even an empty one */
	strcpy(card_sensors[0].name, "12v_pex");
	assert_int_equal(run(&cmd_sensors, "-d c1:00.0", &table), EXIT_SUCCESS);
	assert_null(strstr(table, "cables connected"));
	assert_non_null(strstr(table, "| 12.000 V | valid \r\n\r\n"));
	assert_non_null(strstr(table, "\r\n12v_pex "));
	free(table);
}

/* run() checks that no handle is left open. */
static void test_bad_options(void **state)
{
	static const char * const copy[] = {
		"-d c1:00.0 -i foo:0 -p primary:1",
		"-d c1:00.0 -i primary -p primary:1",
		"-d c1:00.0 -i primary:x -p primary:1",
		"-d c1:00.0 -i primary:0 -p foo:1",
		"-d c1:00.0 -i primary:0 -p primary",
		"-d c1:00.0 -i primary:0 -p primary:x",
		"-d c1:00.0 -i primary:0 -p primary:1",  /* cannot be read */
	};
	char *out = NULL;
	size_t i = 0;

	for (i = 0; i < ARRAY_SIZE(copy); i++) {
		assert_int_not_equal(run(&cmd_cfgmem_copy, copy[i], &out), EXIT_SUCCESS);
		free(out);
	}

	/* nothing is shown for flags that could not be read */
	assert_int_equal(run(&cmd_cfgmem_flags_rd, "-d c1:00.0 -t primary -p 1", &out),
		EXIT_FAILURE);
	assert_null(strstr(out, "Power-up"));
	free(out);

	n_written = 0;
	assert_int_equal(run(&cmd_pdi_program, "-d c1:00.0 -i /dev/null -y -a -r", &out),
		EXIT_FAILURE);
	free(out);
	assert_int_equal(n_written, 0);
	assert_int_equal(run(&cmd_pdi_program, "-d c1:00.0 -i /dev/null -y -q -r", &out),
		EXIT_SUCCESS);
	free(out);
	assert_int_equal(n_written, 1);
}

static void test_long_divider(void **state)
{
	int saved = start_capture();
	char *out = NULL;

	print_divider('-', 300, stdout);
	out = end_capture(saved);
	assert_int_equal(strspn(out, "-"), 300);
	free(out);
}

int main(void)
{
	const struct CMUnitTest tests[] = {
		cmocka_unit_test(test_bar_rd),
		cmocka_unit_test(test_bar_wr),
		cmocka_unit_test(test_sensors),
		cmocka_unit_test(test_bad_options),
		cmocka_unit_test(test_long_divider),
	};

	return cmocka_run_group_tests(tests, setup, teardown);
}
