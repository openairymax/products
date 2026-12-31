/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file gateway_dispatch_cap_registry.c
 * @brief 统一能力网关 — 能力注册表与命名空间策略查询面。
 *
 * 0.1.19 起，能力注册表、命名空间归属、超时、wire 前缀与 L2 透传语义
 * 统一由 gateway/.manifest 声明，构建期经 tools/codegen/gateway_gen.py
 * 生成只读表（gateway_policy_gen.inc）。本文件不含策略数据，仅提供
 * 查询与不变量校验：表外能力一律 fail-closed 拒绝。
 */

#include "gateway_dispatch_cap_registry.h"

#include "gateway_dispatch_policy.h"

#include "gateway_dispatch_internal.h"

#include "logging.h"
#include "airy_memory.h"

#include "gateway_hall_store.h"

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gateway_policy_gen.inc"

_Static_assert(GATEWAY_DISPATCH_NS_POLICY_N <= GATEWAY_DISPATCH_NS_POL_MAX,
               "gateway namespace policy exceeds GATEWAY_DISPATCH_NS_POL_MAX");

const gateway_dispatch_ns_pol_t *gateway_dispatch_ns_pol(const char *ns)
{
    char buf[32];
    size_t n;

    if (!ns)
        return NULL;
    n = strlen(ns);
    if (n == 0 || n >= sizeof(buf))
        return NULL;
    AIRY_MEMCPY(buf, ns, n);
    buf[n] = '\0';
    if (buf[n - 1] == '.') {
        buf[--n] = '\0';
        if (n == 0)
            return NULL;
    }
    for (size_t i = 0; i < GATEWAY_DISPATCH_NS_POLICY_N; ++i) {
        if (strcmp(buf, GATEWAY_DISPATCH_NS_POLICY[i].ns) == 0)
            return &GATEWAY_DISPATCH_NS_POLICY[i];
    }
    return NULL;
}

int gateway_dispatch_ns_slot(const gateway_dispatch_ns_pol_t *pol)
{
    ptrdiff_t idx;

    if (!pol)
        return -1;
    idx = pol - GATEWAY_DISPATCH_NS_POLICY;
    if (idx < 0 || (size_t)idx >= GATEWAY_DISPATCH_NS_POLICY_N)
        return -1;
    return (int)idx;
}

int gateway_dispatch_l2_method(const char *method)
{
    if (!method)
        return 0;
    for (size_t i = 0; i < GATEWAY_DISPATCH_L2_METHODS_N; ++i) {
        if (strcmp(method, GATEWAY_DISPATCH_L2_METHODS[i]) == 0)
            return 1;
    }
    return 0;
}

const gateway_dispatch_cap_t *gateway_dispatch_cap_find(const char *cap_key)
{
    if (!cap_key)
        return NULL;
    for (size_t i = 0; i < GATEWAY_DISPATCH_CAP_REGISTRY_N; ++i) {
        if (strcmp(GATEWAY_DISPATCH_CAP_REGISTRY[i].cap_key, cap_key) == 0)
            return &GATEWAY_DISPATCH_CAP_REGISTRY[i];
    }
    return NULL;
}

/* 预算层哨兵 → 毫秒（唯一解析点）：生成表只存常量，取值在这里发生，
 * 保证「清单声明层 → 运行期毫秒」单向，不再有第二份写死的超时值。 */
static int budget_tier_ms(int tier)
{
    switch (tier) {
    case GATEWAY_DISPATCH_TMO_BUDGET_CLIENT:
        return (int)airy_budget_ms(AIRY_BUDGET_CLIENT);
    case GATEWAY_DISPATCH_TMO_BUDGET_SERVER:
        return (int)airy_budget_ms(AIRY_BUDGET_SERVER);
    case GATEWAY_DISPATCH_TMO_BUDGET_PROVIDER:
        return (int)airy_budget_ms(AIRY_BUDGET_PROVIDER);
    case GATEWAY_DISPATCH_TMO_BUDGET_TOOL:
        return (int)airy_budget_ms(AIRY_BUDGET_TOOL);
    case GATEWAY_DISPATCH_TMO_BUDGET_TOOL_OUTER:
        return (int)airy_budget_outer(airy_budget_ms(AIRY_BUDGET_TOOL));
    default:
        return GATEWAY_DISPATCH_TOOL_TIMEOUT_MS;
    }
}

int gateway_dispatch_cap_ns_timeout(const char *ns)
{
    const gateway_dispatch_ns_pol_t *pol = gateway_dispatch_ns_pol(ns);

    if (!pol)
        return GATEWAY_DISPATCH_TOOL_TIMEOUT_MS;
    return pol->timeout_ms < 0 ? budget_tier_ms(pol->timeout_ms) : pol->timeout_ms;
}

