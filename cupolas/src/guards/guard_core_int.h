// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file guard_core_int.h
 * @brief SafetyGuard 管理器模块内契约：管理器私有布局、异步请求结构与
 *        输入/配置上限常量在核心域、求值域与实例域之间的唯一共享面。
 */

#ifndef CUPOLAS_GUARD_CORE_INT_H
#define CUPOLAS_GUARD_CORE_INT_H

#include "platform.h"
#include "guard_core.h"

#define GUARD_MAX_INPUT_SIZE (10 * 1024 * 1024)

#define GUARD_MAX_CUSTOM_CONFIG_SIZE (1 * 1024 * 1024)

typedef struct guard_manager_private guard_manager_private_t;

typedef struct async_request {
    uint64_t request_id;
    guard_manager_private_t *manager;
    guard_context_t context;
    guard_result_t *results;
    size_t max_results;
    size_t actual_results;
    void (*callback)(uint64_t, const guard_result_t *, size_t, void *);
    void *user_data;
    struct async_request *next;
} async_request_t;

struct guard_manager_private {
    guard_manager_config_t config;
    guard_t **guards;
    size_t guard_count;
    size_t guard_capacity;
    airy_mtx_t lock;
    airy_cond_t cond;
    uint64_t next_guard_id;
    guard_stats_t stats;
    void *result_cache;
    bool initialized;
    airy_thread_t async_thread;
    bool async_running;
    async_request_t *async_queue_head;
    async_request_t *async_queue_tail;
};

#endif /* CUPOLAS_GUARD_CORE_INT_H */
