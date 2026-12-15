// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file grad_verifier.c
 * @brief GRAD 确定性验证器主单元——公开 ABI、判据优先级排序与流水编排。
 *
 * 五判据按 E-02 → E-01 → E-03 → E-04 → E-05 顺序写错误位图，单值裁决
 * 按 E-02 > E-05 > E-01 > E-03 > E-04 取最高优先（元数据完备性先于因果
 * 判定）。DAG 拓扑/闭包见 grad_dag.c，E-01/E-03 见 grad_causal.c，
 * E-04 确定性与语义复核见 grad_guard.c；内部契约见 grad_verify_int.h。
 */

#include "grad_verifier.h"
#include "grad_verify_int.h"
#include "airy_memory.h"

#include <stdio.h>

#ifdef AIRY_HAS_CJSON
#include <cjson/cJSON.h>
#endif

airy_grad_error_t grad_err_rank(uint32_t errors)
{
    if (errors & AIRY_GRAD_ERR_BIT(AIRY_GRAD_E02_DEADLOCK))
        return AIRY_GRAD_E02_DEADLOCK;
    if (errors & AIRY_GRAD_ERR_BIT(AIRY_GRAD_E05_VERIFY_INSUFFICIENT))
        return AIRY_GRAD_E05_VERIFY_INSUFFICIENT;
    if (errors & AIRY_GRAD_ERR_BIT(AIRY_GRAD_E01_CAUSAL_BREAK))
        return AIRY_GRAD_E01_CAUSAL_BREAK;
    if (errors & AIRY_GRAD_ERR_BIT(AIRY_GRAD_E03_RESOURCE_OVER))
        return AIRY_GRAD_E03_RESOURCE_OVER;
    if (errors & AIRY_GRAD_ERR_BIT(AIRY_GRAD_E04_GUARD_DRIFT))
        return AIRY_GRAD_E04_GUARD_DRIFT;
    return AIRY_GRAD_OK;
}

/**
 * @brief Shared verification pipeline (full or scope, with optional goal).
 *
 * Execution order E-02 → E-01 → E-03 → E-04 → E-05 fills the errors
 * bitmap and the report detail of the first hit; the single-value
 * verdict is then chosen by priority E-02 > E-05 > E-01 > E-03 > E-04
 * (metadata completeness gates causal judgment — complete the metadata
 * first, then judge causality). The optional semantic pass (with_semantic,
 * G-04) runs before the single-value verdict is chosen, so the ranked
 * verdict always reflects the final errors bitmap.
 */
static void grad_semantic_tail(const airy_task_plan_t *plan, const airy_gccp_goal_t *goal,
                               int with_semantic, airy_grad_semantic_fn semantic_fn,
                               void *semantic_ctx, airy_grad_report_t *report)
{
    if (with_semantic)
        grad_check_guard_semantic(plan, goal, semantic_fn, semantic_ctx, report);
    report->error = grad_err_rank(report->errors);
}