int gateway_dispatch_cap_version(const char *cap_key)
{
    const gateway_dispatch_cap_t *cap = gateway_dispatch_cap_find(cap_key);

    return cap ? cap->version : -1;
}

int gateway_dispatch_cap_check_version(const char *cap_key, int req_version)
{
    const gateway_dispatch_cap_t *cap = gateway_dispatch_cap_find(cap_key);

    if (!cap)
        return -1;
    if (req_version <= 0)
        return 0; /* 调用方未声明版本：仅存在性校验 */
    return (req_version == cap->version) ? 0 : 1;
}

const char *gateway_dispatch_cap_perm_for(const char *cap_key)
{
    const gateway_dispatch_cap_t *cap = gateway_dispatch_cap_find(cap_key);

    return cap ? cap->perm : NULL; /* 未声明权限 = 默认放行 */
}

/* namespace 独占性门禁（边界契约执行机制）：
 *   - 每个注册 cap_key 的命名空间前缀必须已登记归属（未登记 = 新
 *     namespace 未声明独占，fail-closed）
 *   - FWD 转发目标必须与归属 daemon 一致（namespace 归 A 独占却转发
 *     到 B，即边界漂移，fail-closed）
 * 生成期已完成同一校验；启动期保留本断言作纵深防御。
 * @return 0=通过；非 0=冲突（gateway 启动期据此拒启） */
int gateway_dispatch_cap_ns_validate(void)
{
    size_t i;

    for (i = 0; i < GATEWAY_DISPATCH_CAP_REGISTRY_N; ++i) {
        const gateway_dispatch_cap_t *cap = &GATEWAY_DISPATCH_CAP_REGISTRY[i];
        const char *dot = strchr(cap->cap_key, '.');
        size_t prefix_len;
        const char *owner = NULL;
        size_t j;

        if (!dot) {
            AIRY_LOG_ERROR("cap registry: invalid cap_key '%s' (no '.')",
                           cap->cap_key);
            return -1;
        }
        prefix_len = (size_t)(dot - cap->cap_key);
        for (j = 0; j < GATEWAY_DISPATCH_NS_POLICY_N; ++j) {
            if (strlen(GATEWAY_DISPATCH_NS_POLICY[j].ns) == prefix_len &&
                strncmp(GATEWAY_DISPATCH_NS_POLICY[j].ns, cap->cap_key, prefix_len) == 0) {
                owner = GATEWAY_DISPATCH_NS_POLICY[j].owner;
                break;
            }
        }
        if (!owner) {
            AIRY_LOG_ERROR("cap registry: namespace '%.*s' (cap_key '%s') has "
                           "no registered owner daemon",
                           (int)prefix_len, cap->cap_key, cap->cap_key);
            return -1;
        }
        if (cap->kind == GATEWAY_DISPATCH_CAP_KIND_FWD && strcmp(cap->ns, owner) != 0) {
            AIRY_LOG_ERROR("cap registry: cap_key '%s' forwards to '%s' but "
                           "namespace '%.*s' is exclusively owned by '%s'",
                           cap->cap_key, cap->ns, (int)prefix_len,
                           cap->cap_key, owner);
            return -1;
        }
    }
    return 0;
}

int gateway_dispatch_audit_status(const char *resp, char *detail, size_t detail_sz)
{
    if (detail && detail_sz)
        detail[0] = '\0';
    if (!resp) {
        if (detail && detail_sz)
            snprintf(detail, detail_sz, "dispatch_failed");
        return 0;
    }
    const char *ec = strstr(resp, "\"code\":");
    if (!ec)
        return 1;
    if (detail && detail_sz)
        snprintf(detail, detail_sz, "error_code=%d", atoi(ec + 7));
    return 0;
}

void gateway_dispatch_cap_emit(const char *cap_key, const char *status, const char *detail)
{
    if (!cap_key || !status)
        return;
    cJSON *content = cJSON_CreateObject();
    if (!content)
        return;
    cJSON_AddStringToObject(content, "cap_key", cap_key);
    cJSON_AddStringToObject(content, "status", status);
    if (detail && *detail)
        cJSON_AddStringToObject(content, "detail", detail);
    char *content_str = cJSON_PrintUnformatted(content);
    cJSON_Delete(content);
    if (!content_str)
        return;
    /* 事件流单一真相源：cap 类别事件（task_id 用 "gateway" 汇聚网关侧能力调用） */
    (void)gw_hall_store_event("gateway", "cap", NULL, content_str);
    AIRY_FREE(content_str);
}
