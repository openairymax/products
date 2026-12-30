// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file cupolas_entitlements_export.c
 * @brief Entitlements 导出（YAML/JSON）与路径/主机匹配域（自
 *        cupolas_entitlements.c 拆出，G24）。
 */

#include "platform.h"
#include "cupolas_entitlements_internal.h"

#include "cupolas_error.h"
#include "utils/cupolas_utils.h"

#include <stdio.h>

typedef struct {
    const char *agent_id;
    const char *version;
    unsigned long long not_before;
    unsigned long long not_after;
    unsigned int max_cpu;
    unsigned long long max_mem;
    unsigned long long max_disk;
    unsigned int max_proc;
    unsigned int max_threads;
    unsigned int max_files;
    unsigned int max_conns;
} ent_fields_t;

static void ent_fill(const cupolas_entitlements_t *e, ent_fields_t *f)
{
    f->agent_id = e->info.agent_id ? e->info.agent_id : "";
    f->version = e->info.version ? e->info.version : "";
    f->not_before = (unsigned long long)e->info.not_before;
    f->not_after = (unsigned long long)e->info.not_after;
    f->max_cpu = e->info.resources.max_cpu_percent;
    f->max_mem = (unsigned long long)e->info.resources.max_memory_bytes;
    f->max_disk = (unsigned long long)e->info.resources.max_disk_bytes;
    f->max_proc = e->info.resources.max_processes;
    f->max_threads = e->info.resources.max_threads;
    f->max_files = e->info.resources.max_open_files;
    f->max_conns = e->info.resources.max_network_connections;
}

static int ent_write(const ent_fields_t *f, char *out, size_t cap, int json)
{
    if (json)
        return snprintf(out, cap, "{\n  \"agent_id\": \"%s\",\n  \"version\": \"%s\",\n"
                        "  \"not_before\": %llu,\n  \"not_after\": %llu,\n"
                        "  \"resources\": {\n    \"max_cpu_percent\": %u,\n"
                        "    \"max_memory_bytes\": %llu,\n    \"max_disk_bytes\": %llu,\n"
                        "    \"max_processes\": %u,\n    \"max_threads\": %u,\n"
                        "    \"max_open_files\": %u,\n"
                        "    \"max_network_connections\": %u\n  }\n}\n",
                        f->agent_id, f->version, f->not_before, f->not_after, f->max_cpu,
                        f->max_mem, f->max_disk, f->max_proc, f->max_threads, f->max_files,
                        f->max_conns);

    return snprintf(out, cap, "agent_id: %s\nversion: %s\nnot_before: %llu\nnot_after: %llu\n"
                    "resources:\n  max_cpu_percent: %u\n  max_memory_bytes: %llu\n"
                    "  max_disk_bytes: %llu\n  max_processes: %u\n  max_threads: %u\n"
                    "  max_open_files: %u\n  max_network_connections: %u\n",
                    f->agent_id, f->version, f->not_before, f->not_after, f->max_cpu,
                    f->max_mem, f->max_disk, f->max_proc, f->max_threads, f->max_files,
                    f->max_conns);
}

static int ent_export(cupolas_entitlements_t *e, char *out, size_t *len, int json)
{
    if (!e || !out || !len)
        return CUPOLAS_ENT_INVALID;

    ent_fields_t f;
    ent_fill(e, &f);

    int written = ent_write(&f, out, *len, json);

    if (written < 0 || (size_t)written >= *len) {
        *len = (size_t)written + 1;
        return CUPOLAS_ENT_PARSE_ERROR;
    }

    *len = (size_t)written;
    return CUPOLAS_ENT_OK;
}

int cupolas_entitlements_export_yaml(cupolas_entitlements_t *entitlements, char *yaml_out,
                                     size_t *len)
{
    return ent_export(entitlements, yaml_out, len, 0);
}

int cupolas_entitlements_export_json(cupolas_entitlements_t *entitlements, char *json_out,
                                     size_t *len)
{
    return ent_export(entitlements, json_out, len, 1);
}

const char *cupolas_entitlements_result_string(cupolas_ent_result_t result)
{
    switch (result) {
    case CUPOLAS_ENT_OK:
        return "Success";
    case CUPOLAS_ENT_INVALID:
        return "Invalid parameter";
    case CUPOLAS_ENT_SIGNATURE_INVALID:
        return "Invalid signature";
    case CUPOLAS_ENT_EXPIRED:
        return "Expired";
    case CUPOLAS_ENT_DENIED:
        return "Permission denied";
    case CUPOLAS_ENT_NOT_FOUND:
        return "Not found";
    case CUPOLAS_ENT_PARSE_ERROR:
        return "Parse error";
    default:
        return "Unknown error";
    }
}

int cupolas_entitlements_match_path(const char *pattern, const char *path)
{
    if (!pattern || !path)
        return 0;

    while (*pattern && *path) {
        if (*pattern == '*') {
            pattern++;
            if (*pattern == '\0')
                return 1;

            while (*path) {
                if (cupolas_entitlements_match_path(pattern, path))
                    return 1;
                path++;
            }
            return 0;
        } else if (*pattern == '?') {
            pattern++;
            path++;
        } else if (*pattern == *path) {
            pattern++;
            path++;
        } else {
            return 0;
        }
    }

    while (*pattern == '*')
        pattern++;

    return *pattern == '\0' && *path == '\0';
}

int cupolas_entitlements_match_host(const char *pattern, const char *host)
{
    return cupolas_host_match(pattern, host);
}
