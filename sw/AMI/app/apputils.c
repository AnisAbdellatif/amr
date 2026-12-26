// SPDX-License-Identifier: GPL-2.0-only
#define _GNU_SOURCE	/* memfd_create() */
/*
 * apputils.c - Utility functions for the AMI command line
 *
 * Copyright (c) 2023-2026 Advanced Micro Devices, Inc. All rights reserved.
 */

/* Standard includes */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdbool.h>
#include <libgen.h>
#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <time.h>
#include <unistd.h>
#include <poll.h>  /* Linux only */
#include <sys/mman.h>

/* App includes */
#include "json.h"
#include "apputils.h"

/* API includes */
#include "ami_program.h"

/*****************************************************************************/
/* Defines                                                                   */
/*****************************************************************************/

#define HEX_DATA_FIRST_BUFFER	(100)
#define USER_PROMPT_TIMEOUT_MS	(300000) /* 5 minutes */

/*
 * The PDI version file is used to read PDI metadata and must be in
 * the same directory as the PDI image itself. This is used to check PDI UUID.
 */
#define PDI_VERSION_FILE	"version.json"

#define APP_DEV_COMPAT_STR	"COMPAT"

/* The estimate for a partition copy: chunk size and duration per chunk */
#define COPY_CHUNK_SIZE_AMR	(PDI_CHUNK_SIZE * PDI_CHUNK_MULTIPLIER)
#define COPY_CHUNK_DUR_MS_AMR	(10396)
#define COPY_CHUNK_SIZE_AVED	(32 * 1024)
#define COPY_CHUNK_DUR_MS_AVED	(800)
#define SECOND_IN_MS		(1000)

/*****************************************************************************/
/* Local function definitions                                                */
/*****************************************************************************/

#define SMAP_BUS_WIDTH		4

#define ROM_BH_RESERVED		15
#define PLM_BH_RESERVED		24
#define SHA3_PAD_SIZE		19
#define MAX_REG_INIT		512

#define BLK_GRY_KEY_LENGTH	8
#define IV_LENGTH			3
#define PUF_DATA_LENGTH		1544
#define MAX_IHT_RESERVED	8

/* Version Updates :
   v1 : Initial versal support
   v2 : IHT,PHT sizes doubled
   v3 : Partition secure chunk size changed to 32k from 64k
   v4 : AAD support added for IHT
      : Hash placemnet updated during chunking
        Hash is included into the 32k secure chunk */
#define VERSION_v1_00	0x01030000
#define VERSION_v2_00	0x00020000
#define VERSION_v3_00	0x00030000
#define VERSION_v4_00	0x00040000

typedef struct
{
	uint32_t smapWords[SMAP_BUS_WIDTH];          /* (0x00) */
} PdiSmapWidthTable;

typedef struct
{
	uint32_t smapWords[SMAP_BUS_WIDTH];          /* (0x00)  */
	uint32_t widthDetectionWord;                 /* (0x10)  */
	uint32_t identificationWord;                 /* (0x14)  */
	uint32_t encryptionKeySource;                /* (0x18)  */
	uint32_t sourceOffset;                       /* (0x1C)  */
	uint32_t pmcCdoLoadAddress;                  /* (0x20)  */
	uint32_t pmcCdoLength;                       /* (0x24)  */
	uint32_t totalPmcCdoLength;                  /* (0x28)  */
	uint32_t plmLength;                          /* (0x2C)  */
	uint32_t totalPlmLength;                     /* (0x30)  */
	uint32_t bhAttributes;                       /* (0x34)  */
	uint32_t greyOrBlackKey[BLK_GRY_KEY_LENGTH]; /* (0x38)  */
	uint32_t greyOrBlackIV[IV_LENGTH];           /* (0x58)  */
	uint32_t plmSecureHdrIv[IV_LENGTH];          /* (0x64)  */
	uint32_t shutterValue;                       /* (0x70)  */
	uint32_t pmcCdoSecureHdrIv[IV_LENGTH];       /* (0x74)  */
	uint32_t pufRoSwapConfigVal;                 /* (0x80)  */
	uint32_t revokeId;                           /* (0x84)  */
	uint32_t romReserved[ROM_BH_RESERVED];       /* (0x88)  */
	uint32_t imageHeaderByteOffset;              /* (0xC4)  */
	uint32_t plmReserved[PLM_BH_RESERVED];       /* (0xC8)  */
	uint32_t reginit[MAX_REG_INIT];       	     /* (0x128) */
	uint32_t puf[PUF_DATA_LENGTH / 4];           /* (0x928) */
	uint32_t headerChecksum;                     /* (0xF30) */
	uint32_t sha3Padding[SHA3_PAD_SIZE];  	     /* (0xF34) */
} PdiBootHeader;

