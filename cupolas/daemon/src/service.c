// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file service.c
 * @brief Cupolas 安全穹顶服务核心域：生命周期、权限裁决、净化、命令执行、规则与统计。
 *
 * 凭据保险库域在 service_vault.c，网络访问控制域在 service_net.c，
 * 授权面在 service_entitlement.c；服务私有布局以 service_int.h 为唯一
 * 共享面，公共头与运行行为逐字段不变。
 */

#include "airy_memory.h"
#include "error.h"

#include "cupolas_service.h"
#include "cupolas_d_internal.h"
#include "service_int.h"

#include "cupolas.h"
#include "cupolas_entitlements.h"
#include "cupolas_error.h"
#include "daemon_security.h"
#include "daemon_security_dome.h"
#include "dynamic_policy_engine.h"
#include "svc_logger.h"

#include "atomic_compat.h"

#include <cjson/cJSON.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define CUPOLAS_EXEC_OUTPUT_SIZE (64 * 1024)

#define CUPOLAS_SANITIZE_MAX_OUTPUT (1024 * 1024)

void cupolas_set_dpolicy(cupolas_service_t *svc, struct dpolicy_engine_s *dpolicy)
{
    if (!svc)
        return;
    svc->dpolicy = dpolicy;
}

/* O-100：影子采样钩子。canary 为可换件，未挂载时 svc_canary.c 不参与
 * 链接；服务库只持函数指针，由 canary 启动时注册，避免对可选件产生
 * 硬符号依赖。 */
static cupolas_shadow_sample_fn g_shadow_sample;

void cupolas_service_set_shadow_sampler(cupolas_shadow_sample_fn fn)
{
    g_shadow_sample = fn;
}

cupolas_service_t *cupolas_service_create(const char *config_path)
{
    cupolas_service_t *svc = AIRY_CALLOC(1, sizeof(cupolas_service_t));
    if (!svc)
        return NULL;

    svc->config_path = config_path ? AIRY_STRDUP(config_path) : NULL;
    svc->start_time = (int64_t)time(NULL);
    atomic_init(&svc->permission_checks, 0);
    atomic_init(&svc->sanitize_count, 0);
    return svc;
}

void cupolas_service_destroy(cupolas_service_t *svc)
{
    if (!svc)
        return;
    cupolas_entitlements_free(svc->entitlements);
    svc->entitlements = NULL;
    AIRY_FREE(svc->entitlements_path);
    AIRY_FREE(svc->config_path);
    AIRY_FREE(svc);
}

int cupolas_service_check_permission(cupolas_service_t *svc,
                                     const cupolas_check_permission_params_t *params,
                                     cupolas_check_permission_result_t *out)
{
    if (!svc || !params || !out)
        return AIRY_ERR_INVALID_PARAM;
    if (!params->agent_id || !params->action || !params->resource)
        return AIRY_ERR_INVALID_PARAM;

    atomic_fetch_add_64(&svc->permission_checks, 1, memory_order_relaxed);

    /* 已装载授权书时以验签结论为前置门禁：未验签/过期的授权书一律拒绝，
     * 防止仅装载而未验签的内容影响权限裁决。 */
    if (svc->entitlements && !cupolas_entitlements_is_verified(svc->entitlements)) {
        out->allowed = 0;
        out->err = 0;
        SVC_LOG_WARN("cupolas.check_permission: unverified/expired entitlements -> denied");
        return AIRY_SUCCESS;
    }

    /* M2-S2 PDP overlay（0.1.9 §3.2）：已激活的动态策略命中即权威
     * （含显式 DENY，deny-wins）；未命中回退基础 ACL（下面原链路）。
     * 空运行集跳过评估：未加载动态策略时行为与既往完全一致（零回归）。 */
    dpolicy_engine_t *dp = svc->dpolicy;
    if (dp && g_shadow_sample) {
        /* O-100：C1 影子期对真实流量做双集对比采样（旧运行集 vs 待激活
         * 暂存集）。服务层此处不持引擎锁，回调内再入评估不会自锁；
         * 非 SHADOW 态内部即旁路（零开销）。 */
        (void)g_shadow_sample(params->agent_id, params->action, params->resource);
    }
    if (dp && dpolicy_engine_get_rule_count(dp) > 0) {
        int matched = 0;
        dpolicy_effect_t eff = dpolicy_eval_match(dp, params->agent_id, params->action,
                                                         params->resource, params->context,
                                                         &matched);
        if (matched) {
            /* 引擎对条件规则已在求值层 fail-closed 归为 DENY，此处仅认 ALLOW */
            out->allowed = (eff == DPOLICY_EFFECT_ALLOW) ? 1 : 0;
            out->err = 0;
            SVC_LOG_INFO("cupolas.check_permission: agent=%s action=%s resource=%s -> %s "
                         "(dpolicy epoch=%llu)",
                         params->agent_id, params->action, params->resource,
                         out->allowed ? "allowed" : "denied",
                         (unsigned long long)dpolicy_engine_get_epoch(dp));
            return AIRY_SUCCESS;
        }
    }

    int ret = cupolas_check_permission(params->agent_id, params->action, params->resource,
                                       params->context);
    if (ret < 0) {
        SVC_LOG_ERROR("cupolas.check_permission failed: agent=%s action=%s resource=%s rc=%d",
                      params->agent_id, params->action, params->resource, ret);
        return ret;
    }

    out->allowed = (ret > 0) ? 1 : 0;
    out->err = ret;
    SVC_LOG_INFO("cupolas.check_permission: agent=%s action=%s resource=%s -> %s", params->agent_id,
                 params->action, params->resource, out->allowed ? "allowed" : "denied");
    return AIRY_SUCCESS;
}

