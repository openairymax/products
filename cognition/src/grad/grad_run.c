// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file grad_run.c
 * @brief GRAD 策略入口：装配批判环并执行（airy_grad_ops_t.run 实现）。
 *
 * 从 launch 快照（全 BORROW）装配 LLM 回调上下文与协调器配置，运行
 * "模型 A 生成 → 模型 C 确定性四验 → 模型 B 仲裁"批判环（0.1.19 M5-4
 * §267 自 atoms/coreloopthree 迁出）。降级检测（fallback_ 前缀空壳计划）
 * 上收策略侧——机制核不再感知策略字符串约定。
 *
 * 结果契约（grad.h 三分支，G53/0.1.20 收口为单一成功形态）：SUCCESS +
 * final_plan → 采纳（seed 首轮过门时 final_plan 为 seed 的深拷贝，
 * 由协调器传出）；其他错误码（含降级 AIRY_EFAIL）→ fail-closed，
 * final_plan 必 NULL，调用方转人工评审。SUCCESS + final_plan=NULL 是
 * 契约违约，防御性 fail-closed，绝不放行未验证计划。
 *
 * 0.1.20 C7：出口统一申报 grad_status_e 终态（converged / repaired /
 * fail_closed / lightweight / no_llm）——降级与验证深度降低一律不得以
 * converged 流出。轻载档（launch.lightweight=1）只跑单轮 C 确定性四验，
 * 零生成 token，E-02 环检测等安全守门保持生效。
 */

#include "grad_internal.h"

#include "logging.h"
#include "airy_memory.h"

#include <stdlib.h>
#include <string.h>

typedef struct {
    airy_grad_usage_t r[AIRY_GRAD_ROLE_COUNT];
    uint32_t p, c, t, cached;
} grad_use_t;

static void use_collect(grad_use_t *u, const grad_llm_ctx_t *ctx)
{
    __builtin_memset(u, 0, sizeof(*u));
    for (int r = 0; r < AIRY_GRAD_ROLE_COUNT; r++) {
        u->r[r] = ctx->usage[r];
        u->p += ctx->usage[r].prompt;
        u->c += ctx->usage[r].completion;
        u->t += ctx->usage[r].total;
        u->cached += ctx->usage[r].cached;
    }
}

static void use_commit(airy_grad_outcome_t *o, const grad_use_t *u, int ok)
{
    for (int r = 0; r < AIRY_GRAD_ROLE_COUNT; r++)
        o->usage[r] = ok ? u->r[r] : (airy_grad_usage_t){0};
    if (ok) {
        o->prompt_tokens = u->p;
        o->completion_tokens = u->c;
        o->total_tokens = u->t;
    }
}

