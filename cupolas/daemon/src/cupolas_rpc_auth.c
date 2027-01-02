// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file cupolas_rpc_auth.c
 * @brief cupolas 管理面调用者凭据校验与主体推导实现（B5-06）。
 */

#include "cupolas_rpc_auth.h"

#include "daemon_rpc_auth.h"

#define CUPOLAS_ADMIN_CAP "cap:cupolas.admin"
#define CUPOLAS_SUBJECT_OK "gateway"

static const char *gw_token(cJSON *params)
{
    cJSON *tok;

    if (!cJSON_IsObject(params))
        return NULL;
    tok = cJSON_GetObjectItemCaseSensitive(params, "_gw_tok");
    if (!cJSON_IsString(tok))
        return NULL;
    return tok->valuestring;
}

int cupauth_admin(cJSON *params)
{
    const char *tok = gw_token(params);

    if (!tok)
        return 0;
    return rpc_gw_cap_ok(tok, CUPOLAS_ADMIN_CAP);
}

const char *cupauth_subject(cJSON *params)
{
    const char *tok = gw_token(params);
    const char *who;

    if (!tok || !rpc_gw_tok_ok(tok))
        return CUPOLAS_SUBJECT_ANON;
    who = rpc_gw_who(tok);
    return (who && who[0]) ? who : CUPOLAS_SUBJECT_OK;
}
