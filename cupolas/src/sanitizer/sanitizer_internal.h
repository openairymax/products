// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file sanitizer_internal.h
 * @brief 净化器低层转义规则在核心与转义单元间的内部契约。
 */

#ifndef CUPOLAS_SANITIZER_INTERNAL_H
#define CUPOLAS_SANITIZER_INTERNAL_H

#include "sanitizer.h"

int san_escape_rules(const char *input, char *output, size_t output_size,
                     const sanitize_context_t *ctx);

#endif /* CUPOLAS_SANITIZER_INTERNAL_H */
