// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file grad_internal.h
 * @brief GRAD 策略内部聚合头（协调器、LLM、修补与裁决四域分头承载）。
 *
 * 组装原 atoms/coreloopthree grad 域三份头：
 *   - grad_coordinator.h：批判环配置/回合记录/协调器 API（去 AIRY_API；
 *     stats 类型与 progress 回调上移机制契约头 grad.h）；
 *   - grad_llm_callbacks.h：LLM 回调上下文与回调声明（ctx 闭包化——
 *     llm_adapter/llm_svc/lock 三机制句柄替换为 airy_grad_complete_fn
 *     补全闭包）；
 *   - grad_llm_callbacks_internal.h：跨文件共享声明（ws/call/s2/s1 域）。
 *
 * 实现按接口域拆分为四个内部头：
 *   - grad_coord_internal.h：协调器配置、回合记录与回调契约；
 *   - grad_llm_internal.h：LLM 调用上下文、解析与回调声明；
 *   - grad_patch_internal.h：Δk 修补范围与 patch JSON 构造；
 *   - grad_verdict_internal.h：裁决契约解析/写出与内部原语。
 *
 * GRAD 三权分立：
 *   - 模型 A（t2）：生成/修订 DAG 计划（骨架 → 增量扩展）；
 *   - 模型 C（t1-p）：确定性四路验证（E-01 因果 / E-02 死锁 / E-03 资源
 *     / E-04 护栏计数），零生成 token；E-04 语义评估由模型 B 承载；
 *   - 模型 B（t1-f）：结合目标 G、验证报告与 E-04 判定做最终仲裁。
 *
 * 微分熵缩减（V3.0 §2.5）：每轮验证器只处理增量 patch 及其一阶邻域，
 * 未变节点视为已证定理；总验证代价 O(N + M·Δ_max)。
 *
 * @see atoms/coreloopthree/docs/GRAD.md
 */

#ifndef AIRY_PRODUCTS_COGNITION_GRAD_INTERNAL_H
#define AIRY_PRODUCTS_COGNITION_GRAD_INTERNAL_H

#include "grad.h"
#include "grad_verifier.h"
#include "plan_schema.h"

#include "logging.h"
#include "airy_memory.h"
#include "string_compat.h"
#include "platform.h"

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef AIRY_HAS_CJSON
#include <cjson/cJSON.h>
#endif

#include "grad_coord_internal.h"
#include "grad_llm_internal.h"
#include "grad_patch_internal.h"
#include "grad_verdict_internal.h"

#ifdef __cplusplus
extern "C" {
#endif

#ifdef __cplusplus
}
#endif

#endif /* AIRY_PRODUCTS_COGNITION_GRAD_INTERNAL_H */
