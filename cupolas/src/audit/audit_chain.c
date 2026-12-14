// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file audit_chain.c
 * @brief 审计哈希链域：链尾状态、封链提交与完整性离线校验。
 *
 * 生产路径只负责取号入队；链尾的读改写、摘要计算与写盘在锁内原子完成，
 * 写成功才推进链尾。重启恢复与校验同为本文件唯一入口，链状态不会出现
 * 第二个写者。
 */

#include "audit_chain_internal.h"

#include "atomic_compat.h"
#include "platform.h"
#include "security/cupolas_error.h"

#include <stdio.h>
#include <string.h>

#ifndef LOG_ERROR
#include "logging.h"
#endif

#ifdef AIRY_HAS_OPENSSL
#include <openssl/sha.h>
#endif

static char g_last_hash[65] = "0000000000000000000000000000000000000000000000000000000000000000";
static airy_mtx_t g_hash_chain_lock;
static atomic_int g_chain_inited;

void audit_chain_init(void)
{
    if (atomic_load_32(&g_chain_inited, memory_order_seq_cst) != 0)
        return;
    airy_mtx_init(&g_hash_chain_lock);
    atomic_store_32(&g_chain_inited, 1, memory_order_seq_cst);
}

/**
 * @brief Compute the SHA-256 hash-chain value of an audit entry
 *
 * Hash format: SHA256(prev_hash + id + timestamp + action + resource +
 * detail + result). The chain makes the audit log tamper-evident.
 */
static void chain_hash(const audit_entry_t *entry, const char *prev_hash, char *hash_out)
{
#ifdef AIRY_HAS_OPENSSL
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
    SHA256_CTX sha256;
    SHA256_Init(&sha256);
    SHA256_Update(&sha256, prev_hash, strlen(prev_hash));
    SHA256_Update(&sha256, entry->agent_id ? entry->agent_id : "",
                  entry->agent_id ? strlen(entry->agent_id) : 0);
    SHA256_Update(&sha256, &entry->timestamp_ms, sizeof(entry->timestamp_ms));
    SHA256_Update(&sha256, entry->action ? entry->action : "",
                  entry->action ? strlen(entry->action) : 0);
    SHA256_Update(&sha256, entry->resource ? entry->resource : "",
                  entry->resource ? strlen(entry->resource) : 0);
    SHA256_Update(&sha256, entry->detail ? entry->detail : "",
                  entry->detail ? strlen(entry->detail) : 0);
    SHA256_Update(&sha256, &entry->result, sizeof(entry->result));

    unsigned char digest[SHA256_DIGEST_LENGTH];
    SHA256_Final(digest, &sha256);
#pragma GCC diagnostic pop

    for (int i = 0; i < SHA256_DIGEST_LENGTH; i++) {
        snprintf(hash_out + i * 2, 3, "%02x", digest[i]);
    }
    hash_out[64] = '\0';
#else

    uint32_t checksum = 0;
    const char *str = prev_hash;
    while (*str)
        checksum = checksum * 31 + (unsigned char)*str++;
    if (entry->agent_id) {
        str = entry->agent_id;
        while (*str)
            checksum = checksum * 31 + (unsigned char)*str++;
    }
    checksum ^= (uint32_t)entry->timestamp_ms;
    if (entry->action) {
        str = entry->action;
        while (*str)
            checksum = checksum * 31 + (unsigned char)*str++;
    }
    if (entry->resource) {
        str = entry->resource;
        while (*str)
            checksum = checksum * 31 + (unsigned char)*str++;
    }
    checksum ^= (uint32_t)entry->result;
    snprintf(hash_out, 65, "%016x%016x%016x%016x", checksum, checksum ^ 0xAAAAAAAA,
             checksum ^ 0x55555555, checksum ^ 0xFFFFFFFF);
#endif
}

