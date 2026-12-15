/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file profile_store.c
 * @brief 推理语言策略：模型画像持久化与读写域。
 *
 * JSON 画像文件（$AIRY_DATA_DIR/agentrt/lang/profiles.json）加载/保存与
 * 画像登记：load 采用 all-or-nothing 语义，越界整批拒绝；save 在锁内
 * 仅做纯内存遍历快照，文件 I/O 留在锁外，防止锁内磁盘等待拖住请求路径。
 */

#include "language_policy.h"
#include "canonical.h"
#include "airy_memory.h"
#include "platform.h"
#include "error.h"

#ifdef AIRY_HAS_CJSON
#include <cjson/cJSON.h>
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *language_policy_profiles_path(const struct airy_language_policy *lp)
{
    return lp->profiles_path[0] ? lp->profiles_path : NULL;
}

/* 从 JSON 加载画像到策略实例。all-or-nothing：坏 JSON 或条目数超出
 * AIRY_LANG_PROFILE_MAX 时整批拒绝并返回错误，不部分接受（B6-1）——
 * 防止越界静默截断后随 save 重写文件造成画像永久丢失。 */
int profiles_load(struct airy_language_policy *lp)
{
    const char *path = language_policy_profiles_path(lp);
    if (!path)
        return AIRY_EOK;

    FILE *fp = fopen(path, "rb");
    if (!fp)
        return AIRY_EOK; /* 首次启动无持久化文件属正常 */
    char buf[8192];
    size_t n = fread(buf, 1, sizeof(buf) - 1, fp);
    fclose(fp);
    buf[n] = '\0';

#ifndef AIRY_HAS_CJSON
    (void)buf;
    return AIRY_EOK;
#else
    cJSON *root = cJSON_Parse(buf);
    if (!root)
        return AIRY_EINVAL;
    cJSON *arr = cJSON_GetObjectItemCaseSensitive(root, "profiles");
    if (!cJSON_IsArray(arr)) {
        cJSON_Delete(root);
        return AIRY_EINVAL;
    }
    cJSON *item = NULL;
    cJSON_ArrayForEach(item, arr) {
        if (lp->profile_count >= AIRY_LANG_PROFILE_MAX) {
            /* 越界 fail-fast（V6.2）：整批拒绝，保留原文件待修复 */
            lp->profile_count = 0;
            cJSON_Delete(root);
            return AIRY_EOVERFLOW;
        }
        cJSON *mid = cJSON_GetObjectItemCaseSensitive(item, "model_id");
        cJSON *ratio = cJSON_GetObjectItemCaseSensitive(item, "lang_ratio");
        cJSON *conf = cJSON_GetObjectItemCaseSensitive(item, "lang_confidence");
        cJSON *rhi = cJSON_GetObjectItemCaseSensitive(item, "ratio_high");
        cJSON *rlo = cJSON_GetObjectItemCaseSensitive(item, "ratio_low");
        cJSON *nl = cJSON_GetObjectItemCaseSensitive(item, "native_lang");
        cJSON *prov = cJSON_GetObjectItemCaseSensitive(item, "provider");
        cJSON *fam = cJSON_GetObjectItemCaseSensitive(item, "family");
        cJSON *cal = cJSON_GetObjectItemCaseSensitive(item, "calibrated_at");
        cJSON *samp = cJSON_GetObjectItemCaseSensitive(item, "lang_samples");
        if (!cJSON_IsString(mid) || !mid->valuestring)
            continue;
        size_t idx = lp->profile_count++;
        airy_model_profile_t *p = &lp->profiles[idx];
        /* 旧版持久化无本字段（真实样本量未知）→ 记 0，统计侧按样本不足
         * 呈现，不用「假定充足」掩盖未知。 */
        lp->prof_samples[idx] =
            cJSON_IsNumber(samp) && samp->valuedouble > 0
                ? (uint32_t)samp->valuedouble
                : 0;
        snprintf(p->model_id, sizeof(p->model_id), "%s", mid->valuestring);
        snprintf(p->provider, sizeof(p->provider), "%s",
                 cJSON_IsString(prov) && prov->valuestring ? prov->valuestring : "");
        snprintf(p->family, sizeof(p->family), "%s",
                 cJSON_IsString(fam) && fam->valuestring ? fam->valuestring : "");
        p->native_lang = (cJSON_IsString(nl) && nl->valuestring &&
                          strcmp(nl->valuestring, "zh") == 0)
                             ? AIRY_LANG_ZH
                             : AIRY_LANG_EN;
        p->lang_ratio = cJSON_IsNumber(ratio) ? ratio->valuedouble : 1.0;
        p->lang_confidence = cJSON_IsNumber(conf) ? conf->valuedouble : 0.9;
        /* 阈值同源（V6.3）：旧版持久化无阈值字段时以策略种子填充 */
        p->ratio_high =
            cJSON_IsNumber(rhi) && rhi->valuedouble > 0.0
                ? rhi->valuedouble
                : lp->ratio_high;
        p->ratio_low =
            cJSON_IsNumber(rlo) && rlo->valuedouble > 0.0 ? rlo->valuedouble
                                                          : lp->ratio_low;
        p->calibrated_at = cJSON_IsNumber(cal) ? (uint64_t)cal->valuedouble : 0;
    }
    cJSON_Delete(root);
    return AIRY_EOK;
#endif
}

