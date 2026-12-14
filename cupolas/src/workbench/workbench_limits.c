// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file workbench_limits.c
 * @brief 资源限制运行时编排：生命周期、统计快照、超限判定与执行。
 *
 * OS 限制落盘与用量采集在平台层（POSIX/Windows 各一份），本文件只做
 * 平台无关的编排：把配置并入统计快照、按模式判定超限、触发回调，并在
 * ENFORCED 模式下调用平台层终止监控目标。
 */

#include "workbench_limits_internal.h"

#include "security/cupolas_error.h"
#include "utils/cupolas_utils.h"

#include <string.h>

limit_context_t *limits_create(size_t memory_limit_bytes, uint32_t cpu_time_limit_ms,
                               uint32_t processes_limit)
{
    limit_context_t *ctx = (limit_context_t *)AIRY_CALLOC(1, sizeof(limit_context_t));
    if (!ctx)
        return NULL;

    ctx->memory_limit = memory_limit_bytes;
    ctx->cpu_time_limit_ms = cpu_time_limit_ms;
    ctx->processes_limit = processes_limit;

    ctx->memory_mode = LIMIT_MODE_ENFORCED;
    ctx->cpu_time_mode = LIMIT_MODE_ENFORCED;
    ctx->processes_mode = LIMIT_MODE_ENFORCED;

#if AIRY_PLATFORM_WINDOWS
    ctx->job_handle = INVALID_HANDLE_VALUE;
    ctx->process_handle = GetCurrentProcess();
#else
    ctx->attached_pid = -1;
#endif

    return ctx;
}

void limits_destroy(limit_context_t *ctx)
{
    if (!ctx)
        return;
    limits_plat_release(ctx);
    AIRY_FREE(ctx);
}

int limits_attach(limit_context_t *ctx)
{
    if (!ctx)
        return cupolas_ERROR_INVALID_ARG;
    return limits_plat_attach(ctx);
}

void limits_detach(limit_context_t *ctx)
{
    if (!ctx)
        return;
    limits_plat_detach(ctx);
}

int limits_get_stats(limit_context_t *ctx, resource_stats_t *stats)
{
    if (!ctx || !stats)
        return cupolas_ERROR_INVALID_ARG;

    memset(stats, 0, sizeof(*stats));
    limits_plat_usage(ctx, stats);

    stats->memory_limit = ctx->memory_limit;
    stats->cpu_weight = ctx->cpu_weight;
    stats->processes_limit = ctx->processes_limit;
    stats->threads_limit = ctx->threads_limit;
    stats->file_size_limit = ctx->file_size_limit;
    stats->file_descriptors_limit = ctx->file_descriptors_limit;
    return 0;
}

static limit_mode_t mode_of(const limit_context_t *ctx, limit_type_t type)
{
    switch (type) {
    case LIMIT_TYPE_MEMORY:
        return ctx->memory_mode;
    case LIMIT_TYPE_CPU_TIME:
        return ctx->cpu_time_mode;
    case LIMIT_TYPE_CPU_WEIGHT:
        return ctx->cpu_weight_mode;
    case LIMIT_TYPE_PROCESSES:
        return ctx->processes_mode;
    case LIMIT_TYPE_THREADS:
        return ctx->threads_mode;
    case LIMIT_TYPE_FILE_SIZE:
        return ctx->file_size_mode;
    case LIMIT_TYPE_FILE_DESCRIPTORS:
        return ctx->file_descriptors_mode;
    default:
        return LIMIT_MODE_SOFT;
    }
}

static bool over_limit(const limit_context_t *ctx, const resource_stats_t *stats,
                       limit_type_t type)
{
    switch (type) {
    case LIMIT_TYPE_MEMORY:
        return ctx->memory_limit > 0 && stats->memory_current > ctx->memory_limit;
    case LIMIT_TYPE_CPU_TIME:
        return ctx->cpu_time_limit_ms > 0 &&
               stats->cpu_time_ns > (uint64_t)ctx->cpu_time_limit_ms * 1000000ULL;
    case LIMIT_TYPE_PROCESSES:
        return ctx->processes_limit > 0 && stats->processes_current > ctx->processes_limit;
    case LIMIT_TYPE_THREADS:
        return ctx->threads_limit > 0 && stats->threads_current > ctx->threads_limit;
    case LIMIT_TYPE_FILE_SIZE:
        return ctx->file_size_limit > 0 && stats->file_size_current > ctx->file_size_limit;
    case LIMIT_TYPE_FILE_DESCRIPTORS:
        return ctx->file_descriptors_limit > 0 &&
               stats->file_descriptors_current > ctx->file_descriptors_limit;
    default:
        return false;
    }
}

static limit_status_t over_status(limit_mode_t mode)
{
    return mode == LIMIT_MODE_SOFT ? LIMIT_STATUS_SOFT_EXCEEDED : LIMIT_STATUS_HARD_EXCEEDED;
}

static void notify(const limit_context_t *ctx, limit_type_t type, limit_status_t status)
{
    if (ctx->callback)
        ctx->callback(type, status, ctx->callback_user_data);
}

bool limits_check(limit_context_t *ctx, limit_type_t type, limit_status_t *status)
{
    if (!ctx || !status)
        return false;
    *status = LIMIT_STATUS_OK;

    resource_stats_t stats;
    if (limits_get_stats(ctx, &stats) != 0)
        return false;
    if (!over_limit(ctx, &stats, type))
        return false;

    *status = over_status(mode_of(ctx, type));
    notify(ctx, type, *status);
    return true;
}

int limits_enforce(limit_context_t *ctx)
{
    if (!ctx)
        return 0;

    static const limit_type_t k_types[] = {
        LIMIT_TYPE_MEMORY,     LIMIT_TYPE_CPU_TIME,   LIMIT_TYPE_PROCESSES, LIMIT_TYPE_THREADS,
        LIMIT_TYPE_FILE_SIZE,  LIMIT_TYPE_FILE_DESCRIPTORS,
    };

    resource_stats_t stats;
    if (limits_get_stats(ctx, &stats) != 0)
        return 0;

    bool kill = false;
    for (size_t i = 0; i < sizeof(k_types) / sizeof(k_types[0]); i++) {
        limit_type_t type = k_types[i];
        if (mode_of(ctx, type) != LIMIT_MODE_ENFORCED || !over_limit(ctx, &stats, type))
            continue;
        notify(ctx, type, LIMIT_STATUS_KILLED);
        kill = true;
    }
    return kill ? limits_plat_stop(ctx) : 0;
}

const char *limits_status_string(limit_status_t status)
{
    switch (status) {
    case LIMIT_STATUS_OK:
        return "OK";
    case LIMIT_STATUS_SOFT_EXCEEDED:
        return "Soft limit exceeded";
    case LIMIT_STATUS_HARD_EXCEEDED:
        return "Hard limit exceeded";
    case LIMIT_STATUS_KILLED:
        return "Killed by limit";
    default:
        return "Unknown";
    }
}

bool limits_is_available(void)
{
    return true;
}
