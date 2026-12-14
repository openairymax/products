// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file ml_planner.c
 * @brief ML-based planning strategy with rule-based primary path
 *
 * [DESIGN] Rule-based planning is the current production implementation.
 * ML runtime integration (ONNX/TFLite) is planned for a future release to enhance
 * planning quality with learned task decomposition patterns.
 *
 * M5-4 归位：原 atoms/coreloopthree/src/cognition/think/planner/ml_planner.c
 * 迁至 products/cognition（机制留核、策略迁生态层，台账 §262）。内容守恒；
 * 工厂签名与头声明根因对齐（原 void* 分裂修复），计划节点回收改引机制公共
 * 契约头 airy_plan_nodes.h。
 *
 * 0.1.21 G24：规则分解域（规则表、GRAD 元数据、计划构建）拆至
 * ml_planner_rule.c，本文件保留策略生命周期、计划入口与工厂，公共
 * API/ABI 不变；共享声明见 ml_planner_internal.h。
 */

#include "cognition.h"
#include "logging.h"
#include "airy_memory.h"
#include "plan_strategy.h"
#include "platform.h"

#include <stdbool.h>
#include <stddef.h>
#include "error.h"
#include "ml_planner_internal.h"

/**
 * @brief ML model handle (for future ML runtime integration)
 */
typedef struct ml_model {
    void *handle;
    int (*predict)(void *handle, const float *input, int input_len, float *output, int output_len);
} ml_model_t;

typedef struct ml_planner_data {
    ml_model_t *model;
    char *model_path;
    void *llm;
    airy_mtx_t *lock;
    bool rule_based_active; /* True when using rule-based planning (current production path) */
} ml_planner_data_t;

static void ml_planner_destroy(airy_plan_strategy_t *strategy)
{
    if (!strategy)
        return;
    ml_planner_data_t *data = (ml_planner_data_t *)strategy->data;
    if (data) {
        if (data->model) {
            if (data->model->handle) {
                AIRY_LOG_INFO("ML planner: model handle %p released", data->model->handle);
                data->model->handle = NULL;
            }
            AIRY_FREE(data->model);
        }
        if (data->model_path)
            AIRY_FREE(data->model_path);
        if (data->lock)
            airy_mtx_free(data->lock);
        AIRY_FREE(data);
    }
    AIRY_FREE(strategy);
}

static airy_err_t ml_planner_plan(const airy_intent_t *intent, void *context,
                                  airy_task_plan_t **out_plan)
{

    ml_planner_data_t *data = (ml_planner_data_t *)context;
    if (!data || !intent || !out_plan)
        AIRY_RET_ERR(AIRY_EINVAL);

    // Primary path: rule-based planning (always available)
    // This replaces both the old fallback and the PHASE2-IMPLEMENTED stub
    return ml_planner_rule_based_plan(intent, out_plan);
}

airy_plan_strategy_t *airy_plan_ml_create(const char *model_path, airy_llm_service_t *llm)
{

    airy_plan_strategy_t *strat;
    SAFE_CALLOC_ARRAY(strat, 1, sizeof(airy_plan_strategy_t));
    if (!strat)
        return NULL;

    ml_planner_data_t *data;
    SAFE_CALLOC_ARRAY(data, 1, sizeof(ml_planner_data_t));
    if (!data) {
        AIRY_FREE(strat);
        AIRY_ERROR_NULL(AIRY_ERR_INVALID_PARAM, "null parameter");
    }

    data->model = NULL;
    data->model_path = model_path ? AIRY_STRDUP(model_path) : NULL;
    if (model_path && !data->model_path) {
        AIRY_FREE(data);
        AIRY_FREE(strat);
        AIRY_ERROR_NULL(AIRY_ERR_INVALID_PARAM, "null parameter");
    }
    data->llm = llm;
    data->rule_based_active = false;
    data->lock = airy_mtx_create();
    if (!data->lock) {
        if (data->model_path)
            AIRY_FREE(data->model_path);
        AIRY_FREE(data);
        AIRY_FREE(strat);
        AIRY_ERROR_NULL(AIRY_ERR_INVALID_PARAM, "null parameter");
    }

    /* O-82：无编译期 ML 运行时（ONNX/TFLite）时，任何 model_path 都
     * 无法产生推理能力。接受路径再静默回落规则路径是对调用方的虚假
     * 承诺（"模型已加载"），此处 fail-closed 拒绝；纯规则路径请传
     * model_path=NULL。 */
    if (model_path) {
        AIRY_LOG_ERROR("ML planner: model_path '%s' rejected — no ML runtime compiled in "
                       "(predict=NULL), refusing silent rule-based fallback",
                       model_path);
        if (data->model_path)
            AIRY_FREE(data->model_path);
        if (data->lock)
            airy_mtx_free(data->lock);
        AIRY_FREE(data);
        AIRY_FREE(strat);
        return NULL;
    }

    data->rule_based_active = true;
    AIRY_LOG_INFO("ML planner: no model path, using rule-based planning");

    strat->plan = ml_planner_plan;
    strat->destroy = ml_planner_destroy;
    strat->data = data;

    return strat;
}
