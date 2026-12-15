// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file grad_coord_arb.c
 * @brief GRAD 协调器域——失败路径 B 定向仲裁与 B 终裁阶段。
 *
 * C 失败分流（grad_fail_stage）在预算与节点可定位前提下触发 B 定向仲裁
 * （§5.2b.11），B 终裁（grad_arb_stage）严格解析裁决契约并派生 Δk 修补
 * 范围；失败路径上 B 只细化"怎么修"，不翻成功（fail-closed）。
 */

#include "grad_coord.h"
#include "airy_memory.h"
#include "string_compat.h"
#include "logging.h"

#include <stdio.h>
#include <string.h>

void grad_fo_free(grad_fail_out_t *o)
{
    if (!o)
        return;
    if (o->patch) {
        AIRY_FREE(o->patch);
        o->patch = NULL;
    }
    grad_scope_free(&o->scope, &o->scope_count);
    o->tag = GRAD_ARB_TAG_NONE;
    o->arb[0] = '\0';
}

/*
 * 失败路径 B 定向仲裁（§5.2b.11）：装配权威七字段 → 预算判定 → 调用 B
 * → 契约解析 → 缺陷派生 → patch 分流（B 产物为 OWNER）。
 *
 * 返回 AIRY_SUCCESS 且 out->patch==NULL 表示"按 C 模板 patch 继续"：B 未
 * 参与、B 认可 C 的否定、或 B 自身故障（记 arbiter_internal_error）。
 * 失败路径上 B 只细化"怎么修"，不把 C 的否定翻成成功（fail-closed）。
 */
