// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file grad_coord_internal.h
 * @brief GRAD 协调器与回调契约（配置、回合记录、协调器 API 与补丁构造）。
 */

#ifndef AIRY_PRODUCTS_COGNITION_GRAD_COORD_INTERNAL_H
#define AIRY_PRODUCTS_COGNITION_GRAD_COORD_INTERNAL_H

#include "grad.h"
#include "grad_verifier.h"
#include "plan_schema.h"
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define AIRY_GRAD_COORDINATOR_VERSION "1.0.0"

#define AIRY_GRAD_MAX_ITERATIONS 3

/* C11：GRAD 全链确定性采样——温度 0 + 固定种子，验证/仲裁结论可复现。
 * 种子非零是硬约束（零值=不发送约定下等价缺省）。 */
#define GRAD_SEED 20260101u

/**
 * @brief Model B (t1-f) arbitration confidence threshold θ_B (GRAD V3.0 §11).
 *
 * When B's final ruling confidence falls below this threshold, B forfeits
 * the arbitration right and defaults to Model C's hard-logic verdict
 * (conservative safety policy: a low-confidence "reject" must not trigger
 * a wasteful fix loop, and a low-confidence "accept" must not be trusted).
 */
#define AIRY_GRAD_ARBITER_MIN_CONF 0.55

/* 模型 B 裁决契约界（C2 §5.2b.4）；置于 ctx 之前，round_hist 定长依赖 */
#define GRAD_DEFECT_CODE_MAX 8              /**< "E-01".."E-05" / "SEM" */
#define GRAD_ARBITER_PROMPT_MAX_CHARS 12000 /**< B 的 prompt 字符预算 */
#define GRAD_ARBITER_GOAL_MAX_CHARS 4000    /**< goal 片段截断上界 */
#define GRAD_ARBITER_MAX_DEFECTS 32         /**< defects[] 解析上界（超出截断） */
#define GRAD_ARBITER_MAX_HISTORY 3          /**< round_history[] 保留轮数 */
#define GRAD_ARBITER_HIST_LINE 128          /**< 单条历史行长 */
#define GRAD_HIST_CODES_MAX 128             /**< 单轮缺陷码序列串上界 */

/**
 * @brief C12 上下文预算（0.1.20 §5.2b.9）。
 *
 * 由 launch.n_ctx_slot（服务端 context window）派生；n_ctx_slot=0 时
 * 域关闭（char_cap 回退 GRAD_ARBITER_PROMPT_MAX_CHARS，sem 不设限——
 * 回滚开关：D2-9 接线前全部字段为 0，零行为变化）。
 */
typedef struct grad_ctx_budget {
    uint32_t n_ctx_slot;         /**< 服务端 context window（token；0=off） */
    uint32_t reserve_completion; /**< 响应预留 = min(req_max_tokens, n_ctx_slot/4) */
    uint32_t prompt_budget;      /**< prompt 预算 = n_ctx_slot - reserve_completion */
    uint32_t send_budget;        /**< 单次发送预算 = prompt_budget/(k×1.1) */
    double k;                    /**< est→真实 prompt token 膨胀系数（EWMA） */
} grad_ctx_budget_t;

/** @brief 并发闸排队超时（ms）：超出即 AIRY_EBUSY（fail-closed）。 */
#define GRAD_INFLIGHT_QUEUE_MS 15000u

/**
 * @brief C 侧失败后是否启用 B 定向仲裁（C13 §5.2b.11）。
 *
 * OFF：完全不调 B（保持 0.1.19 行为）；E04_ONLY：仅 E-04 目的漂移
 * 触发（默认，避免每次硬逻辑失败都多付一次仲裁）；FULL：任意非 OK
 * 失败码都调 B。
 */
typedef enum airy_grad_aof {
    AIRY_GRAD_AOF_OFF = 0,
    AIRY_GRAD_AOF_E04_ONLY,
    AIRY_GRAD_AOF_FULL
} airy_grad_aof_t;

