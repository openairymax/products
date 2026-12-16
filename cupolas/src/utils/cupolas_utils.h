/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/*
 *
 * cupolas_utils.h - Common Utility Macros and Functions
 *
 * @brief Unified abstraction layer for Cupolas security module
 * @author SPHARX Ltd. - Airymax Team
 *
 * This header provides platform-independent macros and utility functions
 * that eliminate code duplication across all Cupolas submodules.
 *
 * @section design Design Principles
 * - **Zero-cost abstraction**: Macros expand to direct API calls
 * - **Cross-platform**: Windows (CRITICAL_SECTION) / POSIX (pthread)
 * - **Type safety**: Compile-time type checking via C macros
 * - **Memory safety**: Automatic NULL handling and zero-initialization
 *
 * @section usage Usage Example
 * @code
 * #include "cupolas_utils.h"
 *
 * int my_function(my_config_t* config) {
 *     CUPOLAS_CHECK_NULL(config);
 *
 *     airy_mtx_t lock;
 *     airy_mtx_init(&lock);
 *
 *     my_data_t* data = CUPOLAS_ALLOC_STRUCT(my_data_t);
 *     if (!data) return AIRY_ERR_OUT_OF_MEMORY;
 *
 *     airy_mtx_lock(&lock);
 *     // Critical section...
 *     airy_mtx_unlock(&lock);
 *
 *     CUPOLAS_FREE(data);
 *     airy_mtx_destroy(&lock);
 *     return 0;
 * }
 * @endcode
 *
 * @see cupolas_utils.c for implementation details
 * @see ../security/README.md for security module usage
 */

#ifndef CUPOLAS_UTILS_H
#define CUPOLAS_UTILS_H

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <error.h>
#include <airy_memory.h>

#include "cupolas_utils_macros.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Thread synchronization comes from the commons platform domain:
 * the airy_mtx_* family declared in <platform_sync.h>. Cupolas keeps
 * no platform wrapper of its own.
 *
 * @warning airy_mtx_* is not recursive: locking twice on the same
 * thread will deadlock
 */

#include <platform_sync.h>

/* ============================================================================
 * Memory Management Macros - Unified Allocation and Deallocation
 * ============================================================================
 *
 * Safe memory management wrappers that provide:
 * - Automatic zero-initialization (calloc-based)
 * - NULL-safe deallocation with pointer clearing
 * - Type-safe allocation with sizeof() automation
 *
 * @warning Always use these macros instead of raw malloc/calloc/free
 * @ownership All allocated memory must be freed with corresponding FREE macro
 */

/**
 * @brief Allocate zero-initialized array of given type
 * @param type Data type to allocate
 * @param count Number of elements
 * @return Pointer to zero-initialized memory, or NULL on failure
 * @note Uses calloc internally for security (zero-init prevents info leaks)
 *
 * @code
 * int* numbers = CUPOLAS_ALLOC(int, 100); // 100 ints, all zeroed
 * @endcode
 */
#define CUPOLAS_ALLOC(type, count) ((type *)AIRY_CALLOC(count, sizeof(type)))

/**
 * @brief Allocate single zero-initialized structure
 * @param type Structure type name
 * @return Pointer to zero-initialized struct, or NULL on failure
 *
 * @code
 * my_config_t* cfg = CUPOLAS_ALLOC_STRUCT(my_config_t);
 * @endcode
 */
#define CUPOLAS_ALLOC_STRUCT(type) ((type *)AIRY_CALLOC(1, sizeof(type)))

/**
 * @brief Allocate uninitialized array (faster than CUPOLAS_ALLOC)
 * @param type Data type
 * @param count Number of elements
 * @return Pointer to uninitialized memory, or NULL on failure
 * @warning Memory contents are undefined; initialize before use
 *
 * @code
 * char* buffer = CUPOLAS_ALLOC_ARRAY(char, 4096);
 * AIRY_MEMSET(buffer, 0, 4096); // Manual init if needed
 * @endcode
 */
#define CUPOLAS_ALLOC_ARRAY(type, count) ((type *)AIRY_MALLOC((count) * sizeof(type)))

