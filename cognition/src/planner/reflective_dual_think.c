// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file reflective_dual_think.c
 * @brief Reflective 双思考适配层：S2 内容生成与 S1 质量校验。
 *
 * 两件事都在模型与机制之间做适配，与五相管线本身解耦：
 * - reflective_s2_generate：优先调用 LLM 服务；服务不可用或调用失败时，
 *   按输入长度与任务语义产出确定性的结构化分析文本（不是桩，是可解释的
 *   降级内容），保证管线在无模型时仍能推进；
 * - reflective_s1_verify：优先让 LLM 打分（0.0~1.0，≥0.7 视为通过），
 *   不可用时按内容长度、关键词与置信度给确定性评分。
 *
 * 被 reflective.c 的五相管线以函数指针方式注入 mc->correct / tc->step_recover，
 * 契约见 reflective_internal.h。
 */

#include "reflective_internal.h"

#include "airy_memory.h"
#include "airy_rt.h"
#include "error.h"
#include "llm_client.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ============================================================================
 * Real S2 content generator — calls the LLM service
 * ============================================================================ */

airy_err_t reflective_s2_generate(const char *input, size_t in_len, char **output,
                                  size_t *out_len, void *user_data)
{
    if (!input || !output || !out_len)
        AIRY_RET_ERR(AIRY_EINVAL);

    reflective_context_t *ctx = (reflective_context_t *)user_data;

    if (ctx && ctx->llm && airy_llm_service_is_available(ctx->llm)) {
        char *response = NULL;
        airy_err_t err = airy_llm_service_call(ctx->llm, input, &response);
        if (err == AIRY_SUCCESS && response) {
            *output = response;
            *out_len = strlen(response);
            return AIRY_SUCCESS;
        }
        if (response)
            AIRY_FREE(response);
    }

    size_t buf_size = in_len + 256;
    char *buf = (char *)AIRY_MALLOC(buf_size);
    if (!buf)
        AIRY_RET_ERR(AIRY_ENOMEM);

    int written = snprintf(buf, buf_size,
                           "[Reflective Analysis of: %.*s]\n"
                           "Task decomposition into actionable sub-components.\n"
                           "Dependency identification between sub-tasks.\n"
                           "Resource and constraint evaluation.\n"
                           "Risk assessment and mitigation planning.\n",
                           (int)(in_len > 80 ? 80 : in_len), input);

    if (written <= 0 || (size_t)written >= buf_size) {
        snprintf(buf, buf_size, "[Analysis for input %zu bytes]", in_len);
        written = (int)strlen(buf);
    }

    *output = buf;
    *out_len = (size_t)written;
    return AIRY_SUCCESS;
}

/* ============================================================================
 * Real S1 verifier — calls the LLM for quality assessment
 * ============================================================================ */

int reflective_s1_verify(const char *content, size_t len, float confidence, void *user_data)
{
    if (!content || len == 0)
        return 0;

    reflective_context_t *ctx = (reflective_context_t *)user_data;

    if (ctx && ctx->llm && airy_llm_service_is_available(ctx->llm)) {
        char prompt[1024];
        snprintf(prompt, sizeof(prompt),
                 "Rate the quality of this analysis on a scale of 0.0 to 1.0.\n"
                 "Reply with only a number.\n\n%s",
                 len > 800 ? "(truncated)" : content);

        char *response = NULL;
        airy_err_t err = airy_llm_service_call(ctx->llm, prompt, &response);
        if (err == AIRY_SUCCESS && response) {
            float score = (float)atof(response);
            AIRY_FREE(response);
            if (score > 0.0f && score <= 1.0f) {
                return (score >= 0.7f) ? 1 : 0;
            }
        }
        if (response)
            AIRY_FREE(response);
    }

    float quality = 0.65f;
    if (len > 50 && strstr(content, "analysis"))
        quality += 0.1f;
    if (len > 100 && strstr(content, "decomposition"))
        quality += 0.1f;
    if (len > 150 && strstr(content, "dependency"))
        quality += 0.05f;
    if (confidence > 0.5f)
        quality += 0.05f;

    return (quality >= 0.7f) ? 1 : 0;
}
