// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file safety_guard_check.c
 * @brief V2 SafetyGuard API implementation: rule matching and policy
 *        enforcement domain.
 * 默认守卫策略（权限/配额/内容/输入/资源/审计）在 safety_guard_defaults.c。
 * 本文件负责守卫表快照与执行编排（check / check_chain / check_permission）。
 */

#include "safety_guard.h"
#include "safety_guard_internal.h"

#include "airy_memory.h"
#include "string_compat.h"
#include "config_unified.h"
#include "error.h"

#include <stdio.h>
#include <string.h>

safety_decision_t safety_guard_check(safety_guard_context_t *ctx, const safety_event_t *event,
                                     safety_result_t *result)
{
    if (!ctx || !event) {
        if (result) {
            __builtin_memset(result, 0, sizeof(*result));
            result->decision = SAFETY_DECISION_DENY;
        }
        return SAFETY_DECISION_DENY;
    }

    /* 锁内仅做紧急停机判定与守卫表快照；守卫检查、record_audit 与
     * violation_callback 均在锁外执行，避免重入本模块公有 API 自死锁。 */
    airy_mtx_lock(&ctx->lock);
    if (ctx->emergency_stopped) {
        char reason[sizeof(ctx->emergency_reason)];
        snprintf(reason, sizeof(reason), "%s", ctx->emergency_reason);
        airy_mtx_unlock(&ctx->lock);
        if (result) {
            result->decision = SAFETY_DECISION_ABORT;
            snprintf(result->reason, sizeof(result->reason), "Emergency stop: %s", reason);
            result->severity = SAFETY_SEVERITY_FATAL;
        }
        return SAFETY_DECISION_ABORT;
    }

    size_t guard_count = ctx->guard_count;
    guard_entry_t *snapshot = NULL;
    if (guard_count > 0) {
        snapshot = (guard_entry_t *)AIRY_CALLOC(guard_count, sizeof(*snapshot));
        if (!snapshot) {
            airy_mtx_unlock(&ctx->lock);
            /* 无法复制守卫表即无法判定，按拒绝处理（fail-closed）。 */
            if (result) {
                result->decision = SAFETY_DECISION_DENY;
                snprintf(result->reason, sizeof(result->reason),
                         "Safety guard snapshot allocation failed");
                result->severity = SAFETY_SEVERITY_ERROR;
            }
            return SAFETY_DECISION_DENY;
        }
        __builtin_memcpy(snapshot, ctx->guards, guard_count * sizeof(*snapshot));
    }
    airy_mtx_unlock(&ctx->lock);

    safety_decision_t final_decision = SAFETY_DECISION_ALLOW;

    for (size_t i = 0; i < guard_count; i++) {
        guard_entry_t *entry = &snapshot[i];
        if (!entry->descriptor.enabled)
            continue;

        safety_result_t guard_result;
        __builtin_memset(&guard_result, 0, sizeof(guard_result));

        safety_decision_t decision;
        if (entry->check_fn) {
            decision = entry->check_fn(&entry->descriptor, event, &guard_result, entry->user_data);
        } else {

            decision = sg_def_check(ctx, entry->descriptor.type, &entry->descriptor, event,
                                    &guard_result);
        }

        if (entry->descriptor.audit_enabled) {
            safety_guard_record_audit(ctx, event, &guard_result, entry->descriptor.name);
        }

        if (decision == SAFETY_DECISION_DENY || decision == SAFETY_DECISION_ABORT) {
            final_decision = decision;
            if (result) {
                __builtin_memcpy(result, &guard_result, sizeof(*result));
            }

            if (ctx->violation_callback) {
                ctx->violation_callback(event, &guard_result, ctx->violation_user_data);
            }
            break;
        }

        if (decision == SAFETY_DECISION_CONDITIONAL && final_decision == SAFETY_DECISION_ALLOW) {
            final_decision = SAFETY_DECISION_CONDITIONAL;
        }
    }

    AIRY_FREE(snapshot);

    if (result && final_decision != SAFETY_DECISION_DENY &&
        final_decision != SAFETY_DECISION_ABORT) {
        __builtin_memset(result, 0, sizeof(*result));
        result->decision = final_decision;
        result->severity = SAFETY_SEVERITY_INFO;
    }

    return final_decision;
}

