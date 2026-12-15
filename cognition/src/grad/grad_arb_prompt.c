// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file grad_arb_prompt.c
 * @brief 模型 B 仲裁 prompt 装配域（六级装配与失败轮 prompt）。
 *
 * 只负责文本装配与按字符预算裁剪，不做 LLM 调用与裁决解析；
 * 裁决流程见 grad_llm_s1_arbiter.c。
 */

#include "grad_internal.h"

#include <stdarg.h>

/* 焦点节点上限：全文注入的节点数，防止 guard 密集计划撑爆 prompt */
#define ARB_FOCUS_MAX 8

#define ARB_FOOTER "\n\nRender your verdict now as the single JSON object defined above."

/**
 * @brief 可增长拼接缓冲（OOM 后置 bad，后续写入静默丢弃）。
 *
 * 与 grad_patch.c 的定长 pbuf 不同：本文件的片段长度由计划内容决定，
 * 必须在运行期扩展；bad 标志让失败只需在收尾处检查一次。
 */
typedef struct abuf {
    char *p;
    size_t len;
    size_t cap;
    int bad;
} abuf_t;

static int ab_init(abuf_t *b)
{
    b->cap = 256;
    b->len = 0;
    b->bad = 0;
    b->p = (char *)AIRY_MALLOC(b->cap);
    if (!b->p) {
        b->cap = 0;
        b->bad = 1;
        return -1;
    }
    b->p[0] = '\0';
    return 0;
}

static int ab_grow(abuf_t *b, size_t need)
{
    if (b->bad)
        return -1;
    if (b->len + need + 1 <= b->cap)
        return 0;
    size_t nc = b->cap ? b->cap : 256;
    while (nc < b->len + need + 1)
        nc *= 2;
    char *np = (char *)AIRY_REALLOC(b->p, nc);
    if (!np) {
        b->bad = 1;
        return -1;
    }
    b->p = np;
    b->cap = nc;
    return 0;
}

static void ab_add(abuf_t *b, const char *s)
{
    if (!s || !s[0] || b->bad)
        return;
    size_t n = strlen(s);
    if (ab_grow(b, n) != 0)
        return;
    AIRY_MEMCPY(b->p + b->len, s, n);
    b->len += n;
    b->p[b->len] = '\0';
}

