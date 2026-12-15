// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file safety_guard_defaults.c
 * @brief SafetyGuard 默认守卫策略实现：权限、配额、内容、输入、资源与审计判定。
 */

#include "safety_guard_internal.h"

#include "error.h"

/**
 * @brief Default permission check (SAFETY_GUARD_PERMISSION)
 *
 * O-35：默认拒绝。仅当上游策略引擎显式置位 SAFETY_EVENT_FLAG_AUTHORIZED
 * 且主体/动作齐备时才放行；未显式授权一律 DENY，避免插件默认权限守卫恒
 * ALLOW 使权限声明形同虚设。
 */
static safety_decision_t default_permission_check(safety_guard_context_t *ctx,
                                                  const safety_guard_descriptor_t *guard,
                                                  const safety_event_t *event,
                                                  safety_result_t *result)
{
    (void)guard;
    (void)ctx;

    if (event->subject[0] == '\0' || event->action[0] == '\0') {
        if (result) {
            result->decision = SAFETY_DECISION_DENY;
            snprintf(result->reason, sizeof(result->reason),
                     "Permission denied: empty subject or action");
            result->severity = SAFETY_SEVERITY_ERROR;
        }
        return SAFETY_DECISION_DENY;
    }

    if ((event->flags & SAFETY_EVENT_FLAG_AUTHORIZED) == 0u) {
        if (result) {
            result->decision = SAFETY_DECISION_DENY;
            snprintf(result->reason, sizeof(result->reason),
                     "Permission denied: %s → %s not explicitly authorized",
                     event->subject, event->action);
            result->severity = SAFETY_SEVERITY_WARNING;
        }
        return SAFETY_DECISION_DENY;
    }

    if (result) {
        result->decision = SAFETY_DECISION_ALLOW;
        snprintf(result->reason, sizeof(result->reason), "Permission granted: %s → %s",
                 event->subject, event->action);
        result->severity = SAFETY_SEVERITY_INFO;
    }
    return SAFETY_DECISION_ALLOW;
}

/* O-36：服务端配额判定。首次见到 key 时写入内置默认配额，随后按该配额
 * 检查并消费；调用方自填的 event->flags 不参与放行判定。 */
static bool guard_quota_allow(safety_guard_context_t *ctx, const char *key,
                              int64_t requested, int64_t default_limit, uint64_t window_ms)
{
    bool allowed = false;

    if (!ctx || !key || !key[0])
        return false;

    if (safety_guard_consume_quota(ctx, key, 0) == AIRY_ERR_NOT_FOUND)
        (void)safety_guard_set_quota(ctx, key, default_limit, window_ms);

    if (safety_guard_check_quota(ctx, key, requested, &allowed) != 0 || !allowed)
        return false;
    if (safety_guard_consume_quota(ctx, key, requested) != 0)
        return false;
    return true;
}

/**
 * @brief Default rate-limit check (SAFETY_GUARD_RATE_LIMIT)
 *
 * O-36：不再读取调用方自填的 RATE_LIMITED 标志；改为按服务端配额判定，
 * 首次见到主体时以内置默认值（1000 次 / 60s）建立配额并持续消费。
 */
static safety_decision_t default_rate_limit_check(safety_guard_context_t *ctx,
                                                  const safety_guard_descriptor_t *guard,
                                                  const safety_event_t *event,
                                                  safety_result_t *result)
{
    char key[SAFETY_MAX_SUBJECT_LEN + 8];

    (void)guard;
    snprintf(key, sizeof(key), "rate:%s", event->subject);

    if (!guard_quota_allow(ctx, key, 1, 1000, 60000u)) {
        if (result) {
            result->decision = SAFETY_DECISION_DENY;
            snprintf(result->reason, sizeof(result->reason),
                     "Rate limit exceeded for %s (server-side quota)", event->subject);
            result->severity = SAFETY_SEVERITY_WARNING;
        }
        return SAFETY_DECISION_DENY;
    }
    if (result) {
        result->decision = SAFETY_DECISION_ALLOW;
        snprintf(result->reason, sizeof(result->reason), "Rate limit OK for %s", event->subject);
        result->severity = SAFETY_SEVERITY_INFO;
    }
    return SAFETY_DECISION_ALLOW;
}