/**
 * @brief Reallocate memory block with type safety
 * @param ptr Existing pointer (can be NULL)
 * @param type Data type
 * @param count New element count
 * @return Pointer to reallocated memory, or NULL on failure
 * @note Original pointer is invalid after call; use returned value
 *
 * @code
 * arr = CUPOLAS_REALLOC(arr, int, 200); // Expand to 200 ints
 * @endcode
 */
#define CUPOLAS_REALLOC(ptr, type, count) ((type *)AIRY_REALLOC(ptr, (count) * sizeof(type)))

/**
 * @brief Free memory and set pointer to NULL (dangling pointer prevention)
 * @param ptr Pointer variable to free
 * @post ptr is set to NULL to prevent use-after-free
 *
 * @code
 * char* data = malloc(1024);
 * CUPOLAS_FREE(data); // data == NULL now
 * // Using data here would be obvious bug (NULL dereference)
 * @endcode
 */
#define CUPOLAS_FREE(ptr) \
    do {                  \
        AIRY_FREE(ptr);   \
        ptr = NULL;       \
    } while (0)

/**
 * @brief Free memory with explicit NULL check
 * @param ptr Pointer variable (may already be NULL)
 * @post ptr is set to NULL
 * @sa CUPOLAS_FREE
 */
#define CUPOLAS_FREE_ARRAY(ptr) \
    do {                        \
        if (ptr) {              \
            AIRY_FREE(ptr);     \
            ptr = NULL;         \
        }                       \
    } while (0)

/* ============================================================================
 * Error Handling Macros - Unified Error Checking and Early Return
 * ============================================================================
 *
 * Reduce boilerplate code for common error checking patterns.
 * All macros perform early return on failure condition.
 *
 * @note Return value conventions:
 *   - Default: returns AIRY_EINVAL on error
 *   - _RET variants: allow custom return value
 */

/**
 * @brief Check for NULL pointer, return AIRY_EINVAL if true
 * @param ptr Pointer to check
 * @return AIRY_EINVAL if ptr is NULL, otherwise continues execution
 *
 * @code
 * int process(config_t* cfg) {
 *     CUPOLAS_CHECK_NULL(cfg);
 *     // cfg is guaranteed non-NULL here
 * }
 * @endcode
 */
#define CUPOLAS_CHECK_NULL(ptr) \
    do {                        \
        if ((ptr) == NULL)      \
            return AIRY_EINVAL; \
    } while (0)

/**
 * @brief Check for NULL pointer with custom return value
 * @param ptr Pointer to check
 * @param ret Value to return if NULL
 * @return ret if ptr is NULL
 */
#define CUPOLAS_CHECK_NULL_RET(ptr, ret) \
    do {                                 \
        if ((ptr) == NULL)               \
            return (ret);                \
    } while (0)

/**
 * @brief Check expression result, return AIRY_EINVAL if nonzero (error)
 * @param expr Expression to evaluate (should return 0 on success)
 * @return AIRY_EINVAL if expr != 0
 *
 * @code
 * CUPOLAS_CHECK_RESULT(initialize());
 * @endcode
 */
#define CUPOLAS_CHECK_RESULT(expr) \
    do {                           \
        if ((expr) != 0)           \
            return AIRY_EINVAL;    \
    } while (0)

/**
 * @brief Check result with custom error return value
 * @param expr Expression to evaluate
 * @param ret Value to return on error
 */
#define CUPOLAS_CHECK_RESULT_RET(expr, ret) \
    do {                                    \
        if ((expr) != 0)                    \
            return (ret);                   \
    } while (0)

/**
 * @brief Check condition is true, return AIRY_EINVAL if false
 * @param cond Boolean condition to test
 * @return AIRY_EINVAL if condition is false
 */
#define CUPOLAS_CHECK_TRUE(cond) \
    do {                         \
        if (!(cond))             \
            return AIRY_EINVAL;  \
    } while (0)

/**
 * @brief Check condition with custom return value
 * @param cond Boolean condition
 * @ret Value to return if false
 */
