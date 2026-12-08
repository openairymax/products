/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file cupolas_vault_keyring.h
 * @brief O-11：OS keyring 凭据后端内部接口。
 *
 * 首选 secret-service（经 secret-tool CLI 访问 libsecret，无需新增编译期依赖），
 * 不可用时明确降级为文件后端：目录 0700、文件 0600，并经日志显式告知降级。
 */

#ifndef CUPOLAS_VAULT_KEYRING_H
#define CUPOLAS_VAULT_KEYRING_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    CUPOLAS_KEYRING_BACKEND_NONE = 0,
    CUPOLAS_KEYRING_BACKEND_SECRET_SERVICE = 1,
    CUPOLAS_KEYRING_BACKEND_FILE = 2
} cupolas_keyring_backend_t;

/* 按 CUPOLAS_KEYRING_BACKEND（auto/secret-service/file）选择后端并缓存结果。 */
cupolas_keyring_backend_t cupolas_keyring_backend_select(void);
const char *cupolas_keyring_backend_name(void);

/* 存取删 vault 引导口令；secret 为 NUL 结尾明文，out_secret 由调用方释放。 */
int cupolas_keyring_store(const char *vault_id, const char *secret);
int cupolas_keyring_load(const char *vault_id, char **out_secret);
int cupolas_keyring_delete(const char *vault_id);

#ifdef __cplusplus
}
#endif

#endif /* CUPOLAS_VAULT_KEYRING_H */