/**
 * @brief Default content-filter check (SAFETY_GUARD_CONTENT_FILTER)
 * Checks the input content for sensitive/dangerous patterns
 */
static safety_decision_t default_content_filter_check(safety_guard_context_t *ctx,
                                                      const safety_guard_descriptor_t *guard,
                                                      const safety_event_t *event,
                                                      safety_result_t *result)
{
    (void)guard;
    (void)ctx;

    if (event->context && event->context_size > 0) {
        const char *content = (const char *)event->context;

        static const char *dangerous_patterns[] = {"rm -rf /",  "DROP TABLE",  "DELETE FROM",
                                                   "shutdown",  "format c:",   "wget http",
                                                   "curl http", "/etc/passwd", NULL};
        for (int i = 0; dangerous_patterns[i]; i++) {
            if (strstr(content, dangerous_patterns[i])) {
                if (result) {
                    result->decision = SAFETY_DECISION_DENY;
                    snprintf(result->reason, sizeof(result->reason),
                             "Content filter: dangerous pattern '%s' detected",
                             dangerous_patterns[i]);
                    result->severity = SAFETY_SEVERITY_ERROR;
                }
                return SAFETY_DECISION_DENY;
            }
        }
    }
    if (result) {
        result->decision = SAFETY_DECISION_ALLOW;
        snprintf(result->reason, sizeof(result->reason), "Content filter passed");
        result->severity = SAFETY_SEVERITY_INFO;
    }
    return SAFETY_DECISION_ALLOW;
}

/**
 * @brief Default input check (SAFETY_GUARD_INPUT)
 * Checks the validity of the input parameters
 */
static safety_decision_t default_input_check(safety_guard_context_t *ctx,
                                             const safety_guard_descriptor_t *guard,
                                             const safety_event_t *event, safety_result_t *result)
{
    (void)guard;
    (void)ctx;

    if (event->context_size > (1024 * 1024)) {
        if (result) {
            result->decision = SAFETY_DECISION_DENY;
            snprintf(result->reason, sizeof(result->reason), "Input too large: %zu bytes",
                     event->context_size);
            result->severity = SAFETY_SEVERITY_ERROR;
        }
        return SAFETY_DECISION_DENY;
    }
    if (result) {
        result->decision = SAFETY_DECISION_ALLOW;
        snprintf(result->reason, sizeof(result->reason), "Input validation passed");
        result->severity = SAFETY_SEVERITY_INFO;
    }
    return SAFETY_DECISION_ALLOW;
}

/**
 * @brief Default resource check (SAFETY_GUARD_RESOURCE)
 *
 * O-36：不再依赖调用方自填的 RESOURCE_EXHAUSTED 标志。资源判定全部由
 * 服务端配置决定：
 * 1. 单次操作 context_size 上限（100MB）
 * 2. 服务端配额（首次自动建立：每主体 100MB / 60s）
 * 3. 受限资源清单
 */
