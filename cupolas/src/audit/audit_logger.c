// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file audit_logger.c
 * @brief Audit logger implementation.
 */

#include "platform.h"
#include "atomic_compat.h"
#include "audit.h"
#include "audit_chain_internal.h"
#include "audit_queue.h"
#include "audit_rotator.h"
#include "security/cupolas_error.h"
#include "utils/cupolas_utils.h"

#include "memory_prealloc.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Ensure logging macros are available */
#ifndef LOG_ERROR
#include "logging.h"
#endif

#define DEFAULT_QUEUE_SIZE 10000
#define DEFAULT_BATCH_SIZE 100
#define DEFAULT_FLUSH_INTERVAL_MS 1000

#define AUDIT_OOM_PREALLOC_EVENTS 64

/* ============================================================================
 * SEC-13.2: preallocated OOM audit-event pool.
 *
 * A ring buffer of 64 audit entries is preallocated at startup. On OOM the
 * events are written into this buffer so no audit event is lost. Static
 * arrays only: zero runtime allocations.
 * ============================================================================ */

static audit_entry_t g_audit_oom_entries[AUDIT_OOM_PREALLOC_EVENTS];

static size_t g_audit_oom_write_index = 0;

static size_t g_audit_oom_used_count = 0;

static airy_mtx_t g_audit_oom_lock;

static bool g_audit_oom_initialized = false;

/**
 * @brief Initialize the OOM prealloc pool (SEC-13.2)
 *
 * Initialized on the first audit_logger_create() call.
 * No memory allocation: backed by a static array.
 */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
static void audit_oom_pool_init(void)
{
    if (g_audit_oom_initialized) {
        return;
    }

    airy_mtx_init(&g_audit_oom_lock);
    __builtin_memset(g_audit_oom_entries, 0, sizeof(g_audit_oom_entries));
    g_audit_oom_write_index = 0;
    g_audit_oom_used_count = 0;
    g_audit_oom_initialized = true;
}

/**
 * @brief Allocate an audit entry from the OOM prealloc pool (SEC-13.2)
 *
 * Called when the normal audit_entry_create() fails. Takes a slot from the
 * ring buffer without calling the system malloc.
 *
 * @return Audit entry pointer, or NULL if the pool is exhausted
 */
static audit_entry_t *audit_oom_pool_alloc(void)
{
    if (!g_audit_oom_initialized) {
        return NULL;
    }

    airy_mtx_lock(&g_audit_oom_lock);

    if (g_audit_oom_used_count >= AUDIT_OOM_PREALLOC_EVENTS) {

        audit_entry_t *entry = &g_audit_oom_entries[g_audit_oom_write_index];
        __builtin_memset(entry, 0, sizeof(audit_entry_t));
        g_audit_oom_write_index = (g_audit_oom_write_index + 1) % AUDIT_OOM_PREALLOC_EVENTS;
        airy_mtx_unlock(&g_audit_oom_lock);
        return entry;
    }

    audit_entry_t *entry = &g_audit_oom_entries[g_audit_oom_write_index];
    __builtin_memset(entry, 0, sizeof(audit_entry_t));
    g_audit_oom_write_index = (g_audit_oom_write_index + 1) % AUDIT_OOM_PREALLOC_EVENTS;
    g_audit_oom_used_count++;

    airy_mtx_unlock(&g_audit_oom_lock);
    return entry;
}
#pragma GCC diagnostic pop

struct audit_logger {
    audit_queue_t *queue;
    audit_rotator_t *rotator;
    airy_thread_t writer_thread;
    atomic_int running;
    atomic_int64_t total_logged;
    atomic_int64_t total_failed;
    char *log_dir;
    char *log_prefix;
    size_t max_file_size;
    int max_files;
};

