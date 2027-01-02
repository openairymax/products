// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/*
 *
 * cupolas_api.c - AgentRT Security Dome Query API (Facade)
 *
 * 穹顶的查询与净化面：版本、权限判定、规则装载、输入净化、审计落盘。
 * 组件生命周期在 cupolas.c，命令执行在 cupolas_exec.c。
 */

#include "platform_misc.h"
#include "cupolas.h"

#include "airyrt_version.h"
#include "cupolas_internal.h"
#include "error.h"
#include "security/cupolas_error.h"
#include "utils/cupolas_utils.h"

#include <string.h>

const char *cupolas_version(void)
{
    return AIRYRT_VERSION;
}

/* guard 同步审查机制件：管理器就绪检查、同步检查与中风险阻断判定为机制；
 * 审计落账与拦截返回路径为策略，由调用方持有。命中阻断返回 true。
 * 启用态下管理器缺失或求值失败一律视为阻断：安全面不接受"检查坏了"这种
 * 中间态，否则守卫层故障会静默退化为放行。 */
bool dome_guard_deny(const guard_context_t *ctx)
{
    if (!cupolas_guards_is_enabled()) {
        return false;
    }

    guard_manager_t *gm = cupolas_guards_get_manager();
    if (!gm) {
        return true;
    }

    guard_result_t results[CUPOLAS_GUARD_MAX_RESULTS];
    size_t actual = 0;
    if (guard_manager_check_sync(gm, ctx, results, CUPOLAS_GUARD_MAX_RESULTS, &actual) != 0) {
        return true;
    }

    for (size_t i = 0; i < actual; i++) {
        const guard_result_t *gr = &results[i];
        if (gr->risk_level >= RISK_LEVEL_MEDIUM &&
            (gr->recommended_action == GUARD_ACTION_BLOCK ||
             gr->recommended_action == GUARD_ACTION_ISOLATE ||
             gr->recommended_action == GUARD_ACTION_TERMINATE)) {
            return true;
        }
    }
    return false;
}

int cupolas_check_permission(const char *agent_id, const char *action, const char *resource,
                             const char *context)
{
    if (!agent_id || !action || !resource) {
        CUPOLAS_LOG_ERROR("cupolas_check_permission: null parameter");
        return cupolas_ERR_INVALID_PARAM;
    }

    if (!g_cupolas.initialized || !g_cupolas.perm) {
        CUPOLAS_LOG_ERROR("cupolas_check_permission: not initialized");
        return cupolas_ERR_STATE_ERROR;
    }

    int result = permission_engine_check(g_cupolas.perm, agent_id, action, resource, context);

    if (g_cupolas.audit) {
        audit_logger_log(g_cupolas.audit, AUDIT_EVENT_PERMISSION, agent_id, action, resource, NULL,
                         result >= 0 ? result : -1);
    }

    if (result > 0) {
        guard_context_t guard_ctx = {.operation = "permission_check",
                                     .resource = resource,
                                     .agent_id = agent_id,
                                     .session_id = context,
                                     .input_data = (void *)action,
                                     .input_size = action ? strlen(action) + 1 : 0,
                                     .context_data = NULL,
                                     .timestamp = airy_time_ns()};

        if (dome_guard_deny(&guard_ctx)) {
            if (g_cupolas.audit) {
                audit_logger_log(g_cupolas.audit, AUDIT_EVENT_PERMISSION, agent_id, "guard_block",
                                 resource, NULL, 0);
            }
            return 0;
        }
    }

    return result > 0 ? 1 : (result == 0 ? 0 : result);
}

int cupolas_add_permission_rule(const char *agent_id, const char *action, const char *resource,
                                int allow, int priority)
{
    if (!g_cupolas.initialized || !g_cupolas.perm) {
        CUPOLAS_LOG_ERROR("cupolas_add_permission_rule: not initialized");
        return cupolas_ERR_STATE_ERROR;
    }

    return permission_engine_add_rule(g_cupolas.perm, agent_id, action, resource, allow, priority);
}

void cupolas_clear_permission_cache(void)
{
    if (!g_cupolas.initialized || !g_cupolas.perm) {
        return;
    }

    permission_engine_clear_cache(g_cupolas.perm);
}

/* 净化后按守卫结论分级处置：CRITICAL 清空输出并判拒，HIGH 仅记审计告警。
 * 返回值与净化器结论一一对应，调用方无需区分守卫来源。 */
