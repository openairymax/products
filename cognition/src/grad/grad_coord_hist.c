// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file grad_coord_hist.c
 * @brief GRAD 协调器域——计划等价判定、修补 scope 所有权与轮次历史环。
 *
 * 计划等价（C-8 做法③）决定本轮 patch 是否为空；轮次历史环承载 J-16
 * 无进展检测与 A/B 共用缺陷序列。共享接口见 grad_coord.h。
 */

#include "grad_coord.h"
#include "airy_memory.h"
#include "string_compat.h"

#include <stdio.h>
#include <string.h>

/* Δk 修补 scope 所有权：顶层数组 + 元素（可重复调用） */
void grad_scope_free(char ***scope, size_t *count)
{
    if (!scope || !*scope) {
        if (count)
            *count = 0;
        return;
    }
    for (size_t i = 0; i < *count; i++)
        AIRY_FREE((*scope)[i]);
    AIRY_FREE(*scope);
    *scope = NULL;
    *count = 0;
}

/* 单节点 scope（C 判据 patch 的复验入口） */
airy_err_t grad_scope_one(const char *id, char ***out_scope, size_t *out_count)
{
    *out_scope = (char **)AIRY_CALLOC(1, sizeof(char *));
    if (!*out_scope)
        return AIRY_ENOMEM;
    (*out_scope)[0] = AIRY_STRDUP(id);
    if (!(*out_scope)[0]) {
        AIRY_FREE(*out_scope);
        *out_scope = NULL;
        return AIRY_ENOMEM;
    }
    *out_count = 1;
    return AIRY_SUCCESS;
}

/* 计划内按 id 查节点（失败节点全文注入的前提；查不到即 B 盲判，须跳过） */
const airy_task_node_t *grad_node_find(const airy_task_plan_t *plan, const char *id)
{
    if (!plan || !id || !id[0])
        return NULL;
    for (size_t i = 0; i < plan->task_plan_node_count; i++) {
        const airy_task_node_t *n = plan->task_plan_nodes[i];
        if (n && n->task_node_id && strcmp(n->task_node_id, id) == 0)
            return n;
    }
    return NULL;
}

/* 字符串集合等价（depends/inputs/outputs 顺序不承载语义） */
static int grad_set_eq(char *const *a, size_t an, char *const *b, size_t bn)
{
    if (an != bn)
        return 0;
    for (size_t i = 0; i < an; i++) {
        const char *s = a[i] ? a[i] : "";
        int hit = 0;
        for (size_t j = 0; j < bn; j++) {
            if (strcmp(s, b[j] ? b[j] : "") == 0) {
                hit = 1;
                break;
            }
        }
        if (!hit)
            return 0;
    }
    return 1;
}

static int grad_str_eq(const char *a, const char *b)
{
    return strcmp(a ? a : "", b ? b : "") == 0;
}

/**
 * @brief C-8 做法③：修补轮产物与旧计划结构等价 → 本轮 patch 为空。
 *
 * 空 patch 本身就是零信息增益，不应再消耗下一轮生成与四验。节点按 id
 * 对齐（顺序不承载语义），depends/inputs/outputs 按集合比较。
 */
