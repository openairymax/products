// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file grad_verify_int.h
 * @brief GRAD 验证器内部域间契约：DAG 拓扑/闭包、确定性判据与护栏检查。
 *
 * 自 grad_verifier.c 拆出的验证器域协作面（0.1.21 G24），仅限
 * src/grad 内部包含；对外 ABI、五判据优先级排序与流水编排保留在
 * grad_verifier.c，公开声明仍由 grad_verifier.h 承载。
 */

#ifndef GRAD_VERIFY_INT_H
#define GRAD_VERIFY_INT_H

#include "grad_verifier.h"

int grad_find_node_index(const airy_task_plan_t *plan, const char *node_id);
int grad_kahn_topo(const airy_task_plan_t *plan, int **out_topo_order, size_t *out_topo_count,
                   char *cycle_path, size_t cycle_cap);
int grad_in_closure(const int *closure, size_t closure_count, int idx);
int grad_check_causal(const airy_task_plan_t *plan, const int *topo, size_t topo_count,
                      const int *closure, size_t closure_count, airy_grad_report_t *report);
int grad_check_resource(const airy_task_plan_t *plan, const airy_grad_budget_t *budget,
                        const int *closure, size_t closure_count, airy_grad_report_t *report);
void grad_check_guard(const airy_task_plan_t *plan, const airy_gccp_goal_t *goal,
                      airy_grad_report_t *report);
void grad_check_guard_semantic(const airy_task_plan_t *plan, const airy_gccp_goal_t *goal,
                               airy_grad_semantic_fn semantic_fn, void *semantic_ctx,
                               airy_grad_report_t *report);

#endif /* GRAD_VERIFY_INT_H */
