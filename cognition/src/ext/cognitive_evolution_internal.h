// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file cognitive_evolution_internal.h
 * @brief 认知进化模块私有结构定义与跨拆分单元共享声明。
 */

#ifndef AIRY_RT_COGNITIVE_EVOLUTION_INTERNAL_H
#define AIRY_RT_COGNITIVE_EVOLUTION_INTERNAL_H

#include "cognitive_evolution.h"

struct cog_evolution_s {
    cog_level_t current_level;
    cog_experience_t *experiences;
    size_t experience_count;
    size_t experience_capacity;
    cog_strategy_t *strategies;
    size_t strategy_count;
    size_t strategy_capacity;
    cog_pattern_t *patterns;
    size_t pattern_count;
    size_t pattern_capacity;
    cog_knowledge_t *knowledge;
    size_t knowledge_count;
    size_t knowledge_capacity;
    cog_reward_fn reward_fn;
    void *reward_user_data;
    cog_level_change_fn level_change_fn;
    void *level_change_user_data;
    double total_fitness;
    double level_thresholds[5];
};

char *cog_evo_json_dup(const char *src);

#endif /* AIRY_RT_COGNITIVE_EVOLUTION_INTERNAL_H */
