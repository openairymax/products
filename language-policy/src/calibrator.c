/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file calibrator.c
 * @brief 推理语言策略：模型 Tokenizer 特征校准（ModelProfile 产出方）。
 *
 * 校准方式：经 llm_d 的 count_tokens RPC 对中英文对齐样本计数，计算
 * lang_ratio = zh_tokens / en_tokens（>1 表示该模型中文更费 token）。
 * 校准触发（B6-2 起全部走后台 worker，不阻塞请求路径）：
 *   - 系统启动时投递一轮回合（auto_calibrate_on_create）；
 *   - 每 recalibrate_interval（默认 100）次指令投递一轮回合（tick）。
 * 回合上界 = list_models + 每模型 ≤4 次 count_tokens RPC；模型间响应停机。
 *
 * RPC 测量域在 calibrator_rpc.c，画像持久化域在 profile_store.c；
 * 本文件承载 worker 调度、单模型校准与 per-family 池化回合。
 * 画像持久化于 $AIRY_DATA_DIR/agentrt/lang/profiles.json，重启后直接
 * 加载，避免重复校准。llm_d 不可用时校准返回错误，策略降级为启发式
 * 决策（不阻断主流程）。
 */

#include "language_policy.h"
#include "canonical.h"
#include "airy_memory.h"
#include "platform.h"
#include "error.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* worker 空闲等待超时（仅防 signal 丢失的保险；正常路径由 signal/broadcast
 * 立即唤醒）。停机经 broadcast 通知，不依赖本超时。 */
#define AIRY_LANG_WORKER_IDLE_MS 60000

/* 停机请求查询（calibrate_all 模型间检查点）。 */
static int cal_should_stop(struct airy_language_policy *lp)
{
    airy_mtx_lock(&lp->prof_lock);
    int stop = lp->cal_stop;
    airy_mtx_unlock(&lp->prof_lock);
    return stop;
}

/* worker 主循环：等待投递信号 → 解锁执行校准回合 → 循环。pending 合并
 * 为单回合（多次投递只跑一次）；回合内 RPC 有超时上界，模型间响应停机。
 * 出口清理线程局部错误状态（Windows TLS 无析构钩子；POSIX 由 pthread_key
 * 析构器兜底，此处为无操作）。 */
static void *cal_worker_main(void *arg)
{
    struct airy_language_policy *lp = arg;
    airy_mtx_lock(&lp->prof_lock);
    while (!lp->cal_stop) {
        if (!lp->cal_pending) {
            (void)airy_cond_timedwait(&lp->cal_wake, &lp->prof_lock,
                                      AIRY_LANG_WORKER_IDLE_MS);
            continue;
        }
        lp->cal_pending = 0;
        airy_mtx_unlock(&lp->prof_lock);

        (void)airy_language_policy_calibrate_all(lp, NULL);

        airy_mtx_lock(&lp->prof_lock);
    }
    airy_mtx_unlock(&lp->prof_lock);
    airy_err_thread_cleanup();
    return NULL;
}

void cal_worker_post(struct airy_language_policy *lp)
{
    if (!lp)
        return;
    airy_mtx_lock(&lp->prof_lock);
    lp->cal_pending = 1;
    if (!lp->cal_thread_valid) {
        /* 懒启动：首次投递才创建线程，零校准负载的端侧不占线程 */
        if (airy_platform_thread_create(&lp->cal_thread, cal_worker_main, lp) == 0)
            lp->cal_thread_valid = 1;
    }
    airy_cond_signal(&lp->cal_wake);
    airy_mtx_unlock(&lp->prof_lock);
}

void cal_worker_stop(struct airy_language_policy *lp)
{
    if (!lp)
        return;
    airy_mtx_lock(&lp->prof_lock);
    lp->cal_stop = 1;
    if (!lp->cal_thread_valid) {
        airy_mtx_unlock(&lp->prof_lock);
        return;
    }
    airy_cond_broadcast(&lp->cal_wake);
    airy_thread_t t = lp->cal_thread;
    airy_mtx_unlock(&lp->prof_lock);

    void *ret = NULL;
    (void)airy_platform_thread_join(t, &ret);
    airy_mtx_lock(&lp->prof_lock);
    lp->cal_thread_valid = 0;
    airy_mtx_unlock(&lp->prof_lock);
}

