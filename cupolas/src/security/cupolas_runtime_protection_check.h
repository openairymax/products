/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/*
 *
 * cupolas_runtime_protection_check.h - Runtime Protection: CFI + seccomp layer API
 */

#ifndef CUPOLAS_RUNTIME_PROTECTION_CHECK_H
#define CUPOLAS_RUNTIME_PROTECTION_CHECK_H

#include "cupolas_runtime_protection_types.h"

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Enable control flow integrity
 * @param[in] config CFI configuration
 * @return 0 on success, negative on failure
 * @note Thread-safe: Safe to call from multiple threads (but not concurrently with other
 * operations)
 * @reentrant No
 * @ownership config: caller retains ownership
 */
int cupolas_cfi_enable(const cupolas_cfi_config_t *config);

/**
 * @brief Register valid branch target
 * @param[in] source Source address
 * @param[in] target Target address
 * @return 0 on success, negative on failure
 * @note Thread-safe: Safe to call from multiple threads
 * @reentrant No
 */
int cupolas_cfi_register_target(void *source, void *target);

/**
 * @brief Verify control flow transfer
 * @param[in] source Source address
 * @param[in] target Target address
 * @return 1 if valid, 0 if invalid
 * @note Thread-safe: Safe to call from multiple threads concurrently
 * @reentrant Yes
 */
int cupolas_cfi_verify_transfer(void *source, void *target);

/**
 * @brief Get CFI statistics
 * @param[out] checks Number of checks
 * @param[out] violations Number of violations
 * @return 0 on success, negative on failure
 * @note Thread-safe: Safe to call from multiple threads concurrently
 * @reentrant Yes
 * @ownership checks and violations: caller provides buffers, function writes to them
 */
int cupolas_cfi_get_stats(uint64_t *checks, uint64_t *violations);

/**
 * @brief Enable syscall filtering
 * @param[in] config Seccomp configuration
 * @return 0 on success, negative on failure
 * @note Thread-safe: Safe to call from multiple threads (but not concurrently with other
 * operations)
 * @reentrant No
 * @ownership config: caller retains ownership
 */
int cupolas_seccomp_enable(const cupolas_seccomp_config_t *config);

/**
 * @brief Allow a syscall
 * @param[in] syscall_name Syscall name
 * @return 0 on success, negative on failure
 * @note Thread-safe: Safe to call from multiple threads (but not concurrently with other
 * operations)
 * @reentrant No
 * @ownership syscall_name: caller retains ownership
 */
int cupolas_seccomp_allow(const char *syscall_name);

/**
 * @brief Deny a syscall
 * @param[in] syscall_name Syscall name
 * @return 0 on success, negative on failure
 * @note Thread-safe: Safe to call from multiple threads (but not concurrently with other
 * operations)
 * @reentrant No
 * @ownership syscall_name: caller retains ownership
 */
int cupolas_seccomp_deny(const char *syscall_name);

/**
 * @brief Add syscall rule with argument filtering
 * @param[in] syscall_name Syscall name
 * @param[in] arg_index Argument index
 * @param[in] op Operator (==, !=, <, >, &)
 * @param[in] value Value
 * @param[in] action Action
 * @return 0 on success, negative on failure
 * @note Thread-safe: Safe to call from multiple threads (but not concurrently with other
 * operations)
 * @reentrant No
 * @ownership syscall_name and op: caller retains ownership
 */
int cupolas_seccomp_add_rule(const char *syscall_name, uint32_t arg_index, const char *op,
                             uint64_t value, int action);

/**
 * @brief Check if syscall is allowed
 * @param[in] syscall_name Syscall name
 * @return 1 if allowed, 0 if denied
 * @note Thread-safe: Safe to call from multiple threads concurrently
 * @reentrant Yes
 * @ownership syscall_name: caller retains ownership
 */
int cupolas_seccomp_check(const char *syscall_name);

/**
 * @brief Verify the in-process seccomp policy table after the BPF filter
 *        has been installed
 * @return 0 if every rule's action matches the decision table, -1 otherwise
 * @note Called by cupolas_runtime_protect_enable() right after installation;
 *       deliberately does not update statistics or record violations.
 */
int cupolas_seccomp_verify_policy(void);

/**
 * @brief Get seccomp statistics
 * @param[out] allowed Number of allowed syscalls
 * @param[out] denied Number of denied syscalls
 * @return 0 on success, negative on failure
 * @note Thread-safe: Safe to call from multiple threads concurrently
 * @reentrant Yes
 * @ownership allowed and denied: caller provides buffers, function writes to them
 */
int cupolas_seccomp_get_stats(uint64_t *allowed, uint64_t *denied);

#ifdef __cplusplus
}
#endif

#endif /* CUPOLAS_RUNTIME_PROTECTION_CHECK_H */
