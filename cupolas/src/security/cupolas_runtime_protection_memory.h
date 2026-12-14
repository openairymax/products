/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/*
 *
 * cupolas_runtime_protection_memory.h - Runtime Protection: memory layer API
 */

#ifndef CUPOLAS_RUNTIME_PROTECTION_MEMORY_H
#define CUPOLAS_RUNTIME_PROTECTION_MEMORY_H

#include "cupolas_runtime_protection_types.h"

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Enable memory protection
 * @param[in] config Memory protection configuration
 * @return 0 on success, negative on failure
 * @note Thread-safe: Safe to call from multiple threads (but not concurrently with other
 * operations)
 * @reentrant No
 * @ownership config: caller retains ownership
 */
int cupolas_memory_protect_enable(const cupolas_memory_protect_config_t *config);

/**
 * @brief Lock memory pages
 * @param[in] addr Memory address
 * @param[in] len Length
 * @return 0 on success, negative on failure
 * @note Thread-safe: Safe to call from multiple threads
 * @reentrant No
 */
int cupolas_memory_lock(void *addr, size_t len);

/**
 * @brief Unlock memory pages
 * @param[in] addr Memory address
 * @param[in] len Length
 * @return 0 on success, negative on failure
 * @note Thread-safe: Safe to call from multiple threads
 * @reentrant No
 */
int cupolas_memory_unlock(void *addr, size_t len);

/**
 * @brief Protect memory pages
 * @param[in] addr Memory address
 * @param[in] len Length
 * @param[in] prot Protection flags (PROT_READ | PROT_WRITE | PROT_EXEC)
 * @return 0 on success, negative on failure
 * @note Thread-safe: Safe to call from multiple threads
 * @reentrant No
 */
int cupolas_memory_protect(void *addr, size_t len, int prot);

/**
 * @brief Allocate protected memory
 * @param[in] size Size
 * @param[in] prot Protection flags
 * @return Memory pointer, NULL on failure
 * @note Thread-safe: Safe to call from multiple threads
 * @reentrant No
 */
void *cupolas_memory_alloc_protected(size_t size, int prot);

/**
 * @brief Free protected memory
 * @param[in] ptr Memory pointer returned by cupolas_memory_alloc_protected
 * @param[in] size Exact size passed to cupolas_memory_alloc_protected
 * @note Thread-safe: Safe to call from multiple threads
 * @reentrant No
 */
void cupolas_memory_free_protected(void *ptr, size_t size);

#ifdef __cplusplus
}
#endif

#endif /* CUPOLAS_RUNTIME_PROTECTION_MEMORY_H */
