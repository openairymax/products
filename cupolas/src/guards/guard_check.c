// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file guard_check.c
 * @brief SafetyGuard 管理器求值域：同步/异步检查聚合与上下文拷贝。
 *
 * 检查失败按 fail-closed 入结果（RISK_LEVEL_HIGH + GUARD_ACTION_BLOCK），
 * 超时以累计检测时间阈值熔断剩余守卫；异步工作线程由管理器生命周期
 * 负责停止与回收。管理器私有布局见 guard_core_int.h。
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

static void *guard_async_worker(void *arg);

static void free_guard_context(guard_context_t *context);

static guard_context_t *copy_guard_context(const guard_context_t *src)
{
    if (!src)
        return NULL;

    guard_context_t *dst = (guard_context_t *)AIRY_CALLOC(1, sizeof(guard_context_t));
    if (!dst)
        return NULL;

    if (src->operation)
        dst->operation = AIRY_STRDUP(src->operation);
    if (src->resource)
        dst->resource = AIRY_STRDUP(src->resource);
    if (src->agent_id)
        dst->agent_id = AIRY_STRDUP(src->agent_id);
    if (src->session_id)
        dst->session_id = AIRY_STRDUP(src->session_id);

    if (src->input_data && src->input_size > 0) {
        if (src->input_size > GUARD_MAX_INPUT_SIZE) {
            airy_err_push_ex(cupolas_ERROR_OVERFLOW, __FILE__, __LINE__, __func__,
                             "copy_guard_context: input_size %zu exceeds max %zu", src->input_size,
                             (size_t)GUARD_MAX_INPUT_SIZE);
            free_guard_context(dst);
            return NULL;
        }
        dst->input_data = AIRY_MALLOC(src->input_size);
        if (dst->input_data) {
            __builtin_memcpy(dst->input_data, src->input_data, src->input_size);
            dst->input_size = src->input_size;
        }
    }

    // Note: context_data is not copied; the caller manages it.
    dst->context_data = src->context_data;
    dst->timestamp = src->timestamp;

    return dst;
}

static void free_guard_context(guard_context_t *context)
{
    if (!context)
        return;

    if (context->operation)
        AIRY_FREE((void *)context->operation);
    if (context->resource)
        AIRY_FREE((void *)context->resource);
    if (context->agent_id)
        AIRY_FREE((void *)context->agent_id);
    if (context->session_id)
        AIRY_FREE((void *)context->session_id);
    if (context->input_data)
        AIRY_FREE(context->input_data);

    AIRY_FREE(context);
}
int guard_manager_check_sync(guard_manager_t *manager, const guard_context_t *context,
                             guard_result_t *results, size_t max_results, size_t *actual_results)
{
    if (!manager || !context || !results || !actual_results) {
        return cupolas_ERROR_INVALID_ARG;
    }

    guard_manager_private_t *priv = (guard_manager_private_t *)manager;

    airy_mtx_lock(&priv->lock);

    priv->stats.total_checks++;

    size_t result_count = 0;
    uint64_t start_time = airy_time_ns();

    for (size_t i = 0; i < priv->guard_count && result_count < max_results; i++) {
        guard_t *guard = priv->guards[i];

        if (!guard || guard->state != GUARD_STATE_ENABLED) {
            continue;
        }

        guard_result_t result;
        __builtin_memset(&result, 0, sizeof(result));

        int check_result = guard_check(guard, context, &result);
        if (check_result == CUPOLAS_OK) {
            if (result_count < max_results) {
                results[result_count] = result;
                result_count++;

                if (result.risk_level == RISK_LEVEL_SAFE) {
                    priv->stats.safe_checks++;
                } else {
                    priv->stats.risky_checks++;

                    if (result.recommended_action == GUARD_ACTION_BLOCK ||
                        result.recommended_action == GUARD_ACTION_ISOLATE ||
                        result.recommended_action == GUARD_ACTION_TERMINATE) {
                        priv->stats.blocked_operations++;
                    } else if (result.recommended_action == GUARD_ACTION_WARN) {
                        priv->stats.warning_operations++;
                    }
                }
            }
        } else {
            priv->stats.error_checks++;

            /* 守卫求值失败不得等于放行：以阻断建议入结果，由调用方按同一
             * 判定接管。此前只记 error_checks 就 continue，聚合层一旦有
             * 守卫实现出错，安全穹顶会静默回到"没有检查"的状态。 */
            if (result_count < max_results) {
                guard_result_t *blocked = &results[result_count];
                __builtin_memset(blocked, 0, sizeof(*blocked));
                blocked->risk_level = RISK_LEVEL_HIGH;
                blocked->recommended_action = GUARD_ACTION_BLOCK;
                blocked->risk_type = "guard_error";
                blocked->description = "guard evaluation failed";
                blocked->confidence = 1.0f;
                result_count++;
                priv->stats.risky_checks++;
                priv->stats.blocked_operations++;
            }
        }

        uint64_t current_time = airy_time_ns();
        uint64_t elapsed = current_time - start_time;
        const uint64_t TIMEOUT_THRESHOLD_NS = 100000000ULL;

        if (elapsed > TIMEOUT_THRESHOLD_NS) {
            priv->stats.timeout_checks++;
            size_t remaining = priv->guard_count - i - 1;
            if (remaining > 0) {
                AIRY_LOG_WARN("[GUARD] Check timeout after %zu/%zu guards (%llu ms)", i + 1,
                         priv->guard_count, (unsigned long long)(elapsed / 1000000ULL));
            }
            break;
        }
    }

    uint64_t end_time = airy_time_ns();
    uint64_t detection_time = end_time - start_time;

    priv->stats.total_detection_time += detection_time;
    if (detection_time > priv->stats.max_detection_time) {
        priv->stats.max_detection_time = detection_time;
    }

    *actual_results = result_count;

    airy_mtx_unlock(&priv->lock);

    return CUPOLAS_OK;
}

