// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file grad_llm_s2_parse.c
 * @brief GRAD 模型 A 计划解析域
 *
 * 计划 JSON → airy_task_plan_t 的结构解析、schema 前置校验、字段级失败
 * 详情以及保守降级计划；prompt 装配与 LLM 生成入口在 grad_llm_s2_plan.c。
 */

#include "grad_internal.h"

/* C-8：detail 非 NULL 时导出字段级失败详情（index=-1 表示整份结构错误）。 */
static void grad_detail_set(grad_detail_t *detail, int index, const char *field,
                            const char *reason)
{
    if (!detail)
        return;
    detail->index = index;
    snprintf(detail->field, sizeof(detail->field), "%s", field ? field : "");
    snprintf(detail->reason, sizeof(detail->reason), "%s", reason ? reason : "");
}

/* C-12：执行角色缺省绑定的工具名。GRAD 的 act 节点即「执行一步真实
 * 动作」，与 tool_d 的 shell_run 一一对应；映射只在此处定义一次。 */
#define GRAD_ACT_HANDLER "shell_run"

static uint8_t s2_kind_of(const char *s)
{
    if (!s)
        return AIRY_TASK_NODE_AUTO;
    if (strcmp(s, "exec") == 0)
        return AIRY_TASK_NODE_EXEC;
    if (strcmp(s, "verify") == 0)
        return AIRY_TASK_NODE_VERIFY;
    if (strcmp(s, "report") == 0)
        return AIRY_TASK_NODE_REPORT;
    return AIRY_TASK_NODE_AUTO;
}

/* C-12：角色映射补全（意图图与执行图同一张图）。模型未声明 kind 时按
 * 角色定类别：有 handler 即可执行，act 缺省绑 shell_run，verify 只验证，
 * plan/retrieve/reason 只汇报。kind=exec 而角色非 act 且无 handler 时
 * 保留空 handler，交由 dispatch 报 AIRY_EINVAL（契约违约不得静默成功）。 */
static void s2_kind_fill(airy_task_node_t *tn)
{
    const char *role = tn->task_node_agent_role;

    if (tn->task_node_kind == AIRY_TASK_NODE_AUTO) {
        if (tn->task_node_handler_name)
            tn->task_node_kind = AIRY_TASK_NODE_EXEC;
        else if (role && strcmp(role, "act") == 0)
            tn->task_node_kind = AIRY_TASK_NODE_EXEC;
        else if (role && strcmp(role, "verify") == 0)
            tn->task_node_kind = AIRY_TASK_NODE_VERIFY;
        else
            tn->task_node_kind = AIRY_TASK_NODE_REPORT;
    }
    if (tn->task_node_kind == AIRY_TASK_NODE_EXEC && !tn->task_node_handler_name &&
        role && strcmp(role, "act") == 0)
        tn->task_node_handler_name = AIRY_STRDUP(GRAD_ACT_HANDLER);
}

#ifdef AIRY_HAS_CJSON

/* C-12：params 允许字符串（已是 JSON 文本）或内联对象/数组；内联形式
 * 序列化为未格式化文本。cJSON 打印缓冲用 cJSON_free 释放，转出串走
 * AIRY_FREE 域，避免跨分配器释放。 */
static char *s2_params_dup(cJSON *nj)
{
    cJSON *f = cJSON_GetObjectItem(nj, "params");
    char *printed = NULL;
    char *out = NULL;

    if (!f)
        return NULL;
    if (cJSON_IsString(f) && f->valuestring)
        return AIRY_STRDUP(f->valuestring);
    if (!cJSON_IsObject(f) && !cJSON_IsArray(f))
        return NULL;
    printed = cJSON_PrintUnformatted(f);
    if (!printed)
        return NULL;
    out = AIRY_STRDUP(printed);
    cJSON_free(printed);
    return out;
}

#endif /* AIRY_HAS_CJSON */

