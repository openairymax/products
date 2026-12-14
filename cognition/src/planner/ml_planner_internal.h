// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file ml_planner_internal.h
 * @brief ML 规划策略内部接口：规则规划域入口声明
 */

#ifndef COGNITION_ML_PLANNER_INTERNAL_H
#define COGNITION_ML_PLANNER_INTERNAL_H

#include "cognition.h"
#include "error.h"
#include "plan_strategy.h"

/* 规则规划域（ml_planner_rule.c）：按意图类型生成结构化任务计划。 */
airy_err_t ml_planner_rule_based_plan(const airy_intent_t *intent,
                                      airy_task_plan_t **out_plan);

#endif
