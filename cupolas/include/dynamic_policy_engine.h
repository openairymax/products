/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/** @note This API is planned for next release. Enable with AIRY_ENABLE_V2_API to access. */
/**
 * @file dynamic_policy_engine.h
 * @brief Dynamic Policy Engine for AgentRT SafetyGuard
 *
 * 动态安全策略引擎，支持运行时策略加载、版本管理、
 * 冲突检测与解决、策略热更新和合规性验证。
 *
 * @since 0.1.0
 */

#ifndef AIRY_RT_DYNAMIC_POLICY_ENGINE_H
#define AIRY_RT_DYNAMIC_POLICY_ENGINE_H

#include "safety_guard.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define DPOLICY_MAX_RULES 512
#define DPOLICY_MAX_VERSIONS 32
#define DPOLICY_MAX_CONFLICTS 64

typedef enum {
    DPOLICY_EFFECT_ALLOW = 0,
    DPOLICY_EFFECT_DENY,
    DPOLICY_EFFECT_CONDITIONAL
} dpolicy_effect_t;

typedef enum {
    DPOLICY_CONFLICT_DENY_WINS = 0,
    DPOLICY_CONFLICT_ALLOW_WINS,
    DPOLICY_CONFLICT_HIGHEST_PRIORITY,
    DPOLICY_CONFLICT_MOST_RESTRICTIVE
} dpolicy_conflict_strategy_t;

typedef enum {
    DPOLICY_CHANGE_ADD = 0,
    DPOLICY_CHANGE_REMOVE,
    DPOLICY_CHANGE_UPDATE,
    DPOLICY_CHANGE_COMMIT,
    DPOLICY_CHANGE_ROLLBACK
} dpolicy_change_type_t;

typedef struct {
    char id[64];
    char name[128];
    dpolicy_effect_t effect;
    char subject_pattern[256];
    char action_pattern[128];
    char resource_pattern[256];
    /* 条件表达式 JSON（预留扩展槽），NULL 表示无条件；引擎持有所有权 */
    char *condition_json;
    safety_priority_t priority;
    uint64_t valid_from;
    uint64_t valid_until;
    bool enabled;
} dpolicy_rule_t;

typedef struct {
    char version[32];
    dpolicy_rule_t *rules;
    size_t rule_count;
    uint64_t created_at;
    char *created_by;
    char *description;
} dpolicy_version_t;

typedef struct {
    char rule_a_id[64];
    char rule_b_id[64];
    dpolicy_conflict_strategy_t resolution;
    char reason[256];
} dpolicy_conflict_t;

typedef struct {
    dpolicy_change_type_t type;
    char rule_id[64];
    char *old_value_json;
    char *new_value_json;
    uint64_t timestamp;
    char *changed_by;
} dpolicy_change_record_t;

typedef struct dpolicy_engine_s dpolicy_engine_t;

typedef void (*dpolicy_change_callback_t)(const dpolicy_change_record_t *record, void *user_data);

#ifdef AIRY_ENABLE_V2_API

dpolicy_engine_t *dpolicy_engine_create(dpolicy_conflict_strategy_t default_strategy);
void dpolicy_engine_destroy(dpolicy_engine_t *engine);

int dpolicy_engine_add_rule(dpolicy_engine_t *engine, const dpolicy_rule_t *rule);
int dpolicy_engine_remove_rule(dpolicy_engine_t *engine, const char *rule_id);
int dpolicy_engine_update_rule(dpolicy_engine_t *engine, const char *rule_id,
                               const dpolicy_rule_t *new_rule);

/* 求值：返回权威裁决。条件规则（effect=CONDITIONAL 或带 condition_json）
 * 因条件求值未启用而无法判定，命中即按 DENY fail-closed，绝不返回
 * DPOLICY_EFFECT_CONDITIONAL。 */
dpolicy_effect_t dpolicy_engine_evaluate(dpolicy_engine_t *engine, const char *subject,
                                         const char *action, const char *resource,
                                         const char *context_json);

/* overlay：评估并报告是否命中。matched=1 表示有规则命中（效果为
 * 权威裁决，含显式 DENY 与条件规则的 fail-closed DENY）；matched=0
 * 表示无匹配——调用方回退基础 ACL。 */
dpolicy_effect_t dpolicy_eval_match(dpolicy_engine_t *engine, const char *subject,
                                           const char *action, const char *resource,
                                           const char *context_json, int *matched);

/* 暂存集只读评估（O-100 影子对比用）：对 dpolicy_stage_json 载入但尚未
 * activate 的规则集求值，matched=0 表示暂存集为空/无命中。锁外调用，
 * 不改变运行集、epoch 与灰度会话状态。 */
dpolicy_effect_t dpolicy_eval_staged_match(dpolicy_engine_t *engine, const char *subject,
                                           const char *action, const char *resource,
                                           int *matched);

