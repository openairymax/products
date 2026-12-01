// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file grad_llm_call.c
 * @brief GRAD 统一 LLM 调用域
 *
 * 经 airy_grad_complete_fn 补全闭包发起调用（M5-4 闭包化解耦——策略侧
 * 不持有机制核 LLM 句柄）；响应释放经注入的 LLM ops 表。逐次累计真实
 * token 消耗（思考 token 保留）。
 */

#include "grad_internal.h"

#include "airy_llm_ops.h"

/* C-9：剥围栏失败时的原文归因长度（前缀字节数） */
#define GRAD_FENCE_PROBE_MAX 256

static int grad_ws(char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

/* 首尾空白收缩（返回区间内的左闭右开视图） */
static void grad_trim(const char **ps, const char **pe)
{
    const char *s = *ps;
    const char *e = *pe;
    while (s < e && grad_ws(*s))
        s++;
    while (e > s && grad_ws(e[-1]))
        e--;
    *ps = s;
    *pe = e;
}

/* C-9 做法①：响应提取——```json 围栏、首尾空白、JSON 外解释文字三段剥离。
 * 围栏开启但未闭合时不得猜内容（原文按样返回，记原文前 256 B 归因）；
 * 剥后仍无 JSON 结构则原样 trim 返回，由解析器给出语法失败。 */
char *grad_extract_json_body(const char *text, size_t len, size_t *out_len, int *stripped)
{
    if (out_len)
        *out_len = 0;
    if (stripped)
        *stripped = 0;
    if (!text)
        return NULL;

    const char *s = text;
    const char *e = text + len;
    grad_trim(&s, &e);
    if ((s != text || e != text + len) && stripped)
        *stripped = 1;

    /* ① 代码围栏：```[lang]\n ... \n``` */
    int fence_broken = 0;
    if (e - s >= 3 && s[0] == '`' && s[1] == '`' && s[2] == '`') {
        const char *nl = s;
        while (nl < e && *nl != '\n')
            nl++;
        const char *close = NULL;
        if (nl < e) {
            for (const char *q = nl + 1; q + 3 <= e; q++) {
                if (q[0] == '`' && q[1] == '`' && q[2] == '`') {
                    close = q;
                    break;
                }
            }
        }
        if (close) {
            s = nl + 1;
            e = close;
            grad_trim(&s, &e);
            if (stripped)
                *stripped = 1;
        } else {
            fence_broken = 1;
            AIRY_LOG_WARN("GRAD-LLM: unterminated code fence, raw head: %.*s",
                          GRAD_FENCE_PROBE_MAX, text);
        }
    }

    /* ② JSON 外解释文字：取首个 '{' 到最后一个 '}' 的区间。
     * 围栏开启却未闭合时不得再做区间猜测——原文按样交给解析器归因。 */
    if (!fence_broken && s < e && (*s != '{' || e[-1] != '}')) {
        const char *b = NULL;
        const char *c = NULL;
        for (const char *q = s; q < e; q++) {
            if (*q == '{') {
                b = q;
                break;
            }
        }
        if (b) {
            for (const char *q = e; q > b; q--) {
                if (q[-1] == '}') {
                    c = q;
                    break;
                }
            }
        }
        if (b && c && c > b) {
            s = b;
            e = c;
            grad_trim(&s, &e);
            if (stripped)
                *stripped = 1;
        }
    }

    size_t n = (size_t)(e - s);
    char *out = (char *)AIRY_MALLOC(n + 1);
    if (!out)
        return NULL;
    if (n)
        __builtin_memcpy(out, s, n);
    out[n] = '\0';
    if (out_len)
        *out_len = n;
    return out;
}

airy_err_t grad_llm_call(grad_llm_ctx_t *ctx, const char *system, const char *user,
                         const char *model, airy_grad_role_e role, char **out_text,
                         size_t *out_len)
{
    if (!ctx || !system || !user || !out_text || !out_len)
        return AIRY_EINVAL;

    *out_text = NULL;
    *out_len = 0;

    if (!ctx->complete)
        return AIRY_ESERVICE;

    llm_message_t msgs[2];
    __builtin_memset(&msgs, 0, sizeof(msgs));
    msgs[0].role = "system";
    msgs[0].content = system;
    msgs[1].role = "user";
    msgs[1].content = user;

    llm_request_config_t llm_cfg;
    __builtin_memset(&llm_cfg, 0, sizeof(llm_cfg));
    llm_cfg.model = model;
    llm_cfg.messages = msgs;
    llm_cfg.message_count = 2;
    /* C11：temperature_set 哨兵使 0.0 可显式下发（旧口径 0 被当缺省，
     * 机制面兜底 0.7）；固定种子保证同输入同结论。能力位由机制面
     * 盖印门控，本侧显式请求、机制侧裁剪。 */
    llm_cfg.temperature = 0.0f;
    llm_cfg.temperature_set = true;
    llm_cfg.seed = GRAD_SEED;
    llm_cfg.top_p = 1.0f;
    /* C3：门禁路径显式关闭思考段（r8 联检——推理型模型的思考段是
     * 裁决不确定性与 verify token 虚高的主源）。能力位由机制面裁剪，
     * 不支持关闭的厂商族不下发（宁可不发不乱发）。 */
    llm_cfg.thinking_set = true;
    llm_cfg.enable_thinking = false;
    llm_cfg.max_tokens = (int)ctx->max_tokens;
    if (llm_cfg.max_tokens == 0)
        llm_cfg.max_tokens = 4096;
    /* T4（0.1.20）：流式位可配置（launch 透传）。机制闭包在 cfg->stream
     * 且回调就位时走流式分派，chunk 供 TTFB 计量与 U6 展示；聚合响应
     * 与非流式同构，下方 C11 完整性检查两态共用。 */
    llm_cfg.stream = ctx->stream ? 1 : 0;

    /* C12（§5.2b.9）：预算闸在排队之前（便宜守卫优先）——est×k 超出
     * 单次发送预算直接 AIRY_ERANGE（域关闭时零行为）；排队（进程级
     * 并发闸）超时 AIRY_EBUSY。两者同为 fail-closed：上游采纳模型 C
     * 的确定性判定。激活时同步回写发送上限（响应预留保障）。 */
    size_t est = grad_ctxb_est(system) + grad_ctxb_est(user);
    if (grad_ctxb_active(&ctx->ctxb)) {
        double pred = (double)est * ctx->ctxb.k;
        if (pred > (double)ctx->ctxb.send_budget) {
            AIRY_LOG_WARN("GRAD-LLM: over budget (est=%zu k=%.2f send=%u)", est,
                          ctx->ctxb.k, ctx->ctxb.send_budget);
            return AIRY_ERANGE;
        }
        uint32_t slot_left = ctx->ctxb.n_ctx_slot - (uint32_t)est;
        llm_cfg.max_tokens =
            (uint32_t)llm_cfg.max_tokens < slot_left ? llm_cfg.max_tokens : (int)slot_left;
        if (llm_cfg.max_tokens < 1)
            llm_cfg.max_tokens = 1;
    }

    airy_err_t gate = grad_ctxb_sem_acquire(ctx->max_concurrent, ctx->server_parallel,
                                            GRAD_INFLIGHT_QUEUE_MS);
    if (gate != AIRY_SUCCESS)
        return gate;

    /* 响应释放入口来自注入的 LLM ops 表（llm_d），表缺失时跳过释放。 */
    const airy_llm_ops_t *llm_ops = are_ops_get_llm();

    llm_response_t *resp = NULL;
    int ret = ctx->complete(ctx->complete_ctx, &llm_cfg, &resp);

    if (ret != 0 || !resp || !resp->choices || resp->choice_count == 0 ||
        !resp->choices[0].content) {
        if (resp && llm_ops && llm_ops->response_free)
            llm_ops->response_free(resp);
        grad_ctxb_sem_release();
        AIRY_LOG_WARN("GRAD-LLM: call failed (ret=%d)", ret);
        return AIRY_ESERVICE;
    }

    /* C11 非流式完整性（策略侧）：机制面对非流式不判（max_tokens 截断
     * 属合法消费），GRAD 下游是 JSON 契约解析器——截断/内容过滤/缺终结
     * 必须在此显式失败，禁止半截输出流入 plan/verdict 解析。 */
    const char *fr = resp->finish_reason;
    if (!fr || llm_finish_is_truncated(fr) ||
        strcmp(fr, LLM_FINISH_CONTENT_FILTER) == 0) {
        if (llm_ops && llm_ops->response_free)
            llm_ops->response_free(resp);
        grad_ctxb_sem_release();
        AIRY_LOG_WARN("GRAD-LLM: incomplete output (finish_reason=%s)",
                      fr ? fr : "absent");
        return AIRY_ESERVICE;
    }

    /* C-9 做法①：响应提取先剥围栏/空白/解释文字再交给下游解析器；
     * fence_strip_off=1 仅用于回退对比实验（原文直送）。 */
    const char *raw = resp->choices[0].content;
    size_t len = 0;
    char *text;
    if (ctx->fence_strip_off) {
        len = strlen(raw);
        text = (char *)AIRY_MALLOC(len + 1);
        if (text) {
            __builtin_memcpy(text, raw, len);
            text[len] = '\0';
        }
    } else {
        text = grad_extract_json_body(raw, strlen(raw), &len, NULL);
    }
    if (!text) {
        if (llm_ops && llm_ops->response_free)
            llm_ops->response_free(resp);
        grad_ctxb_sem_release();
        return AIRY_ENOMEM;
    }

    /* 0.1.20 B1-e：真实 token 消耗按调用角色分槽累计（思考 token 保留），
     * 供 feedback / 成本复算区分 prefill/decode 归属模型 A/B。
     * E5：provider 前缀缓存命中同步分槽累计，cache 命中率可观测。 */
    ctx->usage[role].prompt += resp->prompt_tokens;
    ctx->usage[role].completion += resp->completion_tokens;
    ctx->usage[role].total += resp->total_tokens;
    ctx->usage[role].cached += resp->cached_tokens;

    /* C12：真实 prompt token 回馈 k（EWMA），后续轮次预算收敛到真值。 */
    grad_ctxb_k_update(&ctx->ctxb, est, resp->prompt_tokens);
    grad_ctxb_sem_release();

    *out_text = text;
    *out_len = len;
    if (llm_ops && llm_ops->response_free)
        llm_ops->response_free(resp);
    return AIRY_SUCCESS;
}

/**
 * O-99：E-04 语义级复核（模型 B 承载）。
 *
 * 确定性 purpose-drift 只做关键词交集，同义/上下位漂移会漏判。本回调把
 * guard 节点的目标与产出、目标端点一并交给模型 B 做二值语义裁决；任何
 * 不确定（无闭包、调用失败、标签歧义）一律返回 -1，由验证器 fail-closed。
 */
static const char GRAD_E04_SYSTEM_PROMPT[] =
    "你是 GRAD 的 E-04 语义护栏复核器。判断给定任务节点是否仍服务于目标端点"
    "（语义一致即 pass，允许同义改述；偏离、降级或替换目标即 fail）。"
    "只输出 JSON：{\"e04\":\"pass\"} 或 {\"e04\":\"fail\"}，不要输出其他内容。";

int grad_llm_semantic_guard(void *vctx, const airy_gccp_goal_t *goal,
                            const airy_task_plan_t *plan, const char *node_id)
{
    grad_llm_ctx_t *ctx = (grad_llm_ctx_t *)vctx;
    if (!ctx || !ctx->complete || !plan || !node_id)
        return -1;

    const airy_task_node_t *node = NULL;
    for (size_t i = 0; i < plan->task_plan_node_count; i++) {
        const airy_task_node_t *n = plan->task_plan_nodes[i];
        if (n && n->task_node_id && strcmp(n->task_node_id, node_id) == 0) {
            node = n;
            break;
        }
    }
    if (!node)
        return -1;

    char outs[512];
    size_t off = 0;
    outs[0] = '\0';
    for (size_t i = 0; i < node->task_node_outputs_count && i < 4;
         i++) {
        const char *o = node->task_node_outputs[i];
        if (!o)
            continue;
        int w = snprintf(outs + off, sizeof(outs) - off, "- %.200s\n", o);
        if (w < 0)
            break;
        off += (size_t)w;
        if (off >= sizeof(outs))
            break;
    }
    if (off == 0)
        snprintf(outs, sizeof(outs), "- (无输出声明)\n");

    const char *endpoint = (goal && goal->goal_endpoint) ? goal->goal_endpoint : "";
    char user[1536];
    snprintf(user, sizeof(user), "目标端点：%.400s\n节点目标：%.400s\n节点产出：\n%s", endpoint,
             node->task_node_goal ? node->task_node_goal : "", outs);

    char *text = NULL;
    size_t len = 0;
    /* 判据是二值标签而非 JSON 文档：关闭围栏剥离，按原文取标签。 */
    int saved = ctx->fence_strip_off;
    ctx->fence_strip_off = 1;
    airy_err_t err = grad_llm_call(ctx, GRAD_E04_SYSTEM_PROMPT, user,
                                   ctx->s1_verify_model ? ctx->s1_verify_model : ctx->s2_model,
                                   AIRY_GRAD_ROLE_B, &text, &len);
    ctx->fence_strip_off = saved;
    if (err != AIRY_SUCCESS || !text)
        return -1;

    /* 两个标签同时出现即视为歧义：宁可 fail-closed 也不猜。 */
    const char *pass = strstr(text, "\"pass\"");
    const char *fail = strstr(text, "\"fail\"");
    int verdict = -1;
    if (pass && !fail)
        verdict = 1;
    else if (fail && !pass)
        verdict = 0;
    AIRY_FREE(text);
    (void)len;
    return verdict;
}
