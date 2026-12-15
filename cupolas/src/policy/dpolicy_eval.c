// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file dpolicy_eval.c
 * @brief Dynamic Policy Engine 规则评估域。
 *
 * 承接规则匹配（glob + 时间窗口 + enabled）、单一规则集裁决（fail-closed）、
 * 灰度双集观测评估与锁内评估入口，以及 evaluate / match / staged match
 * 三个对外评估接口。规则 CRUD 与生命周期仍在 dynamic_policy_engine.c。
 */

#include "dpolicy_internal.h"

/* 简单 glob：* 匹配任意序列（含空），其余字面匹配 */
int dpol_pat_match(const char *pat, const char *text)
{
    if (!pat || !*pat || !text)
        return 0;
    const char *p = pat;
    const char *t = text;
    while (*p) {
        if (*p == '*') {
            while (*p == '*')
                p++;
            if (!*p)
                return 1;
            for (const char *q = t;; q++) {
                if (dpol_pat_match(p, q))
                    return 1;
                if (!*q)
                    break;
            }
            return 0;
        }
        if (*t != *p)
            return 0;
        p++;
        t++;
    }
    return (*t == '\0');
}

/* 规则是否命中（glob + 时间窗口 + enabled） */
static int rule_matches(const dpolicy_rule_t *r, const char *subject, const char *action,
                        const char *resource)
{
    if (!r->enabled)
        return 0;
    if (r->valid_from > 0 && airy_time_wall_ms() < r->valid_from)
        return 0;
    if (r->valid_until > 0 && airy_time_wall_ms() > r->valid_until)
        return 0;
    if (r->subject_pattern[0] && !dpol_pat_match(r->subject_pattern, subject))
        return 0;
    if (r->action_pattern[0] && !dpol_pat_match(r->action_pattern, action))
        return 0;
    if (r->resource_pattern[0] && !dpol_pat_match(r->resource_pattern, resource))
        return 0;
    return 1;
}

/* ── 评估（fail-closed：无匹配默认 DENY） ─────────────────────────── */

/* 单一规则集裁决：效果归并只看入参规则集，不含来源选择与观测 */
static dpolicy_effect_t eval_rules(const dpolicy_engine_t *engine, const dpolicy_rule_t *rules,
                                   size_t count, const char *subject, const char *action,
                                   const char *resource, int *matched)
{
    dpolicy_effect_t result = DPOLICY_EFFECT_DENY;
    int matched_any = 0;
    int best_prio = -1;
    dpolicy_effect_t best_effect = DPOLICY_EFFECT_DENY;
    int has_deny = 0, has_allow = 0, has_cond = 0;

    for (size_t i = 0; i < count; i++) {
        const dpolicy_rule_t *r = &rules[i];
        if (!rule_matches(r, subject, action, resource))
            continue;
        matched_any = 1;
        /* 条件规则（effect=CONDITIONAL 或带 condition_json）依赖运行时上下文，
         * 而条件求值尚未启用（context_json 被忽略）。命中此类规则即无法给出
         * 确定裁决，按 fail-closed 一律 DENY，绝不把未知条件当成放行。 */
        if (r->effect == DPOLICY_EFFECT_CONDITIONAL ||
            (r->condition_json && r->condition_json[0]))
            has_cond = 1;
        if (r->effect == DPOLICY_EFFECT_DENY)
            has_deny = 1;
        else if (r->effect == DPOLICY_EFFECT_ALLOW)
            has_allow = 1;
        if ((int)r->priority > best_prio) {
            best_prio = (int)r->priority;
            best_effect = r->effect;
        }
    }

    if (matched_any) {
        if (has_cond) {
            result = DPOLICY_EFFECT_DENY;
        } else {
            switch (engine->strategy) {
            case DPOLICY_CONFLICT_DENY_WINS:
            case DPOLICY_CONFLICT_MOST_RESTRICTIVE:
                result = has_deny ? DPOLICY_EFFECT_DENY : DPOLICY_EFFECT_ALLOW;
                break;
            case DPOLICY_CONFLICT_ALLOW_WINS:
                result = has_allow ? DPOLICY_EFFECT_ALLOW : DPOLICY_EFFECT_DENY;
                break;
            case DPOLICY_CONFLICT_HIGHEST_PRIORITY:
            default:
                result = best_effect;
                break;
            }
        }
    }
    if (matched)
        *matched = matched_any;
    return result;
}

/* 耗时量化下界：两次读数落在同一时钟 tick 时差值为 0，而 0 会让宿主
 * K2（旧集耗时/新集耗时）分母为零、恒判未知，灰度停在原阶段。以时钟
 * 分辨率为下界报出——粒度以下的两集差异本不可分辨，比值回落到 1。 */
