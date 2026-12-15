// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file guard_core.c
 * @brief SafetyGuard 管理器核心域：生命周期、注册查询、优先级调度与统计。
 *
 * 求值域（同步/异步检查与上下文深拷贝）在 guard_check.c，单守卫实例
 * 生命周期与检查在 guard_entry.c；三者以 guard_core_int.h 为唯一共享面，
 * 管理器私有布局与异步请求结构逐字段不变。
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

static guard_id_t generate_guard_id(guard_manager_private_t *manager)
{
    airy_mtx_lock(&manager->lock);
    guard_id_t id = ++manager->next_guard_id;
    airy_mtx_unlock(&manager->lock);
    return id;
}

static size_t find_guard_index_by_id(guard_manager_private_t *manager, guard_id_t guard_id)
{
    for (size_t i = 0; i < manager->guard_count; i++) {
        if (manager->guards[i] && manager->guards[i]->id == guard_id) {
            return i;
        }
    }
    return SIZE_MAX;
}

static size_t find_guard_index_by_name(guard_manager_private_t *manager, const char *name)
{
    if (!name)
        return SIZE_MAX;

    for (size_t i = 0; i < manager->guard_count; i++) {
        if (manager->guards[i] && strcmp(manager->guards[i]->name, name) == 0) {
            return i;
        }
    }
    return SIZE_MAX;
}

static int compare_guard_priority(const void *a, const void *b)
{
    const guard_t *guard_a = *(const guard_t **)a;
    const guard_t *guard_b = *(const guard_t **)b;

    if (guard_a->priority > guard_b->priority)
        return AIRY_ERR_UNKNOWN;
    if (guard_a->priority < guard_b->priority)
        return 1;
    return 0;
}

static void sort_guards_by_priority(guard_manager_private_t *manager)
{
    if (manager->guard_count < 2)
        return;

    qsort(manager->guards, manager->guard_count, sizeof(guard_t *), compare_guard_priority);
}

guard_manager_t *guard_manager_create(const guard_manager_config_t *config)
{
    if (!config)
        return NULL;

    guard_manager_private_t *manager =
        (guard_manager_private_t *)AIRY_CALLOC(1, sizeof(guard_manager_private_t));
    if (!manager)
        return NULL;

    manager->config = *config;

    if (manager->config.max_guards == 0) {
        manager->config.max_guards = 32;
    }
    if (manager->config.default_timeout_ms == 0) {
        manager->config.default_timeout_ms = 5000;
    }

    manager->guard_capacity = manager->config.max_guards;
    manager->guards = (guard_t **)AIRY_CALLOC(manager->guard_capacity, sizeof(guard_t *));
    if (!manager->guards) {
        AIRY_FREE(manager);
        return NULL;
    }

    if (airy_mtx_init(&manager->lock) != CUPOLAS_OK) {
        AIRY_FREE(manager->guards);
        AIRY_FREE(manager);
        return NULL;
    }

    if (airy_cond_init(&manager->cond) != CUPOLAS_OK) {
        airy_mtx_destroy(&manager->lock);
        AIRY_FREE(manager->guards);
        AIRY_FREE(manager);
        return NULL;
    }

    __builtin_memset(&manager->stats, 0, sizeof(manager->stats));

    manager->next_guard_id = 1000;
    manager->initialized = true;

    return (guard_manager_t *)manager;
}

void guard_manager_destroy(guard_manager_t *manager)
{
    if (!manager)
        return;

    guard_manager_private_t *priv = (guard_manager_private_t *)manager;

    if (priv->async_running) {
        airy_mtx_lock(&priv->lock);
        priv->async_running = false;
        airy_cond_signal(&priv->cond);
        airy_mtx_unlock(&priv->lock);
        airy_platform_thread_join(priv->async_thread, NULL);
    }

    for (size_t i = 0; i < priv->guard_count; i++) {
        if (priv->guards[i]) {
            guard_destroy(priv->guards[i]);
        }
    }

    airy_mtx_destroy(&priv->lock);
    airy_cond_destroy(&priv->cond);

    AIRY_FREE(priv->guards);
    AIRY_FREE(priv);
}