static airy_err_t grad_parse_plan_impl(const char *json, const char *plan_id,
                                       const char *const *tools, size_t ntools,
                                       airy_task_plan_t **out_plan, grad_detail_t *detail)
{
    grad_detail_set(detail, -1, "", "");
    if (!json || !out_plan) {
        grad_detail_set(detail, -1, "json", "invalid argument");
        return AIRY_EINVAL;
    }
    *out_plan = NULL;
    (void)tools;
    (void)ntools;

#ifdef AIRY_HAS_CJSON
    cJSON *root = cJSON_Parse(json);
    if (!root) {
        grad_detail_set(detail, -1, "json", "syntax");
        return AIRY_ESERVICE;
    }

    /* C1：schema 校验前置——违例整份拒绝（EINVAL），不静默修复。
     * C-8 起 s2_plan 侧默认把该失败直接上报（ESERVICE），不再降级 fallback；
     * 缺省元数据（outputs/inputs/cost）由 C4 在构造后推导补全。
     * plan_id 缺省值必须先于校验归一：否则 schema 以 "missing" 拒绝整份
     * 计划，下方的缺省构造形同虚设，launch 未带 plan_id 的合法计划会被
     * 系统性地降级为 fallback 空壳（终态 fail-closed）。 */
    const char *eff_id = plan_id ? plan_id : GRAD_PLAN_ID_DEFAULT;
    grad_schema_err_t serr;
    /* C-16：除结构校验外，显式 handler 必须来自本轮工具目录快照；
     * tools=NULL 时退化为纯结构校验（既有调用点语义不变）。 */
    if (grad_plan_schema_validate_tools(root, eff_id, tools, ntools, &serr) != AIRY_SUCCESS) {
        AIRY_LOG_WARN("GRAD-A: plan schema violation (node=%d field=%s reason=%s)",
                      serr.index, serr.field, serr.reason);
        grad_detail_set(detail, serr.index, serr.field, serr.reason);
        cJSON_Delete(root);
        return AIRY_EINVAL;
    }

    cJSON *nodes = cJSON_GetObjectItem(root, "nodes");
    if (!cJSON_IsArray(nodes)) {
        grad_detail_set(detail, -1, "nodes", "not_array");
        cJSON_Delete(root);
        return AIRY_ESERVICE;
    }
    size_t n = (size_t)cJSON_GetArraySize(nodes);
    if (n == 0) {
        grad_detail_set(detail, -1, "nodes", "empty");
        cJSON_Delete(root);
        return AIRY_ESERVICE;
    }

    airy_task_plan_t *plan = (airy_task_plan_t *)AIRY_CALLOC(1, sizeof(airy_task_plan_t));
    if (!plan) {
        grad_detail_set(detail, -1, "plan", "alloc");
        cJSON_Delete(root);
        return AIRY_ENOMEM;
    }
    plan->task_plan_id = AIRY_STRDUP(eff_id);
    plan->task_plan_nodes = (airy_task_node_t **)AIRY_CALLOC(n, sizeof(airy_task_node_t *));
    if (!plan->task_plan_nodes) {
        grad_detail_set(detail, -1, "plan", "alloc");
        AIRY_FREE(plan->task_plan_id);
        AIRY_FREE(plan);
        cJSON_Delete(root);
        return AIRY_ENOMEM;
    }

    for (size_t i = 0; i < n; i++) {
        cJSON *node = cJSON_GetArrayItem(nodes, (int)i);
        if (!node)
            continue;
        airy_task_node_t *tn = (airy_task_node_t *)AIRY_CALLOC(1, sizeof(airy_task_node_t));
        if (!tn)
            continue;

        cJSON *id = cJSON_GetObjectItem(node, "id");
        cJSON *goal = cJSON_GetObjectItem(node, "goal");
        cJSON *role = cJSON_GetObjectItem(node, "role");
        tn->task_node_id =
            cJSON_IsString(id) && id->valuestring ? AIRY_STRDUP(id->valuestring) : NULL;
        tn->task_node_goal =
            cJSON_IsString(goal) && goal->valuestring ? AIRY_STRDUP(goal->valuestring) : NULL;
        tn->task_node_agent_role =
            cJSON_IsString(role) && role->valuestring ? AIRY_STRDUP(role->valuestring) : NULL;
        if (tn->task_node_id)
            tn->task_node_id_len = strlen(tn->task_node_id);
        if (tn->task_node_agent_role)
            tn->task_node_role_len = strlen(tn->task_node_agent_role);

        /* C-12：把「意图-产物」节点映射到执行层的「handler + 参数」调用；
         * 角色映射只在 s2_kind_fill 内定义一次（SSoT）。 */
        cJSON *handler = cJSON_GetObjectItem(node, "handler");
        cJSON *kind = cJSON_GetObjectItem(node, "kind");
        tn->task_node_handler_name =
            cJSON_IsString(handler) && handler->valuestring
                ? AIRY_STRDUP(handler->valuestring)
                : NULL;
        tn->task_node_params = s2_params_dup(node);
        tn->task_node_kind = s2_kind_of(cJSON_IsString(kind) ? kind->valuestring : NULL);
        s2_kind_fill(tn);
        tn->task_node_timeout_ms = 30000;
        tn->task_node_priority = 150;

        /* depends */
        cJSON *depends = cJSON_GetObjectItem(node, "depends");
        if (cJSON_IsArray(depends)) {
            size_t dc = (size_t)cJSON_GetArraySize(depends);
            if (dc > 0) {
                tn->task_node_depends_on = (char **)AIRY_CALLOC(dc, sizeof(char *));
                if (tn->task_node_depends_on) {
                    for (size_t d = 0; d < dc; d++) {
                        cJSON *dep = cJSON_GetArrayItem(depends, (int)d);
                        if (cJSON_IsString(dep) && dep->valuestring) {
                            /* 仅在复制成功时推进计数，避免 NULL 槽位被下游解引用 */
                            char *dup = AIRY_STRDUP(dep->valuestring);
                            if (dup)
                                tn->task_node_depends_on[tn->task_node_depends_count++] = dup;
                        }
                    }
                }
            }
        }

        cJSON *inputs = cJSON_GetObjectItem(node, "inputs");
        if (cJSON_IsArray(inputs)) {
            size_t ic = (size_t)cJSON_GetArraySize(inputs);
            if (ic > 0) {
                tn->task_node_inputs = (char **)AIRY_CALLOC(ic, sizeof(char *));
                if (tn->task_node_inputs) {
                    for (size_t d = 0; d < ic; d++) {
                        cJSON *it = cJSON_GetArrayItem(inputs, (int)d);
                        if (cJSON_IsString(it) && it->valuestring) {
                            char *dup = AIRY_STRDUP(it->valuestring);
                            if (dup)
                                tn->task_node_inputs[tn->task_node_inputs_count++] = dup;
                        }
                    }
                }
            }
        }

        cJSON *outputs = cJSON_GetObjectItem(node, "outputs");
        if (cJSON_IsArray(outputs)) {
            size_t oc = (size_t)cJSON_GetArraySize(outputs);
            if (oc > 0) {
                tn->task_node_outputs = (char **)AIRY_CALLOC(oc, sizeof(char *));
                if (tn->task_node_outputs) {
                    for (size_t d = 0; d < oc; d++) {
                        cJSON *ot = cJSON_GetArrayItem(outputs, (int)d);
                        if (cJSON_IsString(ot) && ot->valuestring) {
                            char *dup = AIRY_STRDUP(ot->valuestring);
                            if (dup)
                                tn->task_node_outputs[tn->task_node_outputs_count++] = dup;
                        }
                    }
                }
            }
        }

        /* cost */
        cJSON *cost_t = cJSON_GetObjectItem(node, "cost_time_ms");
        cJSON *cost_m = cJSON_GetObjectItem(node, "cost_mem_mb");
        if (cJSON_IsNumber(cost_t))
            tn->task_node_cost_time_ms = (int64_t)cost_t->valuedouble;
        if (cJSON_IsNumber(cost_m))
            tn->task_node_cost_mem_mb = (int64_t)cost_m->valuedouble;

        /* invariant_guard */
        cJSON *ig = cJSON_GetObjectItem(node, "invariant_guard");
        if (cJSON_IsBool(ig))
            tn->task_node_invariant_guard = (uint8_t)(ig->valueint != 0);

        plan->task_plan_nodes[plan->task_plan_node_count++] = tn;
    }

    /* entry points */
    cJSON *entry = cJSON_GetObjectItem(root, "entry");
    if (cJSON_IsArray(entry)) {
        size_t ec = (size_t)cJSON_GetArraySize(entry);
        if (ec > 0) {
            plan->task_plan_entry_points = (char **)AIRY_CALLOC(ec, sizeof(char *));
            if (plan->task_plan_entry_points) {
                for (size_t d = 0; d < ec; d++) {
                    cJSON *ep = cJSON_GetArrayItem(entry, (int)d);
                    if (cJSON_IsString(ep) && ep->valuestring) {
                        char *dup = AIRY_STRDUP(ep->valuestring);
                        if (dup)
                            plan->task_plan_entry_points[plan->task_plan_entry_count++] = dup;
                    }
                }
            }
        }
    }

    if (plan->task_plan_entry_count == 0) {
        size_t roots = 0;
        for (size_t i = 0; i < plan->task_plan_node_count; i++) {
            airy_task_node_t *tn = plan->task_plan_nodes[i];
            if (tn && tn->task_node_depends_count == 0)
                roots++;
        }
        if (roots > 0) {
            char **grown = (char **)AIRY_REALLOC(
                plan->task_plan_entry_points,
                (plan->task_plan_entry_count + roots) * sizeof(char *));
            if (!grown) {
                cJSON_Delete(root);
                airy_task_plan_free(plan);
                grad_detail_set(detail, -1, "entry", "alloc");
                return AIRY_ENOMEM;
            }
            plan->task_plan_entry_points = grown;
            for (size_t i = 0; i < plan->task_plan_node_count; i++) {
                airy_task_node_t *tn = plan->task_plan_nodes[i];
                if (tn && tn->task_node_depends_count == 0 && tn->task_node_id) {
                    plan->task_plan_entry_points[plan->task_plan_entry_count] =
                        AIRY_STRDUP(tn->task_node_id);
                    if (plan->task_plan_entry_points[plan->task_plan_entry_count])
                        plan->task_plan_entry_count++;
                }
            }
        }
    }

    /* C4：缺省元数据（outputs/inputs/cost）推导补全，只补缺省不覆盖显式值；
     * 推导占比过高时内部告警，不改变成功路径结果。 */
    grad_plan_metadata_fill(plan);

    cJSON_Delete(root);
    *out_plan = plan;
    return AIRY_SUCCESS;
#else
    (void)json;
    airy_task_plan_t *plan = (airy_task_plan_t *)AIRY_CALLOC(1, sizeof(airy_task_plan_t));
    if (!plan)
        return AIRY_ENOMEM;
    plan->task_plan_id = plan_id ? AIRY_STRDUP(plan_id) : AIRY_STRDUP("grad_plan");
    airy_task_node_t *node = (airy_task_node_t *)AIRY_CALLOC(1, sizeof(airy_task_node_t));
    if (!node) {
        AIRY_FREE(plan->task_plan_id);
        AIRY_FREE(plan);
        return AIRY_ENOMEM;
    }
    node->task_node_id = AIRY_STRDUP("S_01");
    node->task_node_id_len = 4;
    node->task_node_goal = AIRY_STRDUP("execute confirmed goal");
    node->task_node_agent_role = AIRY_STRDUP("act");
    node->task_node_role_len = 3;
    s2_kind_fill(node);
    node->task_node_timeout_ms = 30000;
    node->task_node_priority = 150;
    plan->task_plan_nodes = (airy_task_node_t **)AIRY_CALLOC(1, sizeof(airy_task_node_t *));
    if (!plan->task_plan_nodes) {
        AIRY_FREE(node->task_node_id);
        AIRY_FREE(node->task_node_goal);
        AIRY_FREE(node->task_node_agent_role);
        AIRY_FREE(node);
        AIRY_FREE(plan->task_plan_id);
        AIRY_FREE(plan);
        return AIRY_ENOMEM;
    }
    plan->task_plan_nodes[0] = node;
    plan->task_plan_node_count = 1;
    grad_plan_metadata_fill(plan);
    plan->task_plan_entry_points = (char **)AIRY_CALLOC(1, sizeof(char *));
    if (plan->task_plan_entry_points) {
        plan->task_plan_entry_points[0] = AIRY_STRDUP("S_01");
        plan->task_plan_entry_count = 1;
    }
    *out_plan = plan;
    return AIRY_SUCCESS;
#endif
}