/** @brief A 侧单轮失败历史条目（环形保留最近 GRAD_ARBITER_MAX_HISTORY 条）。 */
typedef struct grad_round_hist {
    uint32_t round;
    char codes[GRAD_HIST_CODES_MAX]; /**< 逗号分隔的缺陷码序列 */
    char **scope;                    /**< OWNER（顶层与元素） */
    size_t scope_count;
} grad_round_hist_t;

/**
 * @brief 计划生成失败的字段级详情（C-8，0.1.21）。
 *
 * 无 seed 时模型 A 生成失败不得产出 fallback 空壳，必须把 schema/解析
 * 失败定位回传调用方。index 为 nodes[] 下标；整份结构错误（JSON 语法、
 * nodes 非数组/空数组、LLM 出口失败）统一为 -1，由 field/reason 区分。
 */
#define GRAD_DETAIL_FIELD_MAX 32
#define GRAD_DETAIL_REASON_MAX 64

typedef struct grad_detail {
    int index;
    char field[GRAD_DETAIL_FIELD_MAX];
    char reason[GRAD_DETAIL_REASON_MAX];
} grad_detail_t;

/** @brief 轮次注记（协调器 → A 侧历史记忆写入；全部 BORROW）。 */
typedef struct grad_round_note {
    uint32_t round;
    const char *codes;         /**< "E-01,E-05"；空串表示无缺陷码 */
    const char *const *scope;  /**< affected_scope */
    size_t scope_count;
    const char *arbiter;       /**< reject(structural) | skipped_budget | accept */
} grad_round_note_t;

/**
 * @brief A 侧历史记忆写入回调（C13 决策③）。
 *
 * 协调器每轮结束后调用，把 {round, defect_codes[], affected_scope[],
 * arbiter} 推入 A 的上下文；下一轮 A 生成/修补 prompt 时注入
 * "Previous rounds" 段。
 */
typedef airy_err_t (*grad_round_note_fn)(void *ctx, const grad_round_note_t *note);

/**
 * @brief C 失败后 B 定向仲裁的输入契约 v2（C13 §5.2b.11 权威七字段）。
 *
 * 消偏三规则（§5.2b.11）：①不给 B 看自己上轮 verdict 原文，只给
 * defect_codes[]；②必须给 B 看 C 完整 report（含 affected_node 与
 * errors[]）；③必须给 B 看失败节点正文（否则 E-04 盲判）。
 * 全部字符串 BORROW，由协调器在本轮内构造并保证存活。
 */
typedef struct grad_arb_fail_in {
    const char *goal_json;          /**< GCCP 目标 */
    const char *c_report_json;      /**< C 报告（派生 errors[] 数组） */
    const char *failed_node_json;   /**< 失败节点自身（深度 1） */
    const char *neighbors_json;     /**< 直接前驱 + 直接后继，各限 4 */
    uint32_t round;
    const char *round_history_json; /**< ≤3 条 {round,defect_codes[],affected_scope[]} */
    int64_t token_budget;           /**< 近似预算（非上界） */
} grad_arb_fail_in_t;

/**
 * @brief C 失败后 B 的定向仲裁回调（C13）。
 *
 * 返回 AIRY_SUCCESS 且 *out_verdict 非 NULL 表示 B 给出裁决；返回
 * AIRY_SUCCESS 且 *out_verdict==NULL 表示放弃豁免（按 C 的硬逻辑
 * 失败处理）。
 */
typedef airy_err_t (*grad_s1_failure_fn)(const grad_arb_fail_in_t *in,
                                         char **out_verdict, void *user_data);

