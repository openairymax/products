// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

// @owner: team-B
/**
 * @file gateway_dispatch_forward.c
 * @brief Gateway namespace forwarding: L2 protocol client.
 *
 * Namespace forwarding handlers (<daemon>.<method>). The transport behind
 * gateway_dispatch_svc_call moved to the unified southbound A-IPC client face
 * (gateway_aipc_client.c); this file keeps the legacy entry as
 * a thin wrapper plus the forwarding/ACL logic.
 *
 * 收敛：外部可调用方法的枚举/白名单统一由能力注册表
 * （gateway_dispatch_cap_registry.h，cap_key 单一权威源）承载，本文件不再维护
 * 任何方法清单；未登记能力在 gateway_dispatch_handler.c 主派发处
 * fail-closed 拒绝（-32601），防止任意方法透传。
 *
 * Split from gateway_dispatch_handler.c (single responsibility: namespace
 * forwarding).
 */

#include "gateway_dispatch_internal.h"

#include "logging.h"
#include "platform.h"
#include "daemon_security.h"
#include "gateway_aipc_client.h" /* southbound face owns the transport */
#include "gateway_auth.h"

#include "syscalls.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

char *gateway_dispatch_jsonrpc_error(int code, const char *msg, const cJSON *id)
{
    cJSON *resp = cJSON_CreateObject();
    if (!resp)
        return NULL;
    cJSON_AddStringToObject(resp, "jsonrpc", "2.0");
    cJSON *err = cJSON_CreateObject();
    cJSON_AddNumberToObject(err, "code", code);
    cJSON_AddStringToObject(err, "message", msg ? msg : "Unknown error");
    cJSON_AddItemToObject(resp, "error", err);

    if (id && !cJSON_IsNull(id)) {
        if (cJSON_IsString(id)) {
            cJSON_AddStringToObject(resp, "id", id->valuestring);
        } else if (cJSON_IsNumber(id)) {
            cJSON_AddNumberToObject(resp, "id", id->valuedouble);
        } else {
            cJSON_AddNullToObject(resp, "id");
        }
    } else {
        cJSON_AddNullToObject(resp, "id");
    }

    char *out = cJSON_PrintUnformatted(resp);
    cJSON_Delete(resp);
    return out;
}

/**
 * @brief svc 响应回写：将 daemon 响应 id 重写为请求 id（JSON-RPC 2.0 并发
 *        关联合规，daemon 侧回显内部 id），序列化并释放响应树。
 * @return Complete response string (AIRY_MALLOC, caller AIRY_FREE)
 */
char *gateway_dispatch_jsonrpc_emit(cJSON *rroot, const cJSON *req_id)
{
    /* 响应封装的唯一出口：jsonrpc 版本、id 重写、序列化、所有权移交。
     * 此前 ping / shutdown / l0_status 各自手搓同一段信封，三处对 id 的
     * 类型判定还不一致（只认 number 的实现会把字符串 id 降级成 null）。 */
    if (!cJSON_GetObjectItem(rroot, "jsonrpc"))
        cJSON_AddStringToObject(rroot, "jsonrpc", "2.0");
    cJSON *svc_id = cJSON_GetObjectItem(rroot, "id");
    if (svc_id)
        cJSON_DeleteItemFromObject(rroot, "id");
    if (req_id && cJSON_IsString(req_id)) {
        cJSON_AddStringToObject(rroot, "id", req_id->valuestring);
    } else if (req_id && cJSON_IsNumber(req_id)) {
        cJSON_AddNumberToObject(rroot, "id", req_id->valuedouble);
    } else {
        cJSON_AddNullToObject(rroot, "id");
    }
    char *out = cJSON_PrintUnformatted(rroot);
    cJSON_Delete(rroot);
    return out;
}

