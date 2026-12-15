// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file service_int.h
 * @brief service 模块内部共享面：Cupolas 服务私有布局。
 */

#ifndef CUPOLAS_DAEMON_SERVICE_INT_H
#define CUPOLAS_DAEMON_SERVICE_INT_H

#include "cupolas_service.h"
#include "cupolas_entitlements.h"
#include "atomic_compat.h"

#include <stdint.h>

struct dpolicy_engine_s;

struct cupolas_service {
    char *config_path;
    int64_t start_time;
    atomic_int64_t permission_checks;
    atomic_int64_t sanitize_count;
    cupolas_entitlements_t *entitlements;
    char *entitlements_path;
    struct dpolicy_engine_s *dpolicy;
};

#endif /* CUPOLAS_DAEMON_SERVICE_INT_H */
