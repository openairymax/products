/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/*
 * workbench_limits_internal.h - 资源限制上下文与平台原生层内部契约
 *
 * 平台实现按编译期二选一：workbench_limits_posix.c（Linux/macOS/其它
 * POSIX）与 workbench_limits_win.c（Windows）。公共层只做配置、判定与
 * 回调编排，OS 限制落盘与用量采集全部收敛在平台层。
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

/* 限制上下文为配置域（setter）、运行时判定域（get_stats/check/enforce）
 * 与平台原生层共用状态：配置域写上限与模式，其余域只读。 */
struct limit_context {
#if AIRY_PLATFORM_WINDOWS
    HANDLE job_handle;
    HANDLE process_handle;
#else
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

    limits_exceeded_callback_t callback;
    void *callback_user_data;
};

/* 平台层：按已配置上限与模式把该项限制落到当前进程/作业；SOFT 模式只
 * 登记配置不改 OS 状态，返回 0。value==0 表示解除该上限。 */
int limits_plat_apply(limit_context_t *ctx, limit_type_t type);

/* 平台层：绑定当前进程为监控目标（POSIX 记录 pid 并同步已配置上限；
 * Windows 建 Job Object、写入上限并绑入当前进程）。 */
int limits_plat_attach(limit_context_t *ctx);

/* 平台层：解绑监控目标（Windows 仅关闭句柄，不终止进程；POSIX 清 pid）。 */
void limits_plat_detach(limit_context_t *ctx);

/* 平台层：释放平台句柄（上下文销毁时调用）。 */
void limits_plat_release(limit_context_t *ctx);

/* 平台层：采集当前/峰值用量，只写 usage 字段，limit 字段由公共层填。 */
void limits_plat_usage(limit_context_t *ctx, resource_stats_t *stats);

/* 平台层：终止监控目标；返回实际中止目标数（0 或 1）。 */
int limits_plat_stop(limit_context_t *ctx);

#endif /* CUPOLAS_WORKBENCH_LIMITS_INTERNAL_H */
