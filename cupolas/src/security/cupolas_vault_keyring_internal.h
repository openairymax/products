// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file cupolas_vault_keyring_internal.h
 * @brief keyring 后端内部契约：文件后端（cupolas_vault_keyring.c）与
 *        secret-service 后端（cupolas_vault_keyring_secret.c）共享的常量与
 *        跨编译单元声明。非公共 API（公共面见 cupolas_vault_keyring.h）。
 */

#ifndef CUPOLAS_VAULT_KEYRING_INTERNAL_H
#define CUPOLAS_VAULT_KEYRING_INTERNAL_H

#include <stddef.h>

#define KR_DIR_MAX 1024
#define KR_SECRET_MAX 512

/* 文件后端（cupolas_vault_keyring.c）：目录 0700、文件 0600。 */
int keyring_file_store(const char *vault_id, const char *secret);
int keyring_file_load(const char *vault_id, char **out_secret);
int keyring_file_delete(const char *vault_id);

/* 整段写入 fd：文件后端与 secret-tool 子进程 stdin 共用（EINTR 重试）。 */
int kr_write_all(int fd, const char *data, size_t len);

/* secret-service 后端（cupolas_vault_keyring_secret.c）。_WIN32 上只保留探测，
 * 恒返回 0（无 secret-service 概念），选择逻辑据此降级到文件后端。 */
int secret_tool_available(void);
int secret_service_store(const char *vault_id, const char *secret);
int secret_service_load(const char *vault_id, char **out_secret);
int secret_service_delete(const char *vault_id);

#endif /* CUPOLAS_VAULT_KEYRING_INTERNAL_H */