int audit_chain_commit(audit_rotator_t *rotator, audit_entry_t *entry)
{
    if (!rotator || !entry)
        return cupolas_ERROR_INVALID_ARG;

    airy_mtx_lock(&g_hash_chain_lock);
    __builtin_memcpy(entry->prev_hash, g_last_hash, sizeof(entry->prev_hash));
    chain_hash(entry, g_last_hash, entry->curr_hash);
    int ret = audit_rotator_write(rotator, entry);
    if (ret == cupolas_OK)
        __builtin_memcpy(g_last_hash, entry->curr_hash, sizeof(g_last_hash));
    airy_mtx_unlock(&g_hash_chain_lock);
    return ret;
}

/* Restore the hash-chain tail from existing audit logs: after a process
 * restart, starting g_last_hash from all zeros would break the link to the
 * historical chain. Tamper-evident auditing requires the chain
 * state to be persisted to disk and restored at startup
 * (audit_rotator_write already persists prev_hash/curr_hash). */
void audit_chain_restore(const char *log_dir, const char *log_prefix)
{
    if (!log_dir || !log_prefix)
        return;

    char path[1024];
    snprintf(path, sizeof(path), "%s%s%s.log", log_dir, log_dir[0] ? "/" : "", log_prefix);
    FILE *f = fopen(path, "r");
    if (!f)
        return;

    char line[4096];
    char last_hash[65] = {0};
    while (fgets(line, sizeof(line), f)) {
        const char *key = strstr(line, "\"curr_hash\":\"");
        if (key) {
            const char *start = key + strlen("\"curr_hash\":\"");
            const char *end = strchr(start, '"');
            if (end && (size_t)(end - start) == 64) {
                __builtin_memcpy(last_hash, start, 64);
                last_hash[64] = '\0';
            }
        }
    }
    fclose(f);

    if (last_hash[0]) {
        airy_mtx_lock(&g_hash_chain_lock);
        __builtin_memcpy(g_last_hash, last_hash, sizeof(g_last_hash));
        airy_mtx_unlock(&g_hash_chain_lock);
    }
}

/**
 * @brief Verify the integrity of the audit hash chain
 *
 * Recomputes the chain from the given entry list and checks each entry's
 * curr_hash against the SHA-256 hash derived from prev_hash plus the entry
 * content.
 *
 * @param entries     Audit entries in chronological order
 * @param entry_count Number of entries
 * @param first_prev_hash Chain start hash (usually all zeros)
 * @param out_invalid_index Index of the first invalid entry (-1 if all valid)
 * @return true if the chain is intact, false on any tampering
 */
bool audit_logger_verify_chain(const audit_entry_t **entries, size_t entry_count,
                               const char *first_prev_hash, int *out_invalid_index)
{
    if (!entries || entry_count == 0 || !first_prev_hash) {
        AIRY_LOG_ERROR("audit_logger_verify_chain: NULL/invalid parameter - entries=%p, "
                  "entry_count=%zu, first_prev_hash=%p",
                  (void *)entries, entry_count, (void *)first_prev_hash);
        if (out_invalid_index)
            *out_invalid_index = -1;
        return false;
    }

    char expected_prev[65];
    __builtin_memcpy(expected_prev, first_prev_hash, 65);

    for (size_t i = 0; i < entry_count; i++) {
        const audit_entry_t *entry = entries[i];
        if (!entry) {
            AIRY_LOG_ERROR("audit_logger_verify_chain: NULL entry at index=%zu", i);
            if (out_invalid_index)
                *out_invalid_index = (int)i;
            return false;
        }

        if (memcmp(entry->prev_hash, expected_prev, 65) != 0) {
            AIRY_LOG_ERROR("audit_logger_verify_chain: prev_hash mismatch at index=%zu, chain tampered",
                      i);
            if (out_invalid_index)
                *out_invalid_index = (int)i;
            return false;
        }

        char recomputed_hash[65];
        chain_hash(entry, expected_prev, recomputed_hash);
        if (memcmp(entry->curr_hash, recomputed_hash, 65) != 0) {
            AIRY_LOG_ERROR("audit_logger_verify_chain: curr_hash mismatch at index=%zu, entry tampered "
                      "or corrupted",
                      i);
            if (out_invalid_index)
                *out_invalid_index = (int)i;
            return false;
        }

        __builtin_memcpy(expected_prev, entry->curr_hash, 65);
    }

    if (out_invalid_index)
        *out_invalid_index = -1;
    return true;
}