airy_err_t grad_parse_plan_json_ex_tools(const char *json, const char *plan_id,
                                         const char *const *tools, size_t ntools,
                                         airy_task_plan_t **out_plan, grad_detail_t *detail)
{
    return grad_parse_plan_impl(json, plan_id, tools, ntools, out_plan, detail);
}

airy_err_t grad_parse_plan_json_ex(const char *json, const char *plan_id,
                                   airy_task_plan_t **out_plan, grad_detail_t *detail)
{
    return grad_parse_plan_impl(json, plan_id, NULL, 0, out_plan, detail);
}

airy_err_t grad_parse_plan_json(const char *json, const char *plan_id,
                                airy_task_plan_t **out_plan)
{
    return grad_parse_plan_impl(json, plan_id, NULL, 0, out_plan, NULL);
}

/* 保守降级计划：单节点空壳，以 "fallback_" 前缀标记（engine 采纳前拒绝）。
 * C-8 做法②：fallback 只允许在修补轮内部占位，且必须携带最小可验元数据
 * （1 个 output、1 个 cost 估计、`lit:` 输入），否则 C 的四路验证对
 * 空壳无能为力、B 只能盲判。任一 STRDUP/分配失败返回 ENOMEM（空壳计划
 * 不得带 NULL 节点流入下游）。 */