static uint64_t obs_ns(uint64_t raw)
{
    return raw ? raw : airy_time_res_ns();
}

/* 灰度会话观测：同一请求在新旧两集上各裁一次，取两集耗时与裁决差异。
 * 先后交替（obs_seq 奇偶）——顺序固定会让后跑的集恒占缓存预热便宜，
 * K2 是两集耗时之比，系统性偏差足以盖过 5% 判据。 */
static dpolicy_effect_t eval_obs(dpolicy_engine_t *engine, const dpolicy_rule_t *rules,
                                 size_t count, int live, const char *subject,
                                 const char *action, const char *resource, int *matched)
{
    const dpolicy_rule_t *alt = live ? engine->shadow : engine->rules;
    size_t alt_n = live ? engine->shadow_count : engine->rule_count;
    dpolicy_effect_t result, other;
    uint64_t t0, t1, used_ns, other_ns;

    t0 = airy_time_ns();
    if (engine->obs_seq++ & 1u) {
        other = eval_rules(engine, alt, alt_n, subject, action, resource, NULL);
        t1 = airy_time_ns();
        result = eval_rules(engine, rules, count, subject, action, resource, matched);
        other_ns = t1 - t0;
        used_ns = airy_time_ns() - t1;
    } else {
        result = eval_rules(engine, rules, count, subject, action, resource, matched);
        t1 = airy_time_ns();
        other = eval_rules(engine, alt, alt_n, subject, action, resource, NULL);
        used_ns = t1 - t0;
        other_ns = airy_time_ns() - t1;
    }
    if (live)
        dpol_can_obs(engine, obs_ns(used_ns), obs_ns(other_ns), other != result);
    else
        dpol_can_obs(engine, obs_ns(other_ns), obs_ns(used_ns), other != result);
    return result;
}

/* 锁内评估：返回效果；matched 输出是否命中（可 NULL，服务层 overlay 用） */
static dpolicy_effect_t eval_locked(dpolicy_engine_t *engine, const char *subject,
                                    const char *action, const char *resource, int *matched)
{
    const dpolicy_rule_t *rules;
    size_t count;
    int live = 1;

    /* 灰度会话期按 route 采样选源（旧集/新集），否则恒为运行集 */
    dpol_can_source(engine, subject, action, resource, &rules, &count, &live);
    if (!engine->canary || !engine->canary->observe || !engine->shadow_active)
        return eval_rules(engine, rules, count, subject, action, resource, matched);
    return eval_obs(engine, rules, count, live, subject, action, resource, matched);
}

dpolicy_effect_t dpolicy_engine_evaluate(dpolicy_engine_t *engine, const char *subject,
                                         const char *action, const char *resource,
                                         const char *context_json)
{
    (void)context_json; /* 条件表达式求值未启用；命中条件规则按 DENY fail-closed */
    if (!engine || !subject || !action || !resource)
        return DPOLICY_EFFECT_DENY;

    airy_mtx_lock(&engine->lock);
    dpolicy_effect_t result = eval_locked(engine, subject, action, resource, NULL);
    airy_mtx_unlock(&engine->lock);
    return result;
}

dpolicy_effect_t dpolicy_eval_match(dpolicy_engine_t *engine, const char *subject,
                                           const char *action, const char *resource,
                                           const char *context_json, int *matched)
{
    (void)context_json; /* 条件表达式求值未启用；命中条件规则按 DENY fail-closed */
    if (matched)
        *matched = 0;
    if (!engine || !subject || !action || !resource)
        return DPOLICY_EFFECT_DENY;

    airy_mtx_lock(&engine->lock);
    dpolicy_effect_t result = eval_locked(engine, subject, action, resource, matched);
    airy_mtx_unlock(&engine->lock);
    return result;
}

dpolicy_effect_t dpolicy_eval_staged_match(dpolicy_engine_t *engine, const char *subject,
                                           const char *action, const char *resource,
                                           int *matched)
{
    if (matched)
        *matched = 0;
    if (!engine || !subject || !action || !resource)
        return DPOLICY_EFFECT_DENY;

    airy_mtx_lock(&engine->lock);
    dpolicy_effect_t result = DPOLICY_EFFECT_ALLOW;
    if (engine->staged_valid && engine->staged_count > 0) {
        int hit = 0;

        result = eval_rules(engine, engine->staged, engine->staged_count, subject, action,
                            resource, &hit);
        if (matched)
            *matched = hit;
    }
    airy_mtx_unlock(&engine->lock);
    return result;
}