static int sanitize_verdict(sanitize_result_t result)
{
    switch (result) {
    case SANITIZE_OK:
    case SANITIZE_MODIFIED:
        return CUPOLAS_OK;
    case SANITIZE_REJECTED:
        return cupolas_ERR_PERMISSION_DENIED;
    default:
        return cupolas_ERR_STATE_ERROR;
    }
}

/* 净化产物的守卫复核：仅 SANITIZE_OK 且守卫层就绪时执行。 */
static int sanitize_guard(const char *input, char *output)
{
    if (!cupolas_guards_is_enabled()) {
        return CUPOLAS_OK;
    }
    guard_manager_t *guard_manager = cupolas_guards_get_manager();
    if (!guard_manager) {
        return CUPOLAS_OK;
    }

    guard_result_t results[CUPOLAS_GUARD_MAX_RESULTS];
    size_t actual_results = 0;

    guard_context_t guard_ctx = {.operation = "input_sanitization",
                                 .resource = "sanitizer",
                                 .agent_id = "system",
                                 .session_id = NULL,
                                 .input_data = (void *)output,
                                 .input_size = strlen(output) + 1,
                                 .context_data = NULL,
                                 .timestamp = airy_time_ns()};

    if (guard_manager_check_sync(guard_manager, &guard_ctx, results, CUPOLAS_GUARD_MAX_RESULTS,
                                 &actual_results) != 0) {
        return CUPOLAS_OK;
    }

    for (size_t i = 0; i < actual_results; i++) {
        const guard_result_t *gr = &results[i];
        if (gr->risk_level >= RISK_LEVEL_CRITICAL) {
            output[0] = '\0';
            if (g_cupolas.audit) {
                audit_logger_log(g_cupolas.audit, AUDIT_EVENT_SANITIZER, "system", "guard_block",
                                 input, NULL, 0);
            }
            return cupolas_ERROR_INVALID_ARG;
        }
        if (gr->risk_level >= RISK_LEVEL_HIGH && g_cupolas.audit) {
            audit_logger_log(g_cupolas.audit, AUDIT_EVENT_SANITIZER, "system", "guard_warn", input,
                             NULL, 0);
        }
    }
    return CUPOLAS_OK;
}

int cupolas_sanitize_input(const char *input, char *output, size_t output_size)
{
    if (!input || !output || output_size == 0) {
        CUPOLAS_LOG_ERROR("cupolas_sanitize_input: null parameter");
        return cupolas_ERR_INVALID_PARAM;
    }

    airy_mtx_lock(&g_cupolas.lock);
    if (!g_cupolas.initialized || !g_cupolas.san) {
        airy_mtx_unlock(&g_cupolas.lock);
        CUPOLAS_LOG_ERROR("cupolas_sanitize_input: not initialized");
        return cupolas_ERR_STATE_ERROR;
    }

    sanitize_result_t result = sanitizer_sanitize(g_cupolas.san, input, output, output_size, NULL);
    airy_mtx_unlock(&g_cupolas.lock);

    if (g_cupolas.audit) {
        audit_logger_log(g_cupolas.audit, AUDIT_EVENT_SANITIZER, "system", "sanitize_input", input,
                         NULL, (int)result);
    }

    if (result == SANITIZE_OK) {
        int guard_rc = sanitize_guard(input, output);
        if (guard_rc != CUPOLAS_OK) {
            return guard_rc;
        }
    }

    return sanitize_verdict(result);
}

void cupolas_flush_audit_log(void)
{
    if (airy_rwlock_rdlock(&g_cupolas.exec_lock) != 0) {
        return;
    }

    if (g_cupolas.initialized && g_cupolas.audit) {
        audit_logger_flush(g_cupolas.audit);
    }

    airy_rwlock_unlock(&g_cupolas.exec_lock);
}

/* 管理面审计（B5-06）：主体来自调用者凭据推导，动作与结果逐条落账，
 * 覆盖规则变更与审计刷新等管理命令。 */
void cup_audit_log(const char *actor, const char *action, const char *resource, int result)
{
    if (!g_cupolas.audit) {
        return;
    }
    audit_logger_log(g_cupolas.audit, AUDIT_EVENT_SYSTEM, actor ? actor : "anonymous", action,
                     resource, NULL, result);
}

int cup_audit_stats(uint64_t *logged, uint64_t *failed)
{
    if (!g_cupolas.audit) {
        return cupolas_ERR_STATE_ERROR;
    }
    audit_logger_stats(g_cupolas.audit, logged, failed);
    return cupolas_OK;
}
