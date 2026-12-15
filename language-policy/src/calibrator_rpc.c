/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file calibrator_rpc.c
 * @brief 推理语言策略：校准 RPC 测量域（llm_d count_tokens / list_models）。
 *
 * 经 llm_d 的 count_tokens RPC 对中英文对齐样本计数并导出族合并比率与
 * 置信度；经 list_models RPC 获取模型名与其真实 provider 声明。IPC 抽象
 * 表缺失或 RPC 超时（AIRY_LANG_RPC_TIMEOUT_MS）一律降级返回错误，由上层
 * 策略退回启发式决策。
 */

#include "language_policy.h"
#include "canonical.h"
#include "airy_memory.h"
#include "platform.h"
#include "airy_ipc_ops.h"
#include "error.h"

#ifdef AIRY_HAS_CJSON
#include <cjson/cJSON.h>
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define AIRY_LANG_RPC_TIMEOUT_MS 5000

/* 原生语言推断：Qwen 系中文；DeepSeek-V3 中文；其余默认英文（多数模型
 * 英文训练数据占比更高）。family/provider 取自 llm_d list_models。 */
airy_lang_t infer_native_lang(const char *family, const char *provider,
                              double ratio)
{
    if (family && (strstr(family, "Qwen") || strstr(family, "QWEN")))
        return AIRY_LANG_ZH;
    if (family && strstr(family, "DeepSeek") && strstr(family, "V3"))
        return AIRY_LANG_ZH;
    if (provider && strstr(provider, "deepseek"))
        return ratio < 1.3 ? AIRY_LANG_ZH : AIRY_LANG_EN;
    if (provider && strstr(provider, "qwen"))
        return AIRY_LANG_ZH;
    return AIRY_LANG_EN;
}

void family_from_model(const char *model, const char *provider,
                       char *out, size_t out_sz)
{
    if (model && (strstr(model, "gpt") || strstr(model, "GPT"))) {
        snprintf(out, out_sz, "GPT");
    } else if (model && (strstr(model, "claude") || strstr(model, "Claude"))) {
        snprintf(out, out_sz, "Claude");
    } else if (model && (strstr(model, "deepseek") || strstr(model, "DeepSeek"))) {
        snprintf(out, out_sz, "DeepSeek");
    } else if (model && (strstr(model, "qwen") || strstr(model, "Qwen"))) {
        snprintf(out, out_sz, "Qwen");
    } else if (model && (strstr(model, "llama") || strstr(model, "Llama"))) {
        snprintf(out, out_sz, "Llama");
    } else if (provider && provider[0]) {
        snprintf(out, out_sz, "%s", provider);
    } else {
        snprintf(out, out_sz, "Other");
    }
}

/* 分词族映射（产品侧策略）：机制核只识别 generic|bpe|spm|uniform，
 * 模型名到算法族的归属属于策略，随产品发布。 */
static const char *token_family_of(const char *model)
{
    if (!model)
        return "generic";
    if (strstr(model, "gpt-4") || strstr(model, "gpt-4o") ||
        strstr(model, "gpt-35") || strstr(model, "gpt-3.5"))
        return "bpe";
    if (strstr(model, "claude") || strstr(model, "Claude"))
        return "uniform";
    if (strstr(model, "llama") || strstr(model, "Llama") ||
        strstr(model, "vicuna") || strstr(model, "alpaca"))
        return "spm";
    return "generic";
}

double cal_ratio_pooled(double sum_zh, double sum_en)
{
    if (!(sum_en > 0.0))
        return 0.0;
    return sum_zh / sum_en;
}

double cal_confidence(uint32_t samples, double dev)
{
    if (samples < AIRY_LANG_MIN_SAMPLES)
        return 0.0;
    if (dev < 0.0)
        dev = 0.0;
    if (dev > 0.25)
        dev = 0.25;
    return 1.0 - 2.0 * dev;
}

/* 单模型测量：主样本必成，备用样本失败时按单样本计（pairs=1），
 * 离散度以封顶值表达——样本量交由 cal_confidence 显式判定充足性。 */
static int rpc_count_tokens(const char *socket, const char *model, const char *text,
                            int64_t *out_tokens);

int cal_measure(const char *socket, const char *model, cal_meas_t *m)
{
    int64_t zh1 = 0, en1 = 0, zh2 = 0, en2 = 0;

    if (rpc_count_tokens(socket, model, AIRY_LANG_ZH_SAMPLE1, &zh1) != 0 ||
        rpc_count_tokens(socket, model, AIRY_LANG_EN_SAMPLE1, &en1) != 0 ||
        en1 <= 0)
        return -1;

    AIRY_MEMSET(m, 0, sizeof(*m));
    m->sum_zh = zh1;
    m->sum_en = en1;
    m->pairs = 1;
    m->dev = 0.25;

    if (rpc_count_tokens(socket, model, AIRY_LANG_ZH_SAMPLE2, &zh2) != 0 ||
        rpc_count_tokens(socket, model, AIRY_LANG_EN_SAMPLE2, &en2) != 0 ||
        en2 <= 0)
        return 0;

    m->sum_zh += zh2;
    m->sum_en += en2;
    m->pairs = 2;

    double r1 = (double)zh1 / (double)en1;
    double r2 = (double)zh2 / (double)en2;
    double hi = r1 > r2 ? r1 : r2;
    double lo = r1 < r2 ? r1 : r2;
    m->dev = hi > 0.0 ? (hi - lo) / hi : 0.25;
    return 0;
}

