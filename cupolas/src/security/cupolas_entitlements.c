// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file cupolas_entitlements.c
 * @brief Entitlements permission declarations implementation: fine-grained
 *        permission mechanism.
 * @details 核心职责域：上下文生命周期（load/free）、权限仲裁
 *          （fs/net/ipc/syscall/capability/vault/resource）。
 *          解析域见 cupolas_entitlements_parse.c，密码学域见
 *          cupolas_entitlements_crypto.c，导出与匹配域见
 *          cupolas_entitlements_export.c。
 */

#include "platform.h"
#include "cupolas_entitlements_internal.h"

#include "cupolas_error.h"
#include "airy_memory.h"
#include "utils/cupolas_utils.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32
#include <windows.h>
#endif

#include "error.h"

static int ent_load_file(const char *path, cupolas_entitlements_t **entitlements)
{
    if (!path || !entitlements)
        return CUPOLAS_ENT_INVALID;

    FILE *f = fopen(path, "r");
    if (!f)
        return CUPOLAS_ENT_NOT_FOUND;

    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);

    char *content = (char *)AIRY_MALLOC(size + 1);
    if (!content) {
        fclose(f);
        return CUPOLAS_ENT_PARSE_ERROR;
    }

    size_t read_size = fread(content, 1, size, f);
    fclose(f);
    if (read_size != (size_t)size) {
        AIRY_FREE(content);
        return CUPOLAS_ENT_PARSE_ERROR;
    }
    content[read_size] = '\0';

    int result = cupolas_entitlements_load_string(content, entitlements);
    AIRY_FREE(content);

    return result;
}

int cupolas_entitlements_load(const char *yaml_path, cupolas_entitlements_t **entitlements)
{
    return ent_load_file(yaml_path, entitlements);
}

int cupolas_entitlements_load_json(const char *json_path, cupolas_entitlements_t **entitlements)
{
    return ent_load_file(json_path, entitlements);
}

int cupolas_entitlements_load_string(const char *yaml_content,
                                     cupolas_entitlements_t **entitlements)
{
    if (!yaml_content || !entitlements)
        return CUPOLAS_ENT_INVALID;

    *entitlements = (cupolas_entitlements_t *)AIRY_CALLOC(1, sizeof(cupolas_entitlements_t));
    if (!*entitlements)
        return CUPOLAS_ENT_PARSE_ERROR;

    airy_mtx_init(&(*entitlements)->lock);

    (*entitlements)->raw_content = AIRY_STRDUP(yaml_content);
    (*entitlements)->load_time = airy_time_wall_ms();
    (*entitlements)->is_verified = 0;

    int result = cupolas_parse_entitlements_content(yaml_content, &(*entitlements)->info);
    if (result != CUPOLAS_ENT_OK) {
        cupolas_entitlements_free(*entitlements);
        *entitlements = NULL;
        return result;
    }

    /* 签名与密钥标识是文件顶层字段：签名值 base64 解码后立刻验签，
     * 未签名的授权书仍可载入但仲裁必然拒绝（is_verified 保持 0）。 */
    (*entitlements)->key_id = cupolas_ent_field(yaml_content, "key_id");
    char *sig_b64 = cupolas_ent_field(yaml_content, "signature");
    result = cupolas_ent_autoverify(*entitlements, sig_b64);
    AIRY_FREE(sig_b64);
    if (result != CUPOLAS_ENT_OK) {
        cupolas_entitlements_free(*entitlements);
        *entitlements = NULL;
        return result;
    }

    return CUPOLAS_ENT_OK;
}

