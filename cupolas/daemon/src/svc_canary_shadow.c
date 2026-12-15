/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file svc_canary_shadow.c
 * @brief cupolas_d 金丝雀 O-100 影子对比采样域。
 *
 * C1 影子态对真实流量并行求值旧运行集（baseline）与待激活暂存集
 * （candidate），累计一致/失配指标；canary_to_canary 以此为 C1→C2
 * 门禁的真实样本来源。输入为 "subject\0action\0resource" 打包串
 * （见 svc_canary_shadow_sample）。两个回调都在引擎锁外执行——
 * service.c 在 dpolicy_eval_match 返回后采样，不得在锁内再入引擎。
 *
 * 装配入口 can_sh_attach() 由 svc_canary_on() 在 canary_new 成功后调用：
 * 同时接线影子策略回调与宿主采样钩子；采样入口在未挂载时返回 0，
 * 与可换件缺席旁路语义一致。
 */

#include "cupolas_d_internal.h"
#include "svc_canary_internal.h"
#include "dynamic_policy_engine.h"
#include "canary.h"
#include "airy_memory.h"

#include <string.h>

#define CAN_SHADOW_INPUT_MAX 512u

static int can_sh_split(const void *in, size_t len, const char **s, const char **a,
                        const char **r)
{
    const char *p = (const char *)in;
    const char *n1;
    const char *n2;

    if (!in || len == 0)
        return -1;
    n1 = memchr(p, '\0', len);
    if (!n1)
        return -1;
    n2 = memchr(n1 + 1, '\0', (size_t)(p + len - (n1 + 1)));
    if (!n2)
        return -1;
    *s = p;
    *a = n1 + 1;
    *r = n2 + 1;
    return 0;
}

static int can_sh_base(void *ud, const void *in, size_t len, int *decision)
{
    const char *s;
    const char *a;
    const char *r;
    int matched = 0;
    dpolicy_effect_t eff;

    (void)ud;
    if (!g_dpolicy || !decision || can_sh_split(in, len, &s, &a, &r) != 0)
        return -1;
    eff = dpolicy_eval_match(g_dpolicy, s, a, r, NULL, &matched);
    /* 与执行面同口径：命中且 ALLOW 记 1，其余（含未命中）记 0 */
    *decision = (matched && eff == DPOLICY_EFFECT_ALLOW) ? 1 : 0;
    return 0;
}

static int can_sh_cand(void *ud, const void *in, size_t len, int *decision)
{
    const char *s;
    const char *a;
    const char *r;
    int matched = 0;
    dpolicy_effect_t eff;

    (void)ud;
    if (!g_dpolicy || !decision || can_sh_split(in, len, &s, &a, &r) != 0)
        return -1;
    eff = dpolicy_eval_staged_match(g_dpolicy, s, a, r, &matched);
    *decision = (matched && eff == DPOLICY_EFFECT_ALLOW) ? 1 : 0;
    return 0;
}

int svc_canary_shadow_sample(const char *subject, const char *action, const char *resource)
{
    char buf[CAN_SHADOW_INPUT_MAX];
    size_t ls;
    size_t la;
    size_t lr;
    size_t total;

    if (!g_can || !subject || !action || !resource)
        return 0;
    ls = strlen(subject) + 1;
    la = strlen(action) + 1;
    lr = strlen(resource) + 1;
    total = ls + la + lr;
    /* 超长请求不进影子样本：截断会改变判决语义，宁缺样本不造伪证 */
    if (total > sizeof(buf))
        return 0;
    AIRY_MEMCPY_SAFE(buf, subject, ls, sizeof(buf));
    AIRY_MEMCPY_SAFE(buf + ls, action, la, sizeof(buf) - ls);
    AIRY_MEMCPY_SAFE(buf + ls + la, resource, lr, sizeof(buf) - ls - la);
    return canary_shadow_eval(g_can, buf, total);
}

void can_sh_attach(void)
{
    canary_shadow_policy(g_can, can_sh_base, can_sh_cand, NULL);
    cupolas_service_set_shadow_sampler(svc_canary_shadow_sample);
}
