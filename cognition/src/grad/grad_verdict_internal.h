// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file grad_verdict_internal.h
 * @brief GRAD 裁决契约（模型 B 终裁与失败路径仲裁）。
 */

#ifndef AIRY_PRODUCTS_COGNITION_GRAD_VERDICT_INTERNAL_H
#define AIRY_PRODUCTS_COGNITION_GRAD_VERDICT_INTERNAL_H

#include "grad_patch_internal.h"
#include <stddef.h>

#ifdef AIRY_HAS_CJSON
#include <cjson/cJSON.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* grad_verdict.c — C2 裁决契约解析（§5.2b.4 输出强校验） */

/** @brief 终裁取向（契约仅两值；低置信度由协调器按 θ_B 另行折让）。 */
typedef enum grad_vd_kind {
    GRAD_VD_ACCEPT = 0,
    GRAD_VD_REJECT
} grad_vd_kind_t;

/** @brief E-04 目的漂移三态；契约缺省归 UNKNOWN（不臆测）。 */
typedef enum grad_e04 {
    GRAD_E04_UNKNOWN = 0,
    GRAD_E04_PASS,
    GRAD_E04_FAIL
} grad_e04_t;

/**
 * @brief B 裁决解析结果（OWNER 语义：defects/scope 由 grad_verdict_free 回收）。
 *
 * 与原始 JSON 解耦：协调器只消费本结构，不再做松散字段读取。
 */
typedef struct grad_verdict {
    grad_vd_kind_t kind;
    double confidence;
    grad_e04_t e04;
    char opinion[256];
    grad_defect_t *defects; /**< OWNER；defect_count == 0 时为 NULL */
    size_t defect_count;
    char **scope; /**< affected_scope，去重保序；OWNER（顶层与元素） */
    size_t scope_count;
} grad_verdict_t;

/**
 * @brief 严格解析 B 裁决 JSON（契约校验，任一违例整份拒绝）。
 *
 * 校验项（§5.2b.4）：
 *   - verdict ∈ {accept,reject}（缺失/其它值 → 失败）；
 *   - confidence 为数字或数字串且 ∈ [0,1]（类型非法/越界 → 失败）；
 *   - e04 缺省归 UNKNOWN，出现则必须是 pass|fail|unknown；
 *   - defects[] 每项 node_id 必须存在于 plan，code ∈ {E-01..E-05,SEM}；
 *     条数超过 GRAD_ARBITER_MAX_DEFECTS 截断并 WARN（保裁决本体）；
 *   - affected_scope[] 元素必须存在于 plan，去重保序，超计划节点数截断。
 *
 * 契约违例由调用方记 arbiter_parse_error 并降级"采纳 C 判定"，
 * **不得**把非法 JSON 当作 accept。
 *
 * @param json [in] LLM 输出（non-NULL, BORROW）
 * @param plan [in] 被裁决计划（用于 node_id 存在性校验；BORROW）
 * @param out [out] 解析结果（non-NULL, OUT；失败时保持全零）
 * @return AIRY_SUCCESS 合规；AIRY_EINVAL 契约违例；AIRY_ENOMEM
 *
 * @ownership out->defects/out->scope: OWNER（grad_verdict_free）
 * @threadsafe yes（无共享状态）
 */
airy_err_t grad_verdict_parse(const char *json, const airy_task_plan_t *plan,
                              grad_verdict_t *out);

/**
 * @brief 回收裁决解析结果（可重复调用；入参可为 NULL）。
 *
 * @ownership v: NONE（仅释放其内部 OWNER 成员）
 */
void grad_verdict_free(grad_verdict_t *v);

/**
 * @brief 依唯一规范形写出裁决 JSON（审计与往返比对）。
 *
 * 字段序固定 verdict/confidence/e04/opinion/defects[]/affected_scope[]；
 * 空 opinion 与空数组不落键。对 grad_verdict_parse 的输出往返任意次，
 * 结果字节级一致（Gate 33）。
 *
 * @param v [in] 待写出裁决（non-NULL, BORROW）
 * @param out_json [out] 紧凑 JSON（non-NULL, OUT；失败时为 NULL）
 * @return AIRY_SUCCESS / AIRY_EINVAL / AIRY_ENOMEM / AIRY_ESERVICE（无 cJSON）
 *
 * @ownership out_json: OWNER（调用方 AIRY_FREE）
 * @threadsafe yes（无共享状态）
 */
airy_err_t grad_verdict_to_json(const grad_verdict_t *v, char **out_json);

#ifdef AIRY_HAS_CJSON
/* grad_verdict.c / grad_arb_fail.c 共享的裁决契约解析原语（内部） */
int vd_code_ok(const char *code);
int vd_kind(const cJSON *root, grad_vd_kind_t *out);
int vd_copy(char *dst, size_t cap, const cJSON *item);
airy_err_t vd_scope_arr(const cJSON *root, const airy_task_plan_t *plan, char ***out_scope,
                        size_t *out_count);
#endif

/* grad_arb_fail.c — C13 失败路径仲裁契约（§5.2b.11） */

/** @brief C 失败后 B 的定向裁决（OWNER 语义同 grad_verdict_t）。 */
typedef struct grad_arb_fail {
    grad_vd_kind_t kind;
    char defect_class[GRAD_DEFECT_CODE_MAX]; /**< reject 时必填合法缺陷码 */
    int salvageable;                         /**< 1=可在 scope 内定向修补 */
    char **scope;                            /**< OWNER（顶层与元素） */
    size_t scope_count;
    char suggestion[256];
} grad_arb_fail_t;

/**
 * @brief 定长字段拷贝：截断补 NUL（纯字符串来源，非 cJSON）。
 */
void grad_copy_fld(char *dst, size_t cap, const char *src);

/**
 * @brief 该失败码是否触发 B 定向仲裁（按 arbiter_on_failure 策略）。
 *
 * OFF → 0；E04_ONLY → E-04，或 E-01 且 affected_node 为 guard 节点；
 * FULL → 任意非 OK。
 *
 * @param plan [in] 被验证计划（E-01 守卫分支判定；可为 NULL）
 * @param affected_node [in] C 报告点名的失败节点 id（可为 NULL）
 */
int grad_arb_fail_wanted(uint32_t policy, airy_grad_error_t code,
                         const airy_task_plan_t *plan, const char *affected_node);

/**
 * @brief 严格解析失败路径裁决 JSON（契约校验，任一违例整份拒绝）。
 *
 * 校验项：verdict ∈ {accept,reject}（必填）；defect_class 出现则须为
 * 合法缺陷码；salvageable 可选 bool；reject 必须携带合法 defect_class，
 * scope 可空——空 scope 由协调器判 patch_invalid 并整份重绘；
 * scope 元素须存在于 plan，去重保序。
 *
 * @ownership out->scope: OWNER（grad_arb_fail_free）
 */
airy_err_t grad_arb_fail_parse(const char *json, const airy_task_plan_t *plan,
                               grad_arb_fail_t *out);

/**
 * @brief 把失败路径裁决派生为 Δk 修补缺陷集（scope 逐节点一条）。
 *
 * @ownership out_defects: OWNER（调用方 AIRY_FREE）
 */
airy_err_t grad_arb_fail_defects(const grad_arb_fail_t *fail, grad_defect_t **out_defects,
                                 size_t *out_count);

/**
 * @brief 回收失败路径裁决（可重复调用；入参可为 NULL）。
 */
void grad_arb_fail_free(grad_arb_fail_t *fail);

#ifdef __cplusplus
}
#endif

#endif /* AIRY_PRODUCTS_COGNITION_GRAD_VERDICT_INTERNAL_H */