int dpolicy_engine_detect_conflicts(dpolicy_engine_t *engine, dpolicy_conflict_t **conflicts,
                                    size_t *conflict_count);

/* 冲突报告针对暂存集（policy.load 后、activate 前给客户端决策依据） */
int dpolicy_stage_check(dpolicy_engine_t *engine,
                                           dpolicy_conflict_t **conflicts,
                                           size_t *conflict_count);

int dpolicy_engine_resolve_conflict(dpolicy_engine_t *engine, const dpolicy_conflict_t *conflict);

int dpolicy_engine_commit_version(dpolicy_engine_t *engine, const char *description);
int dpolicy_engine_rollback(dpolicy_engine_t *engine, const char *version);

int dpolicy_engine_load_policies_json(dpolicy_engine_t *engine, const char *json);
int dpolicy_engine_export_policies_json(dpolicy_engine_t *engine, char **json);

/* 策略基线单点导入：YAML 文档（顶层序列或 {rules: [...]}）→ 规则文档 →
 * 原子替换运行集。成功后基线即运行集的启动形态，不构成第二真相源。
 * 返回 0 成功；<0 失败（-2 为规则非法/重复 id，运行集保持原状）。 */
int dpolicy_base_load(dpolicy_engine_t *engine, const char *path);

/* 两段式生效：stage_json 装载入暂存集（运行裁决与
 * epoch 不变）；activate 将暂存集原子提交为运行集并版本固化 + epoch+1。
 * activate 前置需 stage_json（无暂存返回 -5）。 */
int dpolicy_stage_json(dpolicy_engine_t *engine, const char *json);
int dpolicy_activate(dpolicy_engine_t *engine, const char *description);

/* 灰度挂载点（canary 自演化）：宿主注入 gate/route，缺席即旁路。
 * gate 契约：0=传统放行；1=canary 分流（仅 ACTIVATE 有效，COMMIT 非 0
 * 一律透传拒绝——灰度会话中禁止旁路固化）；<0 拒绝并透传错误码。
 * route 热路径采样（同请求元组恒同侧），锁外回调须多线程安全。 */
typedef enum {
    DPOLICY_CANARY_COMMIT = 1,
    DPOLICY_CANARY_ACTIVATE = 2
} dpolicy_canary_kind_t;

/* 裁决观测（K1/K2 判据的真实度量源）：灰度会话期每次裁决后回调一次，
 * 同一请求在新旧两集上各裁一次，交替先后抵消缓存预热顺序偏差。
 * live_ns/old_ns 为两集各自的裁决耗时（低于时钟分辨率者按分辨率报出，
 * 保证比值判据有定义），diverge 为两集裁决是否不同——
 * 正确率取「与基线一致」的比例，性能保持取旧集耗时/新集耗时。
 * 锁内回调，禁止再入引擎 API；缺席则不做双集评估（会话外零开销）。 */
typedef struct {
    uint64_t live_ns;
    uint64_t old_ns;
    int diverge;
} dpolicy_canary_obs_t;

typedef struct {
    int (*gate)(dpolicy_canary_kind_t kind, void *user_data);
    int (*route)(const char *subject, const char *action, const char *resource,
                 void *user_data);
    void (*observe)(const dpolicy_canary_obs_t *obs, void *user_data);
    void *user_data;
} dpolicy_canary_ops_t;

/* 设置/清除挂载点（ops=NULL 清除）；灰度会话进行中禁止更换 */
int dpolicy_set_canary_ops(dpolicy_engine_t *engine, const dpolicy_canary_ops_t *ops);
/* 灰度会话进行中返回 1；revert 将旧集换回运行集（epoch+1）；
 * promote 释放旧集并固化新集为正式版本。 */
int dpolicy_canary_active(dpolicy_engine_t *engine);
int dpolicy_canary_revert(dpolicy_engine_t *engine);
int dpolicy_canary_promote(dpolicy_engine_t *engine);

int dpolicy_engine_set_change_callback(dpolicy_engine_t *engine, dpolicy_change_callback_t callback,
                                       void *user_data);

int dpolicy_engine_validate_compliance(dpolicy_engine_t *engine, const char *standard,
                                       char **report_json);

size_t dpolicy_engine_get_rule_count(dpolicy_engine_t *engine);
size_t dpolicy_staged_count(dpolicy_engine_t *engine);
int dpolicy_has_staged(dpolicy_engine_t *engine);
size_t dpolicy_engine_get_version_count(dpolicy_engine_t *engine);

uint64_t dpolicy_engine_get_epoch(dpolicy_engine_t *engine);
dpolicy_conflict_strategy_t dpolicy_engine_get_strategy(dpolicy_engine_t *engine);

#endif /* AIRY_ENABLE_V2_API */
#ifdef __cplusplus
}
#endif

#endif /* AIRY_RT_DYNAMIC_POLICY_ENGINE_H */