safety_decision_t safety_guard_check_chain(safety_guard_context_t *ctx, const safety_event_t *event,
                                           safety_result_t **results, size_t *result_count)
{
    if (!ctx || !event) {
        if (results && result_count) {
            *result_count = 0;
            *results = NULL;
        }
        return SAFETY_DECISION_DENY;
    }

    /* 与 safety_guard_check 相同：锁内快照、锁外执行，防止重入自死锁。 */
    airy_mtx_lock(&ctx->lock);
    if (ctx->emergency_stopped) {
        airy_mtx_unlock(&ctx->lock);
        if (results && result_count) {
            *result_count = 0;
            *results = NULL;
        }
        return SAFETY_DECISION_ABORT;
    }

    size_t count = ctx->guard_count;
    if (count == 0) {
        airy_mtx_unlock(&ctx->lock);
        if (results && result_count) {
            *result_count = 0;
            *results = NULL;
        }
        return SAFETY_DECISION_ALLOW;
    }

    guard_entry_t *snapshot = (guard_entry_t *)AIRY_CALLOC(count, sizeof(*snapshot));
    if (!snapshot) {
        airy_mtx_unlock(&ctx->lock);
        if (results && result_count) {
            *result_count = 0;
            *results = NULL;
        }
        return SAFETY_DECISION_ALLOW;
    }
    __builtin_memcpy(snapshot, ctx->guards, count * sizeof(*snapshot));
    airy_mtx_unlock(&ctx->lock);

    safety_result_t *out_results = (safety_result_t *)AIRY_CALLOC(count, sizeof(safety_result_t));
    if (!out_results) {
        AIRY_FREE(snapshot);
        if (results && result_count) {
            *result_count = 0;
            *results = NULL;
        }
        return SAFETY_DECISION_ALLOW;
    }

    safety_decision_t final_decision = SAFETY_DECISION_ALLOW;
    size_t actual_count = 0;

    for (int prio = SAFETY_PRIORITY_CRITICAL; prio >= SAFETY_PRIORITY_LOWEST; prio--) {
        for (size_t i = 0; i < count; i++) {
            guard_entry_t *entry = &snapshot[i];
            if (!entry->descriptor.enabled)
                continue;
            if ((int)entry->descriptor.priority != prio)
                continue;

            safety_result_t *guard_result = &out_results[actual_count];

            safety_decision_t decision;
            if (entry->check_fn) {
                decision =
                    entry->check_fn(&entry->descriptor, event, guard_result, entry->user_data);
            } else {
                decision = sg_def_check(ctx, entry->descriptor.type, &entry->descriptor, event,
                                        guard_result);
            }

            actual_count++;

            if (entry->descriptor.audit_enabled) {
                safety_guard_record_audit(ctx, event, guard_result, entry->descriptor.name);
            }

            if (decision == SAFETY_DECISION_DENY || decision == SAFETY_DECISION_ABORT) {
                final_decision = decision;

                if (ctx->violation_callback) {
                    ctx->violation_callback(event, guard_result, ctx->violation_user_data);
                }

                if (entry->descriptor.blocking) {
                    goto chain_done;
                }
            }

            if (decision == SAFETY_DECISION_CONDITIONAL &&
                final_decision == SAFETY_DECISION_ALLOW) {
                final_decision = SAFETY_DECISION_CONDITIONAL;
            }
        }
    }

chain_done:
    AIRY_FREE(snapshot);

    if (results) {
        *results = out_results;
    } else {
        AIRY_FREE(out_results);
    }
    if (result_count) {
        *result_count = actual_count;
    }

    return final_decision;
}

/* 权限类型名：仅用于事件 action 与审计留痕，使授权判定可追溯。 */
static const char *guard_type_name(safety_guard_type_t type)
{
    switch (type) {
    case SAFETY_GUARD_PERMISSION:
        return "permission";
    case SAFETY_GUARD_INPUT:
        return "input";
    case SAFETY_GUARD_RESOURCE:
        return "resource";
    case SAFETY_GUARD_AUDIT:
        return "audit";
    case SAFETY_GUARD_RATE_LIMIT:
        return "rate_limit";
    case SAFETY_GUARD_CONTENT_FILTER:
        return "content_filter";
    case SAFETY_GUARD_DATA_FLOW:
        return "data_flow";
    case SAFETY_GUARD_CUSTOM:
        return "custom";
    case SAFETY_GUARD_FILE_READ:
        return "file_read";
    case SAFETY_GUARD_FILE_WRITE:
        return "file_write";
    case SAFETY_GUARD_NETWORK:
        return "network";
    case SAFETY_GUARD_TOOL_EXEC:
        return "tool_exec";
    case SAFETY_GUARD_MEMORY:
        return "memory";
    case SAFETY_GUARD_HOOK:
        return "hook";
    case SAFETY_GUARD_SYSTEM:
        return "system";
    case SAFETY_GUARD_PROCESS:
        return "process";
    case SAFETY_GUARD_IPC:
        return "ipc";
    case SAFETY_GUARD_SERVICE_DISCOVERY:
        return "service_discovery";
    case SAFETY_GUARD_CONFIG:
        return "config";
    case SAFETY_GUARD_LOGGING:
        return "logging";
    case SAFETY_GUARD_METRICS:
        return "metrics";
    case SAFETY_GUARD_VERSION_CHECK:
        return "version_check";
    default:
        return "unknown";
    }
}

