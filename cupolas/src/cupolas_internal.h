/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
 * SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0
 */

/**
 * @file cupolas_internal.h
 * @brief 安全穹顶门面内部共享：初始化配置、全局组件句柄与执行面锁。
 *
 * 仅门面实现文件（cupolas.c 生命周期、cupolas_api.c 查询/净化、
 * cupolas_exec.c 命令执行）包含本头。对外契约仍是 cupolas.h，
 * 守护进程与二次开发方不得依赖此处的状态布局。
 */

#ifndef CUPOLAS_INTERNAL_H
#define CUPOLAS_INTERNAL_H

#include "atomic_compat.h"
#include "cupolas.h"
#include "platform.h"

#include "audit/audit.h"
#include "guards/guard_integration.h"
#include "permission/permission.h"
#include "sanitizer/sanitizer.h"
#include "workbench/workbench.h"

#include <stdbool.h>

#define CUPOLAS_DEFAULT_AUDIT_MAX_FILE_SIZE (10 * 1024 * 1024)
#define CUPOLAS_DEFAULT_AUDIT_MAX_FILES 5
#define CUPOLAS_CONFIG_PATH_MAX 512
#define CUPOLAS_GUARD_MAX_RESULTS 8

typedef struct {
    char permission_rules_path[CUPOLAS_CONFIG_PATH_MAX];
    char audit_log_dir[CUPOLAS_CONFIG_PATH_MAX];
} cupolas_internal_config_t;

/**
 * @brief 穹顶全局状态：组件句柄与两把锁的生命周期由 cupolas_init/cleanup 持有。
 *
 * lock 保护 initialized 与句柄字段的建立/回收；exec_lock 管执行面——
 * 命令执行持读锁（可并发），cleanup 持写锁等待在途命令退出后再回收
 * workbench，阻塞的子进程等待因此不占用 lock。
 */
typedef struct {
    int initialized;
    cupolas_internal_config_t config;
    permission_engine_t *perm;
    sanitizer_t *san;
    workbench_t *wb;
    audit_logger_t *audit;
    airy_mtx_t lock;
    airy_rwlock_t exec_lock;
} cupolas_state_t;

extern cupolas_state_t g_cupolas;

/**
 * @brief 守卫聚合层阻断判定：中风险及以上且建议 BLOCK/ISOLATE/TERMINATE 即拦。
 * @return true 表示应阻断本次操作
 */
bool dome_guard_deny(const guard_context_t *ctx);

#endif /* CUPOLAS_INTERNAL_H */
