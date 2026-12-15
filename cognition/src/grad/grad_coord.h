// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file grad_coord.h
 * @brief GRAD 协调器域私有契约：状态布局、仲裁分流产物与跨编译单元协作接口。
 *
 * 自 grad_coordinator.c 拆出的协调器域共享面（0.1.21 G24），仅限
 * src/grad 内部包含，不进入公开头文件；机制/策略边界仍由 grad.h 与
 * grad_internal.h 承载。
 */

#ifndef GRAD_COORD_H
#define GRAD_COORD_H

#include "grad_internal.h"

struct airy_grad_coordinator {
    airy_grad_config_t config;
    airy_grad_stats_t stats;
    airy_grad_round_t *rounds;
    size_t rounds_capacity;
    size_t rounds_count;
    int active;
};

/* 本轮 patch 来源，决定 s2_plan 产物如何落回计划 */
typedef enum {
    GRAD_PATCH_C = 0, /**< C 判据 patch：整份替换（允许增删节点） */
    GRAD_PATCH_INCR,  /**< B verdict Δk：scope 内合并 + frozen 逐字段校验 */
    GRAD_PATCH_FULL   /**< B 升级整份重绘：整份替换（唯一 full 路径） */
} grad_pmode_t;

/* 失败路径仲裁来源（A 侧历史 arbiter 字段与统计计数共用） */
typedef enum {
    GRAD_ARB_TAG_NONE = 0,    /**< B 未参与（策略关闭/节点不可定位） */
    GRAD_ARB_TAG_ACCEPT,      /**< B 认可 C 的否定，沿用 C 模板 patch */
    GRAD_ARB_TAG_REJECT,      /**< B 定向驳回，patch 由 B 缺陷派生 */
    GRAD_ARB_TAG_SKIP_BUDGET  /**< 预算不足跳过仲裁 */
} grad_arb_tag_t;

/** @brief 失败路径分流产物（patch/scope 为 OWNER，整体移交调用方）。 */
typedef struct grad_fail_out {
    char *patch;
    char **scope;
    size_t scope_count;
    grad_arb_tag_t tag;
    char arb[32]; /**< A 侧历史 arbiter 字段（accept/reject(...)/skipped_budget） */
} grad_fail_out_t;

/** @brief A/B 共享的轮次历史环（保留最近 GRAD_ARBITER_MAX_HISTORY 条）。 */
typedef struct grad_hist_ring {
    grad_round_hist_t e[GRAD_ARBITER_MAX_HISTORY];
    size_t n;
} grad_hist_ring_t;

airy_err_t grad_record_round(airy_grad_coordinator_t *coord, const airy_grad_round_t *round);
void grad_free_rounds(airy_grad_coordinator_t *coord);
void grad_progress(airy_grad_coordinator_t *coord, int level, const char *event, const char *data);
uint64_t grad_plan_digest(const airy_task_plan_t *plan);
void grad_emit_reject_scope(airy_grad_coordinator_t *coord, uint32_t round,
                            const char *code, char *const *scope, size_t scope_count);
const char *grad_error_code(airy_grad_error_t e);
void grad_scope_free(char ***scope, size_t *count);
airy_err_t grad_scope_one(const char *id, char ***out_scope, size_t *out_count);
void grad_fo_free(grad_fail_out_t *o);
const airy_task_node_t *grad_node_find(const airy_task_plan_t *plan, const char *id);
int grad_plan_same(const airy_task_plan_t *a, const airy_task_plan_t *b);
void grad_hist_clr(grad_round_hist_t *h);
void grad_hist_free(grad_hist_ring_t *r);
airy_err_t grad_hist_push(grad_hist_ring_t *r, uint32_t round, airy_grad_error_t code,
                          const char *const *scope, size_t scope_count);
int grad_hist_stall(const grad_hist_ring_t *r);
airy_err_t grad_fail_stage(airy_grad_coordinator_t *coord, const airy_gccp_goal_t *goal,
                           const airy_task_plan_t *plan, uint32_t k,
                           const airy_grad_report_t *report, grad_hist_ring_t *hist,
                           uint64_t round_start_ns, grad_fail_out_t *out);
airy_err_t grad_arb_stage(airy_grad_coordinator_t *coord, const airy_task_plan_t *plan,
                          uint32_t k, const char *verdict_json, int force_full,
                          int *out_reject, char **out_patch, char ***out_scope,
                          size_t *out_scope_count);

#endif /* GRAD_COORD_H */