static airy_err_t grad_fail_arb(airy_grad_coordinator_t *coord, const airy_gccp_goal_t *goal,
                                const airy_task_plan_t *plan, uint32_t k,
                                const airy_grad_report_t *report, grad_hist_ring_t *hist,
                                uint64_t round_start_ns, grad_fail_out_t *out)
{
    const airy_task_node_t *fnode = grad_node_find(plan, report->affected_node);
    if (!fnode)
        return AIRY_SUCCESS; /* 节点不可定位 → 不给 B 盲判的机会 */

    int64_t used_ms = (int64_t)((airy_time_monotonic_ns() - round_start_ns) / 1000000ULL);
    if (coord->config.budget.time_ms > 0 && used_ms >= coord->config.budget.time_ms) {
        coord->stats.arbiter_skipped_budget++;
        out->tag = GRAD_ARB_TAG_SKIP_BUDGET;
        snprintf(out->arb, sizeof(out->arb), "skipped_budget");
        grad_progress(coord, 0, "grad_arbiter_failure_skip", "{\"reason\":\"budget\"}");
        return AIRY_SUCCESS;
    }

    char *goal_json = grad_goal_to_json(goal, NULL);
    char *c_report = NULL;
    char *fnode_json = NULL;
    char *nbr_json = NULL;
    char *hist_json = NULL;
    airy_err_t rc = goal_json ? AIRY_SUCCESS : AIRY_ENOMEM;
    if (rc == AIRY_SUCCESS)
        rc = grad_c_report_json(report, &c_report);
    if (rc == AIRY_SUCCESS)
        rc = grad_node_to_json(fnode, &fnode_json);
    if (rc == AIRY_SUCCESS)
        rc = grad_neighbors_to_json(plan, report->affected_node, &nbr_json);
    if (rc == AIRY_SUCCESS)
        rc = grad_hist_to_json(hist->e, hist->n, &hist_json);
    if (rc != AIRY_SUCCESS) {
        AIRY_LOG_WARN("GRAD-B: failure prompt assembly failed (err=%d)", (int)rc);
        AIRY_FREE(goal_json);
        AIRY_FREE(c_report);
        AIRY_FREE(fnode_json);
        AIRY_FREE(nbr_json);
        AIRY_FREE(hist_json);
        return rc;
    }

    grad_arb_fail_in_t in;
    __builtin_memset(&in, 0, sizeof(in));
    in.goal_json = goal_json;
    in.c_report_json = c_report;
    in.failed_node_json = fnode_json;
    in.neighbors_json = nbr_json;
    in.round = k;
    in.round_history_json = hist_json;
    /* §5.2b.9：token 近似统一走 C12 est（ceil(utf8_bytes/3)）；
     * 真实预算上界由 n_ctx_slot 派生，此处仅供 A 历史与统计。 */
    in.token_budget = (int64_t)(grad_ctxb_est(goal_json) + grad_ctxb_est(c_report) +
                                grad_ctxb_est(fnode_json) + grad_ctxb_est(nbr_json) +
                                grad_ctxb_est(hist_json));

    char *verdict = NULL;
    coord->stats.arbiter_failure_calls++;
    airy_err_t aerr = coord->config.s1_failure(&in, &verdict, coord->config.s1_user_data);
    AIRY_FREE(goal_json);
    AIRY_FREE(c_report);
    AIRY_FREE(fnode_json);
    AIRY_FREE(nbr_json);
    AIRY_FREE(hist_json);

    grad_arb_fail_t f;
    __builtin_memset(&f, 0, sizeof(f));
    int parsed = verdict && aerr == AIRY_SUCCESS &&
                 grad_arb_fail_parse(verdict, plan, &f) == AIRY_SUCCESS;
    AIRY_FREE(verdict);
    if (!parsed) {
        /* C-10（0.1.21）：B 不可用与"裁决不合契约"分开记账。err=0 只允许
         * 表示 B 给出了可解析的裁决，不得用来表示"仲裁不可用"；回退 C 模板
         * patch 是显式降级（status=unusable），不是静默成功。 */
        int unusable = (aerr != AIRY_SUCCESS);
        if (unusable)
            coord->stats.arbiter_unavailable++;
        else
            coord->stats.arbiter_invalid++;
        coord->stats.arbiter_internal_error++;
        coord->stats.stage = GRAD_STAGE_ARBITER;
        AIRY_LOG_WARN("GRAD-B: failure arbitration %s (err=%d), C patch kept",
                      unusable ? "unavailable" : "verdict invalid", (int)aerr);
        char ev[256];
        snprintf(ev, sizeof(ev),
                 "{\"fallback\":\"c_patch\",\"status\":\"unusable\",\"err\":%d,"
                 "\"affected_node\":\"%s\",\"round\":%u}",
                 (int)aerr, report->affected_node[0] ? report->affected_node : "", (unsigned)k);
        grad_progress(coord, 0, "grad_arbiter_failure_error", ev);
        return AIRY_SUCCESS;
    }

    if (f.kind == GRAD_VD_ACCEPT) {
        snprintf(out->arb, sizeof(out->arb), "accept");
        grad_arb_fail_free(&f);
        return AIRY_SUCCESS;
    }

    out->tag = GRAD_ARB_TAG_REJECT;
    snprintf(out->arb, sizeof(out->arb), "%s",
             strcmp(f.defect_class, "SEM") == 0 ? "reject(semantic)" : "reject(structural)");

    grad_defect_t *defects = NULL;
    size_t dcount = 0;
    char **scope = NULL;
    size_t scount = 0;
    size_t closure = 0;

    int salvage = f.salvageable;
    if (salvage) {
        rc = grad_arb_fail_defects(&f, &defects, &dcount);
        if (rc == AIRY_SUCCESS)
            rc = grad_patch_scope(plan, defects, dcount, &scope, &scount, &closure);
        if (rc == AIRY_SUCCESS)
            rc = grad_patch_build(k, defects, dcount, (const char *const *)scope, scount,
                                  &out->patch);
    } else {
        rc = AIRY_EINVAL; /* 不可增量：直接整份重绘 */
    }
    grad_arb_fail_free(&f);
    AIRY_FREE(defects);

    if (rc == AIRY_SUCCESS) {
        out->scope = scope;
        out->scope_count = scount;
        coord->stats.arbiter_failure_override++;
        AIRY_LOG_INFO("GRAD-B: failure repair localized (scope=%zu closure=%zu)", scount, closure);
        return AIRY_SUCCESS;
    }

    grad_scope_free(&scope, &scount);
    if (!salvage) {
        AIRY_LOG_WARN("GRAD-B: failure repair not salvageable, full redraw");
    } else if (rc != AIRY_E2BIG) {
        /* salvageable 但 scope 不可定位（含空 scope）：P0-7 负向用例③，
         * 判 patch_invalid 并回退全量重绘，不做无落点的重试。E2BIG 是
         * 闭包超界的正常升级路径，不属 patch_invalid。 */
        AIRY_LOG_WARN("GRAD-B: failure patch_invalid (err=%d), full redraw", (int)rc);
        grad_progress(coord, 0, "grad_patch_invalid", "{\"action\":\"full_redraw\"}");
    }
    rc = grad_patch_full(plan, k, NULL, 0, &out->patch);
    if (rc != AIRY_SUCCESS)
        return rc;
    coord->stats.arbiter_failure_override++;
    return AIRY_SUCCESS;
}