static void ab_put(abuf_t *b, const char *fmt, ...)
{
    if (b->bad)
        return;
    char tmp[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    if (n < 0) {
        b->bad = 1;
        return;
    }
    if ((size_t)n < sizeof(tmp)) {
        ab_add(b, tmp);
        return;
    }
    if (ab_grow(b, (size_t)n) != 0)
        return;
    va_start(ap, fmt);
    vsnprintf(b->p + b->len, b->cap - b->len, fmt, ap);
    va_end(ap);
    b->len += (size_t)n;
}

static void ab_free(abuf_t *b)
{
    if (!b || !b->p)
        return;
    AIRY_FREE(b->p);
    b->p = NULL;
    b->len = 0;
    b->cap = 0;
    b->bad = 0;
}

/** @brief UTF-8 安全截断：退掉被截断的多字节序列首字节。 */
static size_t u8_cut(const char *s, size_t n)
{
    while (n > 0 && (s[n - 1] & 0xC0) == 0x80)
        n--;
    if (n > 0 && (s[n - 1] & 0x80))
        n--;
    return n;
}

/** @brief 焦点判定：guard 节点 ∪ 报告点名的受影响节点。 */
static int nd_focus(const airy_task_node_t *n, const airy_grad_report_t *rep)
{
    if (n->task_node_invariant_guard)
        return 1;
    if (rep->affected_node[0] && n->task_node_id &&
        strcmp(n->task_node_id, rep->affected_node) == 0)
        return 1;
    return 0;
}

static void nd_deps(abuf_t *b, const airy_task_node_t *n)
{
    ab_add(b, "[");
    for (size_t i = 0; i < n->task_node_depends_count; i++)
        ab_put(b, "%s%s", i ? "," : "",
               (n->task_node_depends_on && n->task_node_depends_on[i])
                   ? n->task_node_depends_on[i]
                   : "?");
    ab_add(b, "]");
}

static void nd_sig(abuf_t *b, const char *label, char **items, size_t count)
{
    ab_put(b, "%s=[", label);
    for (size_t i = 0; i < count; i++)
        ab_put(b, "%s%s", i ? "," : "", (items && items[i]) ? items[i] : "?");
    ab_add(b, "]");
}

/** @brief 焦点节点全文：B 需要看到 goal/依赖/签名才能给出可定位缺陷。 */
static void nd_full(abuf_t *b, const airy_task_node_t *n)
{
    ab_put(b, "- %s | role=%s | prio=%u | timeout=%ums | guard=%u\n",
           n->task_node_id ? n->task_node_id : "?",
           n->task_node_agent_role ? n->task_node_agent_role : "-",
           (unsigned)n->task_node_priority, (unsigned)n->task_node_timeout_ms,
           (unsigned)n->task_node_invariant_guard);
    ab_put(b, "  goal: %s\n", n->task_node_goal ? n->task_node_goal : "-");
    ab_add(b, "  depends: ");
    nd_deps(b, n);
    ab_add(b, "\n  ");
    nd_sig(b, "in", n->task_node_inputs, n->task_node_inputs_count);
    ab_add(b, " ");
    nd_sig(b, "out", n->task_node_outputs, n->task_node_outputs_count);
    ab_add(b, "\n");
}

static void nd_sum(abuf_t *b, const airy_task_node_t *n)
{
    /* §5.2b.9 S3：摘要行 goal 截 120 字符（UTF-8 安全），截断加注。 */
    const char *g = n->task_node_goal ? n->task_node_goal : "";
    char gc[121];
    int cut = 0;
    if (strlen(g) > 120) {
        size_t n8 = u8_cut(g, 120);
        AIRY_MEMCPY(gc, g, n8);
        gc[n8] = '\0';
        g = gc;
        cut = 1;
    }
    ab_put(b, "- %s | role=%s | prio=%u | goal=%s%s | depends=",
           n->task_node_id ? n->task_node_id : "?",
           n->task_node_agent_role ? n->task_node_agent_role : "-",
           (unsigned)n->task_node_priority, g, cut ? "[cut]" : "");
    nd_deps(b, n);
    ab_add(b, "\n");
}

/** @brief 追加一轮裁决到环形历史（保留最近 GRAD_ARBITER_MAX_HISTORY 条）。 */
static void hist_push(grad_llm_ctx_t *ctx, const grad_verdict_t *v)
{
    if (!ctx || !v)
        return;
    char line[GRAD_ARBITER_HIST_LINE];
    const char *code = v->defect_count ? v->defects[0].code : "none";
    const char *node = v->defect_count ? v->defects[0].node_id : "-";
    int n = snprintf(line, sizeof(line), "round=%u verdict=%s defects=%zu first=%s@%s",
                     (unsigned)ctx->round_index,
                     (v->kind == GRAD_VD_ACCEPT) ? "accept" : "reject", v->defect_count,
                     code, node);
    if (n < 0)
        return;
    if ((size_t)n >= sizeof(line))
        line[sizeof(line) - 1] = '\0';

    if (ctx->round_hist_count < GRAD_ARBITER_MAX_HISTORY) {
        AIRY_MEMCPY(ctx->round_hist[ctx->round_hist_count], line, strlen(line) + 1);
        ctx->round_hist_count++;
        return;
    }
    for (uint32_t i = 1; i < GRAD_ARBITER_MAX_HISTORY; i++)
        AIRY_MEMCPY(ctx->round_hist[i - 1], ctx->round_hist[i], GRAD_ARBITER_HIST_LINE);
    AIRY_MEMCPY(ctx->round_hist[GRAD_ARBITER_MAX_HISTORY - 1], line, strlen(line) + 1);
}

/**
 * @brief 构建 B 的 user prompt（六级装配，见文件头）。
 *
 * @param over_budget [out] C12 激活且不可裁核心超预算时置 1（返回 NULL）
 * @param out_omitted [out] 预算内放不下而被丢弃的摘要节点数（可 NULL）
 * @ownership 返回串由调用方 AIRY_FREE；OOM 或超预算返回 NULL。
 */
char *grad_arb_prompt(const airy_gccp_goal_t *goal, const airy_grad_report_t *report,
                      const airy_task_plan_t *plan, const grad_llm_ctx_t *ctx,
                      int *over_budget, size_t *out_omitted)
{
    if (over_budget)
        *over_budget = 0;
    if (out_omitted)
        *out_omitted = 0;

    char *goal_json = grad_goal_to_json(goal, ctx);
    const char *gfrag = goal_json ? goal_json : "null";
    int goal_cut = 0;
    if (strlen(gfrag) > GRAD_ARBITER_GOAL_MAX_CHARS) {
        goal_json[u8_cut(goal_json, GRAD_ARBITER_GOAL_MAX_CHARS)] = '\0';
        goal_cut = 1;
    }

    char *report_json = NULL;
    if (airy_grad_report_to_json(report, &report_json) != AIRY_SUCCESS || !report_json) {
        /* OOM 时退化为空对象：报告仅用于注入与落盘，不影响契约解析 */
        report_json = NULL;
    }

    abuf_t core = {0}, sums = {0}, guards = {0}, hist = {0};
    char *out = NULL;
    int init_ok = ab_init(&core);
    init_ok |= ab_init(&sums);
    init_ok |= ab_init(&guards);
    init_ok |= ab_init(&hist);
    if (init_ok != 0)
        goto done;

    ab_add(&core, "You arbitrate a GRAD task plan against its confirmed goal.\n\n"
                  "Confirmed goal (G):\n");
    ab_add(&core, gfrag);
    if (goal_cut)
        ab_add(&core, "\n[goal_truncated]");
    ab_add(&core, "\n\nVerification report (Model C):\n");
    ab_add(&core, report_json ? report_json : "{}");
    ab_add(&core, "\n\nFocus nodes (full text; every defect node_id must exist in "
                  "this plan):\n");

    size_t focus_n = 0;
    for (size_t i = 0; i < plan->task_plan_node_count; i++) {
        const airy_task_node_t *n = plan->task_plan_nodes[i];
        if (!n || !nd_focus(n, report))
            continue;
        if (focus_n >= ARB_FOCUS_MAX)
            continue;
        nd_full(&core, n);
        focus_n++;
    }
    if (focus_n == 0)
        ab_add(&core, "(none)\n");

    /* 未被全文渲染的 guard 节点：id(goal) 供 E-04 目的漂移评估（去重） */
    for (size_t i = 0; i < plan->task_plan_node_count; i++) {
        const airy_task_node_t *n = plan->task_plan_nodes[i];
        if (!n || !n->task_node_invariant_guard || nd_focus(n, report))
            continue;
        ab_put(&guards, "%s (%s)\n", n->task_node_id ? n->task_node_id : "?",
               n->task_node_goal ? n->task_node_goal : "");
    }

    for (uint32_t i = 0; i < ctx->round_hist_count; i++)
        ab_put(&hist, "%s\n", ctx->round_hist[i]);

    /* 预算（C12 §5.2b.9）：cap 由 n_ctx_slot 派生（域关闭时回退
     * GRAD_ARBITER_PROMPT_MAX_CHARS）。1-3 级不可裁；cap 内放不下核心
     * 时返回 NULL + over_budget=1（fail-closed，B 侧弃权、采纳 C 的
     * 确定性判定）。域关闭时保持旧行为（允许溢出、丢摘要），零回归。 */
    size_t footer = sizeof(ARB_FOOTER) - 1;
    size_t limit = grad_ctxb_char_cap(&ctx->ctxb);
    size_t base = core.len + guards.len + hist.len + footer + 128;
    if (base > limit) {
        if (grad_ctxb_active(&ctx->ctxb)) {
            if (over_budget)
                *over_budget = 1;
            goto done;
        }
        AIRY_LOG_WARN("GRAD-B: prompt core %zu exceeds budget %d, summaries dropped", base,
                      GRAD_ARBITER_PROMPT_MAX_CHARS);
        limit = base;
    }

    /* 第 4 级：其余节点摘要，自最低 priority 起丢弃（同值按原序） */
    size_t shown = 0, omitted = 0;
    int full = 0;
    for (int p = 255; p >= 0; p--) {
        for (size_t i = 0; i < plan->task_plan_node_count; i++) {
            const airy_task_node_t *n = plan->task_plan_nodes[i];
            if (!n || nd_focus(n, report) || (int)n->task_node_priority != p)
                continue;
            if (full) {
                omitted++;
                continue;
            }
            abuf_t line;
            if (ab_init(&line) != 0) {
                full = 1;
                omitted++;
                continue;
            }
            nd_sum(&line, n);
            if (!line.bad && base + sums.len + line.len <= limit) {
                ab_add(&sums, line.p);
                shown++;
            } else {
                full = 1;
                omitted++;
            }
            ab_free(&line);
        }
    }
    if (out_omitted)
        *out_omitted = omitted;

    out = (char *)AIRY_MALLOC(core.len + sums.len + guards.len + hist.len + footer + 256);
    if (out) {
        abuf_t buf;
        buf.p = out;
        buf.len = 0;
        buf.cap = core.len + sums.len + guards.len + hist.len + footer + 256;
        buf.bad = 0;
        out[0] = '\0';

        ab_add(&buf, core.p);
        ab_put(&buf, "\nOther nodes (summary; %zu shown, %zu omitted, lowest priority "
                     "dropped first):\n", shown, omitted);
        ab_add(&buf, sums.len ? sums.p : "(none)\n");
        ab_add(&buf, "\nInvariant-guard nodes (E-04 scope):\n");
        ab_add(&buf, guards.len ? guards.p : "none\n");
        if (hist.len) {
            ab_add(&buf, "\nRound history (most recent last; do not repeat a fixed "
                         "defect):\n");
            ab_add(&buf, hist.p);
        }
        ab_add(&buf, ARB_FOOTER);
    }

done:
    ab_free(&core);
    ab_free(&sums);
    ab_free(&guards);
    ab_free(&hist);
    if (goal_json)
        AIRY_FREE(goal_json);
    if (report_json)
        AIRY_FREE(report_json);
    return out;
}

#define ARB_FAIL_FOOTER "\n\nRender your verdict now as the single JSON object defined above."
char *grad_arb_fail(const grad_arb_fail_in_t *in, int with_ext)
{
    abuf_t b;
    if (ab_init(&b) != 0)
        return NULL;

    ab_add(&b, "Model C rejected this plan. Decide how to repair it.\n\n"
               "Confirmed goal (G):\n");
    ab_add(&b, (in->goal_json && in->goal_json[0]) ? in->goal_json : "null");
    ab_put(&b, "\n\nVerification report (Model C, round %u):\n", (unsigned)(in->round + 1));
    ab_add(&b, (in->c_report_json && in->c_report_json[0]) ? in->c_report_json : "{}");
    ab_add(&b, "\n\nFailed node (full text, depth 1):\n");
    ab_add(&b, (in->failed_node_json && in->failed_node_json[0]) ? in->failed_node_json : "{}");

    if (with_ext) {
        ab_add(&b, "\n\nDirect neighbours (predecessors then successors, max 4 each):\n");
        ab_add(&b, (in->neighbors_json && in->neighbors_json[0]) ? in->neighbors_json : "{}");
        ab_add(&b, "\n\nPrevious rounds (most recent last, max 3):\n");
        ab_add(&b, (in->round_history_json && in->round_history_json[0])
                       ? in->round_history_json
                       : "[]");
        ab_add(&b, "\nRejected rounds above were judged by Model C, not by you. "
                   "Do NOT reproduce the same defect. If the same defect recurs, "
                   "state why the plan cannot avoid it.");
    } else {
        ab_add(&b, "\n\n[neighbours and round history omitted: prompt budget]");
    }
    ab_add(&b, ARB_FAIL_FOOTER);

    if (b.bad) {
        ab_free(&b);
        return NULL;
    }
    return b.p;
}