airy_err_t grad_fallback_plan(airy_task_plan_t **out_plan)
{
    airy_task_plan_t *fb = (airy_task_plan_t *)AIRY_CALLOC(1, sizeof(*fb));
    if (!fb)
        return AIRY_ENOMEM;
    fb->task_plan_id = AIRY_STRDUP("fallback_grad_plan");
    fb->task_plan_node_count = 1;
    fb->task_plan_nodes = (airy_task_node_t **)AIRY_CALLOC(1, sizeof(airy_task_node_t *));
    if (!fb->task_plan_id || !fb->task_plan_nodes) {
        airy_task_plan_free(fb);
        return AIRY_ENOMEM;
    }
    airy_task_node_t *n = (airy_task_node_t *)AIRY_CALLOC(1, sizeof(*n));
    if (!n) {
        /* 节点分配失败不得返回含 NULL 节点的计划（下游遍历会解引用
         * 崩溃），整体按失败处理。 */
        airy_task_plan_free(fb);
        return AIRY_ENOMEM;
    }
    n->task_node_id = AIRY_STRDUP("fallback");
    n->task_node_goal = AIRY_STRDUP("execute the confirmed goal");
    n->task_node_agent_role = AIRY_STRDUP("act");
    n->task_node_role_len = 3;
    s2_kind_fill(n);
    n->task_node_inputs = (char **)AIRY_CALLOC(1, sizeof(char *));
    n->task_node_outputs = (char **)AIRY_CALLOC(1, sizeof(char *));
    if (n->task_node_inputs)
        n->task_node_inputs[0] = AIRY_STRDUP("lit:seed");
    if (n->task_node_outputs)
        n->task_node_outputs[0] = AIRY_STRDUP("fallback_result");
    if (n->task_node_inputs && n->task_node_inputs[0])
        n->task_node_inputs_count = 1;
    if (n->task_node_outputs && n->task_node_outputs[0])
        n->task_node_outputs_count = 1;
    n->task_node_cost_time_ms = 1000;
    n->task_node_cost_mem_mb = 64;
    if (!n->task_node_id || !n->task_node_goal || !n->task_node_agent_role ||
        n->task_node_inputs_count == 0 || n->task_node_outputs_count == 0) {
        airy_task_plan_free(fb);
        return AIRY_ENOMEM;
    }
    fb->task_plan_nodes[0] = n;
    *out_plan = fb;
    return AIRY_SUCCESS;
}
