// SPDX-License-Identifier: GPL-2.0-only
/*
 * test_ami_driver.c - Unit test file for driver code which writes the flash or
 *                     trusts data from the card
 *
 * The driver files are built against kernel_stub.h. The flash and the PCI device
 * are plain memory.
 *
 * Copyright (c) 2026 Advanced Micro Devices, Inc. All rights reserved.
 */

/* Standard includes */
#include <setjmp.h>
#include <stdarg.h>

/* Driver includes */
#include "ami_top.h"
#include "ami_program.h"
#include "ami_pci_dbg.h"

/* External includes */
#include "cmocka.h"

#define KIB		(1024u)
#define MIB		(1024u * KIB)

bool ami_debug_enabled;
const char PCIE_BAR_NAME[NUM_PCIE_BAR][13];

/*****************************************************************************/
/* Flash                                                                     */
/*****************************************************************************/

/* Bus width detection word and the boot tag, as they are in a PDI */
static const uint8_t pdi_header[] = { 0x66, 0x55, 0x99, 0xAA, 'X', 'N', 'L', 'X' };

static uint8_t image[13 * MIB + 5];
static uint8_t buffer[sizeof(image)];  /* what the driver gets */
static uint8_t flash[sizeof(image)];
static uint32_t image_size;
static uint32_t old_pos;   /* position of the PDI which is in flash before */
static uint8_t part_flag;  /* expected in every command */
static bool live;          /* goes to the memory of the card, not to flash */
static int fail_at;        /* this command fails */
static int n_commands;
static uint32_t boot_device;
static int n_last;
static int n_sdr_updates;

static bool boots(void)
{
	for (uint32_t pos = 0; !live && (pos <= 0x80000); pos += 0x8000) {
		if (!memcmp(&flash[pos + 0x10], pdi_header, sizeof(pdi_header)))
			return true;
	}
	return false;
}

int submit_gcq_command(struct amc_control_ctxt *amc_ctrl_ctxt, enum gcq_submit_cmd_req cmd_req,
	uint32_t flags, uint8_t *data_buf, uint32_t data_size)
{
	size_t pos = (size_t)PDI_CHUNK(flags) * amc_ctrl_ctxt->base->pdi_chunk_bytes;

	assert_int_equal(cmd_req, GCQ_SUBMIT_CMD_DOWNLOAD_PDI);
	assert_int_equal(PDI_BOOT_DEVICE(flags), boot_device);
	assert_int_equal(PDI_PARTITION(flags), part_flag);
	assert_int_equal(amc_ctrl_ctxt->pdi_size, image_size);
	assert_true(pos + data_size <= image_size);

	/*
	 * The power may fail now: the card must not boot while something is missing.
	 * Before the first command, the old image is still complete.
	 */
	assert_int_equal(boots(), !live && (n_commands == 0));
	/* The AMC is done after the last chunk */
	assert_int_equal(n_last, 0);

	if (n_commands++ == fail_at)
		return -EIO;

	/*
	 * The eMMC is not erased first, so a power cut during the last command
	 * must find no old data behind the boot tag.
	 */
	if (!live && n_commands > 1 && PDI_CHUNK_IS_LAST(flags) && (pos == 0) &&
		(boot_device == AMI_AMC_BOOT_DEVICE_SECONDARY))
		assert_memory_equal(&flash[0x80014 + 4], &image[0x80014 + 4], image_size - 0x80014 - 4);

	memcpy(&flash[pos], data_buf, data_size);
	n_last += PDI_CHUNK_IS_LAST(flags);
	return 0;
}

void eventfd_signal(struct eventfd_ctx *ctx)
{
	ctx->count++;
}

int update_sdr(struct pf_dev_struct *pf_dev, enum gcq_sdr_repo_type repo_type)
{
	n_sdr_updates++;
	return 0;
}

int read_fpt_partition(struct pf_dev_struct *pf_dev, uint32_t boot_device,
	uint32_t partition_id, struct fpt_partition *partition)
{
	return -EIO;
}

static int download(const struct ami_base *base, uint32_t partition, int fail, int *events)
{
	struct amc_control_ctxt ctxt = { .base = base };
	struct pf_dev_struct pf_dev = { .amc_ctrl_ctxt = &ctxt };
	struct eventfd_ctx efd = { 0 };
	uint8_t md5[MD5_SIZE] = { 0 };
	int ret = 0;

	memset(flash, 0xFF, sizeof(flash));
	memcpy(&flash[old_pos + 0x10], pdi_header, sizeof(pdi_header));
	fail_at = fail;
	n_commands = 0;
	n_last = 0;
	n_sdr_updates = 0;

	if (partition == FPT_UPDATE_MAGIC)
		ret = update_fpt(&pf_dev, buffer, image_size, boot_device, md5, image_size, &efd);
	else
		ret = download_pdi(&ctxt, buffer, image_size, boot_device, partition, md5, image_size, &efd);

	/* The caller gets the image back as it was */
	assert_memory_equal(buffer, image, image_size);
	*events = efd.count;
	return ret;
}

