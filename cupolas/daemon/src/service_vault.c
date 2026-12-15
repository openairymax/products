// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file service_vault.c
 * @brief 服务凭据保险库域：存取、列举、删除与轮换，经 cupolas_dome_vault 复用穹顶库实例。
 */

#include "airy_memory.h"
#include "error.h"

#include "cupolas_service.h"
#include "service_int.h"

#include "cupolas.h"
#include "cupolas_error.h"
#include "cupolas_vault.h"
#include "daemon_security_dome.h"
#include "svc_logger.h"

#include <cjson/cJSON.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The vault instance is opened by the security dome policy unit
 * (daemon_dome_init -> daemon_security_init); this service reuses the same
 * instance via cupolas_dome_vault(), consistent with
 * daemon_store/retrieve_credential reads and writes. */

int cupolas_service_vault_store(cupolas_service_t *svc, const cupolas_vault_store_params_t *params,
                                cupolas_vault_store_result_t *out)
{
    if (!svc || !params || !out)
        return AIRY_ERR_INVALID_PARAM;
    if (!params->cred_id || !params->data || params->data_len == 0)
        return AIRY_ERR_INVALID_PARAM;

    cupolas_vault_t *vault = cupolas_dome_vault();
    if (!vault)
        return AIRY_ERR_STATE_ERROR;

    int rc =
        cupolas_vault_store(vault, params->cred_id, (cupolas_vault_cred_type_t)params->cred_type,
                            params->data, params->data_len, NULL);
    if (rc != 0) {
        SVC_LOG_ERROR("cupolas.vault_store failed: cred_id=%s rc=%d", params->cred_id, rc);
        out->stored = 0;
        out->err = rc;
        return AIRY_ERR_UNKNOWN;
    }

    const char *owner = params->agent_id ? params->agent_id : "system";
    (void)cupolas_vault_grant_access(vault, params->cred_id, owner,
                                     CUPOLAS_VAULT_OP_READ | CUPOLAS_VAULT_OP_WRITE |
                                         CUPOLAS_VAULT_OP_DELETE,
                                     0);

    out->stored = 1;
    out->err = 0;
    SVC_LOG_INFO("cupolas.vault_store: cred_id=%s type=%d len=%zu owner=%s", params->cred_id,
                 params->cred_type, params->data_len, owner);
    return AIRY_SUCCESS;
}

int cupolas_service_vault_retrieve(cupolas_service_t *svc,
                                   const cupolas_vault_retrieve_params_t *params,
                                   cupolas_vault_retrieve_result_t *out)
{
    if (!svc || !params || !out)
        return AIRY_ERR_INVALID_PARAM;
    if (!params->cred_id)
        return AIRY_ERR_INVALID_PARAM;

    cupolas_vault_t *vault = cupolas_dome_vault();
    if (!vault)
        return AIRY_ERR_STATE_ERROR;

    const char *requester = params->agent_id ? params->agent_id : "system";

    /* The vault does not support NULL data_out to probe the length: first
     * call with a default buffer; if BUFFER_TOO_SMALL is returned, grow
     * according to the length the vault reports and retry. */
    size_t buf_len = 4096;
    uint8_t *buf = AIRY_MALLOC(buf_len);
    if (!buf)
        return AIRY_ERR_OUT_OF_MEMORY;

    int rc = cupolas_vault_retrieve(vault, params->cred_id, requester, buf, &buf_len);
    if (rc == (int)cupolas_ERR_BUFFER_TOO_SMALL) {
        uint8_t *grown = AIRY_REALLOC(buf, buf_len);
        if (!grown) {
            AIRY_FREE(buf);
            return AIRY_ERR_OUT_OF_MEMORY;
        }
        buf = grown;
        rc = cupolas_vault_retrieve(vault, params->cred_id, requester, buf, &buf_len);
    }
    if (rc != 0) {
        AIRY_FREE(buf);
        SVC_LOG_WARN("cupolas.vault_retrieve failed: cred_id=%s agent=%s rc=%d", params->cred_id,
                     requester, rc);
        out->data = NULL;
        out->data_len = 0;
        out->err = rc;
        return AIRY_ERR_PERMISSION_DENIED;
    }

    out->data = buf;
    out->data_len = buf_len;
    out->err = 0;
    SVC_LOG_INFO("cupolas.vault_retrieve: cred_id=%s agent=%s len=%zu", params->cred_id, requester,
                 buf_len);
    return AIRY_SUCCESS;
}

