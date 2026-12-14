// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file workbench_limits_win.c
 * @brief 资源限制 Windows 平台层（Job Object 约束 + Win32 用量观测）。
 *
 * 内存、CPU 时间与活动进程数通过 Job Object 硬约束；CPU 权重映射到进程
 * 优先级类。线程数、文件大小与描述符在本平台没有 Job 级内核上限，只做
 * 观测并由监控层判定/执行，不伪称内核约束。解绑仅关闭 Job 句柄，不终止
 * 已绑定的自身进程。
 */

#include "workbench_limits_internal.h"

#include "security/cupolas_error.h"

#include <psapi.h>
#include <tlhelp32.h>

static int win_job_sync(limit_context_t *ctx, limit_type_t type)
{
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION info;
    DWORD size = (DWORD)sizeof(info);
    if (!QueryInformationJobObject(ctx->job_handle, JobObjectExtendedLimitInformation, &info,
                                   size, NULL))
        return cupolas_ERROR_IO;

    if (type == LIMIT_TYPE_MEMORY) {
        info.BasicLimitInformation.LimitFlags &= ~((DWORD)JOB_OBJECT_LIMIT_PROCESS_MEMORY);
        if (ctx->memory_mode != LIMIT_MODE_SOFT && ctx->memory_limit > 0) {
            info.BasicLimitInformation.LimitFlags |= JOB_OBJECT_LIMIT_PROCESS_MEMORY;
            info.ProcessMemoryLimit = (SIZE_T)ctx->memory_limit;
        } else {
            info.ProcessMemoryLimit = 0;
        }
    } else if (type == LIMIT_TYPE_CPU_TIME) {
        info.BasicLimitInformation.LimitFlags &= ~((DWORD)JOB_OBJECT_LIMIT_JOB_TIME);
        if (ctx->cpu_time_mode != LIMIT_MODE_SOFT && ctx->cpu_time_limit_ms > 0) {
            info.BasicLimitInformation.LimitFlags |= JOB_OBJECT_LIMIT_JOB_TIME;
            info.BasicLimitInformation.PerJobUserTimeLimit.QuadPart =
                (ULONGLONG)ctx->cpu_time_limit_ms * 10000ULL;
        } else {
            info.BasicLimitInformation.PerJobUserTimeLimit.QuadPart = 0;
        }
    } else if (type == LIMIT_TYPE_PROCESSES) {
        info.BasicLimitInformation.LimitFlags &= ~((DWORD)JOB_OBJECT_LIMIT_ACTIVE_PROCESS);
        if (ctx->processes_mode != LIMIT_MODE_SOFT && ctx->processes_limit > 0) {
            info.BasicLimitInformation.LimitFlags |= JOB_OBJECT_LIMIT_ACTIVE_PROCESS;
            info.BasicLimitInformation.ActiveProcessLimit = ctx->processes_limit;
        } else {
            info.BasicLimitInformation.ActiveProcessLimit = 0;
        }
    } else {
        return 0;
    }

    if (!SetInformationJobObject(ctx->job_handle, JobObjectExtendedLimitInformation, &info,
                                 (DWORD)sizeof(info)))
        return cupolas_ERROR_IO;
    return 0;
}

static DWORD weight_class(uint32_t weight)
{
    if (weight <= 2500)
        return BELOW_NORMAL_PRIORITY_CLASS;
    if (weight <= 5000)
        return NORMAL_PRIORITY_CLASS;
    if (weight <= 7500)
        return ABOVE_NORMAL_PRIORITY_CLASS;
    return HIGH_PRIORITY_CLASS;
}

int limits_plat_apply(limit_context_t *ctx, limit_type_t type)
{
    if (type == LIMIT_TYPE_CPU_WEIGHT) {
        if (ctx->cpu_weight_mode == LIMIT_MODE_SOFT || ctx->cpu_weight == 0)
            return 0;
        return SetPriorityClass(ctx->process_handle, weight_class(ctx->cpu_weight)) ? 0
                                                                                    : cupolas_ERROR_PERMISSION;
    }
    if (ctx->job_handle == INVALID_HANDLE_VALUE)
        return 0;
    return win_job_sync(ctx, type);
}

