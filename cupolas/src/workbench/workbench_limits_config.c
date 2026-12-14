// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file workbench_limits_config.c
 * @brief 资源限制配置域：上限设置与平台侧即时生效。
 *
 * 每个 setter 先写上下文配置，再按平台把上限落到运行态：Windows 走
 * Job Object 查询-改-写，POSIX 走 setrlimit。统计、检查与执行域只读
 * 上下文，配置写入口收敛在本文件。
 */

#include "workbench_limits_internal.h"

#include "security/cupolas_error.h"

#if AIRY_PLATFORM_WINDOWS
#include <jobapi.h>
#include <psapi.h>
#else
#include <sys/resource.h>
#endif

int limits_set_memory(limit_context_t *ctx, size_t limit_bytes, limit_mode_t mode)
{
    if (!ctx)
        return cupolas_ERROR_INVALID_ARG;

    ctx->memory_limit = limit_bytes;
    ctx->memory_mode = mode;

#if AIRY_PLATFORM_WINDOWS
    if (ctx->job_handle != INVALID_HANDLE_VALUE) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits = {0};
        DWORD size = sizeof(limits);

        if (!QueryInformationJobObject(ctx->job_handle, JobObjectExtendedLimitInformation, &limits,
                                       size, NULL)) {
            return cupolas_ERROR_IO;
        }

        limits.BasicLimitInformation.LimitFlags |= JOB_OBJECT_LIMIT_PROCESS_MEMORY;
        limits.ProcessMemoryLimit = limit_bytes;

        if (!SetInformationJobObject(ctx->job_handle, JobObjectExtendedLimitInformation, &limits,
                                     sizeof(limits))) {
            return cupolas_ERROR_IO;
        }
    }
#else
    struct rlimit rl;
    rl.rlim_cur = limit_bytes;
    rl.rlim_max = (mode == LIMIT_MODE_HARD) ? limit_bytes : RLIM_INFINITY;

    if (setrlimit(RLIMIT_AS, &rl) != 0) {
        return cupolas_ERROR_PERMISSION;
    }
#endif

    return 0;
}

int limits_set_cpu_time(limit_context_t *ctx, uint32_t limit_ms, limit_mode_t mode)
{
    if (!ctx)
        return cupolas_ERROR_INVALID_ARG;

    ctx->cpu_time_limit_ms = limit_ms;
    ctx->cpu_time_mode = mode;

#if AIRY_PLATFORM_WINDOWS
    if (ctx->job_handle != INVALID_HANDLE_VALUE) {
        JOBOBJECT_BASIC_LIMIT_INFORMATION limits = {0};
        DWORD size = sizeof(limits);

        if (!QueryInformationJobObject(ctx->job_handle, JobObjectBasicLimitInformation, &limits,
                                       size, NULL)) {
            return cupolas_ERROR_IO;
        }

        limits.LimitFlags |= JOB_OBJECT_LIMIT_JOB_TIME;
        limits.PerJobUserTimeLimit.QuadPart = (ULONGLONG)limit_ms * 10000;

        if (!SetInformationJobObject(ctx->job_handle, JobObjectBasicLimitInformation, &limits,
                                     sizeof(limits))) {
            return cupolas_ERROR_IO;
        }
    }
#else
    struct rlimit rl;
    rl.rlim_cur = (rlim_t)limit_ms * 1000;
    rl.rlim_max = (mode == LIMIT_MODE_HARD) ? rl.rlim_cur : RLIM_INFINITY;

    if (setrlimit(RLIMIT_CPU, &rl) != 0) {
        return cupolas_ERROR_PERMISSION;
    }
#endif

    return 0;
}

int limits_set_cpu_weight(limit_context_t *ctx, uint32_t weight, limit_mode_t mode)
{
    if (!ctx)
        return cupolas_ERROR_INVALID_ARG;

    if (weight < 1 || weight > 10000) {
        return cupolas_ERROR_INVALID_ARG;
    }

    ctx->cpu_weight = weight;
    ctx->cpu_weight_mode = mode;

#if AIRY_PLATFORM_WINDOWS
    return 0;
#else
    return 0;
#endif
}

