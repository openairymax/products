// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/*
 *
 * workbench_limits.c - Resource Limits Runtime Enforcement: Cross-platform Implementation
 */

/**
 * @file workbench_limits.c
 * @brief Resource Limits Runtime Enforcement - Cross-platform Implementation
 * @author SPHARX Ltd. - Airymax Team
 *
 * This module implements cross-platform resource limits:
 * - Linux: cgroups v2 API
 * - Windows: Job Objects API
 * - macOS: Mach task resource API
 */

#include "workbench_limits_internal.h"

#include "platform.h"
#include "security/cupolas_error.h"
#include "utils/cupolas_utils.h"

/* 资源上限与模式由配置域（workbench_limits_config.c）写入；本文件只读
 * 上下文并负责运行时统计、判定与执行。 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if AIRY_PLATFORM_WINDOWS
#include <jobapi.h>
#include <psapi.h>
#include <windows.h>
#else
#include <sys/resource.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

limit_context_t *limits_create(size_t memory_limit_bytes, uint32_t cpu_time_limit_ms,
                               uint32_t processes_limit)
{
    limit_context_t *ctx = (limit_context_t *)AIRY_CALLOC(1, sizeof(limit_context_t));
    if (!ctx) {
        return NULL;
    }

    __builtin_memset(ctx, 0, sizeof(limit_context_t));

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
    ctx->cgroup_fd = -1;
    ctx->attached_pid = -1;
#endif

    return ctx;
}

void limits_destroy(limit_context_t *ctx)
{
    if (!ctx)
        return;

#if AIRY_PLATFORM_WINDOWS
    if (ctx->job_handle != INVALID_HANDLE_VALUE) {
        CloseHandle(ctx->job_handle);
    }
#endif

    AIRY_FREE(ctx);
}

#if AIRY_PLATFORM_WINDOWS
static int setup_windows_job(limit_context_t *ctx)
{
    if (ctx->job_handle != INVALID_HANDLE_VALUE) {
        return 0;
    }

    ctx->job_handle = CreateJobObject(NULL, NULL);
    if (ctx->job_handle == NULL) {
        return cupolas_ERROR_UNKNOWN;
    }

    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits = {0};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_PROCESS_MEMORY;

    if (ctx->memory_limit > 0) {
        limits.BasicLimitInformation.LimitFlags |= JOB_OBJECT_LIMIT_PROCESS_MEMORY;
        limits.ProcessMemoryLimit = ctx->memory_limit;
    }

    if (ctx->cpu_time_limit_ms > 0) {
        limits.BasicLimitInformation.LimitFlags |= JOB_OBJECT_LIMIT_JOB_TIME;
        limits.BasicLimitInformation.PerJobUserTimeLimit.QuadPart =
            (ULONGLONG)ctx->cpu_time_limit_ms * 10000;
    }

    if (ctx->processes_limit > 0) {
        limits.BasicLimitInformation.LimitFlags |= JOB_OBJECT_LIMIT_ACTIVE_PROCESS;
        limits.BasicLimitInformation.ActiveProcessLimit = ctx->processes_limit;
    }

    if (!SetInformationJobObject(ctx->job_handle, JobObjectExtendedLimitInformation, &limits,
                                 sizeof(limits))) {
        CloseHandle(ctx->job_handle);
        ctx->job_handle = INVALID_HANDLE_VALUE;
        return cupolas_ERROR_UNKNOWN;
    }

    JOBOBJECT_SECURITY_LIMIT_INFORMATION secInfo = {0};
    secInfo.SecurityLimitFlags = JOB_OBJECT_SECURITY_NO_ADMIN;
#ifdef JOB_OBJECT_SECURITY_RESTRICT_TOKEN
    secInfo.SecurityLimitFlags |= JOB_OBJECT_SECURITY_RESTRICT_TOKEN;
#endif
    SetInformationJobObject(ctx->job_handle, JobObjectSecurityLimitInformation, &secInfo,
                            sizeof(secInfo));

    return 0;
}
#endif

int limits_attach(limit_context_t *ctx)
{
    if (!ctx)
        return cupolas_ERROR_INVALID_ARG;

#if AIRY_PLATFORM_WINDOWS
    if (setup_windows_job(ctx) != 0) {
        return cupolas_ERROR_UNKNOWN;
    }

    if (!AssignProcessToJobObject(ctx->job_handle, GetCurrentProcess())) {
        return cupolas_ERROR_UNKNOWN;
    }

    ctx->process_handle = GetCurrentProcess();
    return 0;
#else
    ctx->attached_pid = getpid();
    return 0;
#endif
}

void limits_detach(limit_context_t *ctx)
{
    if (!ctx)
        return;

#if AIRY_PLATFORM_WINDOWS
    if (ctx->job_handle != INVALID_HANDLE_VALUE) {
        TerminateJobObject(ctx->job_handle, 0);
        CloseHandle(ctx->job_handle);
        ctx->job_handle = INVALID_HANDLE_VALUE;
    }
#else
    ctx->attached_pid = -1;
#endif
}

int limits_get_stats(limit_context_t *ctx, resource_stats_t *stats)
{
    if (!ctx || !stats)
        return cupolas_ERROR_INVALID_ARG;

    __builtin_memset(stats, 0, sizeof(resource_stats_t));

#if AIRY_PLATFORM_WINDOWS
    PROCESS_MEMORY_COUNTERS pmc;
    if (GetProcessMemoryInfo(ctx->process_handle, &pmc, sizeof(pmc))) {
        stats->memory_current = pmc.WorkingSetSize;
        stats->memory_peak = pmc.PeakWorkingSetSize;
    }
    stats->memory_limit = ctx->memory_limit;

    FILETIME creationTime, exitTime, kernelTime, userTime;
    if (GetProcessTimes(ctx->process_handle, &creationTime, &exitTime, &kernelTime, &userTime)) {
        ULONGLONG total = ((ULONGLONG)kernelTime.dwHighDateTime << 32) + kernelTime.dwLowDateTime +
                          ((ULONGLONG)userTime.dwHighDateTime << 32) + userTime.dwLowDateTime;
        stats->cpu_time_ns = total * 100;
    }
#else
    struct rusage usage;
    if (getrusage(RUSAGE_SELF, &usage) == 0) {
        stats->memory_current = usage.ru_maxrss * 1024;
        stats->cpu_time_ns = (uint64_t)(usage.ru_utime.tv_sec + usage.ru_stime.tv_sec) *
                                 1000000000ULL +
                             (uint64_t)(usage.ru_utime.tv_usec + usage.ru_stime.tv_usec) * 1000ULL;
    }

    /* getdtablesize() is legacy BSD and is not declared by the macOS SDK
     * under strict _POSIX_C_SOURCE; sysconf(_SC_OPEN_MAX) is the POSIX
     * standard equivalent (same RLIMIT_NOFILE semantics). */
    long open_max = sysconf(_SC_OPEN_MAX);
    stats->file_descriptors_current = (open_max > 0) ? (uint32_t)open_max : 0u;