/* Download an image over another one, and let each command fail once. */
static void check_download_over(uint32_t old, const struct ami_base *base, uint32_t partition,
	uint8_t flag, uint32_t pos, uint32_t size, int chunks, int commands)
{
	int events = 0;
	size_t i;

	for (i = 0; i < size; i++)
		image[i] = i % 251;
	memcpy(&image[pos + 0x10], pdi_header, sizeof(pdi_header));
	memcpy(buffer, image, size);
	image_size = size;
	part_flag = flag;
	old_pos = old;

	for (int fail = 0; fail < commands; fail++) {
		assert_int_equal(download(base, partition, fail, &events), -EIO);
		assert_int_equal(n_commands, fail + 1);
		assert_int_equal(boots(), !live && (fail == 0));
		assert_int_equal(n_sdr_updates, 0);
	}

	assert_int_equal(download(base, partition, -1, &events), 0);
	assert_int_equal(n_commands, commands);
	assert_int_equal(n_last, 1);
	assert_int_equal(events, chunks);
	assert_int_equal(n_sdr_updates, (partition == FPT_UPDATE_MAGIC) ? 1 : 0);
	assert_memory_equal(flash, image, size);
}

/* The old image can be for either base design, with an FPT or without. */
static void check_download(const struct ami_base *base, uint32_t partition, uint8_t flag,
	uint32_t pos, uint32_t size, int chunks, int commands)
{
	const uint32_t old[] = { 0, 0x8000, 0x80000 };

	for (boot_device = 0; boot_device < AMI_AMC_BOOT_DEVICE_MAX; boot_device++) {
		for (size_t i = 0; i < ARRAY_SIZE(old); i++)
			check_download_over(old[i], base, partition, flag, pos, size, chunks, commands);
	}
}

static void test_download_aved(void **state)
{
	const struct ami_base *base = ami_base_detect(256 * MIB);

	/* The chunk with the boot tag is written twice, and the second time as last */
	check_download(base, 3, 3, 0, 3 * MIB + 5, 4, 5);
	check_download(base, 3, 3, 0, 2 * MIB, 2, 3);
	/* With an FPT, for this base design and for the other one */
	check_download(base, FPT_UPDATE_MAGIC, FPT_UPDATE_FLAG, 0x8000, 3 * MIB + 5, 4, 5);
	check_download(base, FPT_UPDATE_MAGIC, FPT_UPDATE_FLAG, 0x80000, 1 * MIB + 4, 2, 3);
	/* The boot tag is in the last chunk anyway */
	check_download(base, FPT_UPDATE_MAGIC, FPT_UPDATE_FLAG, 0x80000, 580 * KIB, 1, 1);
	check_download(base, 3, 3, 0, 100, 1, 1);
}

static void test_download_amr(void **state)
{
	const struct ami_base *base = ami_base_detect(8 * MIB);

	check_download(base, 3, 3, 0, 13 * MIB + 5, 3, 4);
	check_download(base, FPT_UPDATE_MAGIC, FPT_UPDATE_FLAG, 0x8000, 13 * MIB + 5, 3, 4);
	check_download(base, FPT_UPDATE_MAGIC, FPT_UPDATE_FLAG, 0x80000, 12 * MIB, 2, 3);
	check_download(base, 3, 3, 0, 6 * MIB, 1, 1);

	/* Not written to flash, so there is nothing to protect */
	live = true;
	check_download(base, PDI_PROGRAM_MAGIC, PDI_PROGRAM_FLAG, 0, 13 * MIB, 3, 3);
	check_download(base, PDI_APU_PROGRAM_MAGIC, PDI_APU_PROGRAM_FLAG, 0, 13 * MIB, 3, 3);
	check_download(base, PDI_RPU_PROGRAM_MAGIC, PDI_RPU_PROGRAM_FLAG, 0, 13 * MIB, 3, 3);
	live = false;
}

/*****************************************************************************/
/* VSEC table                                                                */
/*****************************************************************************/

#define TABLE_POS	(0x1000000)
#define ROM_POS		(0x1001000)

static uint32_t bar0[256 * MIB / sizeof(uint32_t)];
static uint32_t config[0x1000 / sizeof(uint32_t)];
static uint16_t vsec_pos[2];  /* 0: not there */
static int requested;         /* BAR in use or -1 */
static bool mapped;