int limits_set_processes(limit_context_t *ctx, uint32_t limit, limit_mode_t mode)
{
    if (!ctx)
        return cupolas_ERROR_INVALID_ARG;

    ctx->processes_limit = limit;
    ctx->processes_mode = mode;

#if AIRY_PLATFORM_WINDOWS
    if (ctx->job_handle != INVALID_HANDLE_VALUE) {
        JOBOBJECT_BASIC_LIMIT_INFORMATION limits = {0};
        DWORD size = sizeof(limits);

        if (!QueryInformationJobObject(ctx->job_handle, JobObjectBasicLimitInformation, &limits,
                                       size, NULL)) {
            return cupolas_ERROR_IO;
        }

        limits.LimitFlags |= JOB_OBJECT_LIMIT_ACTIVE_PROCESS;
        limits.ActiveProcessLimit = limit;

        if (!SetInformationJobObject(ctx->job_handle, JobObjectBasicLimitInformation, &limits,
                                     sizeof(limits))) {
            return cupolas_ERROR_IO;
        }
    }
#else
    struct rlimit rl;
    rl.rlim_cur = limit;
    rl.rlim_max = (mode == LIMIT_MODE_HARD) ? limit : RLIM_INFINITY;

    if (setrlimit(RLIMIT_NPROC, &rl) != 0) {
        return cupolas_ERROR_PERMISSION;
    }
#endif

    return 0;
}

int limits_set_threads(limit_context_t *ctx, uint32_t limit, limit_mode_t mode)
{
    if (!ctx)
        return cupolas_ERROR_INVALID_ARG;

    ctx->threads_limit = limit;
    ctx->threads_mode = mode;

#if AIRY_PLATFORM_WINDOWS
    return 0;
#else
    struct rlimit rl;
    rl.rlim_cur = limit;
    rl.rlim_max = (mode == LIMIT_MODE_HARD) ? limit : RLIM_INFINITY;

    if (setrlimit(RLIMIT_NPROC, &rl) != 0) {
        return cupolas_ERROR_PERMISSION;
    }
#endif

    return 0;
}

int limits_set_file_size(limit_context_t *ctx, size_t limit_bytes, limit_mode_t mode)
{
    if (!ctx)
        return cupolas_ERROR_INVALID_ARG;

    ctx->file_size_limit = limit_bytes;
    ctx->file_size_mode = mode;

#if AIRY_PLATFORM_WINDOWS
    return 0;
#else
    struct rlimit rl;
    rl.rlim_cur = limit_bytes;
    rl.rlim_max = (mode == LIMIT_MODE_HARD) ? limit_bytes : RLIM_INFINITY;

    if (setrlimit(RLIMIT_FSIZE, &rl) != 0) {
        return cupolas_ERROR_PERMISSION;
    }
#endif

    return 0;
}

int limits_set_file_descriptors(limit_context_t *ctx, uint32_t limit, limit_mode_t mode)
{
    if (!ctx)
        return cupolas_ERROR_INVALID_ARG;

    ctx->file_descriptors_limit = limit;
    ctx->file_descriptors_mode = mode;

#if AIRY_PLATFORM_WINDOWS
    return 0;
#else
    struct rlimit rl;
    rl.rlim_cur = limit;
    rl.rlim_max = (mode == LIMIT_MODE_HARD) ? limit : RLIM_INFINITY;

    if (setrlimit(RLIMIT_NOFILE, &rl) != 0) {
        return cupolas_ERROR_PERMISSION;
    }
#endif

    return 0;
}

void limits_set_exceeded_callback(limit_context_t *ctx, limits_exceeded_callback_t callback,
                                  void *user_data)
{
    if (!ctx)
        return;

    ctx->callback = callback;
    ctx->callback_user_data = user_data;
}
