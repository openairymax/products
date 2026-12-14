// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file cognitive_evolution_transfer.c
 * @brief 认知进化 - 跨域知识迁移域（自 cognitive_evolution.c 按功能域拆出）。
 */

#include "cognitive_evolution_internal.h"

#include "airy_memory.h"
#include "airy_rt.h"
#include "error.h"

#include <stdio.h>
#include <string.h>

char *cog_evo_json_dup(const char *src)
{
    if (!src)
        return NULL;
    return AIRY_STRDUP(src);
}

int cog_evolution_transfer_knowledge(cog_evolution_t *evo, const char *source_domain,
                                     const char *target_domain, cog_knowledge_t **knowledge)
{
    if (!evo || !source_domain || !target_domain || !knowledge)
        AIRY_RET_ERR(AIRY_EINVAL);

    double best_score = 0.0;
    cog_knowledge_t *best = NULL;

    for (size_t i = 0; i < evo->knowledge_count; i++) {
        cog_knowledge_t *k = &evo->knowledge[i];
        if (strcmp(k->source_domain, source_domain) == 0 &&
            strcmp(k->target_domain, target_domain) == 0) {
            if (k->transfer_score > best_score) {
                best_score = k->transfer_score;
                best = k;
            }
        }
    }

    if (!best) {
        for (size_t i = 0; i < evo->strategy_count; i++) {
            cog_strategy_t *s = &evo->strategies[i];
            if (strcmp(s->domain, source_domain) == 0 && s->fitness > 0.5) {
                if (evo->knowledge_count >= evo->knowledge_capacity) {
                    size_t new_cap = evo->knowledge_capacity * 2;
                    if (new_cap > COG_EVO_MAX_KNOWLEDGE)
                        new_cap = COG_EVO_MAX_KNOWLEDGE;
                    cog_knowledge_t *new_arr =
                        (cog_knowledge_t *)AIRY_REALLOC(evo->knowledge,
                                                        new_cap * sizeof(cog_knowledge_t));
                    if (!new_arr)
                        break;
                    evo->knowledge = new_arr;
                    evo->knowledge_capacity = new_cap;
                }

                cog_knowledge_t *k = &evo->knowledge[evo->knowledge_count];
                __builtin_memset(k, 0, sizeof(cog_knowledge_t));
                snprintf(k->id, sizeof(k->id), "kn_%zu", evo->knowledge_count);
                AIRY_STRNCPY_TERM(k->source_domain, source_domain, sizeof(k->source_domain));
                AIRY_STRNCPY_TERM(k->target_domain, target_domain, sizeof(k->target_domain));
                k->knowledge_json = cog_evo_json_dup(s->action_json);
                k->adaptation_json = cog_evo_json_dup(s->condition_json);
                k->transfer_score = s->fitness * 0.7;
                k->validated = false;
                evo->knowledge_count++;

                if (k->transfer_score > best_score) {
                    best_score = k->transfer_score;
                    best = k;
                }
            }
        }
    }

    *knowledge = best;
    return best ? 0 : 1;
}