/**
 * @brief 域转发管道单源：params 序列化 -> SYS_SVC_CALL 派发 -> 响应解析 ->
 *        gateway_dispatch_jsonrpc_emit（响应 id 重写为请求 id）。
 * @param svc_label 错误消息服务标签（"Memory"/"Tool"/"LLM"）；NULL 用通用 "Service"
 * @return jsonrpc 响应文本（调用方接管所有权）；失败返回 gateway_dispatch_jsonrpc_error 文本
 */
static char *svc_forward(cJSON *root, const char *ns, const char *method,
                         const cJSON *params, uint32_t timeout_ms,
                         const char *svc_label)
{
    cJSON *id = cJSON_GetObjectItem(root, "id");

    char *params_str = params ? cJSON_PrintUnformatted(params) : AIRY_STRDUP("{}");
    if (!params_str)
        return gateway_dispatch_jsonrpc_error(-32603, "Out of memory", id);

    /* 架构约束 2026-08-25 "必须走 syscall": 命名域转发统一经 SYS_SVC_CALL
     * 派发（钩子按命名空间路由到对应 daemon 端点，见 gateway_dispatch_svcdispatch.c）。 */
    char *resp = NULL;
    airy_err_t rc = airy_sys_svc_call(ns, method, params_str, timeout_ms, &resp);
    AIRY_FREE(params_str);
    if (rc != AIRY_SUCCESS || !resp) {
        char msg[64];
        snprintf(msg, sizeof(msg), "%s service unreachable",
                 svc_label ? svc_label : "Service");
        return gateway_dispatch_jsonrpc_error(-32603, msg, id);
    }

    cJSON *rroot = cJSON_Parse(resp);
    AIRY_FREE(resp);
    if (!rroot) {
        char msg[96];
        snprintf(msg, sizeof(msg), "%s service returned invalid response",
                 svc_label ? svc_label : "Service");
        return gateway_dispatch_jsonrpc_error(-32603, msg, id);
    }

    return gateway_dispatch_jsonrpc_emit(rroot, id);
}

/**
 * @brief Generic daemon internal service call (legacy entry)
 *
 * Thin wrapper kept for zero call-site churn: the transport (L2-first per
 * blueprint 8.3.3, socket/TCP fallback) now lives in the unified southbound
 * A-IPC client face (gateway_aipc_client.c). See gw_aipc_call().
 *
 * @param sock_path   Target daemon socket path
 * @param method      Internal service method (e.g. "spawn"/"invoke"/"write")
 * @param params_json Method params JSON string (NULL/empty -> "{}")
 * @param timeout_ms  Receive timeout (ms)
 * @return Response JSON string (AIRY_MALLOC, caller AIRY_FREE), or NULL on failure
 */
char *gateway_dispatch_svc_call(const char *sock_path, const char *method, const char *params_json,
                  int timeout_ms)
{
    return gw_aipc_call(sock_path, method, params_json, timeout_ms);
}

/**
 * @brief ACL check for tool execution from external protocols
 *
 * PEP：经 gateway PEP 裁定缓存判定——命中缓存
 * 零 RPC，miss 时向 PDP（cupolas_d）请求裁定并以响应 epoch 对齐失效；
 * PDP 不可达降级本地 ACL（daemon_check_tool_permission，fail-closed）。
 *
 * @param ctx Gateway dispatch ctx（含 cupolas_d socket 端点）
 * @param tool_name Tool name
 * @return 0 allowed, non-zero denied
 */
int gateway_dispatch_acl_check_tool(const gateway_dispatch_ctx_t *ctx, const char *tool_name)
{
    if (!tool_name)
        return -1;
    int rc = gateway_dispatch_pep_check(ctx, GATEWAY_DISPATCH_EXTERNAL_AGENT_ID, tool_name, "execute");
    if (rc != 0) {
        AIRY_LOG_WARN("gateway ACL DENY: agent=%s tool=%s (fail-closed)", GATEWAY_DISPATCH_EXTERNAL_AGENT_ID,
                 tool_name);
        return -1;
    }
    return 0;
}