#define CUPOLAS_CHECK_TRUE_RET(cond, ret) \
    do {                                  \
        if (!(cond))                      \
            return (ret);                 \
    } while (0)

/* ============================================================================
 * String and Utility Macros
 * ============================================================================
 *
 * General-purpose preprocessor utilities for string manipulation,
 * array operations, and math functions.
 */

/** @brief Convert token to string literal */
#define CUPOLAS_STRINGIFY(x) #x

/** @brief Two-level stringify for macro expansion */
#define CUPOLAS_TOSTRING(x) CUPOLAS_STRINGIFY(x)

/** @brief Concatenate two tokens */
#define CUPOLAS_CONCAT(a, b) a##b

/** @brief Concatenate three tokens */
#define CUPOLAS_CONCAT3(a, b, c) a##b##c

/**
 * @brief Calculate number of elements in static array
 * @param arr Array variable (not pointer!)
 * @return Number of elements
 * @warning Undefined behavior if arr is a pointer, not array
 *
 * @code
 * int values[10];
 * size_t n = CUPOLAS_ARRAY_SIZE(values); // n == 10
 * @endcode
 */
#define CUPOLAS_ARRAY_SIZE(arr) (sizeof(arr) / sizeof((arr)[0]))

/** @brief Return minimum of two values */
#define CUPOLAS_MIN(a, b) ((a) < (b) ? (a) : (b))

/** @brief Return maximum of two values */
#define CUPOLAS_MAX(a, b) ((a) > (b) ? (a) : (b))

/** @brief Clamp value to range [lo, hi] */
#define CUPOLAS_CLAMP(x, lo, hi) CUPOLAS_MIN(CUPOLAS_MAX(x, lo), hi)

/** @brief Absolute value */
#define CUPOLAS_ABS(x) ((x) < 0 ? -(x) : (x))

/* ============================================================================
 * Utility Function Declarations
 * ============================================================================
 *
 * Implemented in cupolas_utils.c
 * These provide runtime functionality beyond what macros can offer.
 */

/**
 * @brief Safe string copy with size limit (strlcpy implementation)
 * @param dest Destination buffer
 * @param src Source string
 * @param len Size of destination buffer (including null terminator)
 * @return Total length of src (excluding null), regardless of truncation
 * @note Always null-terminates dest, even if truncated
 * @sa strlcpy BSD function
 */
size_t cupolas_strlcpy(char *dest, const char *src, size_t len);

/**
 * @brief Match a host name against a pattern
 * @param pattern Pattern: "*" (any), "*.suffix" (suffix match), or exact
 * @param host Host name to test
 * @return 1 on match, 0 on mismatch or NULL argument
 * @note Single source of truth for host/domain wildcard matching shared by
 *       the entitlements and network security domains
 *
 * @code
 * cupolas_host_match("*.example.com", "api.example.com"); // 1
 * cupolas_host_match("*.example.com", "evil.com");        // 0
 * @endcode
 */
int cupolas_host_match(const char *pattern, const char *host);

/**
 * @brief Secure memset that won't be optimized away
 * @param ptr Memory to fill
 * @param len Number of bytes to write
 * @note Uses volatile or compiler-specific barriers to prevent dead-store elimination
 * @security Use for erasing sensitive data (passwords, keys)
 */
void cupolas_memset_s(void *ptr, size_t len);

/**
 * @brief Compute djb2 hash of string
 * @param str Null-terminated string to hash
 * @return 32-bit hash value
 * @note Good distribution for hashtable keys; not cryptographically secure
 */
uint32_t cupolas_hash_string(const char *str);

/**
 * @brief Unified logging function with level control
 * @param level Log level ("INFO", "ERROR", "DEBUG", etc.)
 * @param fmt printf-style format string
 * @param ... Variable arguments
 * @note Thread-safe when used with CUPOLAS_ENABLE_LOGGING
 */
void cupolas_log_message(const char *level, const char *fmt, ...);

#ifdef __cplusplus
}
#endif

#endif /* CUPOLAS_UTILS_H */
