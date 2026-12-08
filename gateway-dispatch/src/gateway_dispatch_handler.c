// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

// @owner: team-B
/**
 * @file gateway_dispatch_handler.c
 * @brief Gateway dispatch handler: ctx lifecycle + main dispatch +
 *        protocol entry.
 *
 * SEC-017 compliant: all features are real implementations, no stubs.
 * Chain: HTTP JSON-RPC agent.run -> dual-think/orchestration -> returns
 * the chat result.
 *
 * Split from the original 2608-line monolith by single responsibility
 * (2026-08-11):
 *   - gateway_dispatch_forward.c  namespace forwarding (L2 protocol client)
 *   - gateway_dispatch_agent.c    LLM calls + ReAct tool loop + agent.run
 *                            orchestration (dual-think injection + cancel)
 *   - gateway_dispatch_backend.c  MCP/OpenAI/A2A protocol backends
 *   - gateway_dispatch_hall.c     hall.* task board / event stream / chain (in-gateway)
 *   - gateway_dispatch_cap_registry.c unified capability registry (0.1.6 P1-4: cap_key
 *                            single source of truth for external capabilities)
 * This file keeps: ctx lifecycle, JSON-RPC main dispatch, protocol-detection entry.
 */

#include "gateway_dispatch_handler.h"

#include "gateway_dispatch_internal.h"

#include "gateway_dispatch_cap_registry.h"

#include "gateway_service.h"

#include "logging.h"
#include "platform.h"
#include "gateway_protocol_router.h"
#include "daemon_security.h"
#include "http_gateway.h"

#include "svc_model_defaults.h"

#include "daemon_heapstore_bootstrap.h"

#include <cjson/cJSON.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* Resolve the daemon endpoint: <ENV_NAME> override ->
 * airy_runtime_dir()/<sock_name> -> <sock_name>. Kept consistent with the
 * daemon-side single source of truth: airy_runtime_dir() resolves $AIRY_HOME/run,
 * defaulting to ~/.airymaxrt/run.
 *
 * Windows: daemon IPC 走 TCP 回环（daemon_main.h parse_args 平台分支强制），
 * 端点约定为 "host:port"，主机恒为 127.0.0.1，端口取自 airy_defaults.h
 * 私有端口带 SSoT（唯一权威定义，此处禁止复刻字面量）。 */
static void resolve_daemon_sock(char *out, size_t out_size, const char *env_name,
                                   const char *sock_name)
{
    const char *env = getenv(env_name);
    if (env && *env) {
        AIRY_STRNCPY_TERM(out, env, out_size);
        return;
    }
#ifdef _WIN32
    static const struct { const char *ns; unsigned port; } WIN_SOCK_TCP[] = {
        {"llm.sock", AIRY_PORT_LLM_D},         {"tool.sock", AIRY_PORT_TOOL_D},
        {"market.sock", AIRY_PORT_MARKET_D},   {"sched.sock", AIRY_PORT_SCHED_D},
        {"mem.sock", AIRY_PORT_MEM_D},         {"agent.sock", AIRY_PORT_AGENT_D},
        {"a2a.sock", AIRY_PORT_A2A_D},         {"maths.sock", AIRY_PORT_MATHS_D},
        {"cupolas.sock", AIRY_PORT_CUPOLAS_D}, {"think.sock", AIRY_PORT_THINK_D},
        {"hook.sock", AIRY_PORT_HOOK},         {"channel.sock", AIRY_PORT_CHANNEL_D},
        {"monit.sock", AIRY_PORT_MONIT_D},     {"notify.sock", AIRY_PORT_NOTIFY_D},
    };
    for (size_t i = 0; i < sizeof(WIN_SOCK_TCP) / sizeof(WIN_SOCK_TCP[0]); i++) {
        if (strcmp(sock_name, WIN_SOCK_TCP[i].ns) == 0) {
            snprintf(out, out_size, "127.0.0.1:%u", WIN_SOCK_TCP[i].port);
            return;
        }
    }
    AIRY_STRNCPY_TERM(out, sock_name, out_size);
#else
    const char *run_dir = airy_runtime_dir();
    if (run_dir && *run_dir) {
        snprintf(out, out_size, "%s/%s", run_dir, sock_name);
    } else {
        AIRY_STRNCPY_TERM(out, sock_name, out_size);
    }
#endif
}

