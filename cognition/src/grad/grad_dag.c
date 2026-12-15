// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file grad_dag.c
 * @brief GRAD 验证器 DAG 域——节点索引、确定性 Kahn 拓扑与差分闭包计算。
 *
 * 拓扑排序同时承担 E-02 环检测与 E-01 因果遍历顺序；闭包计算只裁剪
 * E-01/E-03 的节点域，环检测始终覆盖整图。共享接口见 grad_verify_int.h。
 */

#include "grad_verify_int.h"
#include "airy_memory.h"
#include "string_compat.h"

#include <stdio.h>
#include <string.h>

int grad_find_node_index(const airy_task_plan_t *plan, const char *node_id)
{
    if (!plan || !node_id)
        return -1;
    for (size_t i = 0; i < plan->task_plan_node_count; i++) {
        if (plan->task_plan_nodes[i] && plan->task_plan_nodes[i]->task_node_id &&
            strcmp(plan->task_plan_nodes[i]->task_node_id, node_id) == 0) {
            return (int)i;
        }
    }
    return -1;
}

/**
 * @brief Kahn topological sort (deterministic deadlock detection).
 *
 * @param plan [in] Task plan
 * @param topo_order [out] Topological-order node index array (capacity=n, caller AIRY_FREE)
 * @param topo_count [out] Topological-order length (< n means a cycle exists)
 * @param cycle_path [out] Cycle path string (filled when a cycle is found; may be NULL)
 * @return 0 acyclic; -1 cycle exists
 */