int safety_guard_check_permission_ex(safety_guard_context_t *ctx,
                                     safety_guard_type_t guard_type, const char *agent_id,
                                     uint32_t flags, bool *allowed)
{
    if (!ctx || !agent_id || !allowed)
        return AIRY_ERR_INVALID_PARAM;

    /* 授权判定默认拒绝：无匹配守卫、守卫全部停用或任一守卫非 ALLOW 都不得
     * 视为已授权。旧实现忽略 guard_type、以通用事件走全表检查，空表时恒
     * ALLOW，插件声明的权限因此形同虚设。 */
    *allowed = false;

    safety_event_t event;
    __builtin_memset(&event, 0, sizeof(event));
    event.type = SAFETY_EVENT_ACCESS_REQUEST;
    event.flags = flags;
    snprintf(event.subject, sizeof(event.subject), "%s", agent_id);
    snprintf(event.action, sizeof(event.action), "%s", guard_type_name(guard_type));

    airy_mtx_lock(&ctx->lock);
    bool stopped = ctx->emergency_stopped;
    bool snap_ok = true;
    size_t match_count = 0;
    guard_entry_t *snapshot = NULL;
    if (!stopped) {
        for (size_t i = 0; i < ctx->guard_count; i++) {
            if (ctx->guards[i].descriptor.type == guard_type)
                match_count++;
        }
        if (match_count > 0) {
            snapshot = (guard_entry_t *)AIRY_CALLOC(match_count, sizeof(*snapshot));
            if (snapshot) {
                size_t j = 0;
                for (size_t i = 0; i < ctx->guard_count; i++) {
                    if (ctx->guards[i].descriptor.type == guard_type)
                        snapshot[j++] = ctx->guards[i];
                }
            } else {
                match_count = 0;
                snap_ok = false;
            }
        }
    }
    airy_mtx_unlock(&ctx->lock);

    if (stopped) {
        AIRY_FREE(snapshot);
        return 0;
    }
    if (match_count == 0) {
        /* 无匹配守卫即无本地判据：携带显式授权（上游策略已裁定）的调用放行，
         * 其余一律拒绝，保持无规则时的 fail-closed 默认；快照分配失败按拒绝
         * 处理，不因资源不足放宽。 */
        AIRY_FREE(snapshot);
        *allowed = snap_ok && (flags & SAFETY_EVENT_FLAG_AUTHORIZED) != 0u;
        return 0;
    }

    size_t evaluated = 0;
    bool grant = true;
    for (size_t i = 0; i < match_count; i++) {
        guard_entry_t *entry = &snapshot[i];
        if (!entry->descriptor.enabled)
            continue;

        safety_result_t guard_result;
        __builtin_memset(&guard_result, 0, sizeof(guard_result));

        safety_decision_t decision;
        if (entry->check_fn) {
            decision =
                entry->check_fn(&entry->descriptor, &event, &guard_result, entry->user_data);
        } else {
            decision = sg_def_check(ctx, guard_type, &entry->descriptor, &event, &guard_result);
        }
        evaluated++;

        if (entry->descriptor.audit_enabled)
            safety_guard_record_audit(ctx, &event, &guard_result, entry->descriptor.name);

        if (decision != SAFETY_DECISION_ALLOW) {
            grant = false;
            break;
        }
    }

    AIRY_FREE(snapshot);

    /* 有守卫但全部停用：该能力未被授予，按拒绝处理（fail-closed）。 */
    *allowed = grant && evaluated > 0;
    return 0;
}

int safety_guard_check_permission(safety_guard_context_t *ctx, safety_guard_type_t guard_type,
                                  const char *agent_id, bool *allowed)
{
    /* 默认不带显式授权位：未声明已授权的调用方按 fail-closed 拒绝。 */
    return safety_guard_check_permission_ex(ctx, guard_type, agent_id, 0u, allowed);
}
