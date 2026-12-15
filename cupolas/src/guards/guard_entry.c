// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file guard_entry.c
 * @brief SafetyGuard 单守卫实例域：生命周期、配置、检查、启停与统计。
 *
 * 守卫实例不持管理器锁，由调用方/管理器保证生命周期；guard_check 以
 * 守卫自身状态门控并累计检测时间。管理器聚合见 guard_core.c 与
 * guard_check.c，共享类型见 guard_core_int.h。
 */

#include "platform.h"
#include "guard_core.h"
#include "guard_core_int.h"

#include "security/cupolas_error.h"
#include "logging.h"
#include "atomic_compat.h"
#include "airy_memory.h"
#include "utils/cupolas_utils.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

guard_t *guard_create(const char *name, const char *description, guard_type_t type,
                      const guard_ops_t *ops)
{
    if (!name || !ops)
        return NULL;

    guard_t *guard = (guard_t *)AIRY_CALLOC(1, sizeof(guard_t));
    if (!guard)
        return NULL;

    AIRY_STRNCPY_TERM(guard->name, name, GUARD_NAME_MAX_LEN);
    if (description) {
        AIRY_STRNCPY_TERM(guard->description, description, GUARD_DESC_MAX_LEN);
    }

    guard->type = type;
    guard->state = GUARD_STATE_DISABLED;
    guard->priority = GUARD_PRIORITY_NORMAL;

    guard->ops = (guard_ops_t *)AIRY_MALLOC(sizeof(guard_ops_t));
    if (!guard->ops) {
        AIRY_FREE(guard);
        return NULL;
    }
    __builtin_memcpy(guard->ops, ops, sizeof(guard_ops_t));

    __builtin_memset(&guard->stats, 0, sizeof(guard->stats));

    guard->created_time = airy_time_ns();

    return guard;
}

void guard_destroy(guard_t *guard)
{
    if (!guard)
        return;

    if (guard->ops && guard->ops->cleanup) {
        guard->ops->cleanup(guard->priv_data);
    }

    if (guard->ops)
        AIRY_FREE(guard->ops);

    if (guard->priv_data)
        AIRY_FREE(guard->priv_data);

    if (guard->config.custom_config)
        AIRY_FREE(guard->config.custom_config);

    AIRY_FREE(guard);
}

int guard_init(guard_t *guard, const guard_config_t *config)
{
    if (!guard || !config || !guard->ops)
        return cupolas_ERROR_INVALID_ARG;

    guard->config = *config;

    if (config->custom_config && config->custom_config_size > 0) {
        if (config->custom_config_size > GUARD_MAX_CUSTOM_CONFIG_SIZE) {
            airy_err_push_ex(cupolas_ERROR_OVERFLOW, __FILE__, __LINE__, __func__,
                             "guard_init: custom_config_size %zu exceeds max %zu",
                             config->custom_config_size, (size_t)GUARD_MAX_CUSTOM_CONFIG_SIZE);
            return cupolas_ERROR_INVALID_ARG;
        }
        guard->config.custom_config = AIRY_MALLOC(config->custom_config_size);
        if (!guard->config.custom_config)
            return cupolas_ERROR_NO_MEMORY;
        __builtin_memcpy(guard->config.custom_config, config->custom_config,
                         config->custom_config_size);
    }

    if (guard->ops->init) {
        int result = guard->ops->init(guard->priv_data, config);
        if (result != CUPOLAS_OK) {
            AIRY_FREE(guard->config.custom_config);
            guard->config.custom_config = NULL;
            return result;
        }
    }

    guard->state = GUARD_STATE_ENABLED;

    return CUPOLAS_OK;
}

int guard_check(guard_t *guard, const guard_context_t *context, guard_result_t *result)
{
    if (!guard || !context || !result || !guard->ops)
        return cupolas_ERROR_INVALID_ARG;

    if (guard->state != GUARD_STATE_ENABLED && guard->state != GUARD_STATE_ACTIVE) {
        return cupolas_ERROR_BUSY;
    }

    guard->last_used_time = airy_time_ns();

    if (!guard->ops->check)
        return cupolas_ERROR_NOT_SUPPORTED;

    uint64_t start_time = airy_time_ns();
    int check_result = guard->ops->check(guard->priv_data, context, result);
    uint64_t end_time = airy_time_ns();

    guard->stats.total_checks++;
    guard->stats.total_detection_time += (end_time - start_time);

    if (check_result == CUPOLAS_OK) {
        result->detection_time = end_time - start_time;

        if (result->risk_level == RISK_LEVEL_SAFE) {
            guard->stats.safe_checks++;
        } else {
            guard->stats.risky_checks++;
        }
    }

    return check_result;
}

int guard_enable(guard_t *guard)
{
    if (!guard)
        return cupolas_ERROR_INVALID_ARG;

    guard->state = GUARD_STATE_ENABLED;
    return CUPOLAS_OK;
}

int guard_disable(guard_t *guard)
{
    if (!guard)
        return cupolas_ERROR_INVALID_ARG;

    guard->state = GUARD_STATE_DISABLED;
    return CUPOLAS_OK;
}

int guard_update_rules(guard_t *guard, const guard_rule_t *rules, size_t count)
{
    if (!guard || !rules || count == 0)
        return cupolas_ERROR_INVALID_ARG;

    if (!guard->ops || !guard->ops->update_rules) {
        return cupolas_ERROR_NOT_SUPPORTED;
    }

    return guard->ops->update_rules(guard->priv_data, rules, count);
}

int guard_get_stats(guard_t *guard, guard_stats_t *stats)
{
    if (!guard || !stats)
        return cupolas_ERROR_INVALID_ARG;

    *stats = guard->stats;
    return CUPOLAS_OK;
}

int guard_reset_stats(guard_t *guard)
{
    if (!guard)
        return cupolas_ERROR_INVALID_ARG;

    __builtin_memset(&guard->stats, 0, sizeof(guard->stats));
    return CUPOLAS_OK;
}