int grad_kahn_topo(const airy_task_plan_t *plan, int **out_topo_order, size_t *out_topo_count,
                   char *cycle_path, size_t cycle_cap)
{
    size_t n = plan->task_plan_node_count;
    if (n == 0) {
        *out_topo_order = NULL;
        *out_topo_count = 0;
        return 0;
    }

    size_t *indeg = (size_t *)AIRY_CALLOC(n, sizeof(size_t));
    size_t **adj = (size_t **)AIRY_CALLOC(n, sizeof(size_t *));
    size_t *adj_cap = (size_t *)AIRY_CALLOC(n, sizeof(size_t));
    size_t *adj_cnt = (size_t *)AIRY_CALLOC(n, sizeof(size_t));
    int *topo = (int *)AIRY_MALLOC(n * sizeof(int));
    if (!indeg || !adj || !adj_cap || !adj_cnt || !topo) {
        if (indeg)
            AIRY_FREE(indeg);
        if (adj)
            AIRY_FREE(adj);
        if (adj_cap)
            AIRY_FREE(adj_cap);
        if (adj_cnt)
            AIRY_FREE(adj_cnt);
        if (topo)
            AIRY_FREE(topo);
        return -2; /* ENOMEM */
    }

    for (size_t v = 0; v < n; v++) {
        airy_task_node_t *node = plan->task_plan_nodes[v];
        if (!node)
            continue;
        for (size_t d = 0; d < node->task_node_depends_count; d++) {
            int pred_idx = grad_find_node_index(plan, node->task_node_depends_on[d]);
            if (pred_idx < 0)
                continue;
            indeg[v]++;
            if (adj_cnt[pred_idx] >= adj_cap[pred_idx]) {
                size_t new_cap = adj_cap[pred_idx] ? adj_cap[pred_idx] * 2 : 4;
                size_t *new_adj = (size_t *)AIRY_REALLOC(adj[pred_idx], new_cap * sizeof(size_t));
                if (!new_adj) {

                    for (size_t k = 0; k < n; k++)
                        if (adj[k])
                            AIRY_FREE(adj[k]);
                    AIRY_FREE(adj);
                    AIRY_FREE(adj_cap);
                    AIRY_FREE(adj_cnt);
                    AIRY_FREE(indeg);
                    AIRY_FREE(topo);
                    return -2;
                }
                adj[pred_idx] = new_adj;
                adj_cap[pred_idx] = new_cap;
            }
            adj[pred_idx][adj_cnt[pred_idx]++] = v;
        }
    }

    size_t queue_cap = n;
    size_t *queue = (size_t *)AIRY_MALLOC(queue_cap * sizeof(size_t));
    if (!queue) {
        for (size_t k = 0; k < n; k++)
            if (adj[k])
                AIRY_FREE(adj[k]);
        AIRY_FREE(adj);
        AIRY_FREE(adj_cap);
        AIRY_FREE(adj_cnt);
        AIRY_FREE(indeg);
        AIRY_FREE(topo);
        return -2;
    }
    size_t head = 0, tail = 0;
    for (size_t v = 0; v < n; v++) {
        if (indeg[v] == 0)
            queue[tail++] = v;
    }

    size_t processed = 0;
    while (head < tail) {
        size_t u = queue[head++];
        topo[processed++] = (int)u;
        for (size_t k = 0; k < adj_cnt[u]; k++) {
            size_t v = adj[u][k];
            if (--indeg[v] == 0)
                queue[tail++] = v;
        }
    }

    int has_cycle = (processed < n) ? -1 : 0;
    if (has_cycle && cycle_path && cycle_cap > 0) {

        size_t cycle_node = 0;
        for (size_t v = 0; v < n; v++) {
            if (indeg[v] > 0) {
                cycle_node = v;
                break;
            }
        }

        char tmp[1024];
        size_t off = 0;
        size_t cur = cycle_node;
        size_t visited_guard = 0;
        int cycle_closed = 0;
        while (visited_guard++ < n) {
            airy_task_node_t *node = plan->task_plan_nodes[cur];
            if (!node || !node->task_node_id)
                break;
            int wrote = snprintf(tmp + off, sizeof(tmp) - off, "%s%s", off ? " -> " : "",
                                 node->task_node_id);
            if (wrote <= 0 || off + (size_t)wrote >= sizeof(tmp))
                break;
            off += (size_t)wrote;

            int next = -1;
            for (size_t d = 0; d < node->task_node_depends_count; d++) {
                int pi = grad_find_node_index(plan, node->task_node_depends_on[d]);
                if (pi >= 0 && indeg[pi] > 0) {
                    next = pi;
                    break;
                }
            }
            if (next < 0)
                break;
            if (next == (int)cycle_node) {

                char tmp2[1536];
                snprintf(tmp2, sizeof(tmp2), "%s -> %s", tmp,
                         plan->task_plan_nodes[cycle_node]->task_node_id);
                if (strlen(tmp2) < cycle_cap) {
                    snprintf(cycle_path, cycle_cap, "%s", tmp2);
                    cycle_closed = 1;
                }
                break;
            }
            cur = (size_t)next;
        }
        /* 兜底仅当闭环未闭合时使用（walk 路径缺回边，不得覆盖完整闭环） */
        if (!cycle_closed && off < cycle_cap)
            snprintf(cycle_path, cycle_cap, "%s", tmp);
    }

    for (size_t k = 0; k < n; k++)
        if (adj[k])
            AIRY_FREE(adj[k]);
    AIRY_FREE(adj);
    AIRY_FREE(adj_cap);
    AIRY_FREE(adj_cnt);
    AIRY_FREE(indeg);
    AIRY_FREE(queue);

    if (has_cycle) {
        AIRY_FREE(topo);
        *out_topo_order = NULL;
        *out_topo_count = 0;
        return -1;
    }

    *out_topo_order = topo;
    *out_topo_count = processed;
    return 0;
}

int grad_in_closure(const int *closure, size_t closure_count, int idx)
{
    for (size_t i = 0; i < closure_count; i++) {
        if (closure[i] == idx)
            return 1;
    }
    return 0;
}

