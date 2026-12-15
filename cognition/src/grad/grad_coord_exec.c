// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file grad_coord_exec.c
 * @brief GRAD 协调器域——计划级批判环执行主体（airy_grad_coordinator_execute）。
 *
 * 循环时序与差分熵缩减语义见 grad_coordinator.c；本件只承载执行环本身，
 * 失败分流、仲裁与历史环均委托同域兄弟件，以守单文件行数上限。
 */

#include "grad_coord.h"
#include "airy_memory.h"
#include "string_compat.h"
#include "logging.h"

#include <stdio.h>
#include <string.h>

airy_err_t airy_grad_coordinator_execute(airy_grad_coordinator_t *coord,
                                         const airy_gccp_goal_t *goal,
                                         const airy_task_plan_t *seed_plan,
                                         airy_task_plan_t **out_plan, airy_grad_stats_t *out_stats)
{
    if (!coord || !out_plan)
        return AIRY_EINVAL;
    *out_plan = NULL;

    if (coord->active) {
        AIRY_LOG_ERROR("GRAD: coordinator already active (reentrancy not allowed)");
        return AIRY_EBUSY;
    }
    coord->active = 1;
    uint64_t start_ns = airy_time_monotonic_ns();

    grad_free_rounds(coord);
    __builtin_memset(&coord->stats, 0, sizeof(airy_grad_stats_t));

    /* Round 0 plan: prefer the caller-provided seed_plan (BORROW, not
     * freed); when absent, let model A generate a skeleton. */
    airy_task_plan_t *plan = NULL;
    int plan_owned = 0;
    airy_err_t err = AIRY_SUCCESS;
    /* q8a：记录循环提前 break 的根因（服务错误/OOM/JSON 解析 vs 迭代耗尽）。
     * 此前 build_patch/s2_plan 失败统一归因为 ETIMEDOUT，调用方无法区分
     * "真未收敛"与"服务故障"，只能一律转人工评审而无法重试/降级。 */
    airy_err_t loop_err = AIRY_SUCCESS;
    if (seed_plan) {
        plan = (airy_task_plan_t *)seed_plan; /* BORROW */
    } else {

        err = coord->config.s2_plan(goal, NULL, &plan, coord->config.s2_user_data);
        if (err != AIRY_SUCCESS || !plan) {
            AIRY_LOG_ERROR("GRAD: S2 skeleton generation failed (err=%d)", (int)err);
            coord->stats.stage = GRAD_STAGE_GEN;
            coord->active = 0;
            /* C-8：终态归因不得因早退丢失——stats 必须与错误码一同上报，
             * 否则调用方只见错误码、stage 归 NONE（读起来像"全链通过"）。 */
            if (out_stats)
                *out_stats = coord->stats;
            return err ? err : AIRY_ESERVICE;
        }
        plan_owned = 1;
    }

    AIRY_LOG_INFO("GRAD: initial plan ready (nodes=%zu owned=%d)",
                  plan ? plan->task_plan_node_count : 0, plan_owned);

    /* 2.3.14 决策链可见性：计划就绪（seed 或 S2 骨架生成完成） */
    {
        char pb[96];
        snprintf(pb, sizeof(pb), "{\"nodes\":%zu,\"owned\":%d}",
                 plan ? plan->task_plan_node_count : 0, plan_owned);
        grad_progress(coord, 0, "grad_s2_done", pb);
    }

    /* Δ_k differential scope: round 0 verifies the whole plan; later rounds
     * verify only the previous rejection patch's affected_scope (Δ_k) plus
     * its first-order closure, resolved inside the verifier (F8/F9). */
    char **delta_scope = NULL;
    size_t delta_scope_count = 0;
    /* patch_inconsistent 后的下一轮：跳过增量 scope，强制整份重绘 */
    int force_full = 0;
    /* C13 决策③：A/B 共享的失败轮次环（仅 C 失败轮入环，J-16 依据末两条） */
    grad_hist_ring_t hist;
    __builtin_memset(&hist, 0, sizeof(hist));
    /* C-8 做法③：本轮修补产物是否与旧计划等价（空 patch，零信息增益）；
     * 由本轮末尾记录、下一轮停止判定消费——第 2 轮即停并判 degraded。 */
    int patch_empty = 0;
    uint32_t k = 0;
    for (k = 0; k < coord->config.max_iterations; k++) {
        grad_pmode_t pmode = GRAD_PATCH_C;
        /* 本轮起始时刻：失败路径 B 预算判定（arbiter_skipped_budget）基准 */
        uint64_t round_start_ns = airy_time_monotonic_ns();
        int no_prog = 0;
        airy_grad_report_t report;
        __builtin_memset(&report, 0, sizeof(report));

        /* Step 2/4: model C four-way verification (differential entropy
         * reduction: only Δ_k and its first-order closure; first round
         * delta_scope_count=0 → full verification) */
        {
            char pb[128];
            snprintf(pb, sizeof(pb), "{\"round\":%u,\"scope_nodes\":%zu}", (unsigned)k,
                     delta_scope_count);
            grad_progress(coord, 0, "grad_verify_start", pb);
        }
        /* C5（0.1.20）：透传 goal，启用确定性 E-04 purpose-drift 守卫
         * （guard 节点 outputs 与 goal 关键词实体交集判定）。
         * O-99（0.1.21）：注入语义复核回调时改走语义档——确定性关键词
         * 交集之上叠加模型 B 的语义裁决（无回调则维持原确定性路径）。 */
        if (coord->config.semantic_fn) {
            err = airy_grad_verify_scope_semantic_g(
                plan, &coord->config.budget, goal, (const char *const *)delta_scope,
                delta_scope_count, coord->config.semantic_fn, coord->config.semantic_user_data,
                &report);
        } else {
            err = airy_grad_verify_scope_g(plan, &coord->config.budget, goal,
                                           (const char *const *)delta_scope, delta_scope_count,
                                           &report);
        }
        if (err != AIRY_SUCCESS && err != AIRY_EINVAL) {
            AIRY_LOG_WARN("GRAD: verify failed (err=%d), aborting loop", (int)err);
            coord->stats.stage = GRAD_STAGE_VERIFY;
            loop_err = err;
            break;
        }
        {
            char pb[128];
            snprintf(pb, sizeof(pb), "{\"round\":%u,\"error\":\"%s\",\"node\":\"%s\"}",
                     (unsigned)k, airy_grad_error_str(report.error),
                     report.affected_node[0] ? report.affected_node : "-");
            grad_progress(coord, 0, "grad_verify_done", pb);
        }

        /* scope 复用窗口关闭：本轮验证已消费，下一轮 scope 由本轮裁定重填 */
        grad_scope_free(&delta_scope, &delta_scope_count);

        /* C-10（0.1.21）：节点级归因随每轮验证刷新——stage 说哪一步，
         * affected_node 说哪个节点；跨层错误 data 直接取此处，不另设来源。 */
        snprintf(coord->stats.affected_node, sizeof(coord->stats.affected_node), "%s",
                 report.affected_node);

        airy_grad_round_t round;
        __builtin_memset(&round, 0, sizeof(round));
        round.iteration = k;
        round.error = report.error;
        snprintf(round.error_desc, sizeof(round.error_desc), "%s",
                 airy_grad_error_str(report.error));
        snprintf(round.affected_node, sizeof(round.affected_node), "%s", report.affected_node);
        round.verified_scope = report.causal_checked;
        round.total_nodes = plan->task_plan_node_count;
        round.patch_json = NULL;

        switch (report.error) {
        case AIRY_GRAD_OK:
            coord->stats.converged = 1;
            break;
        case AIRY_GRAD_E01_CAUSAL_BREAK:
            coord->stats.e01_count++;
            coord->stats.rejections++;
            break;
        case AIRY_GRAD_E02_DEADLOCK:
            coord->stats.e02_count++;
            coord->stats.rejections++;
            break;
        case AIRY_GRAD_E03_RESOURCE_OVER:
            coord->stats.e03_count++;
            coord->stats.rejections++;
            break;
        case AIRY_GRAD_E05_VERIFY_INSUFFICIENT:
            coord->stats.e05_count++;
            coord->stats.rejections++;
            break;
        case AIRY_GRAD_E04_GUARD_DRIFT:
            coord->stats.e04_count++;
            coord->stats.rejections++;
            break;
        default:
            break;
        }

        if (report.error == AIRY_GRAD_OK) {

            if (coord->config.s1_arbiter) {
                char *verdict = NULL;
                grad_progress(coord, 0, "grad_arbiter_start", "{\"round\":\"final\"}");
                airy_err_t arb_err = coord->config.s1_arbiter(goal, &report, plan, &verdict,
                                                              coord->config.s1_user_data);
                {
                    char pb[96];
                    snprintf(pb, sizeof(pb), "{\"verdict\":\"%s\"}",
                             (arb_err == AIRY_SUCCESS && verdict) ? "reported" : "accepted");
                    grad_progress(coord, 0, "grad_arbiter_done", pb);
                }
                if (arb_err == AIRY_SUCCESS && verdict) {
                    int reject = 0;
                    /* 契约强校验 + θ_B 折让 + Δk 分流（§5.2b.3/§5.2b.4） */
                    err = grad_arb_stage(coord, plan, k, verdict, force_full, &reject,
                                         &round.patch_json, &delta_scope, &delta_scope_count);
                    AIRY_FREE(verdict);
                    if (err != AIRY_SUCCESS) {
                        coord->stats.stage = GRAD_STAGE_ARBITER;
                        loop_err = err;
                        break;
                    }
                    force_full = 0;
                    if (reject) {
                        /* Contextual rejection: overturn C's "verification
                         * passed", reset convergence, repair Δk or full. */
                        coord->stats.converged = 0;
                        coord->stats.rejections++;
                        pmode = delta_scope_count ? GRAD_PATCH_INCR : GRAD_PATCH_FULL;
                        grad_emit_reject_scope(coord, k, "B-REJECT", delta_scope,
                                               delta_scope_count);
                    } else {
                        coord->stats.converged = 1;
                    }
                } else {
                    /* C7 R4：成功路径 B 缺席/故障（ERANGE 预算弃权、ENOMEM、
                     * 服务故障）显式降级。C 的确定性判定仍然成立（B 语义本就
                     * 是上下文复核），但此前静默吞掉——B 故障在事件流不可归因。 */
                    coord->stats.arbiter_unavailable++;
                    coord->stats.stage = GRAD_STAGE_ARBITER;
                    char ab[96];
                    snprintf(ab, sizeof(ab), "{\"round\":%u,\"err\":%d}", (unsigned)k,
                             (int)arb_err);
                    grad_progress(coord, 1, "grad_arbiter_unavailable", ab);
                }
            }
            if (coord->stats.converged) {
                /* Record this round (grad_record_round already copied a
                 * patch_json copy), then free the original patch_json to
                 * avoid a leak (B final-reject scenario). */
                grad_record_round(coord, &round);
                if (round.patch_json) {
                    AIRY_FREE(round.patch_json);
                    round.patch_json = NULL;
                }
                break;
            }
            if (!round.patch_json) {

                coord->stats.converged = 1;
                grad_record_round(coord, &round);
                break;
            }
        } else {
            /* C 失败路径（C13）：B 定向仲裁优先，B 未参与/认可 C/自身故障
             * 时回退 C 判据模板 patch；B 的 Δk 产物为 OWNER。 */
            grad_fail_out_t fo;
            err = grad_fail_stage(coord, goal, plan, k, &report, &hist, round_start_ns, &fo);
            if (err != AIRY_SUCCESS) {
                AIRY_LOG_WARN("GRAD: failure stage failed (err=%d)", (int)err);
                coord->stats.stage = GRAD_STAGE_VERIFY;
                loop_err = err;
                break;
            }
            round.patch_json = fo.patch;
            fo.patch = NULL;
            grad_scope_free(&delta_scope, &delta_scope_count);
            delta_scope = fo.scope;
            delta_scope_count = fo.scope_count;
            fo.scope = NULL;
            fo.scope_count = 0;
            pmode = (fo.tag == GRAD_ARB_TAG_REJECT)
                        ? (delta_scope_count ? GRAD_PATCH_INCR : GRAD_PATCH_FULL)
                        : GRAD_PATCH_C;
            if (grad_hist_push(&hist, k, report.error, (const char *const *)delta_scope,
                               delta_scope_count) == AIRY_SUCCESS) {
                if (coord->config.round_note_cb) {
                    grad_round_note_t note;
                    __builtin_memset(&note, 0, sizeof(note));
                    note.round = k;
                    note.codes = grad_error_code(report.error);
                    note.scope = (const char *const *)delta_scope;
                    note.scope_count = delta_scope_count;
                    note.arbiter = fo.arb;
                    (void)coord->config.round_note_cb(coord->config.round_note_user_data, &note);
                }
                no_prog = grad_hist_stall(&hist);
            }
            AIRY_LOG_INFO("GRAD: round %u rejected (%s) scope=%zu repair=%s", (unsigned)k,
                          airy_grad_error_str(report.error), delta_scope_count, fo.arb);
            grad_emit_reject_scope(coord, k, grad_error_code(report.error), delta_scope,
                                   delta_scope_count);
            grad_fo_free(&fo);
            /* 本轮已整份替换计划（C 模板或全量重绘），force_full 已被消费 */
            force_full = 0;
        }

        err = grad_record_round(coord, &round);
        if (err != AIRY_SUCCESS) {
            if (round.patch_json)
                AIRY_FREE(round.patch_json);
            coord->stats.stage = GRAD_STAGE_CHANNEL;
            loop_err = err;
            break;
        }

        if (no_prog || patch_empty) {
            coord->stats.stopped = 1;
            if (patch_empty) {
                /* C-8 做法③：空 patch 本身就是无信息增益，第 2 轮即停并判
                 * degraded（区别于缺陷重复导致的 J-16 无进展）。 */
                coord->stats.degraded = 1;
                AIRY_LOG_WARN("GRAD: empty patch in round %u (no plan change), "
                              "stop (J-16)",
                              (unsigned)k);
                grad_progress(coord, 0, "grad_no_progress",
                              "{\"action\":\"stop\",\"reason\":\"empty_patch\"}");
            } else {
                /* J-16：连续两轮缺陷码序列与修补范围完全相同 → 修复环已无
                 * 信息增益，fail-closed 停止（不发第 3 轮），交上层人工/策略处置。 */
                AIRY_LOG_WARN("GRAD: no progress between consecutive rounds, stop (J-16)");
                grad_progress(coord, 0, "grad_no_progress", "{\"action\":\"stop\"}");
            }
            if (round.patch_json) {
                AIRY_FREE(round.patch_json);
                round.patch_json = NULL;
            }
            break;
        }

        /* C7（0.1.20）：末轮不再生成。本轮之后循环即结束，任何新计划都不
         * 可能再经 C/B 验证，生成即纯浪费；轻载档 max_iterations=1，此处
         * 正是唯一生成点，放行会直接破坏"零生成 token"契约。 */
        if (k + 1U >= coord->config.max_iterations) {
            if (round.patch_json) {
                AIRY_FREE(round.patch_json);
                round.patch_json = NULL;
            }
            break;
        }

        airy_task_plan_t *new_plan = NULL;
        err = coord->config.s2_plan(goal, round.patch_json, &new_plan, coord->config.s2_user_data);
        if (err != AIRY_SUCCESS || !new_plan) {
            AIRY_LOG_WARN("GRAD: S2 patch application failed (err=%d)", (int)err);

            if (round.patch_json)
                AIRY_FREE(round.patch_json);
            coord->stats.stage = GRAD_STAGE_GEN;
            loop_err = err ? err : AIRY_ESERVICE;
            break;
        }
        if (round.patch_json) {
            AIRY_FREE(round.patch_json);
            round.patch_json = NULL;
        }

        if (pmode == GRAD_PATCH_INCR) {
            /* Δk 增量：仅 scope 内整节点替换，frozen 逐字段校验。修补产物
             * 越权/frozen 篡改 → 本轮作废（保留旧计划），下一轮强制整份
             * 重绘（§5.2b.3 唯一 full 升级路径）。 */
            airy_task_plan_t *merged = NULL;
            err = grad_plan_merge(plan, new_plan, (const char *const *)delta_scope,
                                  delta_scope_count, &merged);
            airy_task_plan_free(new_plan);
            if (err != AIRY_SUCCESS) {
                AIRY_LOG_WARN("GRAD: patch_inconsistent (err=%d) at round %u, "
                              "rolling back and forcing full redraw",
                              (int)err, (unsigned)k);
                grad_progress(coord, 0, "grad_patch_inconsistent",
                              "{\"action\":\"rollback_full_redraw\"}");
                grad_scope_free(&delta_scope, &delta_scope_count);
                force_full = 1;
                continue;
            }
            new_plan = merged;
        }

        /* C-8 做法③：本轮修补产物与旧计划结构等价 = 空 patch（零信息增益）。
         * 作为 J-16 新增判定键，交给下一轮验证后的停止判定消费（第 2 轮即停）。 */
        patch_empty = grad_plan_same(plan, new_plan);

        if (plan_owned)
            airy_task_plan_free(plan);
        plan = new_plan;
        plan_owned = 1;
    }

    if (!coord->stats.converged) {
        if (coord->stats.stopped) {
            AIRY_LOG_ERROR("GRAD: stopped early (no progress, J-16), plan rejected");
        } else if (loop_err != AIRY_SUCCESS) {
            /* 服务错误/OOM 中止（区别于迭代耗尽）：调用方可据此重试/降级，
             * 而非一律当作"未收敛"转人工评审。 */
            AIRY_LOG_ERROR("GRAD: loop aborted by service error (err=%d), plan rejected",
                           (int)loop_err);
        } else {
            AIRY_LOG_ERROR("GRAD: max iterations (%u) reached without convergence, "
                           "plan rejected (manual review required)",
                           (unsigned)coord->config.max_iterations);
        }
    }

    grad_scope_free(&delta_scope, &delta_scope_count);
    grad_hist_free(&hist);

    coord->stats.total_rounds = (uint32_t)coord->rounds_count; /* size_t→u32（C4267） */
    coord->stats.total_time_ns = airy_time_monotonic_ns() - start_ns;
    /* E1（0.1.20）：终态计划指纹（含未收敛轮的最后状态，审计可回放） */
    coord->stats.plan_digest = grad_plan_digest(plan);

    /* C8（0.1.20）：失败阶段兜底归因——修复环未收敛且此前无更早阶段
     * 归因（J-16 无进展即停 / 迭代耗尽），统一申报为 loop，使调用方
     * 能把"给不出更好计划"与"哪一步坏了"区分开。 */
    if (!coord->stats.converged && coord->stats.stage == GRAD_STAGE_NONE)
        coord->stats.stage = GRAD_STAGE_LOOP;

    if (out_stats)
        *out_stats = coord->stats;

    coord->active = 0;
    /* Ownership contract (G53, 0.1.20): SUCCESS implies *out_plan != NULL.
     * A converged coordinator-owned plan is emitted as OWNER; a converged
     * untouched seed (first-round pass, never BORROWed out) is emitted as
     * a deep copy so callers face a single success shape and can never
     * alias the seed. A non-converged owned plan is discarded here
     * (fail-closed): an unverified plan must never escape the critique
     * gate — the caller sees a non-SUCCESS code + out_plan=NULL and must
     * route to manual review instead of executing the seed. */
    if (plan_owned && coord->stats.converged) {
        *out_plan = plan;
    } else if (coord->stats.converged && seed_plan) {
        airy_err_t cl_err = airy_task_plan_clone(seed_plan, out_plan);
        if (cl_err != AIRY_SUCCESS) {
            /* Clone failure must not report SUCCESS with a NULL plan —
             * degrade to ENOMEM (manual review path) instead. Stats are
             * re-synced: the earlier snapshot still said converged. */
            AIRY_LOG_ERROR("GRAD: seed pass-through clone failed (err=%d)", (int)cl_err);
            coord->stats.converged = 0;
            coord->stats.stage = GRAD_STAGE_CHANNEL;
            if (out_stats)
                *out_stats = coord->stats;
            *out_plan = NULL;
            return cl_err;
        }
    } else {
        if (plan_owned) {
            AIRY_LOG_WARN("GRAD: owned plan not converged, discarded (no plan emitted)");
            airy_task_plan_free(plan);
            plan = NULL;
        }
        *out_plan = NULL;
    }
    AIRY_LOG_INFO("GRAD: execute complete (rounds=%u converged=%d rejections=%u "
                  "time=%llu ms)",
                  (unsigned)coord->stats.total_rounds, coord->stats.converged,
                  (unsigned)coord->stats.rejections,
                  (unsigned long long)(coord->stats.total_time_ns / 1000000ULL));
    {
        char pb[160];
        snprintf(pb, sizeof(pb),
                 "{\"rounds\":%u,\"converged\":%d,\"rejections\":%u,\"review_required\":%s}",
                 (unsigned)coord->stats.total_rounds, coord->stats.converged,
                 (unsigned)coord->stats.rejections,
                 coord->stats.converged ? "false" : "true");
        grad_progress(coord, 0, "grad_done", pb);
    }

    return coord->stats.converged
               ? AIRY_SUCCESS
               : (loop_err != AIRY_SUCCESS ? loop_err : AIRY_ETIMEDOUT);
}