airy_err_t airy_language_policy_calibrate(airy_language_policy_t *lp, const char *model_id)
{
    if (!lp || !model_id || !model_id[0])
        return AIRY_EINVAL;

    if (!lp->llm_socket[0])
        return AIRY_ERR_NOT_FOUND;

    cal_meas_t m;
    if (cal_measure(lp->llm_socket, model_id, &m) != 0)
        return AIRY_ERR_NOT_FOUND;

    double ratio = cal_ratio_pooled((double)m.sum_zh, (double)m.sum_en);
    if (ratio <= 0.0)
        return AIRY_ERR_OVERFLOW;
    /* 置信度只由样本量与主备离散度导出；样本不足（备用样本失败）时
     * 返回 0 并在统计侧显式标注，不再以 0.5/0.6 冒充可信。 */
    double confidence = cal_confidence(m.pairs, m.dev);

    /* 推断 family/provider（复用既有画像字段，缺失时启发式）；路由阈值
     * 同源继承（V6.3）：已有画像保留其阈值，新画像以策略种子为初值 */
    char provider[64] = "";
    char family[64] = "Other";
    double ratio_high = lp->ratio_high;
    double ratio_low = lp->ratio_low;
    airy_model_profile_t old;
    if (airy_language_policy_get_profile(lp, model_id, &old) == AIRY_EOK) {
        snprintf(provider, sizeof(provider), "%s", old.provider);
        snprintf(family, sizeof(family), "%s", old.family);
        if (old.ratio_high > 0.0)
            ratio_high = old.ratio_high;
        if (old.ratio_low > 0.0)
            ratio_low = old.ratio_low;
    }
    family_from_model(model_id, provider[0] ? provider : NULL, family, sizeof(family));

    airy_model_profile_t p;
    AIRY_MEMSET(&p, 0, sizeof(p));
    snprintf(p.model_id, sizeof(p.model_id), "%s", model_id);
    snprintf(p.provider, sizeof(p.provider), "%s", provider);
    snprintf(p.family, sizeof(p.family), "%s", family);
    p.native_lang = infer_native_lang(family, provider, ratio);
    p.lang_ratio = ratio;
    p.lang_confidence = confidence;
    p.ratio_high = ratio_high;
    p.ratio_low = ratio_low;
    p.calibrated_at = (uint64_t)time(NULL);

    airy_mtx_lock(&lp->prof_lock);
    lp->calibrate_count++;
    airy_mtx_unlock(&lp->prof_lock);
    return lang_prof_store(lp, &p, m.pairs);
}

/* per-family 校准（D-3）：先把同族模型的样本池化，再以族合并比率与
 * 族样本量回写每个成员画像；provider 取 list_models 的真实声明。 */
typedef struct {
    char family[64];
    char provider[64];
    double sum_zh;
    double sum_en;
    double min_r;
    double max_r;
    uint32_t samples;
} cal_fam_t;

typedef struct {
    char *name;
    char *provider;
    char family[64];
    cal_meas_t m;
    int ok;
} cal_row_t;

static cal_fam_t *fam_find(cal_fam_t *fams, size_t nfam, const char *family)
{
    for (size_t i = 0; i < nfam; i++) {
        if (strcmp(fams[i].family, family) == 0)
            return &fams[i];
    }
    return NULL;
}

static void fam_add(cal_fam_t *fam, const cal_row_t *row)
{
    double r = cal_ratio_pooled((double)row->m.sum_zh, (double)row->m.sum_en);

    if (fam->samples == 0) {
        snprintf(fam->provider, sizeof(fam->provider), "%s", row->provider);
        fam->min_r = r;
        fam->max_r = r;
    } else {
        if (r < fam->min_r)
            fam->min_r = r;
        if (r > fam->max_r)
            fam->max_r = r;
    }
    fam->sum_zh += (double)row->m.sum_zh;
    fam->sum_en += (double)row->m.sum_en;
    fam->samples += row->m.pairs;
}

