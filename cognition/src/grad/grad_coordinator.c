// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file grad_coordinator.c
 * @brief GRAD 协调器生命周期与共享事件面（计划级批判环）。
 *
 * Loop timing (GRAD V3.0 §4):
 *   Step 0 goal injection → Step 1 A skeleton generation → Step 2 C four-way
 *   verification → Step 3 A incremental expansion Δ_k → Step 4 C incremental
 *   verification (differential scope) → Step 5 B contextual arbitration →
 *   Step 6 A patch fix → Step 7 convergence stop
 *
 * Differential entropy reduction (V3.0 §2.5): later rounds verify only the
 * Δ_k patch scope and its first-order closure; unchanged nodes are treated
 * as proven theorems. B verdict defects drive the incremental repair scope
 * (C6, 0.1.20 §5.2b.3); closure overrun escalates to a single full redraw
 * tagged repair_mode=full.
 *
 * 协调器域按职责拆分为五件（0.1.21 G24）：本文件保留生命周期与共享
 * 事件面（轮次记录、进度/指纹/驳回事件、缺陷码映射），历史环在
 * grad_coord_hist.c，失败仲裁在 grad_coord_arb.c，执行环在
 * grad_coord_exec.c，序列化与补丁组装在 grad_report.c。
 */

#include "grad_coord.h"
#include "airy_memory.h"
#include "string_compat.h"
#include "logging.h"

#include <stdio.h>
#include <string.h>

airy_err_t grad_record_round(airy_grad_coordinator_t *coord, const airy_grad_round_t *round)
{
    if (coord->rounds_count >= coord->rounds_capacity) {
        size_t new_cap = coord->rounds_capacity ? coord->rounds_capacity * 2 : 16;
        airy_grad_round_t *new_arr =
            (airy_grad_round_t *)AIRY_REALLOC(coord->rounds, new_cap * sizeof(airy_grad_round_t));
        if (!new_arr)
            return AIRY_ENOMEM;
        coord->rounds = new_arr;
        coord->rounds_capacity = new_cap;
    }
    airy_grad_round_t *slot = &coord->rounds[coord->rounds_count];
    *slot = *round;
    slot->patch_json = NULL;
    if (round->patch_json) {
        slot->patch_json = AIRY_STRDUP(round->patch_json);
        if (!slot->patch_json)
            return AIRY_ENOMEM;
    }
    coord->rounds_count++;
    return AIRY_SUCCESS;
}

void grad_free_rounds(airy_grad_coordinator_t *coord)
{
    if (!coord || !coord->rounds)
        return;
    for (size_t i = 0; i < coord->rounds_count; i++) {
        if (coord->rounds[i].patch_json) {
            AIRY_FREE(coord->rounds[i].patch_json);
            coord->rounds[i].patch_json = NULL;
        }
    }
    AIRY_FREE(coord->rounds);
    coord->rounds = NULL;
    coord->rounds_capacity = 0;
    coord->rounds_count = 0;
}

/* 2.3.14 GRAD 决策链可见性：阶段进度转发（config.progress_cb 为空时无开销） */
void grad_progress(airy_grad_coordinator_t *coord, int level, const char *event,
                          const char *data)
{
    if (coord && coord->config.progress_cb) {
        coord->config.progress_cb(level, event, data, coord->config.progress_user_data);
    }
}

/* E1（0.1.20）：终态计划指纹——FNV-1a 64 over 节点 id/goal 串联（域
 * 分隔字节防拼接歧义）。同计划同指纹，审计回放可比对"放行的到底是
 * 哪份计划"；无计划返回 0。节点 id 经 schema 约束为安全字符集。 */
uint64_t grad_plan_digest(const airy_task_plan_t *plan)
{
    if (!plan)
        return 0;
    uint64_t h = 1469598103934665603ULL;
    for (size_t i = 0; i < plan->task_plan_node_count; i++) {
        const airy_task_node_t *n = plan->task_plan_nodes[i];
        if (!n)
            continue;
        const char *fields[2] = { n->task_node_id, n->task_node_goal };
        for (int f = 0; f < 2; f++) {
            const char *s = fields[f];
            h ^= 0xff;
            h *= 1099511628211ULL;
            while (s && *s) {
                h ^= (unsigned char)*s++;
                h *= 1099511628211ULL;
            }
        }
    }
    return h;
}