void cupolas_entitlements_free(cupolas_entitlements_t *entitlements)
{
    if (!entitlements)
        return;

    AIRY_FREE(entitlements->raw_content);
    AIRY_FREE(entitlements->signature);
    AIRY_FREE(entitlements->key_id);

    AIRY_FREE(entitlements->info.agent_id);
    AIRY_FREE(entitlements->info.version);

    for (size_t i = 0; i < entitlements->info.fs_count; i++) {
        AIRY_FREE(entitlements->info.fs_permissions[i].path);
        cupolas_free_string_array(entitlements->info.fs_permissions[i].permissions,
                                  entitlements->info.fs_permissions[i].perm_count);
    }
    AIRY_FREE(entitlements->info.fs_permissions);

    for (size_t i = 0; i < entitlements->info.net_count; i++) {
        AIRY_FREE(entitlements->info.net_permissions[i].host);
        AIRY_FREE(entitlements->info.net_permissions[i].protocol);
        AIRY_FREE(entitlements->info.net_permissions[i].direction);
    }
    AIRY_FREE(entitlements->info.net_permissions);

    for (size_t i = 0; i < entitlements->info.ipc_count; i++) {
        AIRY_FREE(entitlements->info.ipc_permissions[i].target);
        cupolas_free_string_array(entitlements->info.ipc_permissions[i].permissions,
                                  entitlements->info.ipc_permissions[i].perm_count);
    }
    AIRY_FREE(entitlements->info.ipc_permissions);

    for (size_t i = 0; i < entitlements->info.vault_count; i++) {
        AIRY_FREE(entitlements->info.vault_permissions[i].cred_id);
        cupolas_free_string_array(entitlements->info.vault_permissions[i].permissions,
                                  entitlements->info.vault_permissions[i].perm_count);
    }
    AIRY_FREE(entitlements->info.vault_permissions);

    cupolas_free_string_array(entitlements->info.allowed_syscalls,
                              entitlements->info.syscall_count);
    cupolas_free_string_array(entitlements->info.allowed_capabilities,
                              entitlements->info.cap_count);

    airy_mtx_destroy(&entitlements->lock);

    AIRY_FREE(entitlements);
}

int cupolas_entitlements_check_fs(cupolas_entitlements_t *entitlements, const char *path,
                                  const char *operation)
{
    if (!entitlements_verified_valid(entitlements) || !path || !operation)
        return 0;

    for (size_t i = 0; i < entitlements->info.fs_count; i++) {
        cupolas_ent_fs_permission_t *perm = &entitlements->info.fs_permissions[i];

        if (cupolas_entitlements_match_path(perm->path, path)) {
            for (size_t j = 0; j < perm->perm_count; j++) {
                if (strcmp(perm->permissions[j], operation) == 0) {
                    return 1;
                }
            }
        }
    }

    return 0;
}

int cupolas_entitlements_check_net(cupolas_entitlements_t *entitlements, const char *host,
                                   uint16_t port, const char *protocol, const char *direction)
{
    if (!entitlements_verified_valid(entitlements) || !host)
        return 0;

    for (size_t i = 0; i < entitlements->info.net_count; i++) {
        cupolas_ent_net_permission_t *perm = &entitlements->info.net_permissions[i];

        int host_match = cupolas_entitlements_match_host(perm->host, host);
        int port_match = (perm->port == 0 || perm->port == port);
        int proto_match = !perm->protocol || strcmp(perm->protocol, protocol) == 0;
        int dir_match = !perm->direction || strcmp(perm->direction, direction) == 0 ||
                        strcmp(perm->direction, "both") == 0;

        if (host_match && port_match && proto_match && dir_match) {
            return 1;
        }
    }

    return 0;
}

int cupolas_entitlements_check_ipc(cupolas_entitlements_t *entitlements, const char *target,
                                   const char *operation)
{
    if (!entitlements_verified_valid(entitlements) || !target || !operation)
        return 0;

    for (size_t i = 0; i < entitlements->info.ipc_count; i++) {
        cupolas_ent_ipc_permission_t *perm = &entitlements->info.ipc_permissions[i];

        if (strcmp(perm->target, target) == 0) {
            for (size_t j = 0; j < perm->perm_count; j++) {
                if (strcmp(perm->permissions[j], operation) == 0) {
                    return 1;
                }
            }
        }
    }

    return 0;
}

int cupolas_entitlements_check_syscall(cupolas_entitlements_t *entitlements,
                                       const char *syscall_name)
{
    if (!entitlements_verified_valid(entitlements) || !syscall_name)
        return 0;

    for (size_t i = 0; i < entitlements->info.syscall_count; i++) {
        if (strcmp(entitlements->info.allowed_syscalls[i], syscall_name) == 0) {
            return 1;
        }
    }

    return 0;
}