uint64_t guard_manager_check_async(guard_manager_t *manager, const guard_context_t *context,
                                   void (*callback)(uint64_t request_id,
                                                    const guard_result_t *results, size_t count,
                                                    void *user_data),
                                   void *user_data)
{
    if (!manager || !context || !callback)
        return 0;

    guard_manager_private_t *priv = (guard_manager_private_t *)manager;

    static atomic_uint64_t next_request_id = 1;
    uint64_t request_id = atomic_fetch_add_explicit(&next_request_id, 1, memory_order_relaxed);

    async_request_t *req = (async_request_t *)AIRY_CALLOC(1, sizeof(async_request_t));
    if (!req)
        return 0;

    req->request_id = request_id;
    req->manager = priv;
    req->results = (guard_result_t *)AIRY_CALLOC(16, sizeof(guard_result_t));
    if (!req->results) {
        AIRY_FREE(req);
        return 0;
    }
    req->max_results = 16;
    req->actual_results = 0;
    req->callback = callback;
    req->user_data = user_data;
    req->next = NULL;

    guard_context_t *ctx_copy = copy_guard_context(context);
    if (ctx_copy) {
        req->context = *ctx_copy;
        AIRY_FREE(ctx_copy);
    }

    airy_mtx_lock(&priv->lock);

    if (!priv->async_running) {
        priv->async_running = true;
        airy_platform_thread_create(&priv->async_thread, guard_async_worker, priv);
    }

    if (priv->async_queue_tail) {
        priv->async_queue_tail->next = req;
    } else {
        priv->async_queue_head = req;
    }
    priv->async_queue_tail = req;

    airy_cond_signal(&priv->cond);
    airy_mtx_unlock(&priv->lock);

    return request_id;
}

static void *guard_async_worker(void *arg)
{
    guard_manager_private_t *priv = (guard_manager_private_t *)arg;

    airy_mtx_lock(&priv->lock);

    while (priv->async_running || priv->async_queue_head) {
        while (!priv->async_queue_head && priv->async_running) {
            airy_cond_wait(&priv->cond, &priv->lock);
        }

        async_request_t *req = priv->async_queue_head;
        if (!req)
            continue;

        priv->async_queue_head = req->next;
        if (!priv->async_queue_head)
            priv->async_queue_tail = NULL;

        airy_mtx_unlock(&priv->lock);

        int result = guard_manager_check_sync((guard_manager_t *)priv, &req->context, req->results,
                                              req->max_results, &req->actual_results);

        if (result == CUPOLAS_OK && req->callback) {
            req->callback(req->request_id, req->results, req->actual_results, req->user_data);
        }

        free_guard_context(&req->context);
        AIRY_FREE(req->results);
        AIRY_FREE(req);

        airy_mtx_lock(&priv->lock);
    }

    airy_mtx_unlock(&priv->lock);
    return NULL;
}