/* 持久化画像到 JSON 文件。锁内仅做纯内存遍历（快照语义），文件 I/O
 * 留在锁外（B6-2：防止锁内磁盘等待拖住请求路径）。 */
int profiles_save(struct airy_language_policy *lp)
{
    const char *path = language_policy_profiles_path(lp);
    if (!path)
        return -1;

#ifdef AIRY_HAS_CJSON
    cJSON *root = cJSON_CreateObject();
    if (!root)
        return -1;
    cJSON_AddNumberToObject(root, "version", 2);
    cJSON *arr = cJSON_AddArrayToObject(root, "profiles");
    airy_mtx_lock(&lp->prof_lock);
    for (size_t i = 0; i < lp->profile_count; i++) {
        const airy_model_profile_t *p = &lp->profiles[i];
        cJSON *item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "model_id", p->model_id);
        cJSON_AddStringToObject(item, "provider", p->provider);
        cJSON_AddStringToObject(item, "family", p->family);
        cJSON_AddStringToObject(item, "native_lang",
                                p->native_lang == AIRY_LANG_ZH ? "zh" : "en");
        cJSON_AddNumberToObject(item, "lang_ratio", p->lang_ratio);
        cJSON_AddNumberToObject(item, "lang_confidence", p->lang_confidence);
        cJSON_AddNumberToObject(item, "ratio_high", p->ratio_high);
        cJSON_AddNumberToObject(item, "ratio_low", p->ratio_low);
        cJSON_AddNumberToObject(item, "calibrated_at", (double)p->calibrated_at);
        cJSON_AddNumberToObject(item, "lang_samples", (double)lp->prof_samples[i]);
        cJSON_AddItemToArray(arr, item);
    }
    airy_mtx_unlock(&lp->prof_lock);
    char *json = cJSON_Print(root);
    cJSON_Delete(root);
    if (!json)
        return -1;

    /* 确保目录存在（agentrt/lang/） */
    const char *slash = strrchr(path, '/');
    if (slash && slash != path) {
        char dir[512];
        size_t dlen = (size_t)(slash - path);
        if (dlen < sizeof(dir)) {
            AIRY_MEMCPY(dir, path, dlen);
            dir[dlen] = '\0';
            airy_mkdir_p(dir);
        }
    }

    FILE *fp = fopen(path, "wb");
    if (!fp) {
        AIRY_FREE(json);
        return -1;
    }
    fputs(json, fp);
    fclose(fp);
    AIRY_FREE(json);
    return 0;
#else
    (void)path;
    return -1;
#endif
}

airy_err_t lang_prof_store(struct airy_language_policy *lp,
                          const airy_model_profile_t *profile, uint32_t samples)
{
    if (!lp || !profile)
        return AIRY_EINVAL;

    airy_mtx_lock(&lp->prof_lock);
    airy_model_profile_t *dst = NULL;
    size_t idx = lp->profile_count;
    for (size_t i = 0; i < lp->profile_count; i++) {
        if (strcmp(lp->profiles[i].model_id, profile->model_id) == 0) {
            dst = &lp->profiles[i];
            idx = i;
            break;
        }
    }
    if (!dst && lp->profile_count >= AIRY_LANG_PROFILE_MAX) {
        airy_mtx_unlock(&lp->prof_lock);
        return AIRY_EOVERFLOW;
    }
    if (!dst) {
        dst = &lp->profiles[lp->profile_count++];
        idx = lp->profile_count - 1;
    }
    *dst = *profile;
    lp->prof_samples[idx] = samples;
    airy_mtx_unlock(&lp->prof_lock);

    /* 持久化在锁外执行（save 内部自行加锁快照），避免锁内文件 I/O */
    profiles_save(lp);
    return AIRY_EOK;
}

airy_err_t airy_language_policy_set_profile(airy_language_policy_t *lp,
                                         const airy_model_profile_t *profile)
{
    /* 公开写入无样本上下文：样本量记 0（未知），统计侧按样本不足呈现，
     * 不伪造「已充足」。校准器内部走 lang_prof_store 显式登记实测量。 */
    return lang_prof_store(lp, profile, 0);
}

airy_err_t airy_language_policy_get_profile(airy_language_policy_t *lp, const char *model_id,
                                         airy_model_profile_t *out)
{
    if (!lp || !model_id || !out)
        return AIRY_EINVAL;

    airy_mtx_lock(&lp->prof_lock);
    for (size_t i = 0; i < lp->profile_count; i++) {
        if (strcmp(lp->profiles[i].model_id, model_id) == 0) {
            *out = lp->profiles[i];
            airy_mtx_unlock(&lp->prof_lock);
            return AIRY_EOK;
        }
    }
    airy_mtx_unlock(&lp->prof_lock);
    return AIRY_ERR_NOT_FOUND;
}
