// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file grad_llm_s2_plan.c
 * @brief GRAD 模型 A（t2）计划生成域
 *
 * 目标 G + 拒绝补丁 → LLM DAG 计划 JSON → airy_task_plan_t。
 * 计划 JSON 解析、schema 校验与保守降级计划在 grad_llm_s2_parse.c；
 * 生成/解析失败默认立即 ESERVICE 并记录字段级失败详情（C-8 做法①），
 * 仅 grad.fallback_as_seed=1 的回退实验路径构造保守单节点降级计划。
 */

#include "grad_internal.h"

/* 模型 A 系统提示（GRAD 计划生成指令）。C-9 做法②：内嵌两个必须通过
 * 校验器的最小样例（lit: 输入 / producer 链），并显式带 schema 版本号；
 * 样例字面量来自 grad_internal.h（与样例自检共用，漂移即判红）。 */
static const char GRAD_S2_SYSTEM_PROMPT[] =
    "You are the generator (Model A) in a goal-anchored DAG planning system. "
    "Produce a task plan as a dependency graph (DAG) targeting the confirmed goal.\n"
    "Reply with ONLY a JSON object (no markdown fences).\n"
    "Schema version: " GRAD_PLAN_SCHEMA_VERSION "\n"
    "Minimal valid sample 1 (literal input):\n"
    GRAD_S2_SAMPLE_LIT_JSON "\n"
    "Minimal valid sample 2 (producer chain):\n"
    GRAD_S2_SAMPLE_CHAIN_JSON "\n"
    "Rules: every inputs entry MUST be either \"lit:<name>\" or "
    "\"<producer_id>.<artifact>\", where producer_id is a node in this node's "
    "transitive depends closure and artifact is one of its outputs; "
    "role MUST be one of plan, retrieve, reason, act, verify; "
    "every node's inputs must be produced by its transitive predecessors "
    "(no dangling dependencies); the graph must be acyclic; "
    "outputs, inputs, cost_time_ms and cost_mem_mb may be omitted "
    "(they are inferred automatically, but explicit values are preferred); "
    "executable nodes MUST declare \"handler\" (a tool name, e.g. shell_run), "
    "\"params\" (JSON object with that handler's arguments, e.g. "
    "{\"command\":\"rpm -q tree\"}) and \"kind\":\"exec\"; nodes that only "
    "verify or summarize MUST declare \"kind\":\"verify\" or "
    "\"kind\":\"report\" and carry no handler. When handler is omitted the "
    "role decides: act -> shell_run/exec, verify -> verify, "
    "plan/retrieve/reason -> report. A node with kind=exec and no handler is "
    "a defective plan, not a no-op.\n"
    "nodes that must not break the goal's core invariant set invariant_guard=true.\n"
    "Structure first (T3): keep every text field terse and verifiable — "
    "concrete metadata, dependencies and acceptance-worthy outputs carry the "
    "plan; do not write long prose in goal/outputs fields.";

/**
 * @brief Serialize goal G into compact JSON text (for prompt injection and goal.json persistence).
 *
 * #11 修复：goal 缺失时不再注入字面 "null"——回退到 ctx 记录的原始用户
 * 输入（original_input），保证 GRAD 模型 A/B 永远有真实目标文本可锚定，
 * 避免 LLM 收到无意义目标后输出漂移计划。
 */
char *grad_goal_to_json(const airy_gccp_goal_t *goal, const grad_llm_ctx_t *ctx)
{
    if (goal) {
        char *json = NULL;
        if (airy_gccp_goal_to_json(goal, &json) == AIRY_SUCCESS && json)
            return json;
    }
    if (ctx && ctx->original_input && ctx->original_input_len > 0) {
        size_t cap = ctx->original_input_len + 32;
        char *fb = (char *)AIRY_MALLOC(cap);
        if (fb) {
            size_t take = ctx->original_input_len > 512 ? 512 : ctx->original_input_len;
            snprintf(fb, cap, "{\"fallback_input\":\"%.*s\"}", (int)take, ctx->original_input);
            return fb;
        }
    }
    return AIRY_STRDUP("null");
}