gateway_dispatch_ctx_t *gateway_dispatch_ctx_create(void)
{
    gateway_dispatch_ctx_t *ctx =
        (gateway_dispatch_ctx_t *)AIRY_CALLOC(1, sizeof(gateway_dispatch_ctx_t));
    if (!ctx)
        return NULL;

    /* Each daemon socket: <DAEMON>_SOCK env -> $AIRY_RUNTIME_DIR/<name>.sock ->
     * $AIRY_HOME/run/<name>.sock */
    resolve_daemon_sock(ctx->llm_sock_path, sizeof(ctx->llm_sock_path), "AIRY_LLM_SOCK",
                           "llm.sock");
    resolve_daemon_sock(ctx->tool_sock_path, sizeof(ctx->tool_sock_path), "AIRY_TOOL_SOCK",
                           "tool.sock");
    resolve_daemon_sock(ctx->agent_sock_path, sizeof(ctx->agent_sock_path), "AIRY_AGENT_SOCK",
                           "agent.sock");
    resolve_daemon_sock(ctx->mem_sock_path, sizeof(ctx->mem_sock_path), "AIRY_MEM_SOCK",
                           "mem.sock");
    resolve_daemon_sock(ctx->sched_sock_path, sizeof(ctx->sched_sock_path), "AIRY_SCHED_SOCK",
                           "sched.sock");
    /* 预算树（0.1.21 C-21）：把本进程实际生效的转发预算打进日志，
     * 使「查配置」与「看运行」不再需要人肉推算。 */
    airy_budget_log("gateway");
    resolve_daemon_sock(ctx->think_sock_path, sizeof(ctx->think_sock_path), "AIRY_THINK_SOCK",
                           "think.sock");
    resolve_daemon_sock(ctx->a2a_sock_path, sizeof(ctx->a2a_sock_path), "AIRY_A2A_SOCK",
                           "a2a.sock");
    resolve_daemon_sock(ctx->notify_sock_path, sizeof(ctx->notify_sock_path), "AIRY_NOTIFY_SOCK",
                           "notify.sock");
    resolve_daemon_sock(ctx->market_sock_path, sizeof(ctx->market_sock_path), "AIRY_MARKET_SOCK",
                           "market.sock");
    resolve_daemon_sock(ctx->hook_sock_path, sizeof(ctx->hook_sock_path), "AIRY_HOOK_SOCK",
                           "hook.sock");
    resolve_daemon_sock(ctx->monit_sock_path, sizeof(ctx->monit_sock_path), "AIRY_MONIT_SOCK",
                           "monit.sock");
    resolve_daemon_sock(ctx->channel_sock_path, sizeof(ctx->channel_sock_path),
                           "AIRY_CHANNEL_SOCK", "channel.sock");
    resolve_daemon_sock(ctx->cupolas_sock_path, sizeof(ctx->cupolas_sock_path),
                           "AIRY_CUPOLAS_SOCK", "cupolas.sock");
    resolve_daemon_sock(ctx->maths_sock_path, sizeof(ctx->maths_sock_path), "AIRY_MATHS_SOCK",
                           "maths.sock");

    const char *tcp_env = getenv("AIRY_LLM_TCP_ADDR");
    AIRY_STRNCPY_TERM(ctx->llm_tcp_addr, (tcp_env && *tcp_env) ? tcp_env : "127.0.0.1",
                      sizeof(ctx->llm_tcp_addr));
    const char *port_env = getenv("AIRY_LLM_TCP_PORT");
    ctx->llm_tcp_port =
        (port_env && *port_env) ? (uint16_t)atoi(port_env) : GATEWAY_DISPATCH_LLM_DEFAULT_TCP_PORT;

    /* 默认模型经 svc_model_defaults_resolve() 解析（唯一入口）：env
     * AIRY_AGENT_MODEL > 用户覆盖 $AIRY_CONFIG_DIR/model.yaml > 请求 model。
     * gateway 不再自行扫描 model.yaml，与 llm_d / agent_d runner 同源；
     * 无来源时留空并由请求期 fail-closed，不注入任何厂商默认值。 */
    if (svc_model_defaults_resolve(NULL, NULL, ctx->default_model, sizeof(ctx->default_model), NULL,
                                   0) != 0)
        AIRY_LOG_WARN("gateway: no default model configured (model.yaml / AIRY_AGENT_MODEL)");

    /* 架构约束 2026-08-25 "必须走 syscall": 注入微核心服务统一派发钩子，
     * gateway 对 daemon 的所有派发经 airy_sys_svc_call() (SYS_SVC_CALL)
     * 完成（见 gateway_dispatch_svcdispatch.c）。 */
    gateway_dispatch_sys_svc_dispatch_init(ctx);

    /* PEP 订阅 airy.cupolas.epoch → 策略热更新
     * 主动失效缓存（<1s 生效）。fail-open：notify_d 不在线仅重连。 */
    gateway_dispatch_pep_epoch_observe(ctx);

    return ctx;
}