/**
 * @brief C 失败分流：B 定向仲裁（可跳过）→ 回退 C 判据模板 patch。
 *
 * out->patch==NULL 仅在 B 未参与/认可 C/自身故障时出现，此时本函数补齐
 * C 模板 patch 与单节点复验 scope；B 产物路径的 scope 由 B 缺陷闭包决定。
 */
airy_err_t grad_fail_stage(airy_grad_coordinator_t *coord, const airy_gccp_goal_t *goal,
                                  const airy_task_plan_t *plan, uint32_t k,
                                  const airy_grad_report_t *report, grad_hist_ring_t *hist,
                                  uint64_t round_start_ns, grad_fail_out_t *out)
{
    __builtin_memset(out, 0, sizeof(*out));
    out->tag = GRAD_ARB_TAG_NONE;
    snprintf(out->arb, sizeof(out->arb), "accept");

    if (coord->config.s1_failure &&
        grad_arb_fail_wanted(coord->config.arbiter_on_failure, report->error, plan,
                             report->affected_node)) {
        airy_err_t rc = grad_fail_arb(coord, goal, plan, k, report, hist, round_start_ns, out);
        if (rc != AIRY_SUCCESS)
            return rc;
        if (out->patch)
            return AIRY_SUCCESS;
    }

    char *patch = NULL;
    airy_err_t rc = airy_grad_build_patch(report, k, &patch);
    if (rc != AIRY_SUCCESS || !patch)
        return rc != AIRY_SUCCESS ? rc : AIRY_ESERVICE;
    out->patch = patch;
    /* E-03 的 affected_node 为 "aggregate"（非真实节点 ID），"all"/"aggregate"
     * 语义即"全量"：置空 scope 保持全量验证，不做无意义的 scope 空转。 */
    if (report->affected_node[0] && strcmp(report->affected_node, "all") != 0 &&
        strcmp(report->affected_node, "aggregate") != 0) {
        rc = grad_scope_one(report->affected_node, &out->scope, &out->scope_count);
        if (rc != AIRY_SUCCESS) {
            grad_fo_free(out);
            return rc;
        }
    }
    return AIRY_SUCCESS;
}

/*
 * B 终裁阶段：严格解析裁决契约（§5.2b.4）→ θ_B 折让 → Δk 修补分流。
 *
 * 契约违例（arbiter_parse_error）、reject 但 defects 缺失、defect 节点
 * 不可定位（G55 patch_invalid）一律降级"采纳 C 判定"，不得把非法输出当
 * accept；闭包超界（E2BIG）与 force_full 走整份重绘（唯一 full 路径）。
 *
 * @return AIRY_SUCCESS：裁定完成（*out_reject=1 时 patch/scope 为 OWNER）；
 *         AIRY_ENOMEM / AIRY_EUNKNOWN：本轮中止
 */
