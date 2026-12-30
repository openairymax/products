// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file service_entitlement.c
 * @brief 服务授权面：授权清单装载与按类判定（fs/net/ipc/syscall/capability/vault）。
 */

#include "airy_memory.h"
#include "error.h"

#include "cupolas_service.h"
#include "service_int.h"

#include "cupolas_entitlements.h"
#include "svc_logger.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

int cupolas_service_entitlements_load(cupolas_service_t *svc,
                                      const cupolas_entitlements_load_params_t *params,
                                      cupolas_entitlements_load_result_t *out)
{
    if (!svc || !params || !out)
        return AIRY_ERR_INVALID_PARAM;
    if (!params->yaml_path)
        return AIRY_ERR_INVALID_PARAM;

    cupolas_entitlements_t *loaded = NULL;
    int rc = cupolas_entitlements_load(params->yaml_path, &loaded);
    if (rc != 0 || !loaded) {
        SVC_LOG_ERROR("cupolas.entitlements_load failed: path=%s rc=%d", params->yaml_path, rc);
        out->loaded = 0;
        out->err = rc;
        return AIRY_ERR_UNKNOWN;
    }

    cupolas_entitlements_free(svc->entitlements);
    svc->entitlements = loaded;
    AIRY_FREE(svc->entitlements_path);
    svc->entitlements_path = AIRY_STRDUP(params->yaml_path);

    out->loaded = 1;
    out->err = 0;
    SVC_LOG_INFO("cupolas.entitlements_load: path=%s loaded", params->yaml_path);
    return AIRY_SUCCESS;
}

int cupolas_service_entitlements_check(cupolas_service_t *svc,
                                       const cupolas_entitlements_check_params_t *params,
                                       cupolas_entitlements_check_result_t *out)
{
    if (!svc || !params || !out)
        return AIRY_ERR_INVALID_PARAM;
    if (!params->kind || !params->param1)
        return AIRY_ERR_INVALID_PARAM;

    if (!svc->entitlements) {
        SVC_LOG_WARN("cupolas.entitlements_check: no entitlements loaded — call "
                     "cupolas.entitlements_load first (fail-closed)");
        out->allowed = 0;
        out->err = AIRY_ERR_STATE_ERROR;
        return AIRY_SUCCESS;
    }

    /* 验签结论在此显式消费：未通过验签或已过期的授权书不进入仲裁。 */
    if (!cupolas_entitlements_is_verified(svc->entitlements)) {
        out->allowed = 0;
        out->err = AIRY_ERR_PERMISSION_DENIED;
        SVC_LOG_WARN("cupolas.entitlements_check: unverified or expired entitlements -> denied");
        return AIRY_SUCCESS;
    }

    int allowed = 0;
    if (strcmp(params->kind, "fs") == 0) {
        allowed = cupolas_entitlements_check_fs(svc->entitlements, params->param1,
                                                params->param2 ? params->param2 : "read");
    } else if (strcmp(params->kind, "net") == 0) {
        uint16_t port = params->param2 ? (uint16_t)strtoul(params->param2, NULL, 10) : 0;
        allowed = cupolas_entitlements_check_net(svc->entitlements, params->param1, port, "tcp",
                                                 "outbound");
    } else if (strcmp(params->kind, "ipc") == 0) {
        allowed = cupolas_entitlements_check_ipc(svc->entitlements, params->param1,
                                                 params->param2 ? params->param2 : "call");
    } else if (strcmp(params->kind, "syscall") == 0) {
        allowed = cupolas_entitlements_check_syscall(svc->entitlements, params->param1);
    } else if (strcmp(params->kind, "capability") == 0) {
        allowed = cupolas_entitlements_check_capability(svc->entitlements, params->param1);
    } else if (strcmp(params->kind, "vault") == 0) {
        allowed = cupolas_entitlements_check_vault(svc->entitlements, params->param1,
                                                   params->param2 ? params->param2 : "read");
    } else {
        out->allowed = 0;
        out->err = AIRY_ERR_INVALID_PARAM;
        return AIRY_ERR_INVALID_PARAM;
    }

    out->allowed = (allowed > 0) ? 1 : 0;
    out->err = 0;
    SVC_LOG_INFO("cupolas.entitlements_check: kind=%s param=%s -> %s", params->kind, params->param1,
                 out->allowed ? "allowed" : "denied");
    return AIRY_SUCCESS;
}