void cupolas_vault_retrieve_result_free(cupolas_vault_retrieve_result_t *out)
{
    if (!out)
        return;
    AIRY_FREE(out->data);
    out->data = NULL;
    out->data_len = 0;
    out->err = 0;
}

int cupolas_service_vault_delete(cupolas_service_t *svc,
                                 const cupolas_vault_delete_params_t *params,
                                 cupolas_vault_delete_result_t *out)
{
    if (!svc || !params || !out)
        return AIRY_ERR_INVALID_PARAM;
    if (!params->cred_id)
        return AIRY_ERR_INVALID_PARAM;

    cupolas_vault_t *vault = cupolas_dome_vault();
    if (!vault)
        return AIRY_ERR_STATE_ERROR;

    const char *requester = params->agent_id ? params->agent_id : "system";
    int rc = cupolas_vault_delete(vault, params->cred_id, requester);
    if (rc != 0) {
        SVC_LOG_WARN("cupolas.vault_delete failed: cred_id=%s agent=%s rc=%d", params->cred_id,
                     requester, rc);
        out->deleted = 0;
        out->err = rc;
        return AIRY_ERR_UNKNOWN;
    }

    out->deleted = 1;
    out->err = 0;
    SVC_LOG_INFO("cupolas.vault_delete: cred_id=%s agent=%s", params->cred_id, requester);
    return AIRY_SUCCESS;
}

char *cupolas_service_vault_list_json(cupolas_service_t *svc, int cred_type)
{
    if (!svc)
        return NULL;

    cupolas_vault_t *vault = cupolas_dome_vault();
    if (!vault)
        return NULL;

    cupolas_vault_metadata_t *metadata = NULL;
    size_t count = 0;
    int rc = cupolas_vault_list(vault, (cupolas_vault_cred_type_t)cred_type, &metadata, &count);
    if (rc != 0)
        return NULL;

    cJSON *arr = cJSON_CreateArray();
    if (!arr) {
        cupolas_vault_free_list(metadata, count);
        return NULL;
    }
    for (size_t i = 0; i < count; i++) {
        cJSON *item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "cred_id", metadata[i].cred_id ? metadata[i].cred_id : "");
        cJSON_AddNumberToObject(item, "type", (double)metadata[i].type);
        cJSON_AddStringToObject(item, "service", metadata[i].service ? metadata[i].service : "");
        cJSON_AddStringToObject(item, "account", metadata[i].account ? metadata[i].account : "");
        cJSON_AddNumberToObject(item, "created_at", (double)(uint64_t)metadata[i].created_at);
        cJSON_AddNumberToObject(item, "updated_at", (double)(uint64_t)metadata[i].updated_at);
        cJSON_AddItemToArray(arr, item);
    }
    cupolas_vault_free_list(metadata, count);

    char *json = cJSON_PrintUnformatted(arr);
    cJSON_Delete(arr);
    SVC_LOG_INFO("cupolas.vault_list: type=%d count=%zu", cred_type, count);
    return json;
}

int cupolas_service_vault_rotate(cupolas_service_t *svc,
                                 const cupolas_vault_rotate_params_t *params,
                                 cupolas_vault_rotate_result_t *out)
{
    if (!svc || !params || !out)
        return AIRY_ERR_INVALID_PARAM;
    if (!params->cred_group || params->strategy < CUPOLAS_VAULT_ROTATE_ROUND_ROBIN ||
        params->strategy > CUPOLAS_VAULT_ROTATE_PRIORITY)
        return AIRY_ERR_INVALID_PARAM;

    cupolas_vault_t *vault = cupolas_dome_vault();
    if (!vault)
        return AIRY_ERR_STATE_ERROR;

    char selected_id[256];
    int rc = cupolas_vault_rotate_credential(vault, params->cred_group,
                                             (cupolas_vault_rotation_strategy_t)params->strategy,
                                             selected_id, sizeof(selected_id));
    if (rc != 0) {
        SVC_LOG_WARN("cupolas.vault_rotate failed: group=%s strategy=%d rc=%d", params->cred_group,
                     params->strategy, rc);
        out->selected_id = NULL;
        out->err = rc;
        return AIRY_ERR_UNKNOWN;
    }

    out->selected_id = AIRY_STRDUP(selected_id);
    out->err = 0;
    SVC_LOG_INFO("cupolas.vault_rotate: group=%s strategy=%d selected=%s", params->cred_group,
                 params->strategy, selected_id);
    return AIRY_SUCCESS;
}