int gateway_dispatch_ctx_set_shutdown_cb(gateway_dispatch_ctx_t *ctx, gateway_dispatch_shutdown_fn_t cb,
                                         void *user_data)
{
    if (!ctx)
        return AIRY_ERR_INVALID_PARAM;
    ctx->on_shutdown = cb;
    ctx->shutdown_user_data = user_data;
    return AIRY_SUCCESS;
}

void gateway_dispatch_ctx_destroy(gateway_dispatch_ctx_t *ctx)
{
    if (!ctx)
        return;

    gateway_dispatch_sys_svc_dispatch_cleanup();
    AIRY_FREE(ctx);
}

char *gateway_dispatch_handle(void *request, void *user_data)
{
    const char *req = (const char *)request;
    gateway_dispatch_ctx_t *ctx = (gateway_dispatch_ctx_t *)user_data;
    if (!req || !ctx) {
        return gateway_dispatch_jsonrpc_error(-32600, "Invalid request", NULL);
    }

    cJSON *root = cJSON_Parse(req);
    if (!root) {
        return gateway_dispatch_jsonrpc_error(-32700, "Parse error", NULL);
    }

    cJSON *method = cJSON_GetObjectItem(root, "method");
    if (!cJSON_IsString(method)) {
        cJSON_Delete(root);
        return gateway_dispatch_jsonrpc_error(-32600, "Invalid Request", NULL);
    }

    daemon_heapstore_log("gateway_d", 1, method->valuestring, NULL);

    char *resp = NULL;

    /* L0 传输级方法（非能力，不入能力注册表）：ping / shutdown */
    if (strcmp(method->valuestring, "ping") == 0) {
        cJSON *id = cJSON_GetObjectItem(root, "id");
        cJSON *out = cJSON_CreateObject();
        cJSON_AddStringToObject(out, "jsonrpc", "2.0");
        if (id && cJSON_IsNumber(id)) {
            cJSON_AddNumberToObject(out, "id", id->valuedouble);
        } else {
            cJSON_AddNullToObject(out, "id");
        }
        cJSON *result = cJSON_CreateObject();
        cJSON_AddStringToObject(result, "status", "ok");
        cJSON_AddItemToObject(out, "result", result);
        resp = cJSON_PrintUnformatted(out);
        cJSON_Delete(out);
    } else if (strcmp(method->valuestring, "shutdown") == 0) {
        /* Standard L2 method <ns>.shutdown (02-l2-service-protocol.md §6.1:
         * graceful stop). Build the success response first, then invoke the
         * host callback to trigger the real graceful exit (main loop exits),
         * so the response is not cut off by the shutdown. */
        cJSON *id = cJSON_GetObjectItem(root, "id");
        cJSON *out = cJSON_CreateObject();
        cJSON_AddStringToObject(out, "jsonrpc", "2.0");
        if (id && cJSON_IsNumber(id)) {
            cJSON_AddNumberToObject(out, "id", id->valuedouble);
        } else {
            cJSON_AddNullToObject(out, "id");
        }
        cJSON *result = cJSON_CreateObject();
        cJSON_AddStringToObject(result, "status", "shutting_down");
        cJSON_AddItemToObject(out, "result", result);
        resp = cJSON_PrintUnformatted(out);
        cJSON_Delete(out);
        if (ctx->on_shutdown) {
            ctx->on_shutdown(ctx->shutdown_user_data);
        } else {
            AIRY_LOG_WARN("gateway: shutdown requested but no shutdown callback registered");
        }
    } else {
        /* 统一能力网关（0.1.6 P1-4）：cap_key 单一权威源查表分派。
         * 能力注册表（gateway_dispatch_cap_registry.h）是外部可调用能力的唯一
         * 枚举；未登记能力 fail-closed 拒绝（-32601），防止任意方法透传。 */
        const gateway_dispatch_cap_t *cap = gateway_dispatch_cap_find(method->valuestring);
        if (!cap) {
            gateway_dispatch_cap_emit(method->valuestring, "deny", "unregistered capability");
            cJSON *id = cJSON_GetObjectItem(root, "id");
            resp = gateway_dispatch_jsonrpc_error(-32601, "Method not found", id);
            cJSON_Delete(root);
            return resp;
        }
        /* SSoT 契约版本校验（0.1.6 P1-4）：调用方可经 params.cap_version 声明
         * 期望契约版本；不匹配即拒绝，防止按过时契约调用。未声明不强制。 */
        cJSON *params = cJSON_GetObjectItem(root, "params");
        cJSON *ver = params ? cJSON_GetObjectItem(params, "cap_version") : NULL;
        if (ver && cJSON_IsNumber(ver) && ver->valuedouble > 0 &&
            gateway_dispatch_cap_check_version(cap->cap_key, (int)ver->valuedouble) != 0) {
            gateway_dispatch_cap_emit(cap->cap_key, "deny", "contract version mismatch");
            resp = gateway_dispatch_jsonrpc_error(-32602, "Capability contract version mismatch",
                                 cJSON_GetObjectItem(root, "id"));
            cJSON_Delete(root);
            return resp;
        }
        /* SSoT 权限校验（0.1.6 P1-4）：高敏能力需显式 ACL 授权（fail-closed，
         * 未注册规则即拒绝）；未声明权限的能力默认放行（核心链路不变量）。
         * M2-S5：裁定经 PEP 缓存（epoch 失效键），PDP 不可达降级本地 ACL。 */
        const char *perm = gateway_dispatch_cap_perm_for(cap->cap_key);
        if (perm && gateway_dispatch_pep_check(ctx, GATEWAY_DISPATCH_EXTERNAL_AGENT_ID, perm, "execute") != 0) {
            gateway_dispatch_cap_emit(cap->cap_key, "deny", "permission denied");
            AIRY_LOG_WARN("gateway cap DENY: cap=%s perm=%s (fail-closed)",
                     cap->cap_key, perm);
            resp = gateway_dispatch_jsonrpc_error(-32603, "Permission denied",
                                 cJSON_GetObjectItem(root, "id"));
            cJSON_Delete(root);
            return resp;
        }
        gateway_dispatch_cap_emit(cap->cap_key, "ok", NULL);
        switch (cap->kind) {
        case GATEWAY_DISPATCH_CAP_KIND_AGENT_RUN:
            /* manifest 在 agent_run kind 下登记 run/run_stream/cancel 三个
             * 方法；「非 run 即 cancel」会把 run_stream 误派成 cancel。
             * 显式白名单分派，其余登记方法在 JSON-RPC 面显式拒绝
             * （run_stream 仅由 SSE 端点承载），保持 fail-closed。 */
            if (strcmp(cap->method, "run") == 0) {
                resp = gateway_dispatch_agent_run(root, ctx);
            } else if (strcmp(cap->method, "cancel") == 0) {
                resp = gateway_dispatch_agent_cancel(root, ctx);
            } else {
                gateway_dispatch_cap_emit(cap->cap_key, "deny", "not carried over JSON-RPC");
                resp = gateway_dispatch_jsonrpc_error(-32601, "Method not carried over JSON-RPC",
                                     cJSON_GetObjectItem(root, "id"));
            }
            break;
        case GATEWAY_DISPATCH_CAP_KIND_TASK_SUBMIT:
            /* manifest 在 task_submit kind 下登记 submit/submit_stream 两个
             * 方法；流式分支由 SSE 端点（/api/v1/agent/run/stream）直接下发
             * 帧，不走业务分派。此前 submit_stream 落到 gateway_dispatch_task_submit
             * 被改写成同步 task_submit 执行——客户端请求流式却拿到同步
             * 结果。显式白名单分派，其余登记方法在 JSON-RPC 面显式拒绝。 */
            if (strcmp(cap->method, "submit") == 0) {
                resp = gateway_dispatch_task_submit(root, ctx);
            } else {
                gateway_dispatch_cap_emit(cap->cap_key, "deny", "not carried over JSON-RPC");
                resp = gateway_dispatch_jsonrpc_error(-32601, "Method not carried over JSON-RPC",
                                     cJSON_GetObjectItem(root, "id"));
            }
            break;
        case GATEWAY_DISPATCH_CAP_KIND_LLM_LIST:
            /* kind 只应登记在 list_models 上（slots_get 曾被标成 llm_list，
             * 恒被转发成 list_models——返回的是别的 method 的数据）。按
             * method 白名单分派，kind/method 错配显式拒绝。 */
            if (strcmp(cap->method, "list_models") == 0) {
                resp = gateway_dispatch_llm_list_models(root, ctx);
            } else {
                gateway_dispatch_cap_emit(cap->cap_key, "deny", "method not dispatched under kind");
                resp = gateway_dispatch_jsonrpc_error(-32601, "Method not found", cJSON_GetObjectItem(root, "id"));
            }
            break;
        case GATEWAY_DISPATCH_CAP_KIND_MEM:
            resp = gateway_dispatch_mem_call(root);
            break;
        case GATEWAY_DISPATCH_CAP_KIND_TOOL_APPROVE:
            resp = gateway_dispatch_tool_approval_call(root, ctx, cap->method);
            break;
        case GATEWAY_DISPATCH_CAP_KIND_HALL:
            resp = gateway_dispatch_hall_call(root, ctx);
            break;
        case GATEWAY_DISPATCH_CAP_KIND_FWD: {
            gateway_dispatch_ns_forward_rule_t rule = {cap->ns, gateway_dispatch_cap_ns_timeout(cap->ns), cap->method};
            resp = gateway_dispatch_ns_forward(root, &rule);
            break;
        }
        default:
            resp = gateway_dispatch_jsonrpc_error(-32601, "Method not found", cJSON_GetObjectItem(root, "id"));
            break;
        }
    }

    cJSON_Delete(root);
    return resp;
}