typedef struct
{
	uint32_t version;                            /* 0x0  */
	uint32_t imageTotalCount;                    /* 0x4  */
	uint32_t firstImageHeaderWordOffset;         /* 0x8  */
	uint32_t partitionTotalCount;                /* 0xc  */
	uint32_t firstPartitionHeaderWordOffset;     /* 0x10 */
	uint32_t secondaryBootDeviceAddress;         /* 0x14 */
	uint32_t idCode;                             /* 0x18 */
	uint32_t imageHeaderTableAttributes;         /* 0x1c */
	uint32_t pdiId;                              /* 0x20 */
	uint32_t parentId;                           /* 0x24 */
	uint32_t identificationString;               /* 0x28 */
	uint32_t headerSizes;                        /* 0x2C */
	uint32_t totalMetaHdrLength;                 /* 0x30 */
	uint32_t metaHdrSecureHdrIv[IV_LENGTH];      /* 0x34 */
	uint32_t metaHdrKeySource;                   /* 0x40 */
	uint32_t extendedIdCode;                     /* 0x44 */
	uint32_t headerAuthCertificateWordOffset;    /* 0x48 */
	uint32_t metaHdrGreyOrBlackIV[IV_LENGTH];    /* 0x4C */
	uint32_t optionalDataSize;                   /* 0x58 */
	uint32_t reserved[MAX_IHT_RESERVED];         /* 0x5C - 0x78 */
	uint32_t ihtChecksum;                        /* 0x7C */
} PdiImageHeaderTable;

typedef struct
{
	uint32_t partitionHeaderWordOffset;         /* 0x00 */
	uint32_t dataSectionCount;                  /* 0x04 */
	uint32_t metaHdrRevokeId;                   /* 0x08 */
	uint32_t imageAttributes;                   /* 0x0C */
	char     imageName[16];                     /* 0x10 */
	uint32_t imageId;                           /* 0x20 */
	uint32_t uniqueId;                          /* 0x24 */
	uint32_t parentUniqueId;                    /* 0x28 */
	uint32_t functionId;                        /* 0x2C */
	uint32_t memcpyAddressLo;                   /* 0x30 */
	uint32_t memcpyAddressHi;                   /* 0x34 */
	uint16_t pcrNumber;                         /* 0x38 */
	uint16_t pcrMeasurementIndex;               /* 0x3A */
	uint32_t ihChecksum;                        /* 0x3C */
} PdiImageHeader;

/**
 * find_parent_uuid() - Utility function to get parent UUID
 * @pdi: PDI file name.
 * @uuid: Array to store found parent uuid string.
 *
 * Return: EXIT_SUCCESS or EXIT_FAILURE
 */
