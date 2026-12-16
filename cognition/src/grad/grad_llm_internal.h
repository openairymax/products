// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file grad_llm_internal.h
 * @brief GRAD LLM 回调上下文、跨文件共享声明与视图/prompt 装配声明。
 */

#ifndef AIRY_PRODUCTS_COGNITION_GRAD_LLM_INTERNAL_H
#define AIRY_PRODUCTS_COGNITION_GRAD_LLM_INTERNAL_H

#include "grad_coord_internal.h"
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief GRAD LLM 回调上下文（闭包化，M5-4）。
 *
 * LLM 出口经 complete/complete_ctx 补全闭包解耦——策略侧不持有机制核
 * llm_adapter/llm_svc/lock 句柄，由 grad_run() 从 launch 快照装配。
 * 其余指针均 BORROW（调用方管理生命周期）；workspace_root 为决策链
 * 持久化目录根（$AIRY_HOME/workspace）。
 */
typedef struct grad_llm_ctx {

    /* LLM 补全闭包（airy_grad_complete_fn 契约，见 grad.h） */
    airy_grad_complete_fn complete;
    void *complete_ctx;

    /* Three-model slots (borrowed):
     * model A(s2) / model B(verify) / model C(expert) */
    const char *s2_model;
    const char *s1_verify_model;
    const char *s1_expert_model;

    uint32_t max_tokens;

    /* 0.1.20 B1-e：GRAD 分角色 token 计量（思考 token 保留）——
     * s2_plan（模型 A 槽）与 s1_arbiter（模型 B 槽）的真实 usage 按
     * 角色逐次累加，供 engine feedback / 成本复算使用。t1-p（模型 C）
     * 为确定性验证器，不调 LLM，不设槽。 */
    airy_grad_usage_t usage[AIRY_GRAD_ROLE_COUNT];

    const airy_gccp_goal_t *goal;

    const char *original_input;
    size_t original_input_len;

    const char *workspace_root;

    const char *plan_id;

    /* C-16：本轮工具目录快照（BORROW）。非 NULL 时计划节点的显式
     * handler 必须命中该集合；NULL 表示调用方未提供目录，保持纯结构
     * 校验。装配点见 grad_run()。 */
    const char *const *allowed_tools;
    size_t allowed_tool_count;

    void *chain_log;

    uint32_t round_index;

    /* C2 轮次历史（§5.2b.4 第 5 优先级片段）：由 B 每次裁决后自行
     * 追加"round=N verdict=... defects=E-01@id"，环形保留最近
     * GRAD_ARBITER_MAX_HISTORY 条，避免 B 在后续轮次重复同一驳回。 */
    char round_hist[GRAD_ARBITER_MAX_HISTORY][GRAD_ARBITER_HIST_LINE];
    uint32_t round_hist_count;

    /* C13 决策③：A 侧历史记忆（与上方 B 侧 round_hist 独立）——
     * 每轮失败后由协调器经 round_note_cb 写入，A 的修补 prompt
     * 注入 "Previous rounds" 段，避免重复提交同一缺陷。 */
    char a_hist[GRAD_ARBITER_MAX_HISTORY][GRAD_ARBITER_HIST_LINE];
    uint32_t a_hist_count;

    /* 0.1.20 T3/T4（launch 快照透传，尾部追加）：
     * incremental_patch=1 时驳回轮 prompt 要求 Δ 渲染（仅受影响节点子集，
     * 协调器 merge 承接）；0 回退全量重绘文案。stream=1 时请求带流式位，
     * chunk 经机制闭包透出（TTFB/U6），聚合响应仍过 C11 完整性检查。 */
    uint32_t incremental_patch;
    int stream;

    /* 0.1.20 C12（launch 快照透传，尾部追加）：n_ctx_slot=0 时域关闭。
     * max_concurrent/server_parallel 收口进程级 LLM 出口并发闸。 */
    grad_ctx_budget_t ctxb;
    uint32_t max_concurrent;
    uint32_t server_parallel;

    /* C-8（0.1.21，尾部追加）：可恢复性开关与字段级失败记忆。
     * fallback_as_seed=0（默认）：无 seed 生成失败直接失败，禁止 fallback
     * 空壳充当初始计划；=1 保留旧行为（仅用于对比实验/回退）。
     * last_detail 记录上一轮 S2 解析/schema 失败，修补轮 prompt 回喂。 */
    int fallback_as_seed;
    grad_detail_t last_detail;
    int last_detail_set;

    /* C-9（0.1.21，尾部追加）：响应提取剥围栏开关与同字段复发计数。
     * fence_strip_off=0（默认）：cJSON_Parse 前剥离 ```json 围栏、首尾
     * 空白与 JSON 外解释文字；=1 原文直送解析器（仅回退对比实验）。
     * detail_repeat=1 表示上一轮与再上一轮同 {field} 违例，修补 prompt
     * 追加格式强化段。 */
    int fence_strip_off;
    int detail_repeat;
} grad_llm_ctx_t;