/**
 * @brief Plan generation callback (model A, t2).
 *
 * Takes the GCCP goal and an optional rejection patch, and outputs or
 * revises the DAG plan. First round: empty patch, generate a skeleton
 * plan; later rounds: rejection patch JSON (patch), generate only an
 * incremental fix.
 *
 * @param goal [in] GCCP goal (may be NULL, BORROW)
 * @param patch_json [in] Rejection patch JSON (NULL on first round, BORROW)
 * @param out_plan [out] Output plan (OWNER, caller airy_task_plan_free)
 * @param user_data [in] User data
 * @return AIRY_SUCCESS on success
 */
typedef airy_err_t (*grad_s2_plan_fn)(const airy_gccp_goal_t *goal, const char *patch_json,
                                      airy_task_plan_t **out_plan, void *user_data);

/**
 * @brief Contextual arbitration callback (model B, t1-f).
 *
 * Combines the goal G with C's four-way verification result to issue a
 * final approval/rejection. Returning NULL unconditionally accepts C's
 * hard-logic verdict (conservative policy).
 *
 * @param goal [in] GCCP goal (may be NULL, BORROW)
 * @param report [in] Verification report (BORROW)
 * @param plan [in] Plan to arbitrate (BORROW)
 * @param out_verdict [out] Arbitration JSON (NULL means accept C; OWNER, caller AIRY_FREE)
 * @param user_data [in] User data
 * @return AIRY_SUCCESS on success
 */
typedef airy_err_t (*grad_s1_arbiter_fn)(const airy_gccp_goal_t *goal,
                                         const airy_grad_report_t *report,
                                         const airy_task_plan_t *plan, char **out_verdict,
                                         void *user_data);

/**
 * @brief Coordinator configuration.
 */
typedef struct airy_grad_config {
    uint32_t max_iterations;
    airy_grad_budget_t budget;
    grad_s2_plan_fn s2_plan;
    grad_s1_arbiter_fn s1_arbiter;
    void *s2_user_data;
    void *s1_user_data;
    /* 阶段进度回调（可为 NULL）：GRAD 各模型回合对上层可见（决策链） */
    grad_progress_fn progress_cb;
    void *progress_user_data;
    /* C13：C 报错后的 B 定向仲裁（默认仅 E-04）+ A 侧历史记忆 */
    grad_s1_failure_fn s1_failure;
    uint32_t arbiter_on_failure;
    grad_round_note_fn round_note_cb;
    void *round_note_user_data;
    /* O-99（0.1.21）：E-04 语义级复核回调。非 NULL 时协调器以语义档校验
     * 护栏节点（模型 B 承载判定）；NULL 时保持确定性四验（无语义补强）。 */
    airy_grad_semantic_fn semantic_fn;
    void *semantic_user_data;
} airy_grad_config_t;

#define AIRY_GRAD_CONFIG_DEFAULTS                \
    {.max_iterations = AIRY_GRAD_MAX_ITERATIONS, \
     .budget = {600000, 1024},                   \
     .s2_plan = NULL,                            \
     .s1_arbiter = NULL,                         \
     .s2_user_data = NULL,                       \
     .s1_user_data = NULL,                       \
     .progress_cb = NULL,                        \
     .progress_user_data = NULL,                 \
     .s1_failure = NULL,                         \
     .arbiter_on_failure = AIRY_GRAD_AOF_E04_ONLY, \
     .round_note_cb = NULL,                      \
     .round_note_user_data = NULL,               \
     .semantic_fn = NULL,                        \
     .semantic_user_data = NULL}

/**
 * @brief Single-round verification/fix record (decision-chain log unit).
 */
typedef struct airy_grad_round {
    uint32_t iteration;
    airy_grad_error_t error;
    char error_desc[128];
    char affected_node[128];
    uint32_t verified_scope;
    uint32_t total_nodes;
    char *patch_json;
} airy_grad_round_t;

typedef struct airy_grad_coordinator airy_grad_coordinator_t;