int find_parent_uuid(const char pdi[PATH_MAX], char uuid[AMI_LOGIC_UUID_SIZE])
{
	int ret = EXIT_FAILURE;
	uint64_t offset = 0;
	uint32_t smap_header_found = 0;
	PdiBootHeader* boot_hdr = NULL;
	PdiImageHeaderTable* img_hdr_table = NULL;
	PdiImageHeader* img_hdr = NULL;
	FILE *fp;

	fp = fopen(pdi, "rb");

	if (fp == NULL)
	{
		printf("Cannot read file %s", pdi);
		return EXIT_FAILURE;
	}

	boot_hdr = (PdiBootHeader*)calloc(1, sizeof(PdiBootHeader));
	if (!boot_hdr) {
		ret = EXIT_FAILURE;
		goto exit;
	}

	/* Boot Header Table Extraction (a small PDI can end before the padding does) */
	if (fread(boot_hdr, 1, sizeof(PdiBootHeader), fp) == 0)
	{
		printf("Cannot read file %s", pdi);
		ret = EXIT_FAILURE;
		goto exit;
	}

	if ((boot_hdr->smapWords[0] == 0xDD000000) ||
		(boot_hdr->smapWords[0] == 0x00DD0000) ||
		(boot_hdr->smapWords[0] == 0x000000DD))
	{
		smap_header_found = 1;
	}

	if (boot_hdr->widthDetectionWord != 0xAA995566)
	{
		offset = smap_header_found ? sizeof(PdiSmapWidthTable) : 0;
		free(boot_hdr);
		boot_hdr = NULL;
	}
	else
	{
		offset = boot_hdr->imageHeaderByteOffset;
	}

	/* Image Header Table Extraction */
	if ((fseek(fp, offset, SEEK_SET)) == 0)
	{
		img_hdr_table = (PdiImageHeaderTable*)malloc(sizeof(PdiImageHeaderTable));
		if (!img_hdr_table) {
			ret = EXIT_FAILURE;
			goto exit;
		}

		if (fread(img_hdr_table, 1, sizeof(PdiImageHeaderTable), fp) !=
			sizeof(PdiImageHeaderTable))
		{
			printf("Error parsing %s Image Header Table", pdi);
			ret = EXIT_FAILURE;
			goto exit;
		}

		if ((img_hdr_table->version != VERSION_v1_00) &&
			(img_hdr_table->version != VERSION_v2_00) &&
			(img_hdr_table->version != VERSION_v3_00) &&
			(img_hdr_table->version != VERSION_v4_00))
		{
			printf("%s file image Header Table invalid version (0x%.8x)",
				pdi, img_hdr_table->version);
			ret = EXIT_FAILURE;
			goto exit;
		}


		if (!((img_hdr_table->partitionTotalCount > 0) &&
			(img_hdr_table->partitionTotalCount < 0xFF)))
		{
			printf("Invalid partititon count");
			ret = EXIT_FAILURE;
			goto exit;
		}
	}
	else
	{
		printf("Error parsing %s Image Header Table", pdi);
		ret = EXIT_FAILURE;
		goto exit;
	}

	/* Image Header Extraction */
	if (img_hdr_table->metaHdrKeySource == 0)
	{
		offset = (uint64_t)img_hdr_table->firstImageHeaderWordOffset * 4;
		img_hdr = (PdiImageHeader*)malloc(sizeof(PdiImageHeader));
		if (!img_hdr) {
			ret = EXIT_FAILURE;
			goto exit;
		}
		if ((fseek(fp, offset, SEEK_SET)) == 0)
		{
			ret = fread(img_hdr, 1, sizeof(PdiImageHeader), fp);
			if (ret != sizeof(PdiImageHeader))
			{
				printf("Error parsing %s Image Headers\n", pdi);
				ret = EXIT_FAILURE;
				goto exit;
			}
		}
		else
		{
			printf("Error parsing %s Image Headers\n", pdi);
			ret = EXIT_FAILURE;
			goto exit;
		}
	}
	else
	{
		printf("Cannot read %s Image Header (encrypted meta header)\n", pdi);
		ret = EXIT_FAILURE;
		goto exit;
	}

	snprintf(uuid, AMI_LOGIC_UUID_SIZE, "%0*x",
		(AMI_LOGIC_UUID_SIZE - 1), img_hdr->parentUniqueId);

	ret = EXIT_SUCCESS;

exit:
	if (img_hdr != NULL)
		free(img_hdr);

	if (img_hdr_table != NULL)
		free(img_hdr_table);

	if (boot_hdr != NULL)
		free(boot_hdr);

	fclose(fp);

	return ret;
}