/**
 * @brief Model A plan generation callback (grad_s2_plan_fn 实现)。
 *
 * First round (patch_json=NULL): LLM generates a skeleton plan JSON →
 * parsed into airy_task_plan_t.
 * Later rounds (patch_json non-NULL): LLM generates an incremental fix
 * plan JSON from the rejection patch.
 *
 * C-8（0.1.21）：无 seed 的初始生成失败不再降级为 fallback 空壳——
 * fallback_as_seed=0 时返回 AIRY_ESERVICE 并写 ctx->last_detail；
 * fallback 只允许在修补轮内部占位（且携带最小可验元数据）。
 *
 * @ownership out_plan: OWNER
 */
airy_err_t grad_llm_s2_plan(const airy_gccp_goal_t *goal, const char *patch_json,
                            airy_task_plan_t **out_plan, void *user_data);

/**
 * @brief Model B contextual arbitration callback (grad_s1_arbiter_fn 实现)。
 *
 * Combines goal G with C's verification report; LLM issues the final
 * verdict JSON (C2 契约, §5.2b.4):
 *   {"verdict":"accept|reject","confidence":0..1,"e04":"pass|fail|unknown",
 *    "defects":[{node_id,code,evidence,suggestion}],"affected_scope":[...],
 *    "opinion":"..."}
 * prompt 按六级优先级装配（goal → c_report → 审查节点全文 → 其余节点
 * 摘要 → 轮次历史 → guard 列表），受 GRAD_ARBITER_PROMPT_MAX_CHARS 约束。
 * Returns NULL verdict when LLM is unavailable (accept C's hard-logic
 * verdict, conservative policy).
 *
 * @ownership out_verdict: OWNER
 */
airy_err_t grad_llm_s1_arbiter(const airy_gccp_goal_t *goal, const airy_grad_report_t *report,
                               const airy_task_plan_t *plan, char **out_verdict, void *user_data);

/**
 * @brief E-04 语义级复核回调（O-99，airy_grad_semantic_fn 实现）。
 *
 * 以模型 B 角色对单个 invariant_guard 节点做「节点目标/输出 与 goal 端点
 * 语义一致否」二值判定，补强确定性关键词交集无法覆盖的同义/上下位漂移。
 * 后端不可用（无补全闭包、调用失败或输出非 YES/NO）返回 -1，由验证器
 * fail-closed 处理。
 *
 * @return 1 一致 / 0 漂移 / -1 后端不可用或未知
 */
int grad_llm_semantic_guard(void *vctx, const airy_gccp_goal_t *goal,
                            const airy_task_plan_t *plan, const char *node_id);

/**
 * @brief Open/create the decision-chain log (JSONL, append mode).
 *
 * @return AIRY_SUCCESS (or silently skipped when workspace_root is empty)
 * @threadsafe no
 */
airy_err_t grad_llm_trace_open(grad_llm_ctx_t *ctx);

/**
 * @brief Append a decision-chain record (one JSONL line).
 *
 * @param event [in] Event name (e.g. "s2_plan"/"c_verify"/"b_arbiter"/"patch")
 * @threadsafe no
 */
airy_err_t grad_llm_trace_append(grad_llm_ctx_t *ctx, const char *event, const char *json);

/**
 * @brief Close the decision-chain log.
 * @threadsafe no
 */
void grad_llm_trace_close(grad_llm_ctx_t *ctx);

/* grad_llm_ws.c — 工作区/文件域 */
int grad_ws_mkdir(const char *path);
char *grad_ws_dir(const grad_llm_ctx_t *ctx);
int grad_ws_write_file(const char *dir, const char *sub, const char *name, const char *data,
                       size_t data_len);

/* grad_ctx_budget.c — C12 上下文预算域（0.1.20 §5.2b.9） */
size_t grad_ctxb_est(const char *s);
int grad_ctxb_active(const grad_ctx_budget_t *b);
void grad_ctxb_resolve(grad_ctx_budget_t *b, uint32_t n_ctx_slot, uint32_t req_max_tokens);
void grad_ctxb_k_update(grad_ctx_budget_t *b, size_t est, uint32_t actual);
size_t grad_ctxb_char_cap(const grad_ctx_budget_t *b);
void grad_ctxb_sem_init(void);
airy_err_t grad_ctxb_sem_acquire(uint32_t max_concurrent, uint32_t server_parallel,
                                 uint32_t queue_ms);
void grad_ctxb_sem_release(void);

/* grad_llm_call.c — LLM 调用域（经 complete 闭包）；role 决定 usage 计量槽 */
airy_err_t grad_llm_call(grad_llm_ctx_t *ctx, const char *system, const char *user,
                         const char *model, airy_grad_role_e role, char **out_text,
                         size_t *out_len);

/* C-9（0.1.21）：响应提取——剥 ```json 围栏、首尾空白与 JSON 外解释
 * 文字。返回新分配串（OWNER，调用方 AIRY_FREE）；*stripped 置 1 表示
 * 发生过剥离。无 JSON 结构时按原文 trim 返回，由 cJSON_Parse 归因。 */
char *grad_extract_json_body(const char *text, size_t len, size_t *out_len, int *stripped);

