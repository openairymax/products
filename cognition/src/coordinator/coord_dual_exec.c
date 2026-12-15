// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file coord_dual_exec.c
 * @brief 双轨协调执行域——健康探活、交叉验证、选模与结果拼装。
 *
 * 承载 airy_coordinator_base_t.coordinate 回调实现：按权重/相似度/
 * 置信度/自适应阈值决定主次轨输出，并推进错误计数与降级状态。
 * 计分与统计原语见 coord_dual_score.c，域间契约见 coord_dual_int.h。
 */

#include "coord_dual_int.h"
#include "text_utils.h"
#include "airy_rt.h"
#include "airy_memory.h"
#include "logging_compat.h"
#include "string_compat.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/**
 * @brief Coordinate execution (with cross-validation and enhanced features).
 */
airy_err_t dual_coordinate(airy_coordinator_base_t *base,
                           const airy_coordination_context_t *context, const char **inputs,
                           size_t input_count, char **out_result)
{
    if (!base || !context || !out_result) {
        return AIRY_EINVAL;
    }

    dual_model_coordinator_t *coordinator = (dual_model_coordinator_t *)base;

    if (input_count == 0) {
        *out_result = NULL;
        return AIRY_SUCCESS;
    }

    size_t total_len = 1024;
    char *result = (char *)AIRY_MALLOC(total_len);
    if (!result)
        return AIRY_ENOMEM;

    const char *primary_output = (input_count > 0) ? inputs[0] : "";
    const char *secondary_output = (input_count > 1) ? inputs[1] : "";

    uint64_t now_ns = (uint64_t)airy_time_ns();
    if (coordinator->last_health_check_time == 0 ||
        now_ns > coordinator->last_health_check_time + coordinator->health_check_interval) {
        coordinator->last_health_check_time = now_ns;

        if (coordinator->primary_error_count > 5)
            coordinator->primary_healthy = 0;
        if (coordinator->secondary_error_count > 5)
            coordinator->secondary_healthy = 0;

        if (coordinator->primary_healthy == 0 &&
            now_ns > coordinator->primary_last_error_time + 300000000000ULL) {
            coordinator->primary_healthy = 1;
            coordinator->primary_error_count = 0;
        }
        if (coordinator->secondary_healthy == 0 &&
            now_ns > coordinator->secondary_last_error_time + 300000000000ULL) {
            coordinator->secondary_healthy = 1;
            coordinator->secondary_error_count = 0;
        }
    }

    if (!coordinator->primary_healthy && coordinator->secondary_healthy && input_count > 1) {
        snprintf(result, total_len, "[Secondary-Failover|primary_unhealthy] %s", secondary_output);
        dual_record(&coordinator->stats, "Secondary-Failover", 0.0f, 0.5f, 0);
        *out_result = result;
        return AIRY_SUCCESS;
    }

    if (!coordinator->primary_healthy && !coordinator->secondary_healthy) {
        const char *best = (input_count > 0) ? primary_output : "[System: both models unhealthy]";
        snprintf(result, total_len, "[Degraded|both_unhealthy] %s", best);
        dual_record(&coordinator->stats, "Degraded", 0.0f, 0.2f, 0);
        *out_result = result;
        return AIRY_SUCCESS;
    }

    cross_validation_mode_t validation_mode = coordinator->validation_mode;
    float disagreement_threshold = coordinator->disagreement_threshold;

    if (disagreement_threshold <= 0.0f || disagreement_threshold > 1.0f) {
        disagreement_threshold = 0.3f;
    }

    if ((validation_mode == CROSS_VALIDATION_NONE && !coordinator->enable_adaptive_learning) ||
        input_count < 2) {
        if (coordinator->primary_weight >= coordinator->secondary_weight && input_count > 0) {
            snprintf(result, total_len, "[Primary] %s", primary_output);
        } else if (input_count > 1) {
            snprintf(result, total_len, "[Secondary] %s", secondary_output);
        } else if (input_count > 0) {
            snprintf(result, total_len, "[Fallback] %s", primary_output);
        } else {
            snprintf(result, total_len, "[Empty]");
        }

        if (coordinator->enable_adaptive_learning) {
            dual_record(&coordinator->stats,
                        (coordinator->primary_weight >= coordinator->secondary_weight) ?
                            "Primary" :
                            "Secondary",
                        1.0f, 1.0f, 1);
        }

        *out_result = result;
        return AIRY_SUCCESS;
    }

    float similarity = 0.0f;
    if (*primary_output && *secondary_output) {
        if (validation_mode >= CROSS_VALIDATION_ADVANCED || coordinator->enable_adaptive_learning) {
            similarity = dual_similar(primary_output, secondary_output);
        } else {
            similarity = airy_text_similar(primary_output, secondary_output);
        }
    } else {

        similarity = 0.0f;
    }

    float effective_threshold = disagreement_threshold;
    if (coordinator->enable_adaptive_learning && validation_mode == CROSS_VALIDATION_ADAPTIVE) {
        effective_threshold = dual_adapt_thr(coordinator, similarity);
    }

    float consistency_threshold = 1.0f - effective_threshold;
    int is_consistent = (similarity >= consistency_threshold);

    float primary_confidence = 1.0f;
    float secondary_confidence = 1.0f;
    if (coordinator->enable_confidence_scoring) {
        primary_confidence = dual_calc_conf(primary_output);
        secondary_confidence = dual_calc_conf(secondary_output);
    }

    char selected_model[64] = "Unknown";
    const char *selected_output = primary_output;
    float final_confidence = 0.0f;

    if (is_consistent) {

        if (coordinator->primary_weight >= coordinator->secondary_weight) {
            AIRY_STRNCPY_TERM(selected_model, "Primary", sizeof(selected_model));
            (selected_model)[sizeof(selected_model) - 1] = '\0';
            selected_output = primary_output;
            final_confidence = (primary_confidence + similarity) / 2.0f;
        } else {
            AIRY_STRNCPY_TERM(selected_model, "Secondary", sizeof(selected_model));
            (selected_model)[sizeof(selected_model) - 1] = '\0';
            selected_output = secondary_output;
            final_confidence = (secondary_confidence + similarity) / 2.0f;
        }
    } else {

        switch (validation_mode) {
        case CROSS_VALIDATION_BASIC:

            AIRY_STRNCPY_TERM(selected_model, "Primary (Basic)", sizeof(selected_model));
            (selected_model)[sizeof(selected_model) - 1] = '\0';
            selected_output = primary_output;
            final_confidence = primary_confidence * 0.7f;
            break;

        case CROSS_VALIDATION_ADVANCED:

            if (primary_confidence >= secondary_confidence) {
                AIRY_STRNCPY_TERM(selected_model, "Primary (Confidence)", sizeof(selected_model));
                (selected_model)[sizeof(selected_model) - 1] = '\0';
                selected_output = primary_output;
                final_confidence = primary_confidence;
            } else {
                AIRY_STRNCPY_TERM(selected_model, "Secondary (Confidence)", sizeof(selected_model));
                (selected_model)[sizeof(selected_model) - 1] = '\0';
                selected_output = secondary_output;
                final_confidence = secondary_confidence;
            }
            break;

        case CROSS_VALIDATION_ADAPTIVE:

        {
            performance_stats_t *stats = &coordinator->stats;

            if (stats->total_decisions > 20) {
                float primary_success_rate =
                    (float)(stats->total_decisions - stats->inconsistent_decisions) /
                    (float)stats->total_decisions;

                float combined_primary = 0.6f * primary_confidence + 0.4f * primary_success_rate;
                float combined_secondary =
                    0.6f * secondary_confidence + 0.4f * (1.0f - primary_success_rate);

                if (combined_primary >= combined_secondary) {
                    snprintf(selected_model, sizeof(selected_model), "Primary (Adaptive|Hist:%.2f)",
                             primary_success_rate);
                    selected_model[sizeof(selected_model) - 1] = '\0';
                    selected_output = primary_output;
                    final_confidence = combined_primary;
                } else {
                    snprintf(selected_model, sizeof(selected_model),
                             "Secondary (Adaptive|Hist:%.2f)", 1.0f - primary_success_rate);
                    selected_model[sizeof(selected_model) - 1] = '\0';
                    selected_output = secondary_output;
                    final_confidence = combined_secondary;
                }
            } else {

                if (primary_confidence >= secondary_confidence) {
                    AIRY_STRNCPY_TERM(selected_model, "Primary (Adaptive-Fallback)",
                                      sizeof(selected_model));
                    selected_output = primary_output;
                    final_confidence = primary_confidence;
                } else {
                    AIRY_STRNCPY_TERM(selected_model, "Secondary (Adaptive-Fallback)",
                                      sizeof(selected_model));
                    selected_output = secondary_output;
                    final_confidence = secondary_confidence;
                }
            }
        } break;

        default:

            AIRY_STRNCPY_TERM(selected_model, "Primary (Default)", sizeof(selected_model));
            (selected_model)[sizeof(selected_model) - 1] = '\0';
            selected_output = primary_output;
            final_confidence = primary_confidence * 0.5f;
            break;
        }
    }

    if (coordinator->enable_adaptive_learning || validation_mode != CROSS_VALIDATION_NONE) {
        dual_record(&coordinator->stats, selected_model, similarity, final_confidence,
                    is_consistent);
    }

    if (primary_confidence < 0.3f || (input_count > 0 && !*primary_output)) {
        coordinator->primary_error_count++;
        coordinator->primary_last_error_time = (uint64_t)airy_time_ns();
    }
    if (input_count > 1 && (secondary_confidence < 0.3f || !*secondary_output)) {
        coordinator->secondary_error_count++;
        coordinator->secondary_last_error_time = (uint64_t)airy_time_ns();
    }
    if (!is_consistent && final_confidence < 0.5f) {
        if (coordinator->primary_weight >= coordinator->secondary_weight) {
            coordinator->primary_error_count++;
            coordinator->primary_last_error_time = (uint64_t)airy_time_ns();
        } else {
            coordinator->secondary_error_count++;
            coordinator->secondary_last_error_time = (uint64_t)airy_time_ns();
        }
    }

    if (validation_mode != CROSS_VALIDATION_NONE || coordinator->enable_adaptive_learning) {
        if (validation_mode == CROSS_VALIDATION_ADAPTIVE && coordinator->enable_adaptive_learning) {
            snprintf(result, total_len, "[%s|相似度:%.2f|置信度:%.2f|阈值:%.2f|统计#%llu] %s",
                     selected_model, similarity, final_confidence,
                     coordinator->stats.adaptive_threshold,
                     (unsigned long long)coordinator->stats.total_decisions, selected_output);
        } else {
            snprintf(result, total_len, "[%s|相似度:%.2f|置信度:%.2f] %s", selected_model,
                     similarity, final_confidence, selected_output);
        }
    } else {
        snprintf(result, total_len, "[%s] %s", selected_model, selected_output);
    }

    *out_result = result;
    return AIRY_SUCCESS;
}