uint16_t pci_find_next_ext_capability(struct pci_dev *dev, uint16_t pos, int cap)
{
	assert_int_equal(cap, PCI_EXT_CAP_ID_VNDR);
	for (size_t i = 0; i < ARRAY_SIZE(vsec_pos); i++) {
		if (vsec_pos[i] > pos)
			return vsec_pos[i];
	}
	return 0;
}

int pci_read_config_dword(struct pci_dev *dev, int pos, uint32_t *val)
{
	*val = config[pos / sizeof(uint32_t)];
	return 0;
}

uint64_t pci_resource_len(struct pci_dev *dev, int bar)
{
	assert_in_range(bar, 0, NUM_PCIE_BAR - 1);
	return (bar == 0) ? sizeof(bar0) : 0;
}

int pci_request_region(struct pci_dev *dev, int bar, const char *name)
{
	assert_int_equal(requested, -1);
	requested = bar;
	return 0;
}

void pci_release_region(struct pci_dev *dev, int bar)
{
	assert_false(mapped);
	assert_int_equal(requested, bar);
	requested = -1;
}

void *pci_iomap_range(struct pci_dev *dev, int bar, unsigned long offset, unsigned long len)
{
	assert_int_equal(bar, 0);
	assert_int_equal(requested, bar);
	assert_true((len <= sizeof(bar0)) && (offset <= sizeof(bar0) - len));
	mapped = true;
	return &bar0[offset / sizeof(uint32_t)];
}

void pci_iounmap(struct pci_dev *dev, void *addr)
{
	mapped = false;
}

uint32_t ioread32(const void *addr)
{
	assert_true(mapped);
	return *(const uint32_t *)addr;
}

void msleep(unsigned int msecs)
{
}

void print_endpoint_info(struct pci_dev *dev, endpoint_info_struct endpoint_info)
{
}

/* A card with the table of the AVED V80 design */
static int setup_card(void **state)
{
	const uint32_t table[] = {
		0, 0x10 + 5 * 8, 8, 0,   /* header: length, entry size */
		0x10000050, 0x00000100,  /* UUID ROM at 0x1001000 */
		0x00000051, 0x00000200,  /* a type which the driver does not know */
		0x00000054, 0x00000101,  /* queue at 0x1010000 */
		0x00000055, 0x00000800,  /* shared memory at 0x8000000 */
		0x000000FF, 0x00000000,  /* end */
	};
	const uint32_t uuid[] = { 0x03020100, 0x07060504, 0x0B0A0908, 0x0F0E0D0C };

	memcpy(&bar0[TABLE_POS / 4], table, sizeof(table));
	memcpy(&bar0[ROM_POS / 4], uuid, sizeof(uuid));
	memset(config, 0, sizeof(config));
	vsec_pos[0] = 0x400;
	vsec_pos[1] = 0x600;
	/* the first one is not the table: outside of the BAR */
	config[0x408 / 4] = 0xFFFFFFF0;
	config[0x604 / 4] = 0x0100 << 20;
	config[0x608 / 4] = TABLE_POS;
	config[0x60C / 4] = 0;
	requested = -1;
	mapped = false;
	return 0;
}

static int read_card(endpoints_struct **ep)
{
	struct pci_dev dev = { 0 };
	int ret = 0;

	*ep = (endpoints_struct *)&dev;
	ret = read_vsec(&dev, ami_base_detect(sizeof(bar0)), ep);

	/* Everything is released again, and there is only a result if it worked */
	assert_int_equal(requested, -1);
	assert_false(mapped);
	assert_int_equal(*ep != NULL, ret == 0);
	return ret;
}

/* Change one word, read the card and restore the word. */
static void check_card(uint32_t *word, uint32_t value, int expected)
{
	uint32_t old = *word;
	endpoints_struct *ep = NULL;

	*word = value;
	assert_int_equal(read_card(&ep), expected);
	*word = old;
	free(ep);
}

static void test_vsec(void **state)
{
	endpoints_struct *ep = NULL;

	assert_int_equal(read_card(&ep), 0);
	assert_true(ep->gcq.found && ep->gcq_payload.found && ep->uuid_rom.found);
	assert_int_equal(ep->gcq.bar_num, 0);
	assert_int_equal(ep->gcq.start_addr, 0x1010000);
	assert_int_equal(ep->gcq.end_addr, 0x1010FFF);
	assert_int_equal(ep->gcq_payload.bar_num, 0);
	assert_int_equal(ep->gcq_payload.start_addr, 0x8000000);
	assert_int_equal(ep->gcq_payload.end_addr, 0xFFFFFFF);
	assert_int_equal(ep->uuid_rom.start_addr, ROM_POS);
	assert_string_equal(ep->logic_uuid_str, "0f0e0d0c0b0a09080706050403020100");
	release_vsec_mem(&ep);
	assert_null(ep);
}