int cupolas_service_sanitize(cupolas_service_t *svc, const cupolas_sanitize_params_t *params,
                             cupolas_sanitize_result_t *out)
{
    if (!svc || !params || !out)
        return AIRY_ERR_INVALID_PARAM;
    if (!params->input)
        return AIRY_ERR_INVALID_PARAM;

    size_t in_len = strlen(params->input);

    size_t out_size = in_len * 6 + 64;
    if (out_size < 256)
        out_size = 256;
    if (out_size > CUPOLAS_SANITIZE_MAX_OUTPUT)
        out_size = CUPOLAS_SANITIZE_MAX_OUTPUT;

    char *buf = AIRY_MALLOC(out_size);
    if (!buf)
        return AIRY_ERR_OUT_OF_MEMORY;

    int ret = cupolas_sanitize_input(params->input, buf, out_size);

    /* In strict mode, dangerous input is rejected (SANITIZE_REJECTED/ERROR
     * or guard interception): the output buffer stays empty and a non-zero
     * code is returned — no sanitized artifact, treated as denied
     * (fail-closed). */
    if (ret != CUPOLAS_OK && buf[0] == '\0') {
        SVC_LOG_WARN("cupolas.sanitize: input rejected (rc=%d)", ret);
        AIRY_FREE(buf);
        return AIRY_ERR_PERMISSION_DENIED;
    }

    atomic_fetch_add_64(&svc->sanitize_count, 1, memory_order_relaxed);
    out->sanitized = buf;
    out->err = ret;
    SVC_LOG_INFO("cupolas.sanitize: input_len=%zu rc=%d", in_len, ret);
    return AIRY_SUCCESS;
}

void cupolas_sanitize_result_free(cupolas_sanitize_result_t *out)
{
    if (!out)
        return;
    AIRY_FREE(out->sanitized);
    out->sanitized = NULL;
    out->err = 0;
}