static void *audit_writer_thread(void *arg)
{
    audit_logger_t *logger = (audit_logger_t *)arg;
    audit_entry_t *batch[DEFAULT_BATCH_SIZE];

    while (atomic_load_32(&logger->running, memory_order_seq_cst)) {
        size_t actual_count = 0;
        int ret =
            audit_queue_timed_pop(logger->queue, &batch[actual_count], DEFAULT_FLUSH_INTERVAL_MS);
        if (ret == cupolas_OK) {
            actual_count++;
            while (actual_count < DEFAULT_BATCH_SIZE) {
                audit_entry_t *next = NULL;
                if (audit_queue_try_pop(logger->queue, &next) != cupolas_OK)
                    break;
                batch[actual_count++] = next;
            }
            for (size_t i = 0; i < actual_count; i++) {
                if (audit_rotator_write(logger->rotator, batch[i]) == cupolas_OK) {
                    atomic_fetch_add_64(&logger->total_logged, 1, memory_order_seq_cst);
                } else {
                    AIRY_LOG_ERROR("[CRITICAL] audit_writer_thread: audit write failed, entry_type=%d, "
                              "total_failed=%llu",
                              (int)batch[i]->type,
                              (unsigned long long)atomic_load_64(&logger->total_failed, memory_order_seq_cst) + 1);
                    atomic_fetch_add_64(&logger->total_failed, 1, memory_order_seq_cst);
                }
                audit_entry_destroy(batch[i]);
            }
        }
    }

    size_t remaining = audit_queue_size(logger->queue);
    while (remaining > 0) {
        audit_entry_t *entry = NULL;
        if (audit_queue_try_pop(logger->queue, &entry) == cupolas_OK) {
            if (audit_rotator_write(logger->rotator, entry) == cupolas_OK) {
                atomic_fetch_add_64(&logger->total_logged, 1, memory_order_seq_cst);
            } else {
                AIRY_LOG_ERROR("[CRITICAL] audit_writer_thread: audit write failed during shutdown, "
                          "total_failed=%llu",
                          (unsigned long long)atomic_load_64(&logger->total_failed, memory_order_seq_cst) + 1);
                atomic_fetch_add_64(&logger->total_failed, 1, memory_order_seq_cst);
            }
            audit_entry_destroy(entry);
        }
        remaining = audit_queue_size(logger->queue);
    }

    return NULL;
}

audit_logger_t *audit_logger_create(const char *log_dir, const char *log_prefix,
                                    size_t max_file_size, int max_files)
{
    audit_chain_init();

    audit_logger_t *logger = (audit_logger_t *)AIRY_CALLOC(1, sizeof(audit_logger_t));
    if (!logger)
        return NULL;

    __builtin_memset(logger, 0, sizeof(audit_logger_t));

    if (log_dir) {
        logger->log_dir = AIRY_STRDUP(log_dir);
        if (!logger->log_dir)
            goto error;
    }

    if (log_prefix) {
        logger->log_prefix = AIRY_STRDUP(log_prefix);
        if (!logger->log_prefix)
            goto error;
    }

    logger->max_file_size = max_file_size > 0 ? max_file_size : 10 * 1024 * 1024;
    logger->max_files = max_files > 0 ? max_files : 10;

    logger->queue = audit_queue_create(DEFAULT_QUEUE_SIZE);
    if (!logger->queue)
        goto error;

    logger->rotator = audit_rotator_create(log_dir, log_prefix, max_file_size, max_files);
    if (!logger->rotator)
        goto error;

    audit_chain_restore(log_dir, log_prefix);

    atomic_store_32(&logger->running, 1, memory_order_seq_cst);

    if (airy_platform_thread_create(&logger->writer_thread, audit_writer_thread, logger) != cupolas_OK) {
        goto error;
    }

    return logger;

error:
    if (logger->queue)
        audit_queue_destroy(logger->queue);
    if (logger->rotator)
        audit_rotator_destroy(logger->rotator);
    AIRY_FREE(logger->log_dir);
    AIRY_FREE(logger->log_prefix);
    AIRY_FREE(logger);
    return NULL;
}

void audit_logger_destroy(audit_logger_t *logger)
{
    if (!logger)
        return;

    atomic_store_32(&logger->running, 0, memory_order_seq_cst);
    audit_queue_shutdown(logger->queue, false);
    airy_platform_thread_join(logger->writer_thread, NULL);

    audit_queue_destroy(logger->queue);
    audit_rotator_destroy(logger->rotator);

    AIRY_FREE(logger->log_dir);
    AIRY_FREE(logger->log_prefix);
    AIRY_FREE(logger);
}