int cupolas_entitlements_check_capability(cupolas_entitlements_t *entitlements,
                                          const char *capability)
{
    if (!entitlements_verified_valid(entitlements) || !capability)
        return 0;

    for (size_t i = 0; i < entitlements->info.cap_count; i++) {
        if (strcmp(entitlements->info.allowed_capabilities[i], capability) == 0) {
            return 1;
        }
    }

    return 0;
}

int cupolas_entitlements_check_vault(cupolas_entitlements_t *entitlements, const char *cred_id,
                                     const char *operation)
{
    if (!entitlements_verified_valid(entitlements) || !cred_id || !operation)
        return 0;

    for (size_t i = 0; i < entitlements->info.vault_count; i++) {
        cupolas_ent_vault_permission_t *perm = &entitlements->info.vault_permissions[i];

        if (strcmp(perm->cred_id, cred_id) == 0) {
            for (size_t j = 0; j < perm->perm_count; j++) {
                if (strcmp(perm->permissions[j], operation) == 0) {
                    return 1;
                }
            }
        }
    }

    return 0;
}

int cupolas_entitlements_get_resource_limits(cupolas_entitlements_t *entitlements,
                                             cupolas_ent_resource_limits_t *limits)
{
    if (!entitlements || !limits)
        return CUPOLAS_ENT_INVALID;
    if (!entitlements_verified_valid(entitlements))
        return CUPOLAS_ENT_DENIED;

    *limits = entitlements->info.resources;
    return CUPOLAS_ENT_OK;
}

int cupolas_entitlements_check_resource(cupolas_entitlements_t *entitlements,
                                        const char *resource_type, uint64_t current_value)
{
    if (!entitlements_verified_valid(entitlements) || !resource_type)
        return 0;

    cupolas_ent_resource_limits_t *limits = &entitlements->info.resources;

    if (strcmp(resource_type, "cpu") == 0) {
        return current_value <= limits->max_cpu_percent;
    } else if (strcmp(resource_type, "memory") == 0) {
        return current_value <= limits->max_memory_bytes;
    } else if (strcmp(resource_type, "disk") == 0) {
        return current_value <= limits->max_disk_bytes;
    } else if (strcmp(resource_type, "process") == 0) {
        return current_value <= limits->max_processes;
    } else if (strcmp(resource_type, "thread") == 0) {
        return current_value <= limits->max_threads;
    } else if (strcmp(resource_type, "file") == 0) {
        return current_value <= limits->max_open_files;
    } else if (strcmp(resource_type, "connection") == 0) {
        return current_value <= limits->max_network_connections;
    }

    return 0;
}

int cupolas_entitlements_get_info(cupolas_entitlements_t *entitlements,
                                  cupolas_entitlements_info_t *info)
{
    if (!entitlements || !info)
        return CUPOLAS_ENT_INVALID;

    *info = entitlements->info;
    info->is_verified = entitlements->is_verified;
    return CUPOLAS_ENT_OK;
}

int cupolas_entitlements_is_verified(cupolas_entitlements_t *entitlements)
{
    return entitlements_verified_valid(entitlements);
}

const char *cupolas_entitlements_get_agent_id(cupolas_entitlements_t *entitlements)
{
    if (!entitlements)
        return NULL;
    return entitlements->info.agent_id;
}

int cupolas_entitlements_check_validity(cupolas_entitlements_t *entitlements)
{
    if (!entitlements)
        return CUPOLAS_ENT_INVALID;

    uint64_t now = airy_time_wall_ms() / 1000;

    if (entitlements->info.not_before > 0 && now < entitlements->info.not_before) {
        return CUPOLAS_ENT_EXPIRED;
    }

    if (entitlements->info.not_after > 0 && now > entitlements->info.not_after) {
        return CUPOLAS_ENT_EXPIRED;
    }

    return CUPOLAS_ENT_OK;
}


/* Unified pre-arbitration check (fail-closed): entitlements must have
 * passed signature verification (is_verified==1) and still be within their
 * validity period. Unverified/tampered/expired entitlements are always
 * rejected -- signature validation and permission arbitration must not be
 * decoupled, otherwise arbitration would proceed on tampered entitlements
 * (a security flaw). */
int entitlements_verified_valid(cupolas_entitlements_t *entitlements)
{
    if (!entitlements)
        return 0;
    if (!entitlements->is_verified)
        return 0;
    return cupolas_entitlements_check_validity(entitlements) == CUPOLAS_ENT_OK;
}
