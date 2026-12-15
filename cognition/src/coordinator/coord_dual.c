// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file coord_dual.c
 * @brief 双轨协调器生命周期与策略配置单元。
 *
 * 保留对外创建/销毁、交叉验证模式、自适应学习与统计读写接口；
 * 计分与统计原语见 coord_dual_score.c，执行回调见 coord_dual_exec.c，
 * 内部契约见 coord_dual_int.h。
 */

#include "coord_dual_int.h"
#include "text_utils.h"
#include "airy_rt.h"
#include "airy_memory.h"
#include "logging_compat.h"
#include "string_compat.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define VALIDATE_STRING(str) ((str) != NULL && (str)[0] != '\0')

/**
 * @brief Destroy the coordinator.
 */
static void dual_destroy(airy_coordinator_base_t *base)
{
    if (!base)
        return;
    dual_model_coordinator_t *coordinator = (dual_model_coordinator_t *)base;
    if (coordinator->primary_model)
        AIRY_FREE(coordinator->primary_model);
    if (coordinator->secondary_model)
        AIRY_FREE(coordinator->secondary_model);

    AIRY_FREE(base);
}

/**
 * @brief Create a dual-model coordinator.
 */
airy_err_t airy_coord_dual_create(const char *primary_model, const char *secondary_model,
                                  float primary_weight, float secondary_weight,
                                  airy_coordinator_base_t **out_base)
{
    if (!out_base)
        return AIRY_EINVAL;

    if (!VALIDATE_STRING(primary_model)) {
        return AIRY_EINVAL;
    }
    if (!VALIDATE_STRING(secondary_model)) {
        return AIRY_EINVAL;
    }

    if (strlen(primary_model) > MODEL_NAME_MAX_LEN) {
        return AIRY_EINVAL;
    }
    if (strlen(secondary_model) > MODEL_NAME_MAX_LEN) {
        return AIRY_EINVAL;
    }

    if (!dual_validate_weights(primary_weight, secondary_weight)) {
        return AIRY_EINVAL;
    }

    dual_model_coordinator_t *coordinator =
        (dual_model_coordinator_t *)AIRY_CALLOC(1, sizeof(dual_model_coordinator_t));
    if (!coordinator)
        return AIRY_ENOMEM;

    if (primary_model) {
        coordinator->primary_model = AIRY_STRDUP(primary_model);
        if (!coordinator->primary_model) {
            AIRY_FREE(coordinator);
            return AIRY_ENOMEM;
        }
    }

    if (secondary_model) {
        coordinator->secondary_model = AIRY_STRDUP(secondary_model);
        if (!coordinator->secondary_model) {
            if (coordinator->primary_model)
                AIRY_FREE(coordinator->primary_model);
            AIRY_FREE(coordinator);
            return AIRY_ENOMEM;
        }
    }

    coordinator->primary_weight = primary_weight;
    coordinator->secondary_weight = secondary_weight;

    coordinator->primary_healthy = 1;
    coordinator->secondary_healthy = 1;
    coordinator->primary_error_count = 0;
    coordinator->secondary_error_count = 0;
    coordinator->primary_last_error_time = 0;
    coordinator->secondary_last_error_time = 0;
    coordinator->health_check_interval = 60ULL * 1000000000ULL;
    coordinator->last_health_check_time = 0;

    coordinator->validation_mode = CROSS_VALIDATION_NONE;
    coordinator->disagreement_threshold = 0.3f;
    coordinator->enable_confidence_scoring = 0;

    dual_stats_init(&coordinator->stats);
    coordinator->enable_adaptive_learning = 0;
    coordinator->learning_rate = 0.1f;

    coordinator->base.coordinate = dual_coordinate;
    coordinator->base.destroy = dual_destroy;

    *out_base = &coordinator->base;
    return AIRY_SUCCESS;
}

/**
 * @brief Configure the cross-validation mode of the dual-model coordinator.
 * @param base Coordinator instance
 * @param mode Validation mode (NONE/BASIC/ADVANCED/ADAPTIVE)
 * @return Error code
 */
airy_err_t airy_coord_dual_set_valmode(airy_coordinator_base_t *base, cross_validation_mode_t mode)
{
    if (!base)
        return AIRY_EINVAL;

    dual_model_coordinator_t *coordinator = (dual_model_coordinator_t *)base;
    coordinator->validation_mode = mode;

    if (mode == CROSS_VALIDATION_ADAPTIVE) {
        coordinator->enable_adaptive_learning = 1;
    }

    return AIRY_SUCCESS;
}

/**
 * @brief Enable or disable adaptive learning.
 * @param base Coordinator instance
 * @param enable Whether to enable (1=enabled, 0=disabled)
 * @param learning_rate Learning rate (0.0-1.0), only meaningful when enabled
 * @return Error code
 */
airy_err_t airy_coord_dual_enable_adapt(airy_coordinator_base_t *base, int enable,
                                        float learning_rate)
{
    if (!base)
        return AIRY_EINVAL;

    dual_model_coordinator_t *coordinator = (dual_model_coordinator_t *)base;
    coordinator->enable_adaptive_learning = enable;

    if (enable) {

        if (learning_rate < 0.0f || learning_rate > 1.0f) {
            learning_rate = 0.1f;
        }
        coordinator->learning_rate = learning_rate;

        if (coordinator->validation_mode == CROSS_VALIDATION_NONE) {
            coordinator->validation_mode = CROSS_VALIDATION_ADAPTIVE;
        }
    }

    return AIRY_SUCCESS;
}

/**
 * @brief Get performance statistics.
 * @param base Coordinator instance
 * @param[out] stats Output statistics structure
 * @return Error code
 */
airy_err_t airy_coord_dual_get_stats(airy_coordinator_base_t *base, performance_stats_t **stats)
{
    if (!base || !stats)
        return AIRY_EINVAL;

    dual_model_coordinator_t *coordinator = (dual_model_coordinator_t *)base;
    *stats = &coordinator->stats;

    return AIRY_SUCCESS;
}

/**
 * @brief Reset performance statistics and history.
 * @param base Coordinator instance
 * @return Error code
 */
airy_err_t airy_coord_dual_reset_stats(airy_coordinator_base_t *base)
{
    if (!base)
        return AIRY_EINVAL;

    dual_model_coordinator_t *coordinator = (dual_model_coordinator_t *)base;
    dual_stats_init(&coordinator->stats);

    return AIRY_SUCCESS;
}