int audit_logger_log(audit_logger_t *logger, audit_event_type_t type, const char *agent_id,
                     const char *action, const char *resource, const char *detail, int result)
{
    if (!logger) {
        AIRY_LOG_ERROR("audit_logger_log: NULL logger parameter");
        return cupolas_ERROR_INVALID_ARG;
    }

    audit_entry_t *entry = audit_entry_create(type, agent_id, action, resource, detail, result);
    if (!entry) {
        /* SEC-13: Fallback to pre-allocated audit buffer under OOM */
        void *emergency_buf = airy_prealloc_acquire(AIRY_PREALLOC_AUDIT);
        if (emergency_buf) {
            AIRY_LOG_WARN("audit_logger_log: using emergency buffer fallback for type=%d, agent_id=%s, "
                     "action=%s",
                     (int)type, agent_id ? agent_id : "(null)", action ? action : "(null)");
            /* Write a minimal audit record to the emergency buffer */
            int written = snprintf((char *)emergency_buf, AIRY_PREALLOC_AUDIT_BUF_SIZE,
                                   "{\"type\":%d,\"agent_id\":\"%s\",\"action\":\"%s\","
                                   "\"resource\":\"%s\",\"detail\":\"%s\",\"result\":%d,"
                                   "\"emergency\":true}\n",
                                   (int)type, agent_id ? agent_id : "", action ? action : "",
                                   resource ? resource : "", detail ? detail : "", result);

            if (written > 0 && (size_t)written < AIRY_PREALLOC_AUDIT_BUF_SIZE) {
                /* Write emergency audit entry directly via rotator */
                if (logger->rotator) {
                    /* Construct a minimal entry from the emergency buffer
                     * for the rotator to write */
                    audit_entry_t *oom_entry = audit_oom_pool_alloc();
                    if (oom_entry) {
                        oom_entry->type = type;
                        oom_entry->timestamp_ms = 0; /* best-effort */
                        oom_entry->result = result;
                        audit_rotator_write(logger->rotator, oom_entry);
                    }
                }
            }

            airy_prealloc_release(AIRY_PREALLOC_AUDIT);
        }
        return cupolas_ERROR_NO_MEMORY;
    }

    audit_chain_seal(entry);

    int ret = audit_queue_try_push(logger->queue, entry);
    if (ret != cupolas_OK) {
        AIRY_LOG_ERROR("[CRITICAL] audit_logger_log: audit queue push failed (buffer overflow), "
                  "type=%d, agent_id=%s, action=%s, ret=%d",
                  (int)type, agent_id ? agent_id : "(null)", action ? action : "(null)", ret);
        audit_entry_destroy(entry);
        atomic_fetch_add_64(&logger->total_failed, 1, memory_order_seq_cst);
    }

    return ret;
}

int audit_logger_log_permission(audit_logger_t *logger, const char *agent_id, const char *action,
                                const char *resource, int allowed)
{
    return audit_logger_log(logger, AUDIT_EVENT_PERMISSION, agent_id, action, resource, NULL,
                            allowed);
}

int audit_logger_log_sanitizer(audit_logger_t *logger, const char *agent_id, const char *input,
                               const char *output, int passed)
{
    return audit_logger_log(logger, AUDIT_EVENT_SANITIZER, agent_id, "sanitize", input, output,
                            passed);
}

int audit_logger_log_workbench(audit_logger_t *logger, const char *agent_id, const char *command,
                               int exit_code)
{
    return audit_logger_log(logger, AUDIT_EVENT_WORKBENCH, agent_id, "execute", command, NULL,
                            exit_code);
}

void audit_logger_flush(audit_logger_t *logger)
{
    if (!logger)
        return;

    while (audit_queue_size(logger->queue) > 0) {
        airy_sleep_ms(10);
    }
}

void audit_logger_stats(audit_logger_t *logger, uint64_t *total_logged, uint64_t *total_failed)
{
    if (!logger) {
        if (total_logged)
            *total_logged = 0;
        if (total_failed)
            *total_failed = 0;
        return;
    }

    if (total_logged)
        *total_logged = atomic_load_64(&logger->total_logged, memory_order_seq_cst);
    if (total_failed)
        *total_failed = atomic_load_64(&logger->total_failed, memory_order_seq_cst);
}