int grad_plan_same(const airy_task_plan_t *a, const airy_task_plan_t *b)
{
    if (!a || !b || a->task_plan_node_count != b->task_plan_node_count)
        return 0;
    for (size_t i = 0; i < a->task_plan_node_count; i++) {
        const airy_task_node_t *x = a->task_plan_nodes[i];
        if (!x)
            return 0;
        const airy_task_node_t *y = grad_node_find(b, x->task_node_id);
        if (!y)
            return 0;
        if (!grad_str_eq(x->task_node_handler_name, y->task_node_handler_name) ||
            !grad_str_eq(x->task_node_params, y->task_node_params) ||
            x->task_node_kind != y->task_node_kind ||
            x->task_node_priority != y->task_node_priority ||
            x->task_node_timeout_ms != y->task_node_timeout_ms ||
            x->task_node_failed != y->task_node_failed ||
            !grad_str_eq(x->task_node_goal, y->task_node_goal) ||
            !grad_str_eq(x->task_node_agent_role, y->task_node_agent_role))
            return 0;
        if (!grad_set_eq(x->task_node_depends_on, x->task_node_depends_count,
                         y->task_node_depends_on, y->task_node_depends_count) ||
            !grad_set_eq(x->task_node_inputs, x->task_node_inputs_count,
                         y->task_node_inputs, y->task_node_inputs_count) ||
            !grad_set_eq(x->task_node_outputs, x->task_node_outputs_count,
                         y->task_node_outputs, y->task_node_outputs_count))
            return 0;
        if (x->task_node_cost_time_ms != y->task_node_cost_time_ms ||
            x->task_node_cost_mem_mb != y->task_node_cost_mem_mb)
            return 0;
        /* 目的漂移（E-04）修补改变的是节点的守卫标记，节点图可能逐字不变；
         * 不比较该字段就会把一次合法修补误判成空 patch 而提前停环。 */
        if (x->task_node_invariant_guard != y->task_node_invariant_guard)
            return 0;
    }
    return 1;
}

void grad_hist_clr(grad_round_hist_t *h)
{
    if (!h)
        return;
    grad_scope_free(&h->scope, &h->scope_count);
    h->round = 0;
    h->codes[0] = '\0';
}

void grad_hist_free(grad_hist_ring_t *r)
{
    if (!r)
        return;
    for (size_t i = 0; i < r->n; i++)
        grad_hist_clr(&r->e[i]);
    r->n = 0;
}

/**
 * @brief 追加一轮 C 失败记录（codes 为 C 缺陷码，scope 为本轮修补范围）。
 *
 * scope 深拷贝：调用方的 delta_scope 仍属下一轮验证，不得移交所有权。
 */
airy_err_t grad_hist_push(grad_hist_ring_t *r, uint32_t round, airy_grad_error_t code,
                                 const char *const *scope, size_t scope_count)
{
    if (r->n >= GRAD_ARBITER_MAX_HISTORY) {
        grad_hist_clr(&r->e[0]);
        for (size_t i = 1; i < r->n; i++)
            r->e[i - 1] = r->e[i];
        r->n--;
    }
    grad_round_hist_t *slot = &r->e[r->n];
    __builtin_memset(slot, 0, sizeof(*slot));
    slot->round = round;
    snprintf(slot->codes, sizeof(slot->codes), "%s", grad_error_code(code));
    if (scope_count) {
        slot->scope = (char **)AIRY_CALLOC(scope_count, sizeof(char *));
        if (!slot->scope)
            return AIRY_ENOMEM;
        for (size_t i = 0; i < scope_count; i++) {
            slot->scope[i] = AIRY_STRDUP(scope[i] ? scope[i] : "");
            if (!slot->scope[i]) {
                grad_hist_clr(slot);
                return AIRY_ENOMEM;
            }
            slot->scope_count++;
        }
    }
    r->n++;
    return AIRY_SUCCESS;
}

/* 两轮"同一缺陷 + 同一范围"（集合语义，顺序无关） */
static int grad_hist_same(const grad_round_hist_t *a, const grad_round_hist_t *b)
{
    if (strcmp(a->codes, b->codes) != 0)
        return 0;
    if (a->scope_count != b->scope_count)
        return 0;
    for (size_t i = 0; i < a->scope_count; i++) {
        int hit = 0;
        for (size_t j = 0; j < b->scope_count; j++) {
            if (strcmp(a->scope[i], b->scope[j]) == 0) {
                hit = 1;
                break;
            }
        }
        if (!hit)
            return 0;
    }
    return 1;
}

/** @brief J-16 无进展：连续两轮缺陷码序列与修补范围完全相同。 */
int grad_hist_stall(const grad_hist_ring_t *r)
{
    return r && r->n >= 2 && grad_hist_same(&r->e[r->n - 2], &r->e[r->n - 1]);
}