/**
 * @brief Create a GRAD coordinator.
 *
 * @param config [in] Configuration (non-NULL, BORROW)
 * @param out_coord [out] Output coordinator (OWNER, airy_grad_coordinator_destroy)
 * @return AIRY_SUCCESS / AIRY_EINVAL / AIRY_ENOMEM
 *
 * @ownership out_coord: OWNER
 */
airy_err_t airy_grad_coordinator_create(const airy_grad_config_t *config,
                                        airy_grad_coordinator_t **out_coord);

/**
 * @brief Destroy a GRAD coordinator.
 *
 * @param coord [in] Coordinator (may be NULL, TRANSFER)
 *
 * @ownership coord: TRANSFER
 */
void airy_grad_coordinator_destroy(airy_grad_coordinator_t *coord);

/**
 * @brief Run the GRAD plan-level critique loop.
 *
 * Anchored on the GCCP goal, iteratively verifies the initial plan
 * (seed_plan):
 *   round 0: verify seed_plan → converged if passed; rejected enters loop.
 *   later rounds: "generate → verify → arbitrate → fix" until convergence
 *   or max iterations.
 * Outputs the converged final plan (D_final).
 *
 * @param coord [in] Coordinator (non-NULL, BORROW)
 * @param goal [in] GCCP goal (may be NULL, BORROW)
 * @param seed_plan [in] Initial plan (may be NULL = fully generated by
 *        model A; BORROW, coordinator does not free)
 * @param out_plan [out] Output final plan (OWNER, airy_task_plan_free);
 *        NULL when the seed plan passed round 0 unmodified
 * @param out_stats [out] Run statistics (may be NULL, OUT)
 * @return AIRY_SUCCESS converged; AIRY_ETIMEDOUT max rounds reached,
 *         needs manual review; AIRY_EINVAL/other on failure
 *
 * @ownership out_plan: OWNER
 * @threadsafe no
 */
airy_err_t airy_grad_coordinator_execute(airy_grad_coordinator_t *coord,
                                         const airy_gccp_goal_t *goal,
                                         const airy_task_plan_t *seed_plan,
                                         airy_task_plan_t **out_plan,
                                         airy_grad_stats_t *out_stats);

/**
 * @brief Get coordinator statistics.
 *
 * @param coord [in] Coordinator (non-NULL, BORROW)
 * @param out_stats [out] Output statistics (non-NULL, OUT)
 * @return AIRY_SUCCESS / AIRY_EINVAL
 *
 * @ownership out_stats: NONE
 */
airy_err_t airy_grad_coordinator_get_stats(const airy_grad_coordinator_t *coord,
                                           airy_grad_stats_t *out_stats);

/**
 * @brief Serialize a round record to JSON (decision-chain logging).
 *
 * @param round [in] Round record (non-NULL, BORROW)
 * @param out_json [out] JSON string (OWNER, caller AIRY_FREE)
 * @return AIRY_SUCCESS / AIRY_ENOMEM
 *
 * @ownership out_json: OWNER
 */
airy_err_t airy_grad_round_to_json(const airy_grad_round_t *round, char **out_json);

/**
 * @brief Build the E-01~E-04 rejection patch JSON (for model A precise fixing).
 *
 * Generates the GRAD §6.2 standard patch format from the verification report:
 * {"patch_id":"...","source":"C_Model","error_code":"E-xx",
 *  "affected_scope":[...],"missing_artifact":"...","suggestion":"..."}
 *
 * @param report [in] Verification report (non-NULL, BORROW)
 * @param iteration [in] Current round
 * @param out_patch [out] Patch JSON (OWNER, caller AIRY_FREE)
 * @return AIRY_SUCCESS / AIRY_ENOMEM
 *
 * @ownership out_patch: OWNER
 */
airy_err_t airy_grad_build_patch(const airy_grad_report_t *report, uint32_t iteration,
                                 char **out_patch);

#ifdef __cplusplus
}
#endif

#endif /* AIRY_PRODUCTS_COGNITION_GRAD_COORD_INTERNAL_H */
