// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file dpolicy_internal.h
 * @brief Dynamic Policy Engine 内部共享契约（仅 src/policy 内可见）。
 *
 * 拆分布局：生命周期与 CRUD（dynamic_policy_engine.c）/ 规则评估域
 * （dpolicy_eval.c）/ 版本管理（dpolicy_version.c）/ JSON 导入导出
 * （dpolicy_json.c）。
 * epoch 单调递增为引擎 SSoT（commit/rollback +1），PEP 缓存以其为失效键。
 */

#ifndef CUPOLAS_DPOLICY_INTERNAL_H
#define CUPOLAS_DPOLICY_INTERNAL_H

#include "airy_memory.h"
#include "dynamic_policy_engine.h"
#include "platform.h"

#include <stddef.h>
#include <stdint.h>

/* ── 引擎内部结构 ─────────────────────────────────────────────────── */

struct dpolicy_engine_s {
    dpolicy_conflict_strategy_t strategy;
    /* 运行集：check_permission 评估的唯一规则源（epoch SSoT 保护其变更） */
    dpolicy_rule_t *rules;
    size_t rule_count;
    size_t rule_cap;
    /* 暂存集（两段式生效）：policy.load 装载、policy.activate 提交到运行集。
     * load 不改变运行裁决与 epoch；activate 原子替换 + 版本固化 + epoch+1。 */
    dpolicy_rule_t *staged;
    size_t staged_count;
    size_t staged_cap;
    int staged_valid;
    /* 版本历史：每 commit/rollback 深拷贝快照，[0] 为最早，最近在尾 */
    dpolicy_version_t versions[DPOLICY_MAX_VERSIONS];
    size_t version_count;
    uint64_t epoch;
    /* canary 灰度会话：ops 缺席即旁路；shadow 为旧集深拷贝（回滚锚点），
     * shadow_active 期间 evaluate 按 route 分流且 epoch 不变 */
    const dpolicy_canary_ops_t *canary;
    dpolicy_rule_t *shadow;
    size_t shadow_count;
    size_t shadow_cap;
    int shadow_active;
    /* 观测双集评估的先后交替位（奇偶抵消缓存预热顺序偏差） */
    uint32_t obs_seq;
    dpolicy_change_callback_t cb;
    void *cb_ud;
    airy_mtx_t lock;
};

/* ── 跨文件共享内部函数（dpol_ 前缀防静态库符号冲突） ─────────────── */

void dpol_rule_free(dpolicy_rule_t *r);
void dpol_rule_copy(dpolicy_rule_t *dst, const dpolicy_rule_t *src);

/* glob 匹配（* 任意序列），规则评估与冲突重叠判定共用 */
int dpol_pat_match(const char *pat, const char *text);

void dpol_version_free(dpolicy_version_t *v);
/* 深拷贝当前规则集到版本快照，失败返回 -1 */
int dpol_ver_snapshot(dpolicy_engine_t *e, dpolicy_version_t *v, const char *desc,
                      const char *by);

/* 变更回调（锁外调用约定由各触发点保证） */
void dpol_fire_change(dpolicy_engine_t *e, dpolicy_change_type_t type, const char *rule_id,
                      const char *old_json, const char *new_json, const char *by);

/* 锁内版本固化：快照当前运行集 → 版本历史 + epoch+1（commit/activate 共用） */
int dpol_commit_locked(dpolicy_engine_t *e, const char *description);

/* canary 灰度会话机制（dpolicy_canary.c；除 source 外均须锁内调用） */
int dpol_can_gate(dpolicy_engine_t *e, dpolicy_canary_kind_t kind);
/* 评估源选择：route==0 走旧集（shadow），否则运行集（热路径，锁内调用）。
 * live 输出 1 表示裁决取自运行集（灰度会话进行中即新集） */
void dpol_can_source(const dpolicy_engine_t *e, const char *subject, const char *action,
                     const char *resource, const dpolicy_rule_t **rules, size_t *count,
                     int *live);
/* 裁决观测上报（锁内调用）：无会话或无 observe 回调即空操作 */
void dpol_can_obs(const dpolicy_engine_t *e, uint64_t live_ns, uint64_t old_ns, int diverge);
/* 旧集深拷入 shadow（canary activate 前置；失败 shadow 不变） */
int dpol_can_snap(dpolicy_engine_t *e);
/* 释放 shadow 并结束会话（promote/rollback/destroy 共用） */
void dpol_can_free(dpolicy_engine_t *e);

#endif /* CUPOLAS_DPOLICY_INTERNAL_H */