airy_err_t grad_run(const airy_grad_launch_t *launch, const airy_task_plan_t *seed_plan,
                    airy_grad_outcome_t *out_outcome)
{
    if (!launch || !out_outcome)
        return AIRY_EINVAL;
    __builtin_memset(out_outcome, 0, sizeof(*out_outcome));
    /* C-8：detail_index 缺省 -1 表示"无字段级详情"（0 是合法节点下标）。 */
    out_outcome->detail_index = -1;
    /* C7（0.1.20）：终态先置 fail-closed——枚举 0 即 converged，任何
     * 早退/装配失败路径都不得被误读为"已收敛"（fail-safe by default）。 */
    out_outcome->stats.status = GRAD_STATUS_FAIL_CLOSED;

    const int light = launch->lightweight ? 1 : 0;
    /* 轻载档不经模型 A，seed 是唯一候选来源（缺席即入参非法）。 */
    if (light && !seed_plan) {
        out_outcome->stats.stage = GRAD_STAGE_INPUT;
        return AIRY_EINVAL;
    }
    if (!launch->complete && !light) {
        /* C7 路径 1：LLM 出口缺席，批判环未运行——显式申报终态，
         * 不再以零值静默返回（降级必须可观测）。 */
        out_outcome->degraded = 1;
        out_outcome->stats.status = GRAD_STATUS_NO_LLM;
        out_outcome->stats.stage = GRAD_STAGE_LLM;
        return AIRY_ESERVICE;
    }

    grad_llm_ctx_t grad_ctx;
    __builtin_memset(&grad_ctx, 0, sizeof(grad_ctx));
    grad_ctx.complete = launch->complete;
    grad_ctx.complete_ctx = launch->complete_ctx;
    grad_ctx.max_tokens = launch->max_tokens;
    grad_ctx.s2_model = launch->s2_model;
    grad_ctx.s1_verify_model = launch->s1_verify_model;
    /* t1-p（PROF）在 GRAD 中的角色是模型 C 的确定性四验（零生成 token，
     * 见 coreloopthree/README 模型 C 槽说明），无需 LLM 模型名；
     * s1_expert_model 为设计保留位（追踪用），t1-p 的真实 LLM 消费点
     * 在 GCCP 意图确认，不在 GRAD。 */
    grad_ctx.s1_expert_model = launch->s1_expert_model;
    grad_ctx.goal = launch->goal;
    grad_ctx.original_input = launch->input;
    grad_ctx.original_input_len = launch->input_len;
    grad_ctx.workspace_root = launch->workspace_root;
    grad_ctx.plan_id = launch->plan_id;
    /* 0.1.20 T3/T4：增量 patch 与流式位经 launch 快照透传（0 缺省安全）。 */
    grad_ctx.incremental_patch = launch->incremental_patch ? 1u : 0u;
    grad_ctx.stream = launch->stream ? 1 : 0;
    /* C-8 回退开关：文档键 grad.fallback_as_seed，进程环境名按项目约定
     * 大写并加 AIRY_ 前缀；缺省 0（生成失败即 ESERVICE，禁止 fallback
     * 顶替初始计划），置 1 恢复旧降级行为仅用于对比实验。 */
    const char *fb_env = getenv("AIRY_GRAD_FALLBACK_AS_SEED");
    grad_ctx.fallback_as_seed = (fb_env && fb_env[0] == '1') ? 1 : 0;
    /* 0.1.20 C12：n_ctx_slot=0 时域关闭（回滚开关；D2-9 接线真实源）。
     * 并发闸为进程级单例，daemon prepare 期单线程先行，此处防御性幂等。 */
    grad_ctx.max_concurrent = launch->max_concurrent;
    grad_ctx.server_parallel = launch->server_parallel;
    grad_ctxb_resolve(&grad_ctx.ctxb, launch->n_ctx_slot,
                      grad_ctx.max_tokens ? grad_ctx.max_tokens : 4096);
    grad_ctxb_sem_init();

    airy_err_t trace_err = grad_llm_trace_open(&grad_ctx);
    if (trace_err != AIRY_SUCCESS) {
        out_outcome->stats.stage = GRAD_STAGE_CHANNEL;
        return trace_err;
    }

    airy_grad_config_t grad_cfg = AIRY_GRAD_CONFIG_DEFAULTS;
    grad_cfg.s2_plan = grad_llm_s2_plan;
    grad_cfg.s1_arbiter = grad_llm_s1_arbiter;
    grad_cfg.s2_user_data = &grad_ctx;
    grad_cfg.s1_user_data = &grad_ctx;
    /* C13：C 报错后的 B 定向仲裁（默认 e04_only）+ A 侧轮次记忆写入 */
    grad_cfg.s1_failure = grad_llm_s1_failure;
    grad_cfg.round_note_cb = grad_llm_round_note;
    grad_cfg.round_note_user_data = &grad_ctx;
    /* O-99（0.1.21）：非轻载档注入 E-04 语义级复核回调（模型 B 承载）；
     * 轻载档在下方显式清空，保持零生成 token 的确定性四验契约。 */
    grad_cfg.semantic_fn = grad_llm_semantic_guard;
    grad_cfg.semantic_user_data = &grad_ctx;
    /* 2.3.14 GRAD 决策链可见性：阶段进度回调经 launch 透传。 */
    grad_cfg.progress_cb = launch->progress_cb;
    grad_cfg.progress_user_data = launch->progress_user_data;

    /* C7（0.1.20）轻载档：单轮 + 仅 C 确定性四验。B 语义仲裁与失败路径
     * 仲裁全部缺席（零生成 token）；C 四验（E-01/E-02/E-03/E-05）不降级
     * ——环检测等安全守门必须在低算力设备上同样生效。 */
    if (light) {
        grad_cfg.max_iterations = 1;
        grad_cfg.s1_arbiter = NULL;
        grad_cfg.s1_user_data = NULL;
        grad_cfg.s1_failure = NULL;
        grad_cfg.round_note_cb = NULL;
        grad_cfg.round_note_user_data = NULL;
        grad_cfg.semantic_fn = NULL;
        grad_cfg.semantic_user_data = NULL;
    }

    airy_grad_coordinator_t *grad_coord = NULL;
    airy_err_t grad_err = airy_grad_coordinator_create(&grad_cfg, &grad_coord);
    if (grad_err != AIRY_SUCCESS || !grad_coord) {
        grad_llm_trace_close(&grad_ctx);
        out_outcome->stats.stage = GRAD_STAGE_CHANNEL;
        return grad_err != AIRY_SUCCESS ? grad_err : AIRY_EFAIL;
    }

    airy_task_plan_t *grad_final = NULL;
    airy_grad_stats_t grad_stats;
    __builtin_memset(&grad_stats, 0, sizeof(grad_stats));
    grad_err = airy_grad_coordinator_execute(grad_coord, grad_ctx.goal, seed_plan, &grad_final,
                                             &grad_stats);
    airy_grad_coordinator_destroy(grad_coord);

    out_outcome->converged = grad_stats.converged;
    out_outcome->stats = grad_stats;
    /* C-8 做法①：生成/解析失败导出的 {index, field, reason} 随失败一并
     * 交调用方，调用方据此定位违例字段而非只能看到笼统错误码。 */
    if (grad_ctx.last_detail_set) {
        out_outcome->detail_index = grad_ctx.last_detail.index;
        snprintf(out_outcome->detail_field, sizeof(out_outcome->detail_field), "%s",
                 grad_ctx.last_detail.field);
        snprintf(out_outcome->detail_reason, sizeof(out_outcome->detail_reason), "%s",
                 grad_ctx.last_detail.reason);
    }
    /* C-8 做法③：空 patch 停止由协调器判 degraded，此处并入终态申报。 */
    if (grad_stats.degraded)
        out_outcome->degraded = 1;

    /* B7-23：token 先归集为本地诊断账，失败路径只落 trace/统计，不写
     * outcome 计费字段；成功路径再统一入账一次。 */
    grad_use_t u;
    use_collect(&u, &grad_ctx);
    out_outcome->stats.cached_tokens += u.cached;

    /* C7（0.1.20）：门禁状态机终态——run 出口是唯一裁决点（协调器不知
     * 降级检出与 fallback 结果）。取值优先级：硬失败 > 轻载 > B 违例 >
     * B 缺席 > 有驳回修复收敛 > 零驳回。hard-fail 优先保证「计划不放行」
     * 不被任何降级标签掩盖。 */
    if (grad_err != AIRY_SUCCESS)
        out_outcome->stats.status = GRAD_STATUS_FAIL_CLOSED;
    else if (light)
        /* 轻载档的"收敛"不含语义仲裁，验证深度与完整批判环不等价，
         * 单独申报为未知态，禁止并入 converged/repaired 统计。 */
        out_outcome->stats.status = GRAD_STATUS_LIGHTWEIGHT;
    else if (grad_stats.arbiter_invalid)
        /* 计划按 C 判定放行，但 B 的结论不可采（违例/无证据），
         * 语义复核缺失必须显式申报，不得记为 converged。 */
        out_outcome->stats.status = GRAD_STATUS_B_INVALID;
    else if (grad_stats.arbiter_unavailable)
        out_outcome->stats.status = GRAD_STATUS_B_UNAVAILABLE;
    else if (grad_stats.rejections == 0)
        out_outcome->stats.status = GRAD_STATUS_CONVERGED;
    else
        out_outcome->stats.status = GRAD_STATUS_REPAIRED;

    /* P1：GRAD 降级产物（LLM 故障时模型 A 返回 "fallback_" 前缀空壳
     * 单节点计划，C/B 判定"收敛"）不得作为精化结果流出批判门——降级
     * 收敛意味着 seed 计划从未通过 C/B 验证（C 验证的是空壳、B 仲裁也
     * 故障 defer），绝不能被当作已验证放行——置 degraded 走 fail-closed
     * 人工评审。C8：归因于生成阶段（GEN），且必须先于 trace 落盘，
     * 否则 trace 会记下被覆盖前的 converged 状态。 */
    if (grad_err == AIRY_SUCCESS && grad_final && grad_final->task_plan_id &&
        strncmp(grad_final->task_plan_id, "fallback_", 9) == 0) {
        AIRY_LOG_WARN("GRAD: converged on degraded fallback plan, seed NOT verified "
                      "(plan_id=%s) — manual review required",
                      grad_final->task_plan_id);
        airy_task_plan_free(grad_final);
        grad_final = NULL;
        out_outcome->degraded = 1;
        /* C7/G45：降级路径终态必非 converged（P1 检出先于状态机出口） */
        out_outcome->stats.status = GRAD_STATUS_FAIL_CLOSED;
        out_outcome->stats.stage = GRAD_STAGE_GEN;
        grad_err = AIRY_EFAIL;
    }

    /* B7-23：仅成功路径入账；失败/取消只保留 trace 与统计诊断计数。 */
    use_commit(out_outcome, &u, grad_err == AIRY_SUCCESS);

    /* 2.1.1.6 修复：思考 token 保留——GRAD 各阶段 LLM 调用（模型 A 计划
     * 生成 / 模型 B 仲裁）的真实 token 消耗写入决策链 trace，与
     * rounds/rejections 等元数据同链持久化，可回溯审计。B1-e 起 trace
     * 同时携带分角色明细（a_ 与 b_ 前缀字段），成本报表可对账到模型槽。 */
    {
        char tok_trace[640];
        snprintf(tok_trace, sizeof(tok_trace),
                 "{\"prompt_tokens\":%u,\"completion_tokens\":%u,\"total_tokens\":%u,"
                 "\"cached_tokens\":%u,\"digest\":\"%016llx\",\"status\":%u,"
                 "\"stage\":%u,"
                 "\"a_prompt\":%u,\"a_completion\":%u,\"a_total\":%u,"
                 "\"b_prompt\":%u,\"b_completion\":%u,\"b_total\":%u}",
                 u.p, u.c, u.t, u.cached,
                 (unsigned long long)grad_stats.plan_digest,
                 (unsigned)out_outcome->stats.status,
                 (unsigned)out_outcome->stats.stage,
                 u.r[AIRY_GRAD_ROLE_A].prompt,
                 u.r[AIRY_GRAD_ROLE_A].completion,
                 u.r[AIRY_GRAD_ROLE_A].total,
                 u.r[AIRY_GRAD_ROLE_B].prompt,
                 u.r[AIRY_GRAD_ROLE_B].completion,
                 u.r[AIRY_GRAD_ROLE_B].total);
        grad_llm_trace_append(&grad_ctx, "token_usage", tok_trace);
    }
    grad_llm_trace_close(&grad_ctx);

    if (grad_err == AIRY_SUCCESS && grad_final) {
        out_outcome->final_plan = grad_final;
        return AIRY_SUCCESS;
    }
    /* G53（0.1.20）：SUCCESS 必伴随 final_plan（协调器对 seed 过门场景
     * 传出深拷贝）。此分支是契约违约的防御性 fail-closed：无产物的
     * "成功"意味着批判门没有真正把过关，绝不允许静默放行 seed。
     * C8：交付链违约（结果未能送达调用方）归因于 channel。 */
    if (grad_err == AIRY_SUCCESS && !grad_final) {
        AIRY_LOG_ERROR("GRAD: contract violation (SUCCESS without final_plan) "
                       "— fail-closed, manual review required");
        out_outcome->degraded = 1;
        /* C7/G45：契约违约路径终态必非 converged */
        out_outcome->stats.status = GRAD_STATUS_FAIL_CLOSED;
        out_outcome->stats.stage = GRAD_STAGE_CHANNEL;
        return AIRY_EFAIL;
    }
    if (grad_final) {
        /* Fail-closed：协调器未收敛时已丢弃 owned 计划（返回 NULL），
         * 此处防御性释放任何残留产物——未验证计划绝不允许流出批判门。 */
        AIRY_LOG_WARN("GRAD: non-converged result discarded (err=%d)", (int)grad_err);
        airy_task_plan_free(grad_final);
    }
    return grad_err;
}
