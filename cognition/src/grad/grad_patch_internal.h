// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file grad_patch_internal.h
 * @brief GRAD 增量修补域（缺陷、Δk scope、patch 构建与计划合并）。
 */

#ifndef AIRY_PRODUCTS_COGNITION_GRAD_PATCH_INTERNAL_H
#define AIRY_PRODUCTS_COGNITION_GRAD_PATCH_INTERNAL_H

#include "grad_coord_internal.h"
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* grad_patch.c — C6 增量修补域（0.1.20 §5.2b.3）：
 * B 驳回缺陷 → Δk 修补 scope → 计划合并 → 合并产物序列化复验 */

/* 模型 B 裁决契约界（C2 §5.2b.4）——定义见文件前部 */

/** @brief 单条缺陷（B_Model verdict defects[] 元素）。 */
typedef struct grad_defect {
    char node_id[GRAD_NODE_ID_MAX + 1];
    char code[GRAD_DEFECT_CODE_MAX]; /**< "E-01".."E-05" | "SEM"（C2 契约枚举） */
    char evidence[256];
    char suggestion[256];
} grad_defect_t;

/** @brief Δk 修补闭包上界：min(本值, ceil(N/2))，超界整份重绘。 */
#define GRAD_PATCH_MAX_NODES 8

/**
 * @brief 计划节点定位：返回 id 所在下标，未找到返回 task_plan_node_count。
 *
 * 修补域（scope 生成、合并）与视图域（邻居序列化）共用同一判据——「不在
 * 计划内」的唯一表示是越界下标，避免各侧各写一份 0/-1 约定。
 */
size_t grad_node_index(const airy_task_plan_t *plan, const char *id);

/**
 * @brief 计算 Δk 修补 scope：unique(defects.node_id) 经一阶闭包上界裁定。
 *
 * scope 空 / defect 节点不在计划内 → AIRY_EINVAL（G55：模板 patch 不重绘）；
 * 闭包超界 → AIRY_E2BIG（调用方整份重绘 repair_mode=full）。
 *
 * @param out_closure_size [out] 一阶闭包实际大小（可为 NULL）
 * @ownership out_scope: OWNER（调用方 AIRY_FREE 顶层与元素）
 */
airy_err_t grad_patch_scope(const airy_task_plan_t *plan, const grad_defect_t *defects,
                            size_t defect_count, char ***out_scope, size_t *out_count,
                            size_t *out_closure_size);

/**
 * @brief 构建 B_Model 增量修补 patch JSON（repair_mode=incremental）。
 *
 * @ownership out_json: OWNER（调用方 AIRY_FREE）
 */
airy_err_t grad_patch_build(uint32_t iteration, const grad_defect_t *defects,
                            size_t defect_count, const char *const *scope,
                            size_t scope_count, char **out_json);

/**
 * @brief 构建整份重绘 patch JSON（repair_mode=full，§5.2b.3 唯一升级路径）。
 *
 * 用于闭包超界（E2BIG）与 patch_inconsistent 之后的一轮：affected_scope
 * 取全部节点 id（非空，满足 G55），defects 可为空（C 侧判据触发的重绘）。
 *
 * @ownership out_json: OWNER（调用方 AIRY_FREE）
 */
airy_err_t grad_patch_full(const airy_task_plan_t *plan, uint32_t iteration,
                           const grad_defect_t *defects, size_t defect_count, char **out_json);

/**
 * @brief 合并 sub（模型 A 修补产物）到 plan：scope 内整节点替换，
 *        frozen 逐字段精确相等，sub 新节点仅限 scope（E-01 插入生产者）。
 *
 * frozen 篡改 → AIRY_ERR_STATE_ERROR（patch_inconsistent，本轮作废）；
 * 越权新节点 → AIRY_EINVAL；entry points 合并后重算（无依赖节点）。
 *
 * @ownership out_merged: OWNER（调用方 airy_task_plan_free）
 */
airy_err_t grad_plan_merge(const airy_task_plan_t *plan, const airy_task_plan_t *sub,
                           const char *const *scope, size_t scope_count,
                           airy_task_plan_t **out_merged);

/**
 * @brief 序列化计划为 schema v1 视图 JSON（合并产物复验与决策链日志）。
 *
 * @ownership out_json: OWNER（调用方 AIRY_FREE）
 */
airy_err_t grad_plan_to_json(const airy_task_plan_t *plan, char **out_json);

#ifdef __cplusplus
}
#endif

#endif /* AIRY_PRODUCTS_COGNITION_GRAD_PATCH_INTERNAL_H */
