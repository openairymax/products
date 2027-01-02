// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/*
 *
 * cupolas_exec.c - AgentRT Security Dome Command Execution (Facade)
 *
 * 命令执行面：能力门 → 守卫复核 → workbench 执行 → 审计落账。
 * exec_lock 读锁覆盖整段执行，cleanup 的写锁因此在途命令退出后才回收
 * workbench；组件生命周期在 cupolas.c，查询与净化在 cupolas_api.c。
 */

#include "platform_misc.h"
#include "cupolas.h"

#include "airy_memory.h"
#include "cupolas_internal.h"
#include "security/cupolas_error.h"
#include "utils/cupolas_utils.h"

#include <stdio.h>
#include <string.h>

/* 命令与参数拼成单行供守卫审查。缓冲满即停止追加，与执行面实际
 * argv 的审查覆盖面以缓冲为界，不改变命令本身的执行。 */
static void join_command(const char *command, char *const argv[], char *buf, size_t size)
{
    size_t pos = (size_t)snprintf(buf, size, "%s", command);
    for (int i = 0; argv[i] && pos < size - 1; i++) {
        pos += (size_t)snprintf(buf + pos, size - pos, " %s", argv[i]);
    }
}

/* 懒建 workbench：调用方持 lock。返回 NULL 即 OOM。 */
static workbench_t *dome_workbench(void)
{
    if (g_cupolas.wb) {
        return g_cupolas.wb;
    }
    workbench_config_t wbcfg;
    workbench_default_config(&wbcfg);
    g_cupolas.wb = workbench_create(&wbcfg);
    return g_cupolas.wb;
}

/* 执行面出口：解锁、写失败码、审计，三点在所有失败路径上同源。 */
static int exec_fail(audit_logger_t *audit, const char *subject, int *exit_code,
                     const char *command, const char *why, audit_event_type_t event, int code)
{
    if (exit_code) {
        *exit_code = -1;
    }
    if (audit) {
        audit_logger_log(audit, event, subject, "execute_command", command, why, code);
    }
    airy_rwlock_unlock(&g_cupolas.exec_lock);
    return code;
}

int cupolas_execute_command(const char *subject, const char *command, char *const argv[],
                            int *exit_code, char *stdout_buf, size_t stdout_size,
                            char *stderr_buf, size_t stderr_size)
{
    if (!subject || !subject[0] || !command || !argv) {
        CUPOLAS_LOG_ERROR("cupolas_execute_command: null parameter");
        return cupolas_ERR_INVALID_PARAM;
    }

    if (airy_rwlock_rdlock(&g_cupolas.exec_lock) != 0) {
        CUPOLAS_LOG_ERROR("cupolas_execute_command: exec lock unavailable");
        return cupolas_ERR_STATE_ERROR;
    }

    airy_mtx_lock(&g_cupolas.lock);
    if (!g_cupolas.initialized) {
        airy_mtx_unlock(&g_cupolas.lock);
        if (exit_code) {
            *exit_code = -1;
        }
        airy_rwlock_unlock(&g_cupolas.exec_lock);
        CUPOLAS_LOG_ERROR("cupolas_execute_command: not initialized");
        return cupolas_ERR_STATE_ERROR;
    }

    workbench_t *wb = dome_workbench();
    if (!wb) {
        airy_mtx_unlock(&g_cupolas.lock);
        airy_rwlock_unlock(&g_cupolas.exec_lock);
        if (exit_code) {
            *exit_code = -1;
        }
        return cupolas_ERR_OUT_OF_MEMORY;
    }
    audit_logger_t *audit = g_cupolas.audit;
    permission_engine_t *perm = g_cupolas.perm;
    airy_mtx_unlock(&g_cupolas.lock);

    /* 能力门：命令执行是特权操作，必须由本地策略引擎显式放行。
     * 主体取自调用者凭据推导（B5-06），与随包策略模板的
     * (gateway, command_execution, workbench) 授权对齐。PEP 模式不持有
     * 本地策略，也不提供绕过策略的本地执行路径，无引擎或无规则一律
     * 拒绝（fail-closed）。 */
    int gate =
        perm ? permission_engine_check(perm, subject, "command_execution", "workbench", NULL) : 0;
    if (gate != 1) {
        return exec_fail(audit, subject, exit_code, command, "capability_gate",
                         AUDIT_EVENT_PERMISSION,
                         gate < 0 ? gate : cupolas_ERR_PERMISSION_DENIED);
    }

    char cmd_buffer[1024] = {0};
    join_command(command, argv, cmd_buffer, sizeof(cmd_buffer));

    guard_context_t guard_ctx = {.operation = "command_execution",
                                 .resource = "workbench",
                                 .agent_id = subject,
                                 .session_id = NULL,
                                 .input_data = cmd_buffer,
                                 .input_size = strlen(cmd_buffer) + 1,
                                 .context_data = NULL,
                                 .timestamp = airy_time_ns()};

    if (dome_guard_deny(&guard_ctx)) {
        return exec_fail(audit, subject, exit_code, command, "guard_block",
                         AUDIT_EVENT_WORKBENCH, cupolas_ERR_PERMISSION_DENIED);
    }

    /* 结果零初始化：workbench_execute 在 spawn 失败时返回错误且不写
     * result，调用方必须先判返回值，失败时不得读取结果字段。 */
    workbench_result_t result = {0};
    int ret = workbench_execute(wb, command, argv, &result);

    if (ret == cupolas_OK || ret == cupolas_ERROR_TIMEOUT) {
        if (exit_code) {
            *exit_code = result.exit_code;
        }

        if (stdout_buf && stdout_size > 0 && result.stdout_data) {
            AIRY_STRNCPY_TERM(stdout_buf, result.stdout_data, stdout_size);
        }

        if (stderr_buf && stderr_size > 0 && result.stderr_data) {
            AIRY_STRNCPY_TERM(stderr_buf, result.stderr_data, stderr_size);
        }
    } else if (exit_code) {
        *exit_code = -1;
    }

    workbench_result_free(&result);

    if (audit) {
        audit_logger_log(audit, AUDIT_EVENT_WORKBENCH, subject, "execute_command", command, NULL,
                         ret);
    }

    airy_rwlock_unlock(&g_cupolas.exec_lock);
    return ret;
}