int cupolas_service_execute_command(cupolas_service_t *svc,
                                    const cupolas_execute_command_params_t *params,
                                    cupolas_execute_command_result_t *out)
{
    if (!svc || !params || !out)
        return AIRY_ERR_INVALID_PARAM;
    if (!params->command || !params->argv)
        return AIRY_ERR_INVALID_PARAM;
    if (!params->actor || !params->actor[0])
        return AIRY_ERR_PERMISSION_DENIED;

    /* 管理面执行必须走完整策略链（授权书验签门禁 → dpolicy 权威 →
     * 基础 ACL），主体取自凭据推导而非固定 system（B5-06）。 */
    cupolas_check_permission_params_t cp = {.agent_id = params->actor,
                                            .action = "command_execution",
                                            .resource = "workbench"};
    cupolas_check_permission_result_t cr = {0};
    int prc = cupolas_service_check_permission(svc, &cp, &cr);
    if (prc != AIRY_SUCCESS || cr.allowed != 1) {
        SVC_LOG_WARN("cupolas.execute_command denied: actor=%s", params->actor);
        return prc != AIRY_SUCCESS ? prc : AIRY_ERR_PERMISSION_DENIED;
    }

    char *stdout_buf = AIRY_CALLOC(1, CUPOLAS_EXEC_OUTPUT_SIZE);
    char *stderr_buf = AIRY_CALLOC(1, CUPOLAS_EXEC_OUTPUT_SIZE);
    if (!stdout_buf || !stderr_buf) {
        AIRY_FREE(stdout_buf);
        AIRY_FREE(stderr_buf);
        return AIRY_ERR_OUT_OF_MEMORY;
    }

    int exit_code = -1;
    int ret = cupolas_execute_command(params->actor, params->command, params->argv, &exit_code,
                                      stdout_buf, CUPOLAS_EXEC_OUTPUT_SIZE, stderr_buf,
                                      CUPOLAS_EXEC_OUTPUT_SIZE);
    if (ret != CUPOLAS_OK) {
        AIRY_FREE(stdout_buf);
        AIRY_FREE(stderr_buf);
        SVC_LOG_ERROR("cupolas.execute_command failed: cmd=%s rc=%d", params->command, ret);
        return ret;
    }

    out->exit_code = exit_code;
    out->stdout_buf = stdout_buf;
    out->stderr_buf = stderr_buf;
    out->err = 0;
    SVC_LOG_INFO("cupolas.execute_command: actor=%s cmd=%s exit_code=%d", params->actor,
                 params->command, exit_code);
    return AIRY_SUCCESS;
}

void cupolas_execute_command_result_free(cupolas_execute_command_result_t *out)
{
    if (!out)
        return;
    AIRY_FREE(out->stdout_buf);
    AIRY_FREE(out->stderr_buf);
    out->stdout_buf = NULL;
    out->stderr_buf = NULL;
    out->exit_code = -1;
    out->err = 0;
}

int cupolas_service_add_rule(cupolas_service_t *svc, const cupolas_add_rule_params_t *params,
                             cupolas_add_rule_result_t *out)
{
    if (!svc || !params || !out)
        return AIRY_ERR_INVALID_PARAM;
    if (!params->resource)
        return AIRY_ERR_INVALID_PARAM;
    if (!params->actor || !params->actor[0])
        return AIRY_ERR_PERMISSION_DENIED;

    int ret = cupolas_add_permission_rule(params->agent_id, params->action, params->resource,
                                          params->allow, params->priority);
    cup_audit_log(params->actor, "add_rule", params->resource, ret);
    if (ret != CUPOLAS_OK) {
        SVC_LOG_ERROR("cupolas.add_rule failed: resource=%s rc=%d", params->resource, ret);
        return ret;
    }

    out->added = 1;
    out->err = 0;
    SVC_LOG_INFO("cupolas.add_rule: actor=%s agent=%s action=%s resource=%s allow=%d priority=%d",
                 params->actor, params->agent_id ? params->agent_id : "*",
                 params->action ? params->action : "*", params->resource, params->allow,
                 params->priority);
    return AIRY_SUCCESS;
}

int cupolas_service_audit_flush(cupolas_service_t *svc, const char *actor)
{
    if (!svc)
        return AIRY_ERR_INVALID_PARAM;
    if (!actor || !actor[0])
        return AIRY_ERR_PERMISSION_DENIED;
    cup_audit_log(actor, "audit_flush", "audit", AIRY_SUCCESS);
    cupolas_flush_audit_log();
    SVC_LOG_INFO("cupolas.audit_flush: audit log flushed by %s", actor);
    return AIRY_SUCCESS;
}

char *cupolas_service_get_stats_json(cupolas_service_t *svc)
{
    if (!svc)
        return NULL;

    cJSON *obj = cJSON_CreateObject();
    if (!obj)
        return NULL;

    cJSON_AddStringToObject(obj, "daemon", "cupolas_d");
    cJSON_AddStringToObject(obj, "version", cupolas_version());
    cJSON_AddNumberToObject(obj, "uptime_s", (double)((int64_t)time(NULL) - svc->start_time));
    cJSON_AddNumberToObject(obj, "permission_checks",
                            (double)atomic_load_64(&svc->permission_checks,
                                                   memory_order_relaxed));
    cJSON_AddNumberToObject(obj, "sanitize_count",
                            (double)atomic_load_64(&svc->sanitize_count,
                                                   memory_order_relaxed));

    char *json = cJSON_PrintUnformatted(obj);
    cJSON_Delete(obj);
    return json;
}