/**
 * @brief 字段级违规的合法形态提示（C-9 做法③：回喂不止位置，还给可照抄的形态）。
 *
 * @ownership return: NONE（静态串）
 */
static const char *grad_field_hint(const char *field)
{
    if (!field)
        return NULL;
    if (strcmp(field, "inputs") == 0)
        return "each entry must be \"lit:<name>\" or \"<producer_id>.<artifact>\", "
               "where producer_id is in this node's transitive depends closure and "
               "lists <artifact> in its outputs";
    if (strcmp(field, "role") == 0)
        return "one of plan, retrieve, reason, act, verify";
    if (strcmp(field, "outputs") == 0)
        return "unique non-empty artifact names ([A-Za-z0-9_.-]); no other node may "
               "declare the same artifact";
    if (strcmp(field, "depends") == 0)
        return "existing node ids only; self references are forbidden";
    if (strcmp(field, "id") == 0)
        return "unique node id matching [A-Za-z0-9_-]{1,48}";
    if (strcmp(field, "handler") == 0)
        return "a tool name available at runtime (e.g. shell_run); required "
               "when kind is exec";
    if (strcmp(field, "params") == 0)
        return "a JSON object holding the handler's arguments, e.g. "
               "{\"command\":\"rpm -q tree\"}";
    if (strcmp(field, "kind") == 0)
        return "one of exec, verify, report; role act defaults to exec";
    if (strcmp(field, "goal") == 0)
        return "a non-empty string of at most 512 characters";
    return NULL;
}

/**
 * @brief Build model A's user prompt (goal G + rejection patch + round history).
 *
 * C13 决策③：patch 分支注入 "Previous rounds" 段（≤3 条，来自
 * round_note_cb 写入的 ctx->a_hist），A 因此知道此前哪些缺陷已被 C 拒绝、
 * 修补范围多大，避免重复提交同一计划。
 */