/**
 * @brief Compute the differential verification closure: scope nodes +
 *        their dependency predecessors + their direct successors.
 *
 * Closure rules (GRAD V3.0 §6.4 first-order closure):
 *   - the changed nodes themselves
 *   - all dependency predecessors of changed nodes (verify input source chain)
 *   - direct successors of changed nodes (verify downstream consumers
 *     are not broken)
 * Used only to trim the node scope for E-01/E-03; E-02 cycle detection
 * needs the whole graph (kept full).
 *
 * @param plan [in] Task plan
 * @param scope_nodes [in] Changed node ID array
 * @param scope_count [in] Number of changed nodes
 * @param out_closure [out] Closure node index array (AIRY_MALLOC, caller frees)
 * @param out_count [out] Closure size
 * @return 0 success; -1 invalid arguments; -2 ENOMEM
 */
static int grad_closure_impl(const airy_task_plan_t *plan, const char *const *scope_nodes,
                             size_t scope_count, int **out_closure, size_t *out_count);

airy_err_t grad_compute_closure(const airy_task_plan_t *plan, const char *const *scope_nodes,
                                size_t scope_count, int **out_closure, size_t *out_count)
{
    if (!plan || !out_closure || !out_count)
        return AIRY_EINVAL;
    *out_closure = NULL;
    *out_count = 0;
    return grad_closure_impl(plan, scope_nodes, scope_count, out_closure, out_count) == 0
               ? AIRY_SUCCESS
               : AIRY_ENOMEM;
}

static int grad_closure_impl(const airy_task_plan_t *plan, const char *const *scope_nodes,
                             size_t scope_count, int **out_closure, size_t *out_count)
{
    size_t n = plan->task_plan_node_count;
    if (n == 0) {
        *out_closure = NULL;
        *out_count = 0;
        return 0;
    }

    int *closure = (int *)AIRY_CALLOC(n, sizeof(int));
    int *in_set = (int *)AIRY_CALLOC(n, sizeof(int));
    if (!closure || !in_set) {
        if (closure)
            AIRY_FREE(closure);
        if (in_set)
            AIRY_FREE(in_set);
        return -2;
    }
    size_t count = 0;

    for (size_t s = 0; s < scope_count; s++) {
        int idx = grad_find_node_index(plan, scope_nodes[s]);
        if (idx < 0 || in_set[idx])
            continue;
        in_set[idx] = 1;
        closure[count++] = idx;
    }

    /* 一阶闭包：scope + 传递前驱 + scope 的直接后继。后继扩展必须以
     * scope 原集合为准（先快照），否则前驱的兄弟节点与同趟级联都会被
     * 吸进来，修补域被无谓放大。 */
    int *snap = (int *)AIRY_CALLOC(n, sizeof(int));
    if (!snap) {
        AIRY_FREE(closure);
        AIRY_FREE(in_set);
        return -2;
    }
    AIRY_MEMCPY(snap, in_set, n * sizeof(int));

    int changed = 1;
    while (changed) {
        changed = 0;
        for (size_t i = 0; i < count; i++) {
            airy_task_node_t *node = plan->task_plan_nodes[closure[i]];
            if (!node)
                continue;
            for (size_t d = 0; d < node->task_node_depends_count; d++) {
                int pi = grad_find_node_index(plan, node->task_node_depends_on[d]);
                if (pi >= 0 && !in_set[pi]) {
                    in_set[pi] = 1;
                    closure[count++] = pi;
                    changed = 1;
                }
            }
        }
    }

    for (size_t v = 0; v < n; v++) {
        airy_task_node_t *node = plan->task_plan_nodes[v];
        if (!node || in_set[v])
            continue;
        for (size_t d = 0; d < node->task_node_depends_count; d++) {
            int pi = grad_find_node_index(plan, node->task_node_depends_on[d]);
            if (pi >= 0 && snap[pi]) {
                in_set[v] = 1;
                closure[count++] = (int)v; /* size_t→int 收窄显式化（C4267） */
                break;
            }
        }
    }

    AIRY_FREE(snap);
    AIRY_FREE(in_set);
    *out_closure = closure;
    *out_count = count;
    return 0;
}