static int is_mcp_jsonrpc_method(const char *method)
{
    static const char *mcp_methods[] = {
        "initialize",
        "tools/list",
        "tools/call",
        "resources/list",
        "resources/read",
        "prompts/list",
        "notifications/initialized",
        NULL,
    };
    if (!method)
        return 0;
    for (int i = 0; mcp_methods[i]; i++) {
        if (strcmp(method, mcp_methods[i]) == 0)
            return 1;
    }

    return 0;
}

static int is_a2a_jsonrpc_method(const char *method)
{
    static const char *a2a_methods[] = {
        "tasks/send",   "tasks/get",      "tasks/cancel",       "tasks/pushNotification",
        "message/send", "agent-card/get", "agent/getAgentCard", NULL,
    };
    if (!method)
        return 0;
    for (int i = 0; a2a_methods[i]; i++) {
        if (strcmp(method, a2a_methods[i]) == 0)
            return 1;
    }
    /* Note: must not hijack by the "a2a." prefix — a2a.* is also a JSON-RPC
     * business namespace (gateway -> a2a_d forwarding chain, e.g.
     * a2a.discover_agents). The earlier prefix matching misrouted business
     * methods to the A2A protocol handler (proto=A2A) causing -32603. */
    return 0;
}

/* O-69：gateway 自身的 status/health 查询接入生产 RPC 方法表。
 * 方法名 health_check / get_stats（与 gateway_d/.manifest 的 methods 一致）。
 * 由 gateway_dispatch_protocol_entry 在 JSON-RPC 检测阶段拦截，避免落入业务能力
 * 注册表后被 fail-closed 成 -32601。 */
