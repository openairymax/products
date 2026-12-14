/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/*
 *
 * cupolas_runtime_protection.h - Runtime Protection: seccomp, CFI, and Multiple Defense Layers
 *
 * 本头是 Runtime Protection 的伞头：核心生命周期（init/enable/disable/status/
 * config）与自省（字符串化、能力探测）在此；四层防御的契约按实现单元分列于
 * cupolas_runtime_protection_types.h（共享词汇）、_memory.h（内存页）、
 * _check.h（CFI + seccomp）、_integrity.h（完整性）。包含本头即得到全部声明。
 */

#ifndef CUPOLAS_RUNTIME_PROTECTION_H
#define CUPOLAS_RUNTIME_PROTECTION_H

#include "cupolas_runtime_protection_types.h"
#include "cupolas_runtime_protection_memory.h"
#include "cupolas_runtime_protection_check.h"
#include "cupolas_runtime_protection_integrity.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Initialize runtime protection module
 * @param[in] config Configuration (NULL for defaults)
 * @return 0 on success, negative on failure
 * @note Thread-safe: Safe to call from multiple threads (initialization only)
 * @reentrant No
 * @ownership config: caller retains ownership
 */
int cupolas_runtime_protect_init(const cupolas_runtime_protect_config_t *config);

/**
 * @brief Shutdown runtime protection module
 * @note Thread-safe: Safe to call from multiple threads (but not concurrently with other
 * operations)
 * @reentrant No
 */
void cupolas_runtime_protect_cleanup(void);

/**
 * @brief Enable runtime protection
 * @param[in] config Protection configuration
 * @return 0 on success, negative on failure
 * @note Thread-safe: Safe to call from multiple threads (but not concurrently with other
 * operations)
 * @reentrant No
 * @ownership config: caller retains ownership
 */
int cupolas_runtime_protect_enable(const cupolas_runtime_protect_config_t *config);

/**
 * @brief Disable runtime protection
 * @return 0 on success, negative on failure
 * @note Thread-safe: Safe to call from multiple threads (but not concurrently with other
 * operations)
 * @reentrant No
 */
int cupolas_runtime_protect_disable(void);

/**
 * @brief Get protection status
 * @return Protection status
 * @note Thread-safe: Safe to call from multiple threads concurrently
 * @reentrant Yes
 */
cupolas_protection_status_t cupolas_runtime_protect_get_status(void);

/**
 * @brief Get current configuration
 * @param[out] config Configuration output
 * @return 0 on success, negative on failure
 * @note Thread-safe: Safe to call from multiple threads concurrently
 * @reentrant Yes
 * @ownership config: caller provides buffer, function writes to it
 */
int cupolas_runtime_protect_get_config(cupolas_runtime_protect_config_t *config);

/**
 * @brief Get protection level string
 * @param[in] level Protection level
 * @return Level name string (static, do not free)
 * @note Thread-safe: Safe to call from multiple threads concurrently
 * @reentrant Yes
 */
const char *cupolas_protection_level_string(cupolas_protection_level_t level);

/**
 * @brief Get protection status string
 * @param[in] status Protection status
 * @return Status string (static, do not free)
 * @note Thread-safe: Safe to call from multiple threads concurrently
 * @reentrant Yes
 */
const char *cupolas_protection_status_string(cupolas_protection_status_t status);

/**
 * @brief Get violation type string
 * @param[in] type Violation type
 * @return Type name string (static, do not free)
 * @note Thread-safe: Safe to call from multiple threads concurrently
 * @reentrant Yes
 */
const char *cupolas_violation_type_string(cupolas_violation_type_t type);

/**
 * @brief Check if protection feature is supported
 * @param[in] feature Feature name (aslr, dep, cfi, seccomp, etc.)
 * @return true if supported, false otherwise
 * @note Thread-safe: Safe to call from multiple threads concurrently
 * @reentrant Yes
 * @ownership feature: caller retains ownership
 */
bool cupolas_protection_is_supported(const char *feature);

/**
 * @brief Get system protection capabilities
 * @param[out] capabilities Capabilities list output
 * @param[out] count Number of capabilities
 * @return 0 on success, negative on failure
 * @note Thread-safe: Safe to call from multiple threads concurrently
 * @reentrant Yes
 * @ownership capabilities: caller provides buffer, function writes to it
 * @ownership count: caller provides buffer, function writes to it
 */
int cupolas_protection_get_capabilities(char ***capabilities, size_t *count);

#ifdef __cplusplus
}
#endif

#endif /* CUPOLAS_RUNTIME_PROTECTION_H */
