/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/*
 *
 * cupolas_runtime_protection_integrity.h - Runtime Protection: integrity layer API
 */

#ifndef CUPOLAS_RUNTIME_PROTECTION_INTEGRITY_H
#define CUPOLAS_RUNTIME_PROTECTION_INTEGRITY_H

#include "cupolas_runtime_protection_types.h"

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Enable integrity checking
 * @param[in] config Integrity configuration
 * @return 0 on success, negative on failure
 * @note Thread-safe: Safe to call from multiple threads (but not concurrently with other
 * operations)
 * @reentrant No
 * @ownership config: caller retains ownership
 */
int cupolas_integ_enable(const cupolas_integrity_config_t *config);

/**
 * @brief Perform integrity check
 * @return 0 if intact, negative if compromised
 * @note Thread-safe: Safe to call from multiple threads concurrently
 * @reentrant Yes
 */
int cupolas_integ_check(void);

/**
 * @brief Compute code section hash
 * @param[out] hash_out Hash output (32 bytes)
 * @return 0 on success, negative on failure
 * @note Thread-safe: Safe to call from multiple threads
 * @reentrant Yes
 * @ownership hash_out: caller provides buffer, function writes to it
 */
int cupolas_integ_hash(uint8_t *hash_out);

/**
 * @brief Verify code section integrity
 * @param[in] expected_hash Expected hash
 * @return 0 if intact, negative if compromised
 * @note Thread-safe: Safe to call from multiple threads concurrently
 * @reentrant Yes
 * @ownership expected_hash: caller retains ownership
 */
int cupolas_verify_code(const uint8_t *expected_hash);

/**
 * @brief Verify data section integrity
 * @param[in] expected_hash Expected hash
 * @return 0 if intact, negative if compromised
 * @note Thread-safe: Safe to call from multiple threads concurrently
 * @reentrant Yes
 * @ownership expected_hash: caller retains ownership
 */
int cupolas_verify_data(const uint8_t *expected_hash);

/**
 * @brief Set integrity check callback
 * @param[in] callback Callback function
 * @return 0 on success, negative on failure
 * @note Thread-safe: Safe to call from multiple threads
 * @reentrant No
 */
int cupolas_integ_set_cb(void (*callback)(int result));

#ifdef __cplusplus
}
#endif

#endif /* CUPOLAS_RUNTIME_PROTECTION_INTEGRITY_H */