/**
 * parse_logic_uuid() - Utility function to parse logic UUID JSON.
 * @json: Raw JSON string.
 * @uuid: Pointer to store parsed uuid string.
 *
 * The expected JSON format is `{"design": {"logic_uuid": "..."}}`.
 * For best results, the logic UUID should be lowercase.
 *
 * Return: EXIT_SUCCESS or EXIT_FAILURE
 */
static int parse_logic_uuid(const char *json, char *uuid)
{
	int ret = EXIT_FAILURE;

	/* Parsed JSON nodes. */
	JsonNode *parent = NULL;
	JsonNode *partition_meta = NULL;
	JsonNode *uuid_meta = NULL;

	if (!json || !uuid)
		return EXIT_FAILURE;

	parent = json_decode(json);

	if (parent) {
		partition_meta = json_find_member(parent, "design");

		if (partition_meta) {
			uuid_meta = json_find_member(partition_meta, "logic_uuid");

			/* `string_` is only valid for strings */
			if (uuid_meta && (uuid_meta->tag == JSON_STRING) &&
					(strlen(uuid_meta->string_) < AMI_LOGIC_UUID_SIZE)) {
				strcpy(uuid, uuid_meta->string_);
				ret = EXIT_SUCCESS;
			}
		}

		json_delete(parent);
	}

	return ret;
}

/**
 * str_to_u64() - Convert a whole string to an unsigned number.
 * @str: String to convert.
 * @base: Base as understood by strtoull().
 * @min: Smallest accepted value.
 * @max: Largest accepted value.
 * @value: Variable to store the result, only written on success.
 *
 * Return: EXIT_SUCCESS or EXIT_FAILURE
 */
static int str_to_u64(const char *str, int base, uint64_t min, uint64_t max,
	uint64_t *value)
{
	char *end = NULL;
	unsigned long long parsed = 0;

	/* strtoull() alone would accept leading space and signs ("-1" wraps) */
	if (!isdigit((unsigned char)str[0]))
		return EXIT_FAILURE;

	errno = 0;
	parsed = strtoull(str, &end, base);

	if (errno || (*end != '\0') || (parsed < min) || (parsed > max))
		return EXIT_FAILURE;

	*value = parsed;
	return EXIT_SUCCESS;
}

/*****************************************************************************/
/* Public function declarations                                              */
/*****************************************************************************/

/*
 * Parse a numeric command line argument.
 */
int parse_number(const char *option, const char *str, int base, uint64_t min,
	uint64_t max, uint64_t *value)
{
	if (!option || !str || !value)
		return EXIT_FAILURE;

	if (str_to_u64(str, base, min, max, value) != EXIT_SUCCESS) {
		fprintf(stderr,
			"Error: invalid value '%s' for %s (expected a number from %"
			PRIu64 " to %" PRIu64 ")\r\n",
			str, option, min, max);
		return EXIT_FAILURE;
	}

	return EXIT_SUCCESS;
}

/*
 * Read hex data from a file.
 */