static char *l0_status(const char *method, void *service, const cJSON *id)
{
    gateway_service_t svc = (gateway_service_t)service;
    if (!svc)
        return gateway_dispatch_jsonrpc_error(-32603, "gateway service unavailable", id);

    cJSON *result = cJSON_CreateObject();
    if (!result)
        return NULL;

    if (strcmp(method, "health_check") == 0) {
        airy_err_t hc = gateway_service_healthcheck(svc);
        cJSON_AddBoolToObject(result, "healthy", hc == AIRY_SUCCESS);
        cJSON_AddNumberToObject(result, "status", (double)hc);
    } else if (strcmp(method, "get_stats") == 0) {
        airy_svc_stats_t stats;
        if (gateway_service_get_stats(svc, &stats) != AIRY_SUCCESS) {
            cJSON_Delete(result);
            return gateway_dispatch_jsonrpc_error(-32603, "gateway stats unavailable", id);
        }
        cJSON_AddNumberToObject(result, "request_count", (double)stats.request_count);
        cJSON_AddNumberToObject(result, "success_count", (double)stats.success_count);
        cJSON_AddNumberToObject(result, "error_count", (double)stats.error_count);
        cJSON_AddNumberToObject(result, "concurrent", (double)stats.current_concurrent);
        cJSON_AddNumberToObject(result, "avg_time_ms", stats.avg_time_ms);
    } else {
        cJSON_Delete(result);
        return NULL;
    }

    cJSON *out = cJSON_CreateObject();
    if (!out) {
        cJSON_Delete(result);
        return NULL;
    }
    cJSON_AddStringToObject(out, "jsonrpc", "2.0");
    if (id && cJSON_IsString(id)) {
        cJSON_AddStringToObject(out, "id", id->valuestring);
    } else if (id && cJSON_IsNumber(id)) {
        cJSON_AddNumberToObject(out, "id", id->valuedouble);
    } else {
        cJSON *nid = cJSON_CreateNull();
        if (nid)
            cJSON_AddItemToObject(out, "id", nid);
    }
    cJSON_AddItemToObject(out, "result", result);
    char *resp = cJSON_PrintUnformatted(out);
    cJSON_Delete(out);
    return resp;
}