static safety_decision_t default_resource_check(safety_guard_context_t *ctx,
                                                const safety_guard_descriptor_t *guard,
                                                const safety_event_t *event,
                                                safety_result_t *result)
{
    char key[SAFETY_MAX_SUBJECT_LEN + 8];
    const size_t MAX_RESOURCE_OP_SIZE = 100 * 1024 * 1024;

    (void)guard;

    if (event->context_size > MAX_RESOURCE_OP_SIZE) {
        if (result) {
            result->decision = SAFETY_DECISION_DENY;
            snprintf(result->reason, sizeof(result->reason),
                     "Resource operation too large: %zu bytes (max %zu)", event->context_size,
                     MAX_RESOURCE_OP_SIZE);
            result->severity = SAFETY_SEVERITY_ERROR;
        }
        return SAFETY_DECISION_DENY;
    }

    snprintf(key, sizeof(key), "res:%s", event->subject);
    if (!guard_quota_allow(ctx, key, (int64_t)event->context_size,
                           (int64_t)MAX_RESOURCE_OP_SIZE, 60000u)) {
        if (result) {
            result->decision = SAFETY_DECISION_DENY;
            snprintf(result->reason, sizeof(result->reason),
                     "Resource quota exceeded for %s (server-side quota)", event->subject);
            result->severity = SAFETY_SEVERITY_ERROR;
        }
        return SAFETY_DECISION_DENY;
    }

    if (event->resource[0] != '\0') {
        static const char *restricted_resources[] = {"/proc/kcore", "/dev/mem", "/dev/kmem",
                                                     "/dev/port", NULL};
        for (int i = 0; restricted_resources[i]; i++) {
            if (strstr(event->resource, restricted_resources[i])) {
                if (result) {
                    result->decision = SAFETY_DECISION_DENY;
                    snprintf(result->reason, sizeof(result->reason),
                             "Resource access denied: '%s' is restricted", restricted_resources[i]);
                    result->severity = SAFETY_SEVERITY_ERROR;
                }
                return SAFETY_DECISION_DENY;
            }
        }
    }

    if (result) {
        result->decision = SAFETY_DECISION_ALLOW;
        snprintf(result->reason, sizeof(result->reason), "Resource check passed for %s",
                 event->resource[0] ? event->resource : "(none)");
        result->severity = SAFETY_SEVERITY_INFO;
    }
    return SAFETY_DECISION_ALLOW;
}

/**
 * @brief Default audit check (SAFETY_GUARD_AUDIT)
 *
 * Design semantics: auditing never blocks operations, it only records
 * events. The actual audit-log write is performed by the orchestration
 * functions (safety_guard_check / check_chain) via
 * safety_guard_record_audit() after this check runs.
 *
 * Responsibilities:
 * 1. Verify the event carries the minimal metadata for auditing
 *    (subject + action)
 * 2. Mark the audit result for the orchestrator to record
 * 3. Always return ALLOW (auditing does not block the business flow)
 */
static safety_decision_t default_audit_check(safety_guard_context_t *ctx,
                                             const safety_guard_descriptor_t *guard,
                                             const safety_event_t *event, safety_result_t *result)
{
    (void)guard;
    (void)ctx;

    if (event->subject[0] == '\0' || event->action[0] == '\0') {
        if (result) {
            result->decision = SAFETY_DECISION_ALLOW;
            snprintf(result->reason, sizeof(result->reason),
                     "Audit warning: incomplete event metadata (subject/action empty)");
            result->severity = SAFETY_SEVERITY_WARNING;
        }
        return SAFETY_DECISION_ALLOW;
    }

    if (result) {
        result->decision = SAFETY_DECISION_ALLOW;
        snprintf(result->reason, sizeof(result->reason), "Audit: event recorded for %s → %s",
                 event->subject, event->action);
        result->severity = SAFETY_SEVERITY_INFO;
    }
    return SAFETY_DECISION_ALLOW;
}

safety_decision_t sg_def_check(safety_guard_context_t *ctx, safety_guard_type_t type,
                               const safety_guard_descriptor_t *guard,
                               const safety_event_t *event, safety_result_t *result)
{
    switch (type) {
    case SAFETY_GUARD_PERMISSION:
        return default_permission_check(ctx, guard, event, result);
    case SAFETY_GUARD_RATE_LIMIT:
        return default_rate_limit_check(ctx, guard, event, result);
    case SAFETY_GUARD_CONTENT_FILTER:
        return default_content_filter_check(ctx, guard, event, result);
    case SAFETY_GUARD_INPUT:
        return default_input_check(ctx, guard, event, result);
    case SAFETY_GUARD_RESOURCE:
        return default_resource_check(ctx, guard, event, result);
    case SAFETY_GUARD_AUDIT:
        return default_audit_check(ctx, guard, event, result);
    default:
        return SAFETY_DECISION_ALLOW;
    }
}