int limits_plat_attach(limit_context_t *ctx)
{
    if (ctx->job_handle != INVALID_HANDLE_VALUE)
        return 0;

    HANDLE job = CreateJobObjectA(NULL, NULL);
    if (!job)
        return cupolas_ERROR_UNKNOWN;
    ctx->job_handle = job;

    static const limit_type_t k_job[] = {LIMIT_TYPE_MEMORY, LIMIT_TYPE_CPU_TIME,
                                         LIMIT_TYPE_PROCESSES};
    for (size_t i = 0; i < sizeof(k_job) / sizeof(k_job[0]); i++) {
        int ret = win_job_sync(ctx, k_job[i]);
        if (ret != 0) {
            ctx->job_handle = INVALID_HANDLE_VALUE;
            CloseHandle(job);
            return ret;
        }
    }
    if (!AssignProcessToJobObject(job, ctx->process_handle)) {
        ctx->job_handle = INVALID_HANDLE_VALUE;
        CloseHandle(job);
        return cupolas_ERROR_PERMISSION;
    }
    return 0;
}

void limits_plat_detach(limit_context_t *ctx)
{
    if (ctx->job_handle != INVALID_HANDLE_VALUE) {
        CloseHandle(ctx->job_handle);
        ctx->job_handle = INVALID_HANDLE_VALUE;
    }
}

void limits_plat_release(limit_context_t *ctx)
{
    limits_plat_detach(ctx);
}

int limits_plat_stop(limit_context_t *ctx)
{
    if (ctx->job_handle == INVALID_HANDLE_VALUE)
        return 0;
    return TerminateJobObject(ctx->job_handle, 1) ? 1 : 0;
}

static uint32_t win_child_procs(DWORD self_pid)
{
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE)
        return 1;
    PROCESSENTRY32A pe;
    pe.dwSize = sizeof(pe);
    uint32_t count = 1;
    if (Process32FirstA(snap, &pe)) {
        do {
            if (pe.th32ParentProcessID == self_pid)
                count++;
        } while (Process32NextA(snap, &pe));
    }
    CloseHandle(snap);
    return count;
}

static uint32_t win_thread_count(DWORD self_pid)
{
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE)
        return 0;
    THREADENTRY32 te;
    te.dwSize = sizeof(te);
    uint32_t count = 0;
    if (Thread32First(snap, &te)) {
        do {
            if (te.th32OwnerProcessID == self_pid)
                count++;
        } while (Thread32Next(snap, &te));
    }
    CloseHandle(snap);
    return count;
}

static uint32_t win_proc_count(const limit_context_t *ctx)
{
    if (ctx->job_handle != INVALID_HANDLE_VALUE) {
        JOBOBJECT_BASIC_ACCOUNTING_INFORMATION acct;
        if (QueryInformationJobObject(ctx->job_handle, JobObjectBasicAccountingInformation,
                                      &acct, (DWORD)sizeof(acct), NULL) &&
            acct.ActiveProcesses > 0)
            return (uint32_t)acct.ActiveProcesses;
    }
    return win_child_procs(GetCurrentProcessId());
}

static size_t win_file_size(void)
{
    HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    if (out == NULL || out == INVALID_HANDLE_VALUE)
        return 0;
    if (GetFileType(out) != FILE_TYPE_DISK)
        return 0;
    LARGE_INTEGER size;
    if (!GetFileSizeEx(out, &size) || size.QuadPart < 0)
        return 0;
    return (size_t)size.QuadPart;
}

void limits_plat_usage(limit_context_t *ctx, resource_stats_t *stats)
{
    PROCESS_MEMORY_COUNTERS pmc;
    if (GetProcessMemoryInfo(ctx->process_handle, &pmc, (DWORD)sizeof(pmc))) {
        stats->memory_current = (size_t)pmc.WorkingSetSize;
        stats->memory_peak = (size_t)pmc.PeakWorkingSetSize;
    }

    FILETIME create_time;
    FILETIME exit_time;
    FILETIME kernel_time;
    FILETIME user_time;
    if (GetProcessTimes(ctx->process_handle, &create_time, &exit_time, &kernel_time,
                        &user_time)) {
        ULARGE_INTEGER kt;
        ULARGE_INTEGER ut;
        kt.LowPart = kernel_time.dwLowDateTime;
        kt.HighPart = kernel_time.dwHighDateTime;
        ut.LowPart = user_time.dwLowDateTime;
        ut.HighPart = user_time.dwHighDateTime;
        stats->cpu_time_ns = (kt.QuadPart + ut.QuadPart) * 100ULL;
    }

    DWORD self_pid = GetCurrentProcessId();
    stats->processes_current = win_proc_count(ctx);
    stats->threads_current = win_thread_count(self_pid);
    DWORD handles = 0;
    if (GetProcessHandleCount(ctx->process_handle, &handles))
        stats->file_descriptors_current = (uint32_t)handles;
    stats->file_size_current = win_file_size();
}
