/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/*
 *
 * workbench_limits_internal.h - 资源限制上下文内部契约
 */

#ifndef CUPOLAS_WORKBENCH_LIMITS_INTERNAL_H
#define CUPOLAS_WORKBENCH_LIMITS_INTERNAL_H

#include "workbench_limits.h"

#include "platform.h"

#if AIRY_PLATFORM_WINDOWS
#include <windows.h>
#else
#include <sys/types.h>
#include <unistd.h>
#endif

/* 限制上下文为配置域（setter）与统计/执行域（get_stats/check/enforce）共用
 * 的唯一状态载体：配置域写入上限与模式，统计域只读。 */
struct limit_context {
#if AIRY_PLATFORM_WINDOWS
    HANDLE job_handle;
    HANDLE process_handle;
#else
    int cgroup_fd;
    pid_t attached_pid;
#endif

    size_t memory_limit;
    uint32_t cpu_time_limit_ms;
    uint32_t cpu_weight;
    uint32_t processes_limit;
    uint32_t threads_limit;
    size_t file_size_limit;
    uint32_t file_descriptors_limit;

    limit_mode_t memory_mode;
    limit_mode_t cpu_time_mode;
    limit_mode_t cpu_weight_mode;
    limit_mode_t processes_mode;
    limit_mode_t threads_mode;
    limit_mode_t file_size_mode;
    limit_mode_t file_descriptors_mode;

    resource_stats_t stats;
    limits_exceeded_callback_t callback;
    void *callback_user_data;
};

#endif /* CUPOLAS_WORKBENCH_LIMITS_INTERNAL_H */