/* E1-E5（0.1.20）：驳回影响面事件——B 驳回与 C 失败两条路径共用，
 * 携带缺陷码、scope 规模与前 8 个节点 id（schema 约束安全字符集，
 * 无需转义）。审计可回放"驳回的是哪些节点、修补对准了没有"。 */
void grad_emit_reject_scope(airy_grad_coordinator_t *coord, uint32_t round,
                                   const char *code, char *const *scope, size_t scope_count)
{
    char buf[384];
    size_t off = (size_t)snprintf(buf, sizeof(buf),
                                  "{\"round\":%u,\"code\":\"%s\",\"scope\":%zu,\"nodes\":[",
                                  (unsigned)round, code ? code : "-", scope_count);
    if (off >= sizeof(buf))
        return;
    size_t shown = scope_count > 8 ? 8 : scope_count;
    for (size_t i = 0; i < shown && off < sizeof(buf); i++) {
        int w = snprintf(buf + off, sizeof(buf) - off, "%s\"%s\"",
                         i ? "," : "", scope[i] ? scope[i] : "");
        if (w <= 0 || off + (size_t)w >= sizeof(buf))
            break;
        off += (size_t)w;
    }
    if (off < sizeof(buf) - 1)
        snprintf(buf + off, sizeof(buf) - off, "]");
    grad_progress(coord, 1, "grad_reject_scope", buf);
}

/* 失败码 → 契约缺陷码串（C 判据 patch 与 A 历史缺陷序列共用，避免
 * 同一映射在两处漂移）。E-00 仅用于枚举外的内部错误兜底。 */
const char *grad_error_code(airy_grad_error_t e)
{
    switch (e) {
    case AIRY_GRAD_E01_CAUSAL_BREAK:
        return "E-01";
    case AIRY_GRAD_E02_DEADLOCK:
        return "E-02";
    case AIRY_GRAD_E03_RESOURCE_OVER:
        return "E-03";
    case AIRY_GRAD_E05_VERIFY_INSUFFICIENT:
        return "E-05";
    case AIRY_GRAD_E04_GUARD_DRIFT:
        return "E-04";
    default:
        return "E-00";
    }
}

airy_err_t airy_grad_coordinator_create(const airy_grad_config_t *config,
                                        airy_grad_coordinator_t **out_coord)
{
    if (!out_coord)
        return AIRY_EINVAL;
    *out_coord = NULL;

    if (!config || !config->s2_plan) {
        AIRY_LOG_ERROR("GRAD: create with missing s2_plan callback");
        return AIRY_EINVAL;
    }

    airy_grad_coordinator_t *coord =
        (airy_grad_coordinator_t *)AIRY_CALLOC(1, sizeof(airy_grad_coordinator_t));
    if (!coord)
        return AIRY_ENOMEM;

    coord->config = *config;
    if (coord->config.max_iterations == 0)
        coord->config.max_iterations = AIRY_GRAD_MAX_ITERATIONS;

    coord->rounds = NULL;
    coord->rounds_capacity = 0;
    coord->rounds_count = 0;
    coord->active = 0;
    __builtin_memset(&coord->stats, 0, sizeof(airy_grad_stats_t));

    *out_coord = coord;
    AIRY_LOG_INFO("GRAD: coordinator created (max_iterations=%u)",
                  (unsigned)coord->config.max_iterations);
    return AIRY_SUCCESS;
}

void airy_grad_coordinator_destroy(airy_grad_coordinator_t *coord)
{
    if (!coord)
        return;
    grad_free_rounds(coord);
    AIRY_FREE(coord);
}

airy_err_t airy_grad_coordinator_get_stats(const airy_grad_coordinator_t *coord,
                                           airy_grad_stats_t *out_stats)
{
    if (!coord || !out_stats)
        return AIRY_EINVAL;
    *out_stats = coord->stats;
    return AIRY_SUCCESS;
}