/* 经 llm_d count_tokens RPC 统计文本 token 数（按声明的分词族计数）。 */
static int rpc_count_tokens(const char *socket, const char *model, const char *text,
                            int64_t *out_tokens)
{
    char params[1024];
    int n = snprintf(params, sizeof(params),
                     "{\"family\":\"%s\",\"model\":\"%s\",\"text\":\"%s\"}",
                     token_family_of(model), model ? model : "", text);
    if (n < 0 || (size_t)n >= sizeof(params))
        return -1;

    /* The RPC client comes from the injected IPC ops table
     * (svc_common); degrade gracefully when absent. */
    const airy_ipc_ops_t *ipc_ops = are_ops_get_ipc();
    if (!ipc_ops || !ipc_ops->rpc_call)
        return -1;

    char *result = NULL;
    int rc = ipc_ops->rpc_call(socket, "count_tokens", params, &result,
                               AIRY_LANG_RPC_TIMEOUT_MS);
    if (rc != 0 || !result)
        return -1;

#ifdef AIRY_HAS_CJSON
    cJSON *root = cJSON_Parse(result);
    AIRY_FREE(result);
    if (!root)
        return -1;
    cJSON *tok = cJSON_GetObjectItemCaseSensitive(root, "tokens");
    int64_t tokens = (tok && cJSON_IsNumber(tok)) ? (int64_t)tok->valuedouble : -1;
    cJSON_Delete(root);
#else
    /* 无 cJSON：手写扫描 {"tokens":123} */
    int64_t tokens = -1;
    const char *key = strstr(result, "\"tokens\"");
    if (key) {
        const char *colon = strchr(key, ':');
        if (colon)
            tokens = strtoll(colon + 1, NULL, 10);
    }
    AIRY_FREE(result);
#endif

    if (tokens < 0)
        return -1;
    *out_tokens = tokens;
    return 0;
}

/* 经 llm_d list_models RPC 获取模型名与其真实 provider（D-3：provider
 * 必须回填上游声明，不再留空或继承旧画像的过期值）。 */
void cal_models_free(cal_model_t *ms, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        AIRY_FREE(ms[i].name);
        AIRY_FREE(ms[i].provider);
    }
    AIRY_FREE(ms);
}

int rpc_list_models(const char *socket, cal_model_t **out_models, size_t *out_count)
{
    /* The RPC client comes from the injected IPC ops table
     * (svc_common); degrade gracefully when absent. */
    const airy_ipc_ops_t *ipc_ops = are_ops_get_ipc();
    if (!ipc_ops || !ipc_ops->rpc_call)
        return -1;

    char *result = NULL;
    int rc = ipc_ops->rpc_call(socket, "list_models", "{}", &result,
                               AIRY_LANG_RPC_TIMEOUT_MS);
    if (rc != 0 || !result)
        return -1;

    cal_model_t *models = NULL;
    size_t count = 0;

#ifdef AIRY_HAS_CJSON
    cJSON *root = cJSON_Parse(result);
    AIRY_FREE(result);
    if (!root)
        return -1;
    cJSON *arr = cJSON_GetObjectItemCaseSensitive(root, "models");
    if (cJSON_IsArray(arr)) {
        cJSON *item = NULL;
        size_t cap = 0;
        cJSON_ArrayForEach(item, arr) {
            cJSON *name = cJSON_GetObjectItemCaseSensitive(item, "name");
            cJSON *prov = cJSON_GetObjectItemCaseSensitive(item, "provider");
            if (!cJSON_IsString(name) || !name->valuestring)
                continue;
            if (count >= AIRY_LANG_PROFILE_MAX) {
                /* 越界 fail-fast（B6-1）：模型数超出画像容量，整批拒绝 */
                cal_models_free(models, count);
                models = NULL;
                count = 0;
                cJSON_Delete(root);
                return -1;
            }
            if (count == cap) {
                cap = cap == 0 ? 8 : cap * 2;
                cal_model_t *tmp = AIRY_REALLOC(models, cap * sizeof(cal_model_t));
                if (!tmp)
                    break;
                models = tmp;
            }
            models[count].name = AIRY_STRDUP(name->valuestring);
            models[count].provider =
                (cJSON_IsString(prov) && prov->valuestring)
                    ? AIRY_STRDUP(prov->valuestring)
                    : AIRY_STRDUP("");
            if (!models[count].name || !models[count].provider) {
                AIRY_FREE(models[count].name);
                AIRY_FREE(models[count].provider);
                break;
            }
            count++;
        }
    }
    cJSON_Delete(root);
#else
    (void)models;
    (void)count;
#endif

    *out_models = models;
    *out_count = count;
    return (count > 0) ? 0 : -1;
}