int read_hex_data(const char *fname, void **values, uint32_t *num_values,
	size_t value_size)
{
	int ret = EXIT_FAILURE;
	FILE *file = NULL;
	char *line = NULL;
	size_t len = 0;
	uint32_t *buf = NULL;

	uint32_t n_lines_done = 0;
	size_t n_lines_allocated = HEX_DATA_FIRST_BUFFER;

	if (!fname || !values || !num_values)
		return EXIT_FAILURE;

	buf = (uint32_t*)malloc(HEX_DATA_FIRST_BUFFER * sizeof(uint32_t));

	if (!buf)
		return EXIT_FAILURE;

	file = fopen(fname, "r");

	if (file) {
		while (getline(&line, &len, file) != -1) {
			if (n_lines_done == n_lines_allocated) {
				uint32_t *tmp = (uint32_t*)realloc(
					buf,
					2 * n_lines_allocated * sizeof(uint32_t)
				);

				if (!tmp)
					goto exit;

				buf = tmp;

				n_lines_allocated *= 2;
			}

			char *start = line;
			size_t end = 0;
			uint64_t value = 0;

			while (isspace((unsigned char)*start))
				start++;

			end = strlen(start);
			while (end && isspace((unsigned char)start[end - 1]))
				start[--end] = '\0';

			if (str_to_u64(start, 0, 0,
					(value_size < sizeof(uint32_t)) ?
					((1ULL << (8 * value_size)) - 1) : UINT32_MAX,
					&value) != EXIT_SUCCESS) {
				fprintf(stderr, "Error: invalid value '%s' on line %u of %s\r\n",
					start, n_lines_done + 1, fname);
				goto exit;
			}

			buf[n_lines_done++] = (uint32_t)value;
		}

		/* Allocate output buffer and populate values */
		switch (value_size) {
			case sizeof(uint8_t):
			{
				uint32_t i = 0;
				uint8_t *v = (uint8_t*)malloc(n_lines_done * value_size);
				if (!v)
					goto exit;

				for (i = 0; i < n_lines_done; i++) {
					v[i] = (uint8_t)buf[i];
				}
				*((uint8_t**)values) = v;
			}
			break;

			case sizeof(uint16_t):
			{
				uint32_t i = 0;
				uint16_t *v = (uint16_t*)malloc(n_lines_done * value_size);
				if (!v)
					goto exit;

				for (i = 0; i < n_lines_done; i++) {
					v[i] = (uint16_t)buf[i];
				}
				*((uint16_t**)values) = v;
			}
			break;

			case sizeof(uint32_t):
			{
				uint32_t i = 0;
				uint32_t *v = (uint32_t*)malloc(n_lines_done * value_size);
				if (!v)
					goto exit;

				for (i = 0; i < n_lines_done; i++) {
					v[i] = (uint32_t)buf[i];
				}
				*((uint32_t**)values) = v;
			}
			break;

			default:
				goto exit;
		}

		*num_values = n_lines_done;
		ret = EXIT_SUCCESS;
	}

exit:
	if (file)
		fclose(file);

	if (line)
		free(line);

	if (buf)
		free(buf);

	return ret;
}

/*
 * Write hex data to a file.
 */
int write_hex_data(const char *fname, void *values, uint32_t num_values,
	size_t value_size, bool append)
{
	int ret = EXIT_FAILURE;
	FILE *file = NULL;

	if (!fname || !values)
		return EXIT_FAILURE;

	file = fopen(fname, append ? "a" : "w");

	if (file) {
		uint32_t i = 0;
		for (i = 0; i < num_values; i++) {
			switch (value_size) {
				case sizeof(uint8_t):
					fprintf(file, "0x%02x\r\n", ((uint8_t*)values)[i]);
					break;

				case sizeof(uint16_t):
					fprintf(file, "0x%04x\r\n", ((uint16_t*)values)[i]);
					break;

				case sizeof(uint32_t):
					fprintf(file, "0x%08x\r\n", ((uint32_t*)values)[i]);
					break;

				default:
					goto exit;
			}
		}

		if (!ferror(file))
			ret = EXIT_SUCCESS;
	}

exit:
	/* this writes the rest, so it can fail too */
	if (file && (fclose(file) != 0))
		ret = EXIT_FAILURE;

	return ret;
}

/*
 * Read a file into a buffer.
 */
