// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file grad_guard.c
 * @brief GRAD 验证器护栏域——E-04 目的漂移的确定性与语义两级复核。
 *
 * 确定性路径要求护栏节点产出与目标关键词双向子串重叠；语义路径经注入
 * 回调复核同义/上下位漂移，无后端时 fail-closed 计入降级。共享接口见
 * grad_verify_int.h。
 */

#include "grad_verify_int.h"
#include "text_utils.h"

#include <stdio.h>
#include <string.h>

/**
 * @brief E-04 purpose-drift guard check (deterministic, 0.1.20 C5).
 *
 * Extracts lowercased keywords from the goal endpoint text and requires
 * every judgeable invariant_guard node's outputs to share entity overlap
 * with at least one keyword (bidirectional substring match). A guard node
 * whose outputs mention nothing the goal mentions protects entities the
 * goal never asked for — purpose drift. `artifact:` signatures are
 * references, not artifact names, so they are not judgeable evidence:
 * when no guard node carries a real signature the verdict is SKIP
 * (guard_state = NONE, n_degraded++) rather than FAIL — rejecting here
 * would fail closed on missing evidence instead of on real drift.
 * Without a goal (or without keywords or guard nodes) the check is not
 * applicable: guard_state = NONE, and only invariant_guards counting
 * remains (semantic layer B still owns the fine-grained verdict).
 *
 * Whole-graph domain (E-03 alike): drift is a plan-level property, so
 * scope mode still inspects every guard node (fail-closed).
 */
#define GUARD_KW_MAX 24

/* `artifact:` 前缀是产物引用签名，不承载可比较的产物名。 */
static int grad_ref_sig(const char *sig)
{
    return strncmp(sig, "artifact:", 9) == 0;
}

void grad_check_guard(const airy_task_plan_t *plan, const airy_gccp_goal_t *goal,
                      airy_grad_report_t *report)
{
    report->guard_state = AIRY_GRAD_GUARD_NONE;
    if (!goal || !goal->goal_endpoint || report->invariant_guards == 0)
        return;
    char *keywords[GUARD_KW_MAX];
    size_t kw_count = airy_text_keywords(goal->goal_endpoint, keywords, GUARD_KW_MAX);
    if (kw_count == 0)
        return;
    size_t judged = 0;
    int fail = 0;
    for (size_t i = 0; i < plan->task_plan_node_count && !fail; i++) {
        airy_task_node_t *node = plan->task_plan_nodes[i];
        if (!node || !node->task_node_invariant_guard)
            continue;
        int overlap = 0;
        int weighable = 0;
        for (size_t o = 0; o < node->task_node_outputs_count && !overlap; o++) {
            const char *sig = node->task_node_outputs[o];
            if (!sig || !sig[0] || grad_ref_sig(sig))
                continue;
            weighable = 1;
            for (size_t k = 0; k < kw_count; k++) {
                if (strstr(sig, keywords[k]) || strstr(keywords[k], sig)) {
                    overlap = 1;
                    break;
                }
            }
        }
        if (!weighable)
            continue;
        judged++;
        if (!overlap) {
            snprintf(report->affected_node, sizeof(report->affected_node), "%s",
                     node->task_node_id ? node->task_node_id : "?");
            report->errors |= AIRY_GRAD_ERR_BIT(AIRY_GRAD_E04_GUARD_DRIFT);
            fail = 1;
        }
    }
    airy_text_kw_free(keywords, kw_count);
    if (judged == 0) {
        report->n_degraded++;
        return;
    }
    report->guard_state = fail ? AIRY_GRAD_GUARD_FAIL : AIRY_GRAD_GUARD_PASS;
}

/**
 * @brief E-04 语义级复核（O-99）。
 *
 * 确定性 purpose-drift 仅做关键词重叠，无法识别同义/上下位漂移。此路径
 * 对每个 invariant_guard 节点调用注入的模型/嵌入相似度回调：
 *   - 返回 1：语义一致（PASS）
 *   - 返回 0：语义漂移（FAIL）
 *   - 返回 -1 或回调为 NULL（无后端）：fail-closed，按漂移处理并计入
 *     n_degraded，绝不因缺少证据放行。
 */
void grad_check_guard_semantic(const airy_task_plan_t *plan, const airy_gccp_goal_t *goal,
                               airy_grad_semantic_fn semantic_fn, void *semantic_ctx,
                               airy_grad_report_t *report)
{
    if (!goal || !goal->goal_endpoint || report->invariant_guards == 0)
        return;

    int judged = 0;
    int fail = 0;
    for (size_t i = 0; i < plan->task_plan_node_count; i++) {
        airy_task_node_t *node = plan->task_plan_nodes[i];
        if (!node || !node->task_node_invariant_guard)
            continue;
        judged++;
        int verdict = -1;
        if (semantic_fn)
            verdict = semantic_fn(semantic_ctx, goal, plan, node->task_node_id);
        if (verdict < 0) {
            /* 无后端/未知：fail-closed */
            report->n_degraded++;
            fail = 1;
        } else if (verdict == 0) {
            fail = 1;
        }
        if (fail) {
            if (report->affected_node[0] == '\0')
                snprintf(report->affected_node, sizeof(report->affected_node), "%s",
                         node->task_node_id ? node->task_node_id : "?");
            report->errors |= AIRY_GRAD_ERR_BIT(AIRY_GRAD_E04_GUARD_DRIFT);
            break;
        }
    }
    if (judged > 0)
        report->guard_state = fail ? AIRY_GRAD_GUARD_FAIL : AIRY_GRAD_GUARD_PASS;
}