static int fwd_tool_exec_method(const char *method)
{
    return strcmp(method, "execute") == 0 || strcmp(method, "execute_tool") == 0 ||
           strcmp(method, "submit") == 0;
}

/* 远端仅允许执行与只读查询；register/cancel/pending/approve 等管理面方法
 * 一律拒绝（D-14：此前仅拦 approve+执行类，远端可注册任意工具）。 */
static int fwd_tool_remote_method(const char *method)
{
    static const char *const k_ok[] = {"execute", "execute_tool", "submit",
                                       "list", "list_tools", "get_tool"};

    for (size_t i = 0; i < sizeof(k_ok) / sizeof(k_ok[0]); i++) {
        if (strcmp(method, k_ok[i]) == 0)
            return 1;
    }
    return 0;
}

/* 非本地对端不得以自报主体或自带风险豁免直接驱动工具执行：统一绑定
 * external 主体、剥离 allow_dangerous，并先经 PDP/PEP 裁定工具许可。 */
static int fwd_tool_remote_guard(cJSON *params, const char *method,
                                 const gateway_dispatch_ctx_t *ctx)
{
    if (!fwd_tool_remote_method(method))
        return -1;
    if (!cJSON_IsObject(params))
        return fwd_tool_exec_method(method) ? -1 : 0;
    if (fwd_tool_exec_method(method)) {
        cJSON *tid = cJSON_GetObjectItem(params, "tool_id");
        const char *name = cJSON_IsString(tid) ? tid->valuestring : NULL;
        if (!name || !name[0] || gateway_dispatch_acl_check_tool(ctx, name) != 0)
            return -1;
    }
    cJSON_DeleteItemFromObjectCaseSensitive(params, "allow_dangerous");
    cJSON_DeleteItemFromObjectCaseSensitive(params, "agent_id");
    cJSON_AddStringToObject(params, "agent_id", "external");
    return 0;
}

/**
 * @brief Namespace method forwarding: gateway JSON-RPC <ns>.<method> ->
 *        daemon <method>
 *
 * Same pass-through mode as gateway_dispatch_mem_call: params/response are forwarded
 * as-is, the response id is rewritten to the request id. For tool namespace requests
 * from non-loopback peers the identity and risk flags are bound at the boundary.
 *
 * 方法存在性校验已由主派发经能力注册表（gateway_dispatch_cap_find）完成。
 * wire 方法名取自注册表（rule->method），不再按目标命名空间截取
 * 请求串——plugin.* 转发 tool 命名空间时前缀与目标不一致（plugin_* 方法）。
 *
 * @param rule Forwarding rule (ns/timeout/method，由能力注册表派生)
 * @return Complete JSON-RPC response string from the target daemon
 *         (AIRY_MALLOC), or an error response on failure
 */
char *gateway_dispatch_ns_forward(cJSON *root, const gateway_dispatch_ns_forward_rule_t *rule,
                                  const gateway_dispatch_ctx_t *ctx)
{
    if (!rule || !rule->ns || !rule->method || !*rule->method)
        return gateway_dispatch_jsonrpc_error(-32601, "Method not found",
                             cJSON_GetObjectItem(root, "id"));

    cJSON *params = cJSON_GetObjectItem(root, "params");
    if (strcmp(rule->ns, "tool") == 0 && !gw_local_is()) {
        if (fwd_tool_remote_guard(params, rule->method, ctx) != 0)
            return gateway_dispatch_jsonrpc_error(-32603, "Permission denied",
                                                  cJSON_GetObjectItem(root, "id"));
    }

    return svc_forward(root, rule->ns, rule->method, params,
                       (uint32_t)rule->timeout_ms, NULL);
}