int read_file(const char *fname, uint8_t **buf, uint32_t *size)
{
	FILE *fp = NULL;
	long offset = 0;
	size_t len = 0;
	int ret = EXIT_FAILURE;
	uint8_t *buffer = NULL;

	if (!fname || !buf || !size)
		return EXIT_FAILURE;

	fp = fopen(fname, "rb");

	if (fp == NULL)
		return EXIT_FAILURE;

	/* Go to end of file. */
	if (fseek(fp, 0L, SEEK_END) != AMI_LINUX_STATUS_OK)
		goto close;

	offset = ftell(fp);
	if ((offset < 0) || ((uint64_t)offset > UINT32_MAX))
		goto close;

	buffer = (uint8_t*)malloc(sizeof(uint8_t) * (offset + 1));

	if (!buffer)
		goto close;

	/* Go back to the start of the file. */
	if (fseek(fp, 0L, SEEK_SET) != AMI_LINUX_STATUS_OK)
		goto del_buf;

	len = fread(buffer, sizeof(uint8_t), offset, fp);
	if (ferror(fp) == AMI_LINUX_STATUS_OK) {
		buffer[len] = '\0';  /* text files are parsed as strings */
		*size = (uint32_t)len;
		*buf = buffer;
		ret = EXIT_SUCCESS;
	} else {
		free(buffer);
	}
	fclose(fp);
	return ret;

del_buf:
	free(buffer);

close:
	fclose(fp);
	return ret;
}

/*
 * Copy a file into memory so that later changes to it have no effect.
 */
int snapshot_file(const char *fname, char path[PATH_MAX])
{
	uint8_t *data = NULL;
	uint32_t size = 0;
	uint32_t done = 0;
	int fd = -1;

	if (!fname || !path || (read_file(fname, &data, &size) != EXIT_SUCCESS))
		return -1;

	fd = memfd_create("ami_snapshot", MFD_CLOEXEC);

	while ((fd >= 0) && (done < size)) {
		ssize_t n = write(fd, &data[done], size - done);

		if (n <= 0) {
			close(fd);
			fd = -1;
		} else {
			done += n;
		}
	}

	if (fd >= 0)
		snprintf(path, PATH_MAX, "/proc/self/fd/%d", fd);

	free(data);
	return fd;
}

/*
 * Format a manufacturing timestamp.
 */
int format_mfg_date(long mins, char *str, size_t len)
{
	/* The EEPROM counts minutes from 00:00 UTC, 1 January 1996 */
	struct tm info = {
		.tm_year = 1996 - 1900,
		.tm_mon  = 0,
		.tm_mday = 1,
		.tm_min  = mins,
	};

	if (!str || (timegm(&info) == -1) || !strftime(str, len, "%c", &info))
		return EXIT_FAILURE;

	return EXIT_SUCCESS;
}

/*
 * Ask a user for confirmation.
 */
bool confirm_action(const char *prompt, char yes, int attempts)
{
	char response = 0;
	int num_attempts = 0;
	struct pollfd mypoll = { STDIN_FILENO, POLLIN | POLLPRI };

	do {
		fflush(stdin);
		printf("%s", prompt);
		fflush(stdout);

		/* Poll stdin before reading */
		if (poll(&mypoll, 1, USER_PROMPT_TIMEOUT_MS)) {
			if (scanf(" %c", &response) != 1)
				response = 0;
			fflush(stdin);
			num_attempts++;
		} else {
			printf("No input. Aborting...\r\n");
			break;
		}
	} while ((response != yes) &&
		(num_attempts < attempts) &&
		(response != 'n'));

	return response == yes;
}

/*
 * Find the logic UUID of a PDI image.
 */
int find_logic_uuid(const char pdi[PATH_MAX], char uuid[AMI_LOGIC_UUID_SIZE])
{
	int ret = EXIT_FAILURE;
	char *dir = NULL;
	char pdi_path[PATH_MAX] = { 0 };
	char path[PATH_MAX] = { 0 };
	uint8_t *data = NULL;
	uint32_t data_size = 0;

	if (!pdi || !uuid)
		return EXIT_FAILURE;

	strncpy(pdi_path, pdi, PATH_MAX);
	dir = dirname(pdi_path);

	snprintf(path, PATH_MAX, "%s/%s", dir, PDI_VERSION_FILE);

	if (access(path, F_OK) == 0) {
		if (read_file(path, &data, &data_size) == AMI_STATUS_OK) {
			ret = parse_logic_uuid((const char *)data, uuid);
			free(data);
		}
	}

	return ret;
}

/*
 * Identify whether a PDI file is a boot PDI or user/partial PDI.
 *
 * A boot PDI has a Versal boot header with widthDetectionWord == 0xAA995566
 * at offset 0x10. A user/partial PDI does not contain a boot header.
 */
