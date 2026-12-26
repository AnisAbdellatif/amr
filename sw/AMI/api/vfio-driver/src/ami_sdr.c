/**
 * Copyright (C) 2026 Advanced Micro Devices, Inc. All rights reserved.
 * SPDX-License-Identifier: MIT
 *
 * SDR (Sensor Data Record) parsing implementation for userspace
 * Based on ami_sensor.c from kernel driver
 *
 * @file ami_sdr.c
 */

#include "ami_sdr.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const char *ami_sdr_repo_type_to_str(enum sdr_repo_type sdr)
{
    switch (sdr) {
        case SDR_TYPE_BDINFO:      return "board info";
        case SDR_TYPE_TEMP:        return "temperature";
        case SDR_TYPE_VOLTAGE:     return "voltage";
        case SDR_TYPE_CURRENT:     return "current";
        case SDR_TYPE_POWER:       return "power";
        case SDR_TYPE_TOTAL_POWER: return "total power";
        case SDR_TYPE_QSFP:        return "qsfp";
        case SDR_TYPE_FPT:         return "fpt";
        default:                   return "unknown";
    }
}

long ami_make_val(enum sdr_value_type type, uint8_t size, uint8_t *data)
{
    if ((type != SDR_VALUE_TYPE_BINARY) || !data)
        return 0;

    /* The value may be unaligned. The host is little endian, as is the card. */
    uint32_t val = 0;

    if ((size != 1) && (size != 2) && (size != 4))
        return 0;

    memcpy(&val, data, size);
    return (long)val;
}

/* Read position in an SDR reply; every length in the reply comes from the card. */
struct sdr_cursor {
    const uint8_t *buf;
    size_t len;
    size_t pos;
    bool overrun;
};

/* Copy at most cap of the next n bytes and move past all n of them. */
static void take_bytes(struct sdr_cursor *cur, void *dst, size_t cap, size_t n)
{
    if (cur->overrun || (n > cur->len - cur->pos)) {
        cur->overrun = true;
        return;
    }

    memcpy(dst, &cur->buf[cur->pos], (n < cap) ? n : cap);
    cur->pos += n;
}

static uint8_t take_u8(struct sdr_cursor *cur)
{
    uint8_t val = 0;

    take_bytes(cur, &val, sizeof(val), sizeof(val));
    return val;
}

/* A string field; dst keeps its terminating NUL. Returns the stored length. */
static uint8_t take_string(struct sdr_cursor *cur, uint8_t *dst, uint8_t len)
{
    take_bytes(cur, dst, SDR_VALUE_MAX_LEN - 1, len);
    return (len < SDR_VALUE_MAX_LEN) ? len : SDR_VALUE_MAX_LEN - 1;
}

static int parse_fpt(struct sdr_cursor *cur, struct fpt_header *hdr,
                     struct fpt_partition_entry **partitions)
{
    int i;

    hdr->version = take_u8(cur);
    hdr->header_size = take_u8(cur);
    hdr->entry_size = take_u8(cur);
    hdr->num_entries = take_u8(cur);

    if (hdr->num_entries == 0)
        return 0;

    *partitions = (struct fpt_partition_entry *)calloc(
        hdr->num_entries, sizeof(struct fpt_partition_entry));
    if (!*partitions)
        return -1;

    for (i = 0; i < hdr->num_entries; i++) {
        struct fpt_partition_entry *part = &(*partitions)[i];
        uint8_t reserved[2];

        /* Little endian: type(2) reserved(2) base(4) size(4) md5(16) pdi_size(4) flags(4) */
        take_bytes(cur, &part->type, sizeof(part->type), sizeof(part->type));
        take_bytes(cur, reserved, sizeof(reserved), sizeof(reserved));
        take_bytes(cur, &part->base_addr, sizeof(part->base_addr), sizeof(part->base_addr));
        take_bytes(cur, &part->size, sizeof(part->size), sizeof(part->size));
        take_bytes(cur, part->md5, sizeof(part->md5), sizeof(part->md5));
        take_bytes(cur, &part->pdi_size, sizeof(part->pdi_size), sizeof(part->pdi_size));
        take_bytes(cur, &part->flags, sizeof(part->flags), sizeof(part->flags));
    }

    return 0;
}

static void parse_record(struct sdr_cursor *cur, struct sdr_record *rec)
{
    uint8_t type_len;
    uint8_t wire_len;

    rec->id = take_u8(cur);

    type_len = take_u8(cur);
    rec->name_type = type_len >> SDR_TYPE_POS;
    rec->name_len = take_string(cur, rec->name, type_len & SDR_LENGTH_MASK);

    /* The limits have the length of the value and hold 4 bytes at most. */
    type_len = take_u8(cur);
    rec->value_type = type_len >> SDR_TYPE_POS;
    wire_len = type_len & SDR_LENGTH_MASK;
    rec->value_len = (wire_len < SDR_THRESHOLD_MAX_LEN) ? wire_len : SDR_THRESHOLD_MAX_LEN;
    take_bytes(cur, rec->value, rec->value_len, wire_len);

    type_len = take_u8(cur);
    rec->unit_type = type_len >> SDR_TYPE_POS;
    rec->unit_len = take_string(cur, rec->unit, type_len & SDR_LENGTH_MASK);

    rec->unit_mod = (char)take_u8(cur);
    rec->threshold_support = take_u8(cur);

    if (rec->threshold_support & THRESHOLD_LOWER_FATAL_MASK)
        take_bytes(cur, rec->lower_fatal_limit, SDR_THRESHOLD_MAX_LEN, wire_len);
    if (rec->threshold_support & THRESHOLD_LOWER_CRITICAL_MASK)
        take_bytes(cur, rec->lower_crit_limit, SDR_THRESHOLD_MAX_LEN, wire_len);
    if (rec->threshold_support & THRESHOLD_LOWER_WARNING_MASK)
        take_bytes(cur, rec->lower_warn_limit, SDR_THRESHOLD_MAX_LEN, wire_len);
    if (rec->threshold_support & THRESHOLD_UPPER_FATAL_MASK)
        take_bytes(cur, rec->upper_fatal_limit, SDR_THRESHOLD_MAX_LEN, wire_len);
    if (rec->threshold_support & THRESHOLD_UPPER_CRITICAL_MASK)
        take_bytes(cur, rec->upper_crit_limit, SDR_THRESHOLD_MAX_LEN, wire_len);
    if (rec->threshold_support & THRESHOLD_UPPER_WARNING_MASK)
        take_bytes(cur, rec->upper_warn_limit, SDR_THRESHOLD_MAX_LEN, wire_len);

    rec->sensor_status = take_u8(cur);

    if (rec->threshold_support & THRESHOLD_SENSOR_AVG_MASK)
        take_bytes(cur, rec->avg, SDR_THRESHOLD_MAX_LEN, wire_len);
    if (rec->threshold_support & THRESHOLD_SENSOR_MAX_MASK)
        take_bytes(cur, rec->max, SDR_THRESHOLD_MAX_LEN, wire_len);
}