int guard_manager_register_guard(guard_manager_t *manager, guard_t *guard)
{
    if (!manager || !guard)
        return cupolas_ERROR_INVALID_ARG;

    guard_manager_private_t *priv = (guard_manager_private_t *)manager;

    airy_mtx_lock(&priv->lock);

    if (priv->guard_count >= priv->guard_capacity) {
        airy_mtx_unlock(&priv->lock);
        return cupolas_ERROR_NO_MEMORY;
    }

    if (find_guard_index_by_name(priv, guard->name) != SIZE_MAX) {
        airy_mtx_unlock(&priv->lock);
        return cupolas_ERROR_BUSY;
    }

    guard->id = generate_guard_id(priv);

    priv->guards[priv->guard_count++] = guard;

    if (priv->config.enable_priority_scheduling) {
        sort_guards_by_priority(priv);
    }

    airy_mtx_unlock(&priv->lock);

    return CUPOLAS_OK;
}

int guard_manager_unregister_guard(guard_manager_t *manager, guard_id_t guard_id)
{
    if (!manager || guard_id == 0)
        return cupolas_ERROR_INVALID_ARG;

    guard_manager_private_t *priv = (guard_manager_private_t *)manager;

    airy_mtx_lock(&priv->lock);

    size_t index = find_guard_index_by_id(priv, guard_id);
    if (index == SIZE_MAX) {
        airy_mtx_unlock(&priv->lock);
        return cupolas_ERROR_NOT_FOUND;
    }

    guard_t *guard = priv->guards[index];

    for (size_t i = index; i < priv->guard_count - 1; i++) {
        priv->guards[i] = priv->guards[i + 1];
    }
    priv->guard_count--;

    airy_mtx_unlock(&priv->lock);

    guard_destroy(guard);

    return CUPOLAS_OK;
}

guard_t *guard_manager_find_guard_by_name(guard_manager_t *manager, const char *name)
{
    if (!manager || !name)
        return NULL;

    guard_manager_private_t *priv = (guard_manager_private_t *)manager;

    airy_mtx_lock(&priv->lock);
    size_t index = find_guard_index_by_name(priv, name);
    guard_t *guard = (index != SIZE_MAX) ? priv->guards[index] : NULL;
    airy_mtx_unlock(&priv->lock);

    return guard;
}

guard_t *guard_manager_find_guard_by_id(guard_manager_t *manager, guard_id_t id)
{
    if (!manager || id == 0)
        return NULL;

    guard_manager_private_t *priv = (guard_manager_private_t *)manager;

    airy_mtx_lock(&priv->lock);
    size_t index = find_guard_index_by_id(priv, id);
    guard_t *guard = (index != SIZE_MAX) ? priv->guards[index] : NULL;
    airy_mtx_unlock(&priv->lock);

    return guard;
}
int guard_manager_get_stats(guard_manager_t *manager, guard_stats_t *stats)
{
    if (!manager || !stats)
        return cupolas_ERROR_INVALID_ARG;

    guard_manager_private_t *priv = (guard_manager_private_t *)manager;

    airy_mtx_lock(&priv->lock);
    *stats = priv->stats;
    airy_mtx_unlock(&priv->lock);

    return CUPOLAS_OK;
}

int guard_manager_reset_stats(guard_manager_t *manager)
{
    if (!manager)
        return cupolas_ERROR_INVALID_ARG;

    guard_manager_private_t *priv = (guard_manager_private_t *)manager;

    airy_mtx_lock(&priv->lock);
    __builtin_memset(&priv->stats, 0, sizeof(priv->stats));
    airy_mtx_unlock(&priv->lock);

    return CUPOLAS_OK;
}