static char *grad_s2_build_prompt(const grad_llm_ctx_t *ctx, const airy_gccp_goal_t *goal,
                                  const char *patch_json)
{
    char *goal_json = grad_goal_to_json(goal, ctx);
    if (!goal_json)
        return NULL;

    size_t hist_len = 0;
    for (uint32_t i = 0; i < ctx->a_hist_count; i++)
        hist_len += strlen(ctx->a_hist[i]) + 4;

    size_t cap = strlen(goal_json) + 2048 + hist_len;
    if (patch_json)
        cap += strlen(patch_json);
    if (ctx->last_detail_set)
        cap += 1024;
    char *prompt = (char *)AIRY_MALLOC(cap);
    if (!prompt) {
        AIRY_FREE(goal_json);
        return NULL;
    }

    if (patch_json && patch_json[0]) {
        size_t off = (size_t)snprintf(prompt, cap,
                                      "Confirmed goal (G): %s\n\n"
                                      "Rejected patch (apply this fix, do not regress "
                                      "unchanged nodes):\n%s\n\n",
                                      goal_json, patch_json);
        if (off >= cap)
            off = cap - 1;
        if (ctx->a_hist_count) {
            off += (size_t)snprintf(prompt + off, cap - off,
                                    "Previous rounds (most recent last, max %d):\n",
                                    GRAD_ARBITER_MAX_HISTORY);
            if (off >= cap)
                off = cap - 1;
            for (uint32_t i = 0; i < ctx->a_hist_count && off < cap - 1; i++)
                off += (size_t)snprintf(prompt + off, cap - off, "  %s\n", ctx->a_hist[i]);
            if (off >= cap)
                off = cap - 1;
            off += (size_t)snprintf(prompt + off, cap - off,
                                    "Do NOT reproduce the same defect. If the same defect "
                                    "recurs, state why the plan cannot avoid it.\n\n");
            if (off >= cap)
                off = cap - 1;
        }
        /* C-8 做法④ / C-9 做法③：修补轮消费上一轮字段级错误文本——解析/
         * schema 失败的 {index, field, reason} 必须显式回喂，并附该字段
         * 的合法形态（只给位置不给形态，模型仍只能猜）。同一字段连续两轮
         * 违例时追加格式强化段（判据：同一 field 不得连续两轮违例）。 */
        if (ctx->last_detail_set) {
            if (ctx->last_detail.index >= 0)
                off += (size_t)snprintf(prompt + off, cap - off,
                                        "The previous plan was rejected by deterministic "
                                        "validation at node index %d (field \"%s\", reason "
                                        "\"%s\"). Correct exactly that field; keep the rest of "
                                        "the graph unchanged.\n\n",
                                        ctx->last_detail.index, ctx->last_detail.field,
                                        ctx->last_detail.reason);
            else
                off += (size_t)snprintf(prompt + off, cap - off,
                                        "The previous plan was rejected by deterministic "
                                        "validation at document level (field \"%s\", reason "
                                        "\"%s\"). Fix the document structure; keep the rest of "
                                        "the graph unchanged.\n\n",
                                        ctx->last_detail.field, ctx->last_detail.reason);
            if (off >= cap)
                off = cap - 1;
            const char *hint = grad_field_hint(ctx->last_detail.field);
            if (hint) {
                off += (size_t)snprintf(prompt + off, cap - off,
                                        "Legal form for field \"%s\": %s.\n\n",
                                        ctx->last_detail.field, hint);
                if (off >= cap)
                    off = cap - 1;
            }
            if (ctx->detail_repeat) {
                off += (size_t)snprintf(prompt + off, cap - off,
                                        "This field has violated in two consecutive rounds. "
                                        "Re-read the schema samples above and emit exactly "
                                        "the legal form; do not vary the shape.\n\n");
                if (off >= cap)
                    off = cap - 1;
            }
        }
        if (ctx->incremental_patch) {
            /* T3（0.1.20）：Δ 渲染契约——只回受影响节点子集（含新增生产
             * 者），未变节点禁止重复。输出 tokens 较全量重绘下降 ≥50%
             * 的 G61 主手段；服务端结构等价性校验由协调器 merge 承接
             * （越权/frozen 篡改回滚并强制整份重绘）。 */
            snprintf(prompt + off, cap - off,
                     "Output ONLY a patch plan JSON: {\"nodes\":[...],\"entry\":[...]} "
                     "containing just the nodes listed in affected_scope (plus any NEW "
                     "producer nodes they depend on), restating each affected node's "
                     "corrected definition with all required fields (id, goal, role, "
                     "depends, handler, params, kind). Do NOT repeat unchanged nodes. "
                     "Keep node ids stable.");
        } else {
            snprintf(prompt + off, cap - off,
                     "Generate the FULL corrected plan JSON (all nodes, consistent "
                     "with the patch).");
        }
    } else {
        snprintf(prompt, cap,
                 "Confirmed goal (G): %s\n\n"
                 "Generate the initial plan JSON. Decompose the goal into concrete "
                 "nodes (typically 3-5) with real dependencies and verifiable outputs.",
                 goal_json);
    }
    AIRY_FREE(goal_json);
    return prompt;
}

/* C-8：把本轮失败落进 ctx 的字段级记忆，下一轮修补 prompt 回喂。
 * C-9：同一 field 连续两轮违例时置 detail_repeat（下一轮 prompt 强化）。 */
static void grad_rec_detail(grad_llm_ctx_t *ctx, int index, const char *field,
                            const char *reason)
{
    const char *f = field ? field : "";
    ctx->detail_repeat =
        (ctx->last_detail_set && f[0] && strcmp(ctx->last_detail.field, f) == 0) ? 1 : 0;
    ctx->last_detail.index = index;
    snprintf(ctx->last_detail.field, sizeof(ctx->last_detail.field), "%s", f);
    snprintf(ctx->last_detail.reason, sizeof(ctx->last_detail.reason), "%s",
             reason ? reason : "");
    ctx->last_detail_set = 1;
}