/* C-9：模型 A 系统提示内嵌的最小合法样例（SSoT——prompt 与样例自检
 * 共用同一字面量；任一改动必须同时通过 grad_plan_schema_validate）。
 * LIT：单节点 + lit: 输入；CHAIN：两节点 + producer 链输入。 */
#define GRAD_S2_SAMPLE_LIT_JSON                                                 \
    "{\"nodes\":[{\"id\":\"S_01\",\"goal\":\"collect facts\","                  \
    "\"role\":\"retrieve\",\"depends\":[],\"inputs\":[\"lit:seed\"],"           \
    "\"outputs\":[\"facts\"],\"cost_time_ms\":2000,\"kind\":\"report\"}],"      \
    "\"entry\":[\"S_01\"]}"
#define GRAD_S2_SAMPLE_CHAIN_JSON                                               \
    "{\"nodes\":["                                                              \
    "{\"id\":\"S_01\",\"goal\":\"collect facts\",\"role\":\"retrieve\","        \
    "\"depends\":[],\"inputs\":[\"lit:seed\"],\"outputs\":[\"facts\"],"         \
    "\"cost_time_ms\":2000,\"kind\":\"report\"},"                               \
    "{\"id\":\"S_02\",\"goal\":\"write report\",\"role\":\"act\","              \
    "\"depends\":[\"S_01\"],\"inputs\":[\"S_01.facts\"],\"outputs\":[\"report\"]," \
    "\"handler\":\"shell_run\",\"params\":{\"command\":\"echo report\"},"       \
    "\"kind\":\"exec\",\"cost_time_ms\":3000}"                                  \
    "],\"entry\":[\"S_01\"]}"

/* grad_llm_s2_plan.c — 模型 A 计划生成域 */
char *grad_goal_to_json(const airy_gccp_goal_t *goal, const grad_llm_ctx_t *ctx);
airy_err_t grad_parse_plan_json(const char *json, const char *plan_id,
                                airy_task_plan_t **out_plan);
/* C-8：带字段级失败详情的解析入口（detail 可 NULL；失败时 index=-1 表示
 * 整份结构错误，否则为 nodes[] 下标）。 */
airy_err_t grad_parse_plan_json_ex(const char *json, const char *plan_id,
                                   airy_task_plan_t **out_plan, grad_detail_t *detail);
/* C-16：解析同时按工具目录快照校验节点 handler（tools 可为 NULL）。 */
airy_err_t grad_parse_plan_json_ex_tools(const char *json, const char *plan_id,
                                         const char *const *tools, size_t ntools,
                                         airy_task_plan_t **out_plan, grad_detail_t *detail);

/* grad_llm_s2_parse.c — 计划 JSON 解析与保守降级计划域 */
airy_err_t grad_fallback_plan(airy_task_plan_t **out_plan);

/* plan_metadata.c — 缺省元数据推导（0.1.20 C4）：只补缺省不覆盖显式值 */
size_t grad_plan_metadata_fill(airy_task_plan_t *plan);

/* grad_json.c — schema v1 视图序列化（计划/节点/邻居/历史/C 报告；
 * C13 失败输入片段的七字段来源） */

/** @brief 单节点 schema v1 视图 JSON（深度 1 失败节点自身）。 */
airy_err_t grad_node_to_json(const airy_task_node_t *node, char **out_json);

/** @brief 节点一阶邻居 JSON：直接前驱 + 直接后继，各限 4。 */
airy_err_t grad_neighbors_to_json(const airy_task_plan_t *plan, const char *node_id,
                                  char **out_json);

/** @brief A 侧历史 JSON：[{round,defect_codes[],affected_scope[]}]（≤3 条）。 */
airy_err_t grad_hist_to_json(const grad_round_hist_t *hist, size_t count, char **out_json);

/** @brief C 报告 JSON（在机制契约字段基础上派生 errors[] 字符串数组）。 */
airy_err_t grad_c_report_json(const airy_grad_report_t *report, char **out_json);

/* grad_arb_prompt.c — 模型 B 仲裁 prompt 装配域（六级装配 + 失败轮） */
char *grad_arb_prompt(const airy_gccp_goal_t *goal, const airy_grad_report_t *report,
                      const airy_task_plan_t *plan, const grad_llm_ctx_t *ctx,
                      int *over_budget, size_t *out_omitted);
char *grad_arb_fail(const grad_arb_fail_in_t *in, int with_ext);

/* grad_llm_s1_arbiter.c — 模型 B 仲裁域（LLM 调用与裁决解析） */

/** @brief 失败路径 B 仲裁（三条消偏规则）。 */
airy_err_t grad_llm_s1_failure(const grad_arb_fail_in_t *in, char **out_verdict,
                               void *user_data);

/** @brief 写 A 侧历史（grad_round_note_fn 实现）。 */
airy_err_t grad_llm_round_note(void *ctx, const grad_round_note_t *note);

#ifdef __cplusplus
}
#endif

#endif /* AIRY_PRODUCTS_COGNITION_GRAD_LLM_INTERNAL_H */