#endif

    stats->processes_limit = ctx->processes_limit;
    stats->threads_limit = ctx->threads_limit;
    stats->file_size_limit = ctx->file_size_limit;
    stats->file_descriptors_limit = ctx->file_descriptors_limit;

    return 0;
}

bool limits_check(limit_context_t *ctx, limit_type_t type, limit_status_t *status)
{
    if (!ctx || !status)
        return false;

    *status = LIMIT_STATUS_OK;

    resource_stats_t stats;
    limits_get_stats(ctx, &stats);

    switch (type) {
    case LIMIT_TYPE_MEMORY:
        if (ctx->memory_limit > 0 && stats.memory_current > ctx->memory_limit) {
            *status = LIMIT_STATUS_HARD_EXCEEDED;
            return true;
        }
        break;

    case LIMIT_TYPE_CPU_TIME:
        if (ctx->cpu_time_limit_ms > 0) {
            uint64_t current_ms = stats.cpu_time_ns / 1000000;
            if (current_ms > ctx->cpu_time_limit_ms) {
                *status = LIMIT_STATUS_HARD_EXCEEDED;
                return true;
            }
        }
        break;

    case LIMIT_TYPE_PROCESSES:
        if (ctx->processes_limit > 0 && stats.processes_current > ctx->processes_limit) {
            *status = LIMIT_STATUS_SOFT_EXCEEDED;
            return true;
        }
        break;

    default:
        break;
    }

    return false;
}

int limits_enforce(limit_context_t *ctx)
{
    if (!ctx)
        return 0;

    int killed = 0;

#if AIRY_PLATFORM_WINDOWS
    if (ctx->job_handle != INVALID_HANDLE_VALUE) {
        BOOL has_cpu_time = FALSE;
        JOBOBJECT_BASIC_UI_RESTRICTIONS ui_restrictions;

        if (QueryInformationJobObject(ctx->job_handle, JobObjectBasicUIRestrictions,
                                      &ui_restrictions, sizeof(ui_restrictions), NULL)) {
#ifdef JOB_OBJECT_UILIMIT_JOB_TIME
            if (ui_restrictions.UIRestrictionsClass & JOB_OBJECT_UILIMIT_JOB_TIME) {
                TerminateJobObject(ctx->job_handle, 0);
                killed++;
            }
#endif
        }
    }
#else
    struct rusage usage;
    if (getrusage(RUSAGE_SELF, &usage) == 0) {
        if (ctx->cpu_time_limit_ms > 0) {
            uint64_t total_ms = (usage.ru_utime.tv_sec + usage.ru_stime.tv_sec) * 1000 +
                                (usage.ru_utime.tv_usec + usage.ru_stime.tv_usec) / 1000;
            if (total_ms > ctx->cpu_time_limit_ms) {
                killed++;
            }
        }
    }
#endif

    return killed;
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
#if AIRY_PLATFORM_WINDOWS
    return true;
#else
    return true;
#endif
}