airy_err_t grad_llm_s2_plan(const airy_gccp_goal_t *goal, const char *patch_json,
                            airy_task_plan_t **out_plan, void *user_data)
{
    if (!out_plan)
        return AIRY_EINVAL;
    *out_plan = NULL;

    grad_llm_ctx_t *ctx = (grad_llm_ctx_t *)user_data;
    if (!ctx)
        return AIRY_EINVAL;

    char *prompt = grad_s2_build_prompt(ctx, goal, patch_json);
    if (!prompt)
        return AIRY_ENOMEM;

    char *plan_json = NULL;
    size_t plan_json_len = 0;
    airy_err_t err = grad_llm_call(ctx, GRAD_S2_SYSTEM_PROMPT, prompt, ctx->s2_model,
                                   AIRY_GRAD_ROLE_A, &plan_json, &plan_json_len);
    AIRY_FREE(prompt);

    if (err != AIRY_SUCCESS || !plan_json) {
        grad_rec_detail(ctx, -1, "llm",
                        err != AIRY_SUCCESS ? "call_failed" : "empty_response");
        AIRY_LOG_WARN("GRAD-A: LLM plan generation failed (err=%d)", (int)err);
        AIRY_FREE(plan_json);
        return AIRY_ESERVICE;
    }

    if (ctx->workspace_root && ctx->plan_id) {
        char *dir = grad_ws_dir(ctx);
        if (dir) {
            char fname[64];
            /* P13 (2026-08-23)：round 序号递进归一到 S2（每轮修复计划
             * 生成处）。此前进位耦合在 b_arbiter 的文件写入分支——LLM
             * 故障提前 return 或 workspace 不可用时 round_index 停滞，
             * 后续轮次的 plan_round_N 互相覆盖（决策链断档）。现在每轮
             * S2 必递增：plan_round_N 与下一轮 c_verify/b_arbiter 的
             * round_N 精确对应（决策链逐轮可回溯）。 */
            ctx->round_index++;
            snprintf(fname, sizeof(fname), "plan_round_%u.json",
                     (unsigned)(ctx->round_index));
            grad_ws_write_file(dir, "t2", fname, plan_json, plan_json_len);
            AIRY_FREE(dir);
        }

        grad_llm_trace_append(ctx, "s2_plan",
                              plan_json_len > 4000 ? "(plan_json truncated)" : plan_json);
    }

    grad_detail_t detail;
    airy_err_t parse_err =
        grad_parse_plan_json_ex_tools(plan_json, ctx->plan_id, ctx->allowed_tools,
                                      ctx->allowed_tool_count, out_plan, &detail);
    if (parse_err != AIRY_SUCCESS) {
        grad_rec_detail(ctx, detail.index, detail.field, detail.reason);
        AIRY_LOG_WARN("GRAD-A: plan JSON parse failed (err=%d index=%d field=%s reason=%s)",
                      (int)parse_err, detail.index, detail.field, detail.reason);
        AIRY_FREE(plan_json);
        /* C-8 做法①：默认路径任何生成/解析失败都不得降级为 fallback 空壳，
         * 否则同一字段违例会反复空转（判据禁止 rounds=3 converged=0）。
         * 仅在 grad.fallback_as_seed=1 的回退实验路径保留保守 fallback。 */
        if (!ctx->fallback_as_seed)
            return AIRY_ESERVICE;
        airy_err_t ferr = grad_fallback_plan(out_plan);
        if (ferr != AIRY_SUCCESS)
            AIRY_LOG_WARN("GRAD-A: fallback plan construction failed (err=%d)", (int)ferr);
        return ferr;
    }
    /* 本轮计划可解析：清掉上一轮的错误记忆，避免旧字段反复回喂。 */
    ctx->last_detail_set = 0;
    ctx->detail_repeat = 0;
    AIRY_FREE(plan_json);
    return AIRY_SUCCESS;
}