airy_err_t airy_language_policy_calibrate_all(airy_language_policy_t *lp, uint32_t *out_count)
{
    if (!lp)
        return AIRY_EINVAL;

    if (!lp->llm_socket[0]) {
        if (out_count)
            *out_count = 0;
        return AIRY_ERR_NOT_FOUND;
    }

    cal_model_t *models = NULL;
    size_t count = 0;
    if (rpc_list_models(lp->llm_socket, &models, &count) != 0) {
        if (out_count)
            *out_count = 0;
        return AIRY_ERR_NOT_FOUND;
    }

    cal_row_t *rows = AIRY_CALLOC(count, sizeof(cal_row_t));
    cal_fam_t *fams = AIRY_CALLOC(count, sizeof(cal_fam_t));
    size_t nfam = 0;
    uint32_t ok = 0;

    if (!rows || !fams) {
        AIRY_FREE(rows);
        AIRY_FREE(fams);
        cal_models_free(models, count);
        if (out_count)
            *out_count = 0;
        return AIRY_ERR_OVERFLOW;
    }

    /* 回合一：逐模型采样，按族池化 */
    for (size_t i = 0; i < count; i++) {
        if (cal_should_stop(lp))
            break; /* 停机请求：放弃剩余模型，回合上界受控 */
        rows[i].name = models[i].name;
        rows[i].provider = models[i].provider;
        snprintf(rows[i].family, sizeof(rows[i].family), "%s", "Other");
        family_from_model(rows[i].name,
                          rows[i].provider[0] ? rows[i].provider : NULL,
                          rows[i].family, sizeof(rows[i].family));
        if (cal_measure(lp->llm_socket, rows[i].name, &rows[i].m) != 0) {
            rows[i].ok = 0;
            continue;
        }
        rows[i].ok = 1;
        cal_fam_t *fam = fam_find(fams, nfam, rows[i].family);
        if (!fam && nfam < count) {
            fam = &fams[nfam++];
            snprintf(fam->family, sizeof(fam->family), "%s", rows[i].family);
        }
        if (fam)
            fam_add(fam, &rows[i]);
    }

    /* 回合二：以族合并事实回写成员画像 */
    for (size_t i = 0; i < count; i++) {
        if (!rows[i].ok || cal_should_stop(lp))
            continue;
        cal_fam_t *fam = fam_find(fams, nfam, rows[i].family);
        if (!fam || fam->samples == 0)
            continue;

        double ratio = cal_ratio_pooled(fam->sum_zh, fam->sum_en);
        if (ratio <= 0.0)
            continue;
        double dev = fam->max_r > 0.0 ? (fam->max_r - fam->min_r) / fam->max_r : 0.25;

        char provider[64] = "";
        double ratio_high = lp->ratio_high;
        double ratio_low = lp->ratio_low;
        airy_model_profile_t old;
        if (airy_language_policy_get_profile(lp, rows[i].name, &old) == AIRY_EOK) {
            snprintf(provider, sizeof(provider), "%s", old.provider);
            if (old.ratio_high > 0.0)
                ratio_high = old.ratio_high;
            if (old.ratio_low > 0.0)
                ratio_low = old.ratio_low;
        }
        if (rows[i].provider[0])
            snprintf(provider, sizeof(provider), "%s", rows[i].provider);

        airy_model_profile_t p;
        AIRY_MEMSET(&p, 0, sizeof(p));
        snprintf(p.model_id, sizeof(p.model_id), "%s", rows[i].name);
        snprintf(p.provider, sizeof(p.provider), "%s", provider);
        snprintf(p.family, sizeof(p.family), "%s", fam->family);
        p.native_lang = infer_native_lang(fam->family, provider, ratio);
        p.lang_ratio = ratio;
        p.lang_confidence = cal_confidence(fam->samples, dev);
        p.ratio_high = ratio_high;
        p.ratio_low = ratio_low;
        p.calibrated_at = (uint64_t)time(NULL);
        if (lang_prof_store(lp, &p, fam->samples) == AIRY_EOK)
            ok++;
    }

    if (ok > 0) {
        airy_mtx_lock(&lp->prof_lock);
        lp->calibrate_count += ok;
        airy_mtx_unlock(&lp->prof_lock);
    }

    AIRY_FREE(rows);
    AIRY_FREE(fams);
    cal_models_free(models, count);

    if (out_count)
        *out_count = ok;
    return ok > 0 ? AIRY_EOK : AIRY_ERR_NOT_FOUND;
}
