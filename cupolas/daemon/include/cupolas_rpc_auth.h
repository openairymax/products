// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file cupolas_rpc_auth.h
 * @brief cupolas 管理面 RPC 的调用者凭据校验与主体推导（B5-06）。
 *
 * 管理命令要求 gateway 签发的能力凭据（能力位 cap:cupolas.admin），
 * 主体由已验凭据推导而非固定 "system"；未通过凭据校验的请求一律拒绝。
 */

#ifndef CUPOLAS_RPC_AUTH_H
#define CUPOLAS_RPC_AUTH_H

#include <cjson/cJSON.h>

#include "jsonrpc_helpers.h"

#define CUPOLAS_SUBJECT_ANON "anonymous"

/* 校验调用者凭据是否携带管理能力位。返回 1 通过，0 拒绝。 */
int cupauth_admin(cJSON *params);

/* 由凭据推导调用主体：通过校验为 "gateway"，否则为 "anonymous"。 */
const char *cupauth_subject(cJSON *params);

/* 管理面方法统一入口守卫：无有效管理能力凭据即返回 AUTH_FAILED。 */
#define CUPOLAS_REQ_ADMIN(params, fd, id)                                                     \
    do {                                                                                      \
        if (!cupauth_admin(params)) {                                                         \
            JSONRPC_SEND_ERROR(fd, JSONRPC_AUTH_FAILED,                                       \
                               "Permission denied: cap:cupolas.admin required", id);          \
            return;                                                                           \
        }                                                                                     \
    } while (0)

#endif /* CUPOLAS_RPC_AUTH_H */