static airy_err_t grad_verify_impl(const airy_task_plan_t *plan, const airy_grad_budget_t *budget,
                                   const airy_gccp_goal_t *goal, const char *const *scope_nodes,
                                   size_t scope_count, int with_semantic,
                                   airy_grad_semantic_fn semantic_fn, void *semantic_ctx,
                                   airy_grad_report_t *report)
{
    if (!plan || !report)
        return AIRY_EINVAL;

    __builtin_memset(report, 0, sizeof(airy_grad_report_t));

    if (plan->task_plan_node_count == 0 || !plan->task_plan_nodes) {
        grad_semantic_tail(plan, goal, with_semantic, semantic_fn, semantic_ctx, report);
        return AIRY_SUCCESS;
    }

    for (size_t i = 0; i < plan->task_plan_node_count; i++) {
        if (plan->task_plan_nodes[i] && plan->task_plan_nodes[i]->task_node_invariant_guard)
            report->invariant_guards++;
    }

    int *topo = NULL;
    size_t topo_count = 0;
    int kahn_ret =
        grad_kahn_topo(plan, &topo, &topo_count, report->cycle_path, sizeof(report->cycle_path));
    if (kahn_ret == -2)
        return AIRY_ENOMEM;
    if (kahn_ret == -1) {
        report->errors |= AIRY_GRAD_ERR_BIT(AIRY_GRAD_E02_DEADLOCK);
        grad_semantic_tail(plan, goal, with_semantic, semantic_fn, semantic_ctx, report);
        return AIRY_SUCCESS;
    }

    int *closure = NULL;
    size_t closure_count = 0;
    if (scope_nodes && scope_count > 0) {
        airy_err_t cl_ret =
            grad_compute_closure(plan, scope_nodes, scope_count, &closure, &closure_count);
        if (cl_ret != AIRY_SUCCESS) {
            AIRY_FREE(topo);
            return cl_ret;
        }

        if (closure_count == 0) {
            AIRY_FREE(closure);
            closure = NULL;
        }
    }

    int causal_ret = grad_check_causal(plan, topo, topo_count, closure, closure_count, report);
    AIRY_FREE(topo);
    if (causal_ret == -2) {
        if (closure)
            AIRY_FREE(closure);
        return AIRY_ENOMEM;
    }

    grad_check_resource(plan, budget, closure, closure_count, report);
    grad_check_guard(plan, goal, report);

    /* E-05 元数据覆盖（any 语义，J-05 等式）：参与集内任一节点元数据
     * 不全即拒。因果遍历恒全覆盖参与集，causal 侧条件防御保留。 */
    size_t participating = 0;
    if (closure) {
        participating = closure_count;
    } else {
        for (size_t i = 0; i < plan->task_plan_node_count; i++)
            if (plan->task_plan_nodes[i])
                participating++;
    }
    if (report->causal_checked < participating || report->metadata_ok < participating) {
        report->errors |= AIRY_GRAD_ERR_BIT(AIRY_GRAD_E05_VERIFY_INSUFFICIENT);
        if (report->affected_node[0] == '\0')
            snprintf(report->affected_node, sizeof(report->affected_node), "all");
    }
    if (closure)
        AIRY_FREE(closure);

    grad_semantic_tail(plan, goal, with_semantic, semantic_fn, semantic_ctx, report);

    return AIRY_SUCCESS;
}

airy_err_t airy_grad_verify_plan_g(const airy_task_plan_t *plan, const airy_grad_budget_t *budget,
                                   const airy_gccp_goal_t *goal, airy_grad_report_t *report)
{
    return grad_verify_impl(plan, budget, goal, NULL, 0, 0, NULL, NULL, report);
}

airy_err_t airy_grad_verify_plan(const airy_task_plan_t *plan, const airy_grad_budget_t *budget,
                                 airy_grad_report_t *report)
{
    return airy_grad_verify_plan_g(plan, budget, NULL, report);
}

airy_err_t airy_grad_verify_scope_g(const airy_task_plan_t *plan, const airy_grad_budget_t *budget,
                                    const airy_gccp_goal_t *goal, const char *const *scope_nodes,
                                    size_t scope_count, airy_grad_report_t *report)
{
    return grad_verify_impl(plan, budget, goal, scope_nodes, scope_count, 0, NULL, NULL, report);
}

airy_err_t airy_grad_verify_scope(const airy_task_plan_t *plan, const airy_grad_budget_t *budget,
                                  const char *const *scope_nodes, size_t scope_count,
                                  airy_grad_report_t *report)
{
    return airy_grad_verify_scope_g(plan, budget, NULL, scope_nodes, scope_count, report);
}

airy_err_t airy_grad_verify_plan_semantic_g(const airy_task_plan_t *plan,
                                            const airy_grad_budget_t *budget,
                                            const airy_gccp_goal_t *goal,
                                            airy_grad_semantic_fn semantic_fn,
                                            void *semantic_ctx,
                                            airy_grad_report_t *report)
{
    return grad_verify_impl(plan, budget, goal, NULL, 0, 1, semantic_fn, semantic_ctx, report);
}

airy_err_t airy_grad_verify_scope_semantic_g(const airy_task_plan_t *plan,
                                             const airy_grad_budget_t *budget,
                                             const airy_gccp_goal_t *goal,
                                             const char *const *scope_nodes,
                                             size_t scope_count,
                                             airy_grad_semantic_fn semantic_fn,
                                             void *semantic_ctx,
                                             airy_grad_report_t *report)
{
    return grad_verify_impl(plan, budget, goal, scope_nodes, scope_count, 1, semantic_fn,
                            semantic_ctx, report);
}

