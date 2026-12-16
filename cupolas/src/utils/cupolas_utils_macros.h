/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file cupolas_utils_macros.h
 * @brief Cupolas 通用辅助宏：日志、编译器提示、对齐、位操作、静态断言与弃用标记。
 *
 * 2026-12-16 G24 域拆分自 cupolas_utils.h：日志宏、编译器提示、对齐/位操作、
 * 静态断言与弃用标记迁入本头；主头保留内存/错误/字符串宏与运行时函数声明，
 * 并通过包含本头保持单头引入兼容。
 */

#ifndef CUPOLAS_UTILS_MACROS_H
#define CUPOLAS_UTILS_MACROS_H

#include <stdio.h>

/* ============================================================================
 * Logging Macros - Conditional Debug Output
 * ============================================================================
 *
 * Level-based logging with compile-time toggle.
 * Define CUPOLAS_ENABLE_LOGGING to activate.
 *
 * In release builds (NDEBUG defined), all logging is disabled
 * automatically to avoid performance overhead.
 */

#ifdef CUPOLAS_ENABLE_LOGGING

/**
 * @brief Log informational message
 * @param fmt printf-style format string
 * @param ... Format arguments
 */
#define CUPOLAS_LOG(fmt, ...)                                                       \
    do {                                                                            \
        char _cup_buf[512];                                                         \
        snprintf(_cup_buf, sizeof(_cup_buf), "[CUPOLAS] " fmt "\n", ##__VA_ARGS__); \
        fputs(_cup_buf, stderr);                                                    \
    } while (0)

/**
 * @brief Log informational message (alias of CUPOLAS_LOG)
 * @param fmt printf-style format string
 * @param ... Format arguments
 */
#define CUPOLAS_LOG_INFO(fmt, ...)                                                       \
    do {                                                                                 \
        char _cup_buf[512];                                                              \
        snprintf(_cup_buf, sizeof(_cup_buf), "[CUPOLAS INFO] " fmt "\n", ##__VA_ARGS__); \
        fputs(_cup_buf, stderr);                                                         \
    } while (0)

/**
 * @brief Log warning message
 * @param fmt printf-style format string
 * @param ... Format arguments
 */
#define CUPOLAS_LOG_WARN(fmt, ...)                                                       \
    do {                                                                                 \
        char _cup_buf[512];                                                              \
        snprintf(_cup_buf, sizeof(_cup_buf), "[CUPOLAS WARN] " fmt "\n", ##__VA_ARGS__); \
        fputs(_cup_buf, stderr);                                                         \
    } while (0)

/**
 * @brief Log error message
 * @param fmt printf-style format string
 * @param ... Format arguments
 */
#define CUPOLAS_LOG_ERROR(fmt, ...)                                                       \
    do {                                                                                  \
        char _cup_buf[512];                                                               \
        snprintf(_cup_buf, sizeof(_cup_buf), "[CUPOLAS ERROR] " fmt "\n", ##__VA_ARGS__); \
        fputs(_cup_buf, stderr);                                                          \
    } while (0)

/**
 * @brief Log debug message (stripped in release builds)
 * @param fmt printf-style format string
 * @param ... Format arguments
 * @note Only emitted when debugging is enabled
 */
#define CUPOLAS_LOG_DEBUG(fmt, ...)                                                       \
    do {                                                                                  \
        char _cup_buf[512];                                                               \
        snprintf(_cup_buf, sizeof(_cup_buf), "[CUPOLAS DEBUG] " fmt "\n", ##__VA_ARGS__); \
        fputs(_cup_buf, stderr);                                                          \
    } while (0)

#else

/** @brief Disabled logging noop (compiles to nothing) */
#define CUPOLAS_LOG(fmt, ...) ((void)0)

/** @brief Disabled info logging noop */
#define CUPOLAS_LOG_INFO(fmt, ...) ((void)0)

/** @brief Disabled warn logging noop */
#define CUPOLAS_LOG_WARN(fmt, ...) ((void)0)

/** @brief Error logging always enabled even in release builds */
#define CUPOLAS_LOG_ERROR(fmt, ...)                                                       \
    do {                                                                                  \
        char _cup_buf[512];                                                               \
        snprintf(_cup_buf, sizeof(_cup_buf), "[CUPOLAS ERROR] " fmt "\n", ##__VA_ARGS__); \
        fputs(_cup_buf, stderr);                                                          \
    } while (0)

/** @brief Disabled debug logging noop */
#define CUPOLAS_LOG_DEBUG(fmt, ...) ((void)0)

#endif /* CUPOLAS_ENABLE_LOGGING */
/* ============================================================================
 * Compiler Hints - Performance Optimization Annotations
 * ============================================================================
 *
 * Branch prediction hints and inline control for hot-path optimization.
 * Use LIKELY/UNLIKELY in performance-critical code paths.
 */

#if defined(__GNUC__) || defined(__clang__)
/** @brief Force inline expansion (GCC/Clang) */
#define CUPOLAS_INLINE __inline__ __attribute__((always_inline))

/** @brief Prevent inlining (for debugging/profiling) */
#define CUPOLAS_NOINLINE __attribute__((noinline))

/** @brief Hint that condition is usually true */
#define CUPOLAS_LIKELY(x) __builtin_expect(!!(x), 1)

/** @brief Hint that condition is usually false (error path) */
#define CUPOLAS_UNLIKELY(x) __builtin_expect(!!(x), 0)

#elif defined(_MSC_VER)
/** @brief Force inline expansion (MSVC) */
#define CUPOLAS_INLINE __forceinline

/** @brief Prevent inlining (MSVC) */
#define CUPOLAS_NOINLINE __declspec(noinline)

/** @brief No-op branch hint (MSVC ignores this) */
#define CUPOLAS_LIKELY(x) (x)

/** @brief No-op branch hint (MSVC ignores this) */
#define CUPOLAS_UNLIKELY(x) (x)

#else
/** @brief Fallback inline keyword */
#define CUPOLAS_INLINE inline

/** @brief Fallback noinline (empty) */
#define CUPOLAS_NOINLINE

/** @brief Fallback branch hints (identity) */
#define CUPOLAS_LIKELY(x) (x)
#define CUPOLAS_UNLIKELY(x) (x)

#endif /* Compiler detection */
/* ============================================================================
 * Alignment and Padding Utilities
 * ============================================================================
 *
 * Memory alignment helpers for cache-line alignment and structure padding.
 */

/**
 * @brief Round up to nearest alignment boundary
 * @param value Input value
 * @param align Alignment (must be power of 2)
 * @return Aligned value >= input
 */
#define CUPOLAS_ALIGN_UP(x, align) (((x) + (align) - 1) & ~((align) - 1))

/**
 * @brief Round down to nearest alignment boundary
 * @param value Input value
 * @param align Alignment (must be power of 2)
 * @return Aligned value <= input
 */
#define CUPOLAS_ALIGN_DOWN(x, align) ((x) & ~((align) - 1))

/**
 * @brief Check if value is aligned to boundary
 * @param value Input value
 * @param align Alignment (must be power of 2)
 * @return Non-zero if aligned, 0 if not
 */
#define CUPOLAS_IS_ALIGNED(x, align) (!((x) & ((align) - 1)))

/* ============================================================================
 * Bit Manipulation Utilities
 * ============================================================================
 *
 * Portable bit operations for flag management and bitfield access.
 */

/** @brief Create bitmask with bit n set (0-indexed) */
#define CUPOLAS_BIT(n) (1U << (n))

/** @brief Set bit n in value x */
#define CUPOLAS_BIT_SET(x, n) ((x) |= CUPOLAS_BIT(n))

/** @brief Clear bit n in value x */
#define CUPOLAS_BIT_CLEAR(x, n) ((x) &= ~CUPOLAS_BIT(n))

/** @brief Test if bit n is set (returns 0 or 1) */
#define CUPOLAS_BIT_TEST(x, n) (!!((x) & CUPOLAS_BIT(n)))

/** @brief Toggle bit n in value x */
#define CUPOLAS_BIT_FLIP(x, n) ((x) ^= CUPOLAS_BIT(n))

/* ============================================================================
 * Compile-Time Assertions
 * ============================================================================
 *
 * Static assertions that fail at compile time with descriptive messages.
 * Use for invariant checking and API contracts.
 */

/**
 * @brief Compile-time assertion with custom message
 * @param cond Condition that must be true
 * @param msg Error message shown on failure
 * @compile_error If cond is false: "negative size for array 'static_assert_LINE'"
 *
 * @code
 * CUPOLAS_STATIC_ASSERT(sizeof(int) == 4, "int must be 32-bit");
 * @endcode
 */
#define CUPOLAS_STATIC_ASSERT(cond, msg) \
    typedef char CUPOLAS_CONCAT(static_assert_, __LINE__)[(cond) ? 1 : -1]

/* ============================================================================
 * Deprecation Markers
 * ============================================================================
 *
 * Mark deprecated APIs with compiler warnings to guide migration.
 */

#if defined(__GNUC__) || defined(__clang__)
/**
 * @brief Mark function/macro as deprecated (GCC/Clang)
 * @param msg Deprecation warning message
 * @compile_warning "msg is deprecated"
 */
#define CUPOLAS_DEPRECATED(msg) __attribute__((deprecated(msg)))

#elif defined(_MSC_VER)
/**
 * @brief Mark as deprecated (MSVC)
 * @param msg Deprecation message
 */
#define CUPOLAS_DEPRECATED(msg) __declspec(deprecated(msg))

#else
/** @brief Fallback deprecation marker (no warning) */
#define CUPOLAS_DEPRECATED(msg)

#endif /* Compiler detection */

#endif /* CUPOLAS_UTILS_MACROS_H */