PDI_IMAGE_TYPE find_pdi_image_type(const char *path)
{
	FILE *fp = NULL;
	uint32_t header[5];
	size_t words_read;

	if (!path)
		return PDI_IMAGE_TYPE_UNKNOWN;

	fp = fopen(path, "rb");
	if (!fp)
		return PDI_IMAGE_TYPE_UNKNOWN;

	words_read = fread(header, sizeof(uint32_t), 5, fp);
	fclose(fp);

	if (words_read < 5)
		return PDI_IMAGE_TYPE_UNKNOWN;

	if (header[4] == 0xAA995566)
		return PDI_IMAGE_TYPE_BOOT;

	return PDI_IMAGE_TYPE_USER;
}

/*
 * Parse output related options.
 */
int parse_output_options(struct app_option *options, enum app_out_format *fmt,
	bool *verbose, FILE **stream, bool *fmt_given, bool *output_given)
{
	bool o_given = false, f_given = false;
	struct app_option *opt = NULL;

	/* `options` are not required */
	if (!options)
		return EXIT_SUCCESS;

	/* `fmt_given`, `output_given`, and `verbose` are optional */
	if (!fmt || !stream)
		return EXIT_FAILURE;

	/* Check output format. */
	if (NULL != (opt = find_app_option('f', options))) {
		f_given = true;

		/* Default to table format. */
		if (strcmp(opt->arg, "table") == 0)
			*fmt = APP_OUT_FORMAT_TABLE;
		else if (strcmp(opt->arg, "json") == 0)
			*fmt = APP_OUT_FORMAT_JSON;
		else
			APP_WARN("invalid output format");
	}

	/* Check if user specified output file. */
	if (NULL != (opt = find_app_option('o', options))) {
		if (access(opt->arg, F_OK) == 0) {
			APP_ERROR("output file already exists");
			return EXIT_FAILURE;
		}

		o_given = true;
		*stream = fopen(opt->arg, "w");

		/* Defaults to stdout */
		if (!(*stream))
			APP_WARN("could not open output file");
	}

	/* The format is only for the output file. */
	if (f_given && !o_given)
		APP_WARN("format specified but no output given");

	/* Check if user requested verbose output */
	if (verbose)
		*verbose = (NULL != find_app_option('v', options));

	if (output_given)
		*output_given = o_given;

	if (fmt_given)
		*fmt_given = f_given;

	return EXIT_SUCCESS;
}

/*
 * Warn the user if a device is running in compatibility mode
 */
bool warn_compat_mode(ami_device *dev)
{
	char buf[AMI_DEV_STATE_SIZE] = { 0 };

	if (!dev)
		return false;

	if (ami_dev_get_state(dev, buf) == AMI_STATUS_ERROR) {
		APP_WARN("could not check device state - you may experience issues!\r\n");
	} else if (strcmp(buf, APP_DEV_COMPAT_STR) == 0) {
		APP_WARN("device is running in compatibility mode - you may experience issues!\r\n");
		return true;
	}

	return false;
}

/*
 * Check if a device is an AVED card.
 */
bool is_aved_card(ami_device *dev)
{
	const char *base = NULL;

	return (ami_dev_get_base(dev, &base) == AMI_STATUS_OK) &&
		(strcmp(base, "aved") == 0);
}

/*
 * Estimate how long it takes to copy a partition.
 */
uint32_t calc_copy_time(ami_device *dev, uint32_t part_size)
{
	bool aved = is_aved_card(dev);
	uint32_t chunk_size = aved ? COPY_CHUNK_SIZE_AVED : COPY_CHUNK_SIZE_AMR;
	uint32_t chunk_dur = aved ? COPY_CHUNK_DUR_MS_AVED : COPY_CHUNK_DUR_MS_AMR;
	uint32_t num_chunks = (part_size + (chunk_size - 1)) / chunk_size;

	return ((num_chunks * chunk_dur) / SECOND_IN_MS) + 1;
}
