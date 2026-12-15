// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file coord_dual_int.h
 * @brief 双轨协调器内部契约：上下文布局、决策历史、统计与计分原语。
 *
 * 自 coord_dual.c 拆出的双轨协调域协作面（0.1.21 G24），仅在
 * src/coordinator/coord_dual*.c 内部包含；对外工厂契约见
 * coord_internal.h 与 include/coord_strategy.h。
 */

#ifndef AIRY_RT_COORD_DUAL_INT_H
#define AIRY_RT_COORD_DUAL_INT_H

#include "coord_internal.h"

#define MAX_DECISION_HISTORY 100
#define MODEL_NAME_MAX_LEN 31

/**
 * @brief Cross-validation mode.
 */
typedef enum {
    CROSS_VALIDATION_NONE = 0,
    CROSS_VALIDATION_BASIC = 1,
    CROSS_VALIDATION_ADVANCED = 2,
    CROSS_VALIDATION_ADAPTIVE = 3,
} cross_validation_mode_t;

/**
 * @brief Decision history entry.
 */
typedef struct decision_record {
    char selected_model[32];
    float similarity;
    float confidence;
    uint64_t timestamp;
    int was_consistent;
} decision_record_t;

/**
 * @brief Performance statistics.
 */
typedef struct performance_stats {
    uint64_t total_decisions;
    uint64_t consistent_decisions;
    uint64_t inconsistent_decisions;
    uint64_t primary_selected;
    uint64_t secondary_selected;
    float avg_similarity;
    float avg_confidence;
    float adaptive_threshold;
    decision_record_t history[MAX_DECISION_HISTORY];
    size_t history_count;
    size_t history_index;
} performance_stats_t;

/**
 * @brief Dual-model coordinator context.
 */
typedef struct dual_model_coordinator {
    airy_coordinator_base_t base;
    char *primary_model;
    char *secondary_model;
    float primary_weight;
    float secondary_weight;

    cross_validation_mode_t validation_mode;
    float disagreement_threshold;
    int enable_confidence_scoring;

    performance_stats_t stats;
    int enable_adaptive_learning;
    float learning_rate;

    int primary_healthy;
    int secondary_healthy;
    uint64_t primary_error_count;
    uint64_t secondary_error_count;
    uint64_t primary_last_error_time;
    uint64_t secondary_last_error_time;
    uint64_t health_check_interval;
    uint64_t last_health_check_time;
} dual_model_coordinator_t;

int dual_validate_weights(float primary_weight, float secondary_weight);
float dual_calc_conf(const char *output);
void dual_stats_init(performance_stats_t *stats);
void dual_record(performance_stats_t *stats, const char *model_name, float similarity,
                 float confidence, int is_consistent);
float dual_adapt_thr(dual_model_coordinator_t *coordinator, float current_similarity);
float dual_similar(const char *str1, const char *str2);
airy_err_t dual_coordinate(airy_coordinator_base_t *base,
                           const airy_coordination_context_t *context, const char **inputs,
                           size_t input_count, char **out_result);

#endif /* AIRY_RT_COORD_DUAL_INT_H */