const char *airy_grad_error_str(airy_grad_error_t err)
{
    switch (err) {
    case AIRY_GRAD_OK:
        return "OK";
    case AIRY_GRAD_E01_CAUSAL_BREAK:
        return "E-01 causal break: input not produced by any predecessor";
    case AIRY_GRAD_E02_DEADLOCK:
        return "E-02 deadlock: dependency cycle detected (not a DAG)";
    case AIRY_GRAD_E03_RESOURCE_OVER:
        return "E-03 resource overrun: aggregate cost exceeds budget";
    case AIRY_GRAD_E05_VERIFY_INSUFFICIENT:
        return "E-05 verify insufficient: node metadata incomplete in participating set";
    case AIRY_GRAD_E04_GUARD_DRIFT:
        return "E-04 purpose drift: guard node outputs share no overlap with goal";
    default:
        return "UNKNOWN";
    }
}

airy_err_t airy_grad_report_to_json(const airy_grad_report_t *report, char **out_json)
{
    if (!report || !out_json)
        return AIRY_EINVAL;
    *out_json = NULL;

#ifdef AIRY_HAS_CJSON
    cJSON *root = cJSON_CreateObject();
    if (!root)
        return AIRY_ENOMEM;
    cJSON_AddNumberToObject(root, "error", (double)report->error);
    cJSON_AddStringToObject(root, "error_desc", airy_grad_error_str(report->error));
    cJSON_AddStringToObject(root, "affected_node", report->affected_node);
    cJSON_AddStringToObject(root, "missing_artifact", report->missing_artifact);
    cJSON_AddStringToObject(root, "cycle_path", report->cycle_path);
    cJSON_AddNumberToObject(root, "cost_sum_ms", (double)report->cost_sum_ms);
    cJSON_AddNumberToObject(root, "cost_sum_mb", (double)report->cost_sum_mb);
    cJSON_AddNumberToObject(root, "checked_nodes", (double)report->checked_nodes);
    cJSON_AddNumberToObject(root, "skipped_nodes", (double)report->skipped_nodes);
    cJSON_AddNumberToObject(root, "invariant_guards", (double)report->invariant_guards);
    cJSON_AddNumberToObject(root, "errors", (double)report->errors);
    cJSON_AddNumberToObject(root, "causal_checked", (double)report->causal_checked);
    cJSON_AddNumberToObject(root, "cost_checked", (double)report->cost_checked);
    cJSON_AddNumberToObject(root, "metadata_ok", (double)report->metadata_ok);
    cJSON_AddNumberToObject(root, "guard_state", (double)report->guard_state);
    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!json)
        return AIRY_ENOMEM;
    *out_json = json;
    return AIRY_SUCCESS;
#else

    size_t cap = 768;
    char *buf = (char *)AIRY_MALLOC(cap);
    if (!buf)
        return AIRY_ENOMEM;
    int n = snprintf(buf, cap,
                     "{\"error\":%d,\"error_desc\":\"%s\",\"affected_node\":\"%s\","
                     "\"cost_sum_ms\":%lld,\"cost_sum_mb\":%lld,\"checked_nodes\":%u,"
                     "\"skipped_nodes\":%u,\"invariant_guards\":%u,\"errors\":%u,"
                     "\"causal_checked\":%u,\"cost_checked\":%u,\"metadata_ok\":%u,"
                     "\"guard_state\":%u,\"n_degraded\":%u}",
                     (int)report->error, airy_grad_error_str(report->error), report->affected_node,
                     (long long)report->cost_sum_ms, (long long)report->cost_sum_mb,
                     (unsigned)report->checked_nodes, (unsigned)report->skipped_nodes,
                     (unsigned)report->invariant_guards, (unsigned)report->errors,
                     (unsigned)report->causal_checked, (unsigned)report->cost_checked,
                     (unsigned)report->metadata_ok, (unsigned)report->guard_state,
                     (unsigned)report->n_degraded);
    if (n <= 0 || (size_t)n >= cap) {
        AIRY_FREE(buf);
        return AIRY_EUNKNOWN;
    }
    *out_json = buf;
    return AIRY_SUCCESS;
#endif
}