char *gateway_dispatch_protocol_entry(void *request, void *user_data)
{
    const gateway_dispatch_entry_ctx_t *ectx = (const gateway_dispatch_entry_ctx_t *)user_data;
    if (!request || !ectx || !ectx->dispatch_ctx || !ectx->router) {
        return gateway_dispatch_jsonrpc_error(-32600, "Invalid request", NULL);
    }

    /* HTTP transport wraps non-JSON-RPC bodies in gateway_http_request_t to
     * preserve method/path; other transports (stdio/ws) pass the plain body.
     * Path is essential for OpenAI routing (/v1/embeddings has no "messages"
     * field in its body, so body-only detection would misclassify it). */
    const char *method = "POST";
    const char *path = NULL;
    const char *body = (const char *)request;
    /* HTTP transport passes gateway_http_request_t (first byte '1' of the
     * "HTT1" magic); plain JSON bodies (stdio/ws) start with '{'/'['. Check
     * the first byte before the 4-byte magic compare to avoid over-read on
     * very short body strings. */
    const unsigned char *req0 = (const unsigned char *)request;
    if (req0[0] != '{' && req0[0] != '[') {
        uint32_t magic = 0;
        __builtin_memcpy(&magic, request, sizeof(uint32_t));
        if (magic == GATEWAY_HTTP_REQUEST_MAGIC) {
            const gateway_http_request_t *http_req = (const gateway_http_request_t *)request;
            method = http_req->method ? http_req->method : "POST";
            path = http_req->path;
            body = http_req->body ? http_req->body : "";
        }
    }

    gw_proto_detect_result_t proto = gw_proto_detect(NULL, path, body);

    if (proto == GW_PROTO_DETECT_JSONRPC) {
        cJSON *root = cJSON_Parse(body);
        if (root) {
            cJSON *m = cJSON_GetObjectItem(root, "method");
            if (cJSON_IsString(m)) {
                /* O-69：gateway 自身 status/health 走生产 RPC 方法表。 */
                if (strcmp(m->valuestring, "health_check") == 0 ||
                    strcmp(m->valuestring, "get_stats") == 0) {
                    char *resp = l0_status(m->valuestring, ectx->service,
                                              cJSON_GetObjectItem(root, "id"));
                    cJSON_Delete(root);
                    if (resp)
                        return resp;
                    return gateway_dispatch_jsonrpc_error(-32603, "gateway status query failed", NULL);
                }
                if (is_mcp_jsonrpc_method(m->valuestring)) {
                    proto = GW_PROTO_DETECT_MCP;
                } else if (is_a2a_jsonrpc_method(m->valuestring)) {
                    proto = GW_PROTO_DETECT_A2A;
                }
            }
            cJSON_Delete(root);
        }
    }

    if (proto == GW_PROTO_DETECT_MCP || proto == GW_PROTO_DETECT_LLM_API ||
        proto == GW_PROTO_DETECT_A2A) {
        char *resp = NULL;
        int rc = gw_proto_router_route((gw_proto_router_t *)ectx->router, proto, method, path, body,
                                       &resp);
        if (rc != 0 || !resp) {
            char msg[256];
            snprintf(msg, sizeof(msg), "Protocol handler failed: proto=%d rc=%d", (int)proto, rc);
            return gateway_dispatch_jsonrpc_error(-32603, msg, NULL);
        }
        return resp;
    }

    return gateway_dispatch_handle((void *)body, ectx->dispatch_ctx);
}