static void test_vsec_table_position(void **state)
{
	/* The high address only counts if the VSEC is long enough to have one */
	config[0x60C / 4] = 1;
	check_card(&config[0x604 / 4], 0x00C << 20, 0);
	check_card(&config[0x604 / 4], 0x010 << 20, -EINVAL);
	config[0x60C / 4] = 0;
	check_card(&config[0x604 / 4], 0x010 << 20, 0);

	/* Up to the last page of the BAR, and only in a BAR which exists */
	check_card(&config[0x608 / 4], sizeof(bar0) - 0x1000 + 0x10, -EINVAL);
	check_card(&config[0x608 / 4], TABLE_POS | 2, -EINVAL);
	check_card(&config[0x608 / 4], TABLE_POS | 4, -EINVAL);
	check_card(&config[0x608 / 4], TABLE_POS | 7, -EINVAL);

	vsec_pos[0] = vsec_pos[1] = 0;
	check_card(&config[0], 0, -ENODEV);
}

static void test_vsec_table_header(void **state)
{
	uint32_t *len = &bar0[TABLE_POS / 4 + 1];
	uint32_t *entry_size = &bar0[TABLE_POS / 4 + 2];
	const uint32_t bad_len[] = { 0, 0x0F, 0x10 + 4, 0x10 + 5 * 8 + 1, 0x1008, 0xFFFFFFFF };
	const uint32_t bad_entry_size[] = { 0, 4, 7, 10, 0x84, 0xFF, 0xFFFFFFFF };

	for (size_t i = 0; i < ARRAY_SIZE(bad_len); i++)
		check_card(len, bad_len[i], -EINVAL);

	for (size_t i = 0; i < ARRAY_SIZE(bad_entry_size); i++)
		check_card(entry_size, bad_entry_size[i], -EINVAL);

	/* One entry of the largest size, and one which is too large */
	*len = 0x10 + 0x80;
	check_card(entry_size, 0x80, -ENODEV);
	*len = 0x10 + 0x84;
	check_card(entry_size, 0x84, -EINVAL);
	*len = 0x10 + 5 * 8;

	/* The largest table; what is behind the end marker does not count */
	bar0[TABLE_POS / 4 + 14] = 0x0000E054;
	check_card(len, 0x1000, 0);
	/* Only the low byte is the entry size */
	check_card(entry_size, 0xABCDEF08, 0);

	/* The table ends before the shared memory */
	check_card(len, 0x10 + 3 * 8, -ENODEV);
	check_card(len, 0x10, -ENODEV);
}

static void test_vsec_endpoints(void **state)
{
	uint32_t *rom = &bar0[TABLE_POS / 4 + 4];
	uint32_t *gcq = &bar0[TABLE_POS / 4 + 8];
	uint32_t *payload = &bar0[TABLE_POS / 4 + 10];
	uint32_t *const all[] = { rom, gcq, payload };

	for (size_t i = 0; i < ARRAY_SIZE(all); i++) {
		/* Missing, far away, or in a BAR which does not exist */
		check_card(all[i], 0x00000051, -ENODEV);
		check_card(all[i], 0x000000FF, -ENODEV);
		check_card(all[i] + 1, 0xFFFFFFFF, -EINVAL);
		check_card(all[i], all[i][0] | (2 << 13), -EINVAL);
		check_card(all[i], all[i][0] | (7 << 13), -EINVAL);
	}

	/* The last position which fits, and one behind it */
	check_card(gcq, 0xF0000054, 0);
	gcq[1] = 0x00000FFF;
	check_card(gcq, 0xF0000054, 0);
	check_card(gcq, 0xF0010054, -EINVAL);
	gcq[1] = 0x00000101;
	check_card(payload, 0x00010055, -EINVAL);
}

int main(void)
{
	const struct CMUnitTest tests[] = {
		cmocka_unit_test(test_download_aved),
		cmocka_unit_test(test_download_amr),
		cmocka_unit_test_setup(test_vsec, setup_card),
		cmocka_unit_test_setup(test_vsec_table_position, setup_card),
		cmocka_unit_test_setup(test_vsec_table_header, setup_card),
		cmocka_unit_test_setup(test_vsec_endpoints, setup_card),
	};

	return cmocka_run_group_tests(tests, NULL, NULL);
}