int ami_parse_sdr(const uint8_t *sdr_buf, size_t len, struct sdr_repo *repo)
{
    struct sdr_cursor cur = { .buf = sdr_buf, .len = len };
    int i = 0;
    uint8_t eor[3] = { 0 };
    uint32_t eor_marker = 0;

    if (!sdr_buf || !repo)
        return -1;

    memset(repo, 0, sizeof(*repo));

    /* Parse SDR header (5 bytes) */
    repo->repo_type = take_u8(&cur);
    repo->repo_ver = take_u8(&cur);
    repo->num_records = take_u8(&cur);
    repo->size = take_u8(&cur);
    repo->size |= (uint16_t)(take_u8(&cur) << 8);

    if (cur.overrun || !repo->size)
        goto fail;

    /* Handle empty SDR (just header + EoR) */
    if (repo->num_records == 0) {
        return -2;  /* ENODATA */
    }

    /* ASDM repo types are 0xC0 and up, the AMI proxy uses 1 to 8 */
    switch (repo->repo_type) {
    case SDR_TYPE_BDINFO:
    case 0xC0: {
        struct field_info *fields;

        repo->bd_info = (struct bd_info_record *)calloc(1, sizeof(struct bd_info_record));
        if (!repo->bd_info)
            goto fail;

        /* Fixed field order, no IDs: type(1) + len(1) + data(len) */
        fields = (struct field_info *)repo->bd_info;
        for (i = 0; i < (int)(sizeof(*repo->bd_info) / sizeof(*fields)); i++) {
            fields[i].type = take_u8(&cur);
            fields[i].len = take_string(&cur, fields[i].bytes, take_u8(&cur));
        }
        break;
    }

    case SDR_TYPE_FPT:
    case 0xF0:
        if ((parse_fpt(&cur, &repo->fpt.hdr_primary, &repo->fpt.partitions_primary) != 0) ||
            (parse_fpt(&cur, &repo->fpt.hdr_secondary, &repo->fpt.partitions_secondary) != 0))
            goto fail;
        break;

    case SDR_TYPE_TEMP:
    case SDR_TYPE_VOLTAGE:
    case SDR_TYPE_CURRENT:
    case SDR_TYPE_POWER:
    case SDR_TYPE_TOTAL_POWER:
    case 0xC1:
    case 0xC2:
    case 0xC3:
    case 0xC4:
    case 0xC6:
        repo->records = (struct sdr_record *)calloc(repo->num_records, sizeof(struct sdr_record));
        if (!repo->records)
            goto fail;

        for (i = 0; i < repo->num_records; i++)
            parse_record(&cur, &repo->records[i]);

        /* End of repo: ASDM uses "END" (0x454E44), not "EOR" (0x454F52) */
        take_bytes(&cur, eor, sizeof(eor), sizeof(eor));
        eor_marker = ((uint32_t)eor[0] << 16) | ((uint32_t)eor[1] << 8) | eor[2];
        if (eor_marker != SDR_EOR && eor_marker != SDR_END)
            goto fail;
        break;

    default:
        goto fail;
    }

    if (cur.overrun)
        goto fail;

    return 0;

fail:
    ami_free_sdr_repo(repo);
    return -1;
}

void ami_free_sdr_repo(struct sdr_repo *repo)
{
    if (!repo)
        return;

    if ((repo->repo_type == SDR_TYPE_BDINFO || repo->repo_type == 0xC0) && repo->bd_info) {
        free(repo->bd_info);
        repo->bd_info = NULL;
    } else if ((repo->repo_type == SDR_TYPE_FPT || repo->repo_type == 0xF0)) {
        /* Free FPT partition arrays */
        if (repo->fpt.partitions_primary) {
            free(repo->fpt.partitions_primary);
            repo->fpt.partitions_primary = NULL;
        }
        if (repo->fpt.partitions_secondary) {
            free(repo->fpt.partitions_secondary);
            repo->fpt.partitions_secondary = NULL;
        }
    } else if (repo->records) {
        free(repo->records);
        repo->records = NULL;
    }

    memset(repo, 0, sizeof(*repo));
}

struct sdr_record *ami_find_sdr_record(struct sdr_repo *repo, uint8_t sensor_id)
{
    if (!repo || !repo->records)
        return NULL;

    for (int i = 0; i < repo->num_records; i++) {
        if (repo->records[i].id == sensor_id)
            return &repo->records[i];
    }

    return NULL;
}