/**
 * @brief mem.* forwarding: gateway JSON-RPC -> mem_d (params/response pass-through)
 *
 * 0.1.6 P1-4：mem.* 方法枚举由能力注册表（GATEWAY_DISPATCH_CAP_KIND_MEM）承载，主派发
 * 已保证方法已登记；本函数直接转发内层方法名（<ns>.<method> 的 method）。
 *
 * Env-gated by AIRY_GATEWAY_MEM_PUBLIC (default true: internal memory service
 * traffic passes; false disables external mem access without affecting the TUI
 * local JSONL).
 */
char *gateway_dispatch_mem_call(cJSON *root)
{
    cJSON *id = cJSON_GetObjectItem(root, "id");
    cJSON *method = cJSON_GetObjectItem(root, "method");
    const char *method_str = cJSON_IsString(method) ? method->valuestring : NULL;
    cJSON *params = cJSON_GetObjectItem(root, "params");

    const char *mem_method = NULL;
    if (method_str && strncmp(method_str, "mem.", 4) == 0)
        mem_method = method_str + 4;
    if (!mem_method || !*mem_method)
        return gateway_dispatch_jsonrpc_error(-32601, "Method not found", id);

    const char *pub = getenv("AIRY_GATEWAY_MEM_PUBLIC");
    if (pub && (strcmp(pub, "false") == 0 || strcmp(pub, "0") == 0)) {
        return gateway_dispatch_jsonrpc_error(-32001, "Memory service access disabled", id);
    }

    return svc_forward(root, "mem", mem_method, params, GATEWAY_DISPATCH_TOOL_TIMEOUT_MS, "Memory");
}

/**
 * @brief llm.list_models forwarding: gateway JSON-RPC -> llm_d list_models
 *
 * Returns all models from the llm_d provider registry plus
 * default_model/default_provider, for CLI/TUI model configuration (read-only,
 * no params, no API key needed). The response id is rewritten to the request
 * id (same concurrency compliance as gateway_dispatch_mem_call).
 */
char *gateway_dispatch_llm_list_models(cJSON *root, const gateway_dispatch_ctx_t *ctx)
{
    (void)ctx; /* 端点解析统一由 svc dispatch 钩子按命名空间完成 */

    return svc_forward(root, "llm", "list_models", NULL,
                       GATEWAY_DISPATCH_LLM_DEFAULT_TIMEOUT_MS, "LLM");
}

/**
 * @brief tool.pending / tool.approve forwarding: gateway JSON-RPC -> tool_d
 *
 * P0 interactive permission approval (Claude Code style permission prompt):
 * external tool.pending -> tool_d "pending"; external tool.approve ->
 * tool_d "approve". params/response pass through, the response id is rewritten
 * to the request id (same concurrency compliance as gateway_dispatch_mem_call).
 */
char *gateway_dispatch_tool_approval_call(cJSON *root, const gateway_dispatch_ctx_t *ctx,
                                const char *tool_method)
{
    cJSON *id = cJSON_GetObjectItem(root, "id");
    cJSON *params = cJSON_GetObjectItem(root, "params");
    (void)ctx; /* 端点解析统一由 svc dispatch 钩子按命名空间完成 */

    if (strcmp(tool_method, "approve") == 0) {
        if (!gw_local_is())
            return gateway_dispatch_jsonrpc_error(-32603, "Permission denied", id);
        const cJSON *req_id = params ? cJSON_GetObjectItem(params, "request_id") : NULL;
        const cJSON *decision = params ? cJSON_GetObjectItem(params, "decision") : NULL;
        if (!cJSON_IsString(req_id) || !req_id->valuestring || !req_id->valuestring[0] ||
            !cJSON_IsString(decision) || !decision->valuestring || !decision->valuestring[0]) {
            return gateway_dispatch_jsonrpc_error(-32602, "Invalid params: request_id and decision required", id);
        }
    }

    return svc_forward(root, "tool", tool_method, params, GATEWAY_DISPATCH_TOOL_TIMEOUT_MS, "Tool");
}
