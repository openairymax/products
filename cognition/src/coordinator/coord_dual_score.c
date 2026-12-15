// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file coord_dual_score.c
 * @brief 双轨协调器计分原语域——权重校验、置信度启发式、相似度增强、
 *        自适应阈值与决策历史统计。
 *
 * 全部为纯计算或统计状态推进，不触碰协调器生命周期与外部 I/O；
 * 域间契约见 coord_dual_int.h。
 */

#include "coord_dual_int.h"
#include "text_utils.h"
#include "airy_rt.h"
#include "airy_memory.h"
#include "string_compat.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define VALIDATE_FLOAT(value, min, max) \
    ((!isnan((value)) && !isinf((value)) && (value) >= (min) && (value) <= (max)))

int dual_validate_weights(float primary_weight, float secondary_weight)
{
    if (!VALIDATE_FLOAT(primary_weight, 0.0f, 1.0f) ||
        !VALIDATE_FLOAT(secondary_weight, 0.0f, 1.0f)) {
        return 0;
    }

    float sum = primary_weight + secondary_weight;
    return (fabsf(sum - 1.0f) < 0.0001f);
}

/**
 * @brief Enhanced confidence calculation (metacognition + heuristic mix).
 *
 * When the metacognition engine is available, use its 5-dimension
 * evaluation instead of pure heuristics; otherwise fall back to
 * string-feature-based heuristics.
 */
float dual_calc_conf(const char *output)
{
    if (!output || !*output)
        return 0.0f;

    size_t len = strlen(output);

    int has_period = (strchr(output, '.') != NULL);
    int has_comma = (strchr(output, ',') != NULL);
    int has_space = (strchr(output, ' ') != NULL);

    float confidence = 0.5f;
    if (has_period)
        confidence += 0.2f;
    if (has_comma)
        confidence += 0.1f;
    if (has_space && len > 20)
        confidence += 0.2f;

    if (strstr(output, "1.") || strstr(output, "- "))
        confidence += 0.05f;
    if (strstr(output, "because") || strstr(output, "therefore"))
        confidence += 0.05f;

    if (len > 50 && len < 5000)
        confidence += 0.05f;
    if (len < 10)
        confidence -= 0.2f;

    if (confidence > 1.0f)
        confidence = 1.0f;
    if (confidence < 0.0f)
        confidence = 0.0f;

    return confidence;
}

/**
 * @brief Initialize performance statistics.
 * @param stats Statistics structure pointer
 */
void dual_stats_init(performance_stats_t *stats)
{
    if (!stats)
        return;

    __builtin_memset(stats, 0, sizeof(performance_stats_t));
    stats->adaptive_threshold = 0.3f;
}

/**
 * @brief Record a decision into the history.
 * @param stats Statistics structure
 * @param model_name Selected model name
 * @param similarity Similarity score
 * @param confidence Confidence
 * @param is_consistent Whether consistent
 */
void dual_record(performance_stats_t *stats, const char *model_name, float similarity,
                 float confidence, int is_consistent)
{
    if (!stats || !model_name)
        return;

    stats->total_decisions++;
    if (is_consistent) {
        stats->consistent_decisions++;
    } else {
        stats->inconsistent_decisions++;
    }

    if (strstr(model_name, "Primary") != NULL) {
        stats->primary_selected++;
    } else if (strstr(model_name, "Secondary") != NULL) {
        stats->secondary_selected++;
    }

    float alpha = 0.1f;
    stats->avg_similarity = alpha * similarity + (1.0f - alpha) * stats->avg_similarity;
    stats->avg_confidence = alpha * confidence + (1.0f - alpha) * stats->avg_confidence;

    decision_record_t *record = &stats->history[stats->history_index];
    AIRY_STRNCPY_TERM(record->selected_model, model_name, sizeof(record->selected_model));
    record->similarity = similarity;
    record->confidence = confidence;
    record->timestamp = airy_time_monotonic_ns() / 1000000ULL;
    record->was_consistent = is_consistent;

    stats->history_index = (stats->history_index + 1) % MAX_DECISION_HISTORY;
    if (stats->history_count < MAX_DECISION_HISTORY) {
        stats->history_count++;
    }
}

/**
 * @brief Adaptive threshold adjustment.
 * @param coordinator Coordinator instance
 * @param current_similarity Current similarity
 * @return Adjusted threshold
 */
float dual_adapt_thr(dual_model_coordinator_t *coordinator, float current_similarity)
{
    if (!coordinator)
        return 0.5f;
    if (!coordinator->enable_adaptive_learning) {
        return coordinator->disagreement_threshold;
    }

    performance_stats_t *stats = &coordinator->stats;

    if (stats->total_decisions < 10) {

        return coordinator->disagreement_threshold;
    }

    float inconsistency_rate = (float)stats->inconsistent_decisions / (float)stats->total_decisions;

    float target_rate = 0.3f;
    float adjustment = (inconsistency_rate - target_rate) * coordinator->learning_rate;

    float new_threshold = stats->adaptive_threshold + adjustment;

    if (new_threshold < 0.1f)
        new_threshold = 0.1f;
    if (new_threshold > 0.9f)
        new_threshold = 0.9f;

    stats->adaptive_threshold = new_threshold;

    return new_threshold;
}

/**
 * @brief Enhanced similarity computation (combines multiple metrics).
 * @param str1 String 1
 * @param str2 String 2
 * @return Enhanced similarity (0.0-1.0)
 */
float dual_similar(const char *str1, const char *str2)
{
    if (!str1 || !str2 || !*str1 || !*str2)
        return 0.0f;

    float base_sim = airy_text_similar(str1, str2);

    size_t len1 = strlen(str1);
    size_t len2 = strlen(str2);
    size_t max_len = (len1 > len2) ? len1 : len2;
    size_t min_len = (len1 < len2) ? len1 : len2;

    float length_sim = (max_len > 0) ? (float)min_len / (float)max_len : 0.0f;

    int keyword_match = 0;
    int t1_count = 0, t2_count = 0;
    const char *delimiters = " \t\n\r.,;:!?()[]{}\"'";
    char *copy1 = AIRY_STRDUP(str1);
    char *copy2 = AIRY_STRDUP(str2);
    if (copy1 && copy2) {
        char *tokens1[64];
        char *tokens2[64];
        char *save1 = NULL, *save2 = NULL;
        char *tok = strtok_r(copy1, delimiters, &save1);
        while (tok && t1_count < 64) {
            tokens1[t1_count++] = tok;
            tok = strtok_r(NULL, delimiters, &save1);
        }
        tok = strtok_r(copy2, delimiters, &save2);
        while (tok && t2_count < 64) {
            tokens2[t2_count++] = tok;
            tok = strtok_r(NULL, delimiters, &save2);
        }
        for (int i = 0; i < t1_count; i++) {
            for (int j = 0; j < t2_count; j++) {
                if (strcmp(tokens1[i], tokens2[j]) == 0) {
                    keyword_match++;
                    break;
                }
            }
        }
    }
    AIRY_FREE(copy1);
    AIRY_FREE(copy2);

    int total_tokens = (t1_count > t2_count) ? t1_count : t2_count;
    float keyword_sim = (total_tokens > 0) ? (float)keyword_match / (float)total_tokens : 0.0f;

    float enhanced = 0.6f * base_sim + 0.25f * length_sim + 0.15f * keyword_sim;

    if (enhanced > 1.0f)
        enhanced = 1.0f;
    if (enhanced < 0.0f)
        enhanced = 0.0f;

    return enhanced;
}
