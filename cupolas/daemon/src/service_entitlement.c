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

static int entl_kind_id(const char *kind)
{
    static const char *const names[] = {"fs", "net", "ipc", "syscall", "capability", "vault"};
    for (int i = 0; i < (int)(sizeof(names) / sizeof(names[0])); i++) {
        if (strcmp(kind, names[i]) == 0)
            return i;
    }
    return -1;
}

static int entl_eval(cupolas_entitlements_t *e, int kind_id,
                     const cupolas_entitlements_check_params_t *params)
{
    const char *p1 = params->param1;
    const char *p2 = params->param2;
    switch (kind_id) {
    case 0:
        return cupolas_entitlements_check_fs(e, p1, p2 ? p2 : "read");
    case 1: {
        uint16_t port = p2 ? (uint16_t)strtoul(p2, NULL, 10) : 0;
        return cupolas_entitlements_check_net(e, p1, port, "tcp", "outbound");
    }
    case 2:
        return cupolas_entitlements_check_ipc(e, p1, p2 ? p2 : "call");
    case 3:
        return cupolas_entitlements_check_syscall(e, p1);
    case 4:
        return cupolas_entitlements_check_capability(e, p1);
    default:
        return cupolas_entitlements_check_vault(e, p1, p2 ? p2 : "read");
    }
}

int cupolas_service_entitlements_check(cupolas_service_t *svc,
                                       const cupolas_entitlements_check_params_t *params,
                                       cupolas_entitlements_check_result_t *out)
{
    if (!svc || !params || !out)
        return AIRY_ERR_INVALID_PARAM;
    if (!params->kind || !params->param1)
        return AIRY_ERR_INVALID_PARAM;

    /* 参数合法性先于状态门禁：未知类别是调用错误，不因授权书未验签而改变语义 */
    int kind_id = entl_kind_id(params->kind);
    if (kind_id < 0) {
        out->allowed = 0;
        out->err = AIRY_ERR_INVALID_PARAM;
        return AIRY_ERR_INVALID_PARAM;
    }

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

    int allowed = entl_eval(svc->entitlements, kind_id, params);

    out->allowed = (allowed > 0) ? 1 : 0;
    out->err = 0;
    SVC_LOG_INFO("cupolas.entitlements_check: kind=%s param=%s -> %s", params->kind, params->param1,
                 out->allowed ? "allowed" : "denied");
    return AIRY_SUCCESS;
}