airy_err_t grad_arb_stage(airy_grad_coordinator_t *coord, const airy_task_plan_t *plan,
                                 uint32_t k, const char *verdict_json, int force_full,
                                 int *out_reject, char **out_patch, char ***out_scope,
                                 size_t *out_scope_count)
{
    *out_reject = 0;
    *out_patch = NULL;
    *out_scope = NULL;
    *out_scope_count = 0;

    grad_verdict_t v;
    __builtin_memset(&v, 0, sizeof(v));
    airy_err_t rc = grad_verdict_parse(verdict_json, plan, &v);
    if (rc != AIRY_SUCCESS) {
        AIRY_LOG_WARN("GRAD-B: arbiter_parse_error (err=%d), deferring to Model C", (int)rc);
        /* C7：无证据/违例裁决单列计数，终态申报为 b_invalid（计划放行，
         * 但语义复核缺失不可并入 converged）。 */
        coord->stats.arbiter_invalid++;
        coord->stats.stage = GRAD_STAGE_ARBITER;
        grad_progress(coord, 0, "grad_arbiter_parse_error", "{\"fallback\":\"accept_c_verdict\"}");
        return AIRY_SUCCESS;
    }

    int objection = (v.kind == GRAD_VD_REJECT || v.e04 == GRAD_E04_FAIL);
    if (!objection || v.confidence < AIRY_GRAD_ARBITER_MIN_CONF) {
        if (objection)
            AIRY_LOG_INFO("GRAD-B: low-confidence objection ignored (conf=%.2f)", v.confidence);
        grad_verdict_free(&v);
        return AIRY_SUCCESS;
    }

    /* 决策④（C13）：opinion 不得丢弃——缺陷条目缺 suggestion 时以
     * opinion 补齐，否则 A 侧只拿到空建议（等于丢失 B 的定位结论）。 */
    for (size_t i = 0; i < v.defect_count; i++) {
        if (!v.defects[i].suggestion[0])
            grad_copy_fld(v.defects[i].suggestion, sizeof(v.defects[i].suggestion), v.opinion);
    }

    int full = force_full;
    char **scope = NULL;
    size_t scope_count = 0;
    if (!full) {
        size_t closure = 0;
        rc = grad_patch_scope(plan, v.defects, v.defect_count, &scope, &scope_count, &closure);
        if (rc == AIRY_E2BIG) {
            full = 1;
        } else if (rc != AIRY_SUCCESS) {
            /* O-47：补丁域构造失败按无效裁决记账，不得并入 converged——
             * accept C 只是放行计划，不是语义复核通过；缺这一笔会让统计
             * 把「复核缺失」误报成「已收敛」。 */
            coord->stats.arbiter_invalid++;
            coord->stats.stage = GRAD_STAGE_ARBITER;
            AIRY_LOG_WARN("GRAD-B: patch_invalid (err=%d defects=%zu), accepting C verdict",
                          (int)rc, v.defect_count);
            grad_progress(coord, 0, "grad_patch_invalid", "{\"fallback\":\"accept_c_verdict\"}");
            grad_verdict_free(&v);
            return AIRY_SUCCESS;
        }
    }

    if (full) {
        AIRY_LOG_WARN("GRAD-B: repair escalated to full redraw (reason=%s)",
                      force_full ? "patch_inconsistent" : "closure_too_large");
        rc = grad_patch_full(plan, k, v.defects, v.defect_count, out_patch);
    } else {
        rc = grad_patch_build(k, v.defects, v.defect_count, (const char *const *)scope,
                              scope_count, out_patch);
    }
    grad_verdict_free(&v);

    if (rc != AIRY_SUCCESS) {
        grad_scope_free(&scope, &scope_count);
        return rc;
    }
    *out_reject = 1;
    *out_scope = scope;
    *out_scope_count = scope_count;
    return AIRY_SUCCESS;
}
