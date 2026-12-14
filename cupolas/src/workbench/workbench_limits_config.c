// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file workbench_limits_config.c
 * @brief 资源限制配置域：上限设置与模式登记。
 *
 * 每个 setter 先写上下文配置，再调用平台层把该项上限按模式落到运行态；
 * 平台差异（setrlimit / Job Object / 优先级映射）全部在平台层实现，本
 * 文件不含任何 OS 条件编译。
 */

#include "workbench_limits_internal.h"

#include "security/cupolas_error.h"

int limits_set_memory(limit_context_t *ctx, size_t limit_bytes, limit_mode_t mode)
{
    if (!ctx)
        return cupolas_ERROR_INVALID_ARG;
    ctx->memory_limit = limit_bytes;
    ctx->memory_mode = mode;
    return limits_plat_apply(ctx, LIMIT_TYPE_MEMORY);
}

int limits_set_cpu_time(limit_context_t *ctx, uint32_t limit_ms, limit_mode_t mode)
{
    if (!ctx)
        return cupolas_ERROR_INVALID_ARG;
    ctx->cpu_time_limit_ms = limit_ms;
    ctx->cpu_time_mode = mode;
    return limits_plat_apply(ctx, LIMIT_TYPE_CPU_TIME);
}

int limits_set_cpu_weight(limit_context_t *ctx, uint32_t weight, limit_mode_t mode)
{
    if (!ctx)
        return cupolas_ERROR_INVALID_ARG;
    if (weight < 1 || weight > 10000)
        return cupolas_ERROR_INVALID_ARG;
    ctx->cpu_weight = weight;
    ctx->cpu_weight_mode = mode;
    return limits_plat_apply(ctx, LIMIT_TYPE_CPU_WEIGHT);
}

int limits_set_processes(limit_context_t *ctx, uint32_t limit, limit_mode_t mode)
{
    if (!ctx)
        return cupolas_ERROR_INVALID_ARG;
    ctx->processes_limit = limit;
    ctx->processes_mode = mode;
    return limits_plat_apply(ctx, LIMIT_TYPE_PROCESSES);
}

int limits_set_threads(limit_context_t *ctx, uint32_t limit, limit_mode_t mode)
{
    if (!ctx)
        return cupolas_ERROR_INVALID_ARG;
    ctx->threads_limit = limit;
    ctx->threads_mode = mode;
    return limits_plat_apply(ctx, LIMIT_TYPE_THREADS);
}

int limits_set_file_size(limit_context_t *ctx, size_t limit_bytes, limit_mode_t mode)
{
    if (!ctx)
        return cupolas_ERROR_INVALID_ARG;
    ctx->file_size_limit = limit_bytes;
    ctx->file_size_mode = mode;
    return limits_plat_apply(ctx, LIMIT_TYPE_FILE_SIZE);
}

int limits_set_file_descriptors(limit_context_t *ctx, uint32_t limit, limit_mode_t mode)
{
    if (!ctx)
        return cupolas_ERROR_INVALID_ARG;
    ctx->file_descriptors_limit = limit;
    ctx->file_descriptors_mode = mode;
    return limits_plat_apply(ctx, LIMIT_TYPE_FILE_DESCRIPTORS);
}

void limits_set_exceeded_callback(limit_context_t *ctx, limits_exceeded_callback_t callback,
                                  void *user_data)
{
    if (!ctx)
        return;
    ctx->callback = callback;
    ctx->callback_user_data = user_data;
}
