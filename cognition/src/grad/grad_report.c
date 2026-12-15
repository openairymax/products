// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file grad_report.c
 * @brief GRAD 协调器域——轮次 JSON 序列化与 C 判据模板补丁组装。
 */

#include "grad_coord.h"
#include "airy_memory.h"

#include <stdio.h>
#include <string.h>

#ifdef AIRY_HAS_CJSON
#include <cjson/cJSON.h>
#endif

airy_err_t airy_grad_round_to_json(const airy_grad_round_t *round, char **out_json)
{
    if (!round || !out_json)
        return AIRY_EINVAL;
    *out_json = NULL;

#ifdef AIRY_HAS_CJSON
    cJSON *root = cJSON_CreateObject();
    if (!root)
        return AIRY_ENOMEM;
    cJSON_AddNumberToObject(root, "iteration", (double)round->iteration);
    cJSON_AddNumberToObject(root, "error", (double)round->error);
    cJSON_AddStringToObject(root, "error_desc", round->error_desc);
    cJSON_AddStringToObject(root, "affected_node", round->affected_node);
    cJSON_AddNumberToObject(root, "verified_scope", (double)round->verified_scope);
    cJSON_AddNumberToObject(root, "total_nodes", (double)round->total_nodes);
    if (round->patch_json)
        cJSON_AddStringToObject(root, "patch", round->patch_json);
    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!json)
        return AIRY_ENOMEM;
    *out_json = json;
    return AIRY_SUCCESS;
#else
    size_t cap = 512 + (round->patch_json ? strlen(round->patch_json) : 0);
    char *buf = (char *)AIRY_MALLOC(cap);
    if (!buf)
        return AIRY_ENOMEM;
    int n = snprintf(buf, cap,
                     "{\"iteration\":%u,\"error\":%d,\"error_desc\":\"%s\","
                     "\"affected_node\":\"%s\",\"verified_scope\":%u,"
                     "\"total_nodes\":%u%s%s}",
                     (unsigned)round->iteration, (int)round->error, round->error_desc,
                     round->affected_node, (unsigned)round->verified_scope,
                     (unsigned)round->total_nodes, round->patch_json ? ",\"patch\":" : "",
                     round->patch_json ? round->patch_json : "");
    if (n <= 0 || (size_t)n >= cap) {
        AIRY_FREE(buf);
        return AIRY_EUNKNOWN;
    }
    *out_json = buf;
    return AIRY_SUCCESS;
#endif
}

airy_err_t airy_grad_build_patch(const airy_grad_report_t *report, uint32_t iteration,
                                 char **out_patch)
{
    if (!report || !out_patch)
        return AIRY_EINVAL;
    *out_patch = NULL;

    const char *code = grad_error_code(report->error);

    const char *suggestion = "review and fix the plan";
    switch (report->error) {
    case AIRY_GRAD_E01_CAUSAL_BREAK:
        suggestion = "insert a producer node or fix the input signature";
        break;
    case AIRY_GRAD_E02_DEADLOCK:
        suggestion = "break the dependency cycle / reorder steps";
        break;
    case AIRY_GRAD_E03_RESOURCE_OVER:
        suggestion = "reduce cost or raise budget";
        break;
    case AIRY_GRAD_E05_VERIFY_INSUFFICIENT:
        suggestion = "fill inputs/outputs/cost metadata for every node";
        break;
    case AIRY_GRAD_E04_GUARD_DRIFT:
        suggestion = "realign guard node outputs with the goal entities";
        break;
    default:
        break;
    }

    size_t cap = 768;
    char *patch = (char *)AIRY_MALLOC(cap);
    if (!patch)
        return AIRY_ENOMEM;

    int n = snprintf(patch, cap,
                     "{\"patch_id\":\"P_%02u\",\"source\":\"C_Model\","
                     "\"error_code\":\"%s\",\"affected_scope\":[\"%s\"],"
                     "\"missing_artifact\":\"%s\",\"suggestion\":\"%s\"}",
                     (unsigned)iteration, code,
                     report->affected_node[0] ? report->affected_node : "all",
                     report->missing_artifact[0] ? report->missing_artifact : "", suggestion);
    if (n <= 0 || (size_t)n >= cap) {
        AIRY_FREE(patch);
        return AIRY_EUNKNOWN;
    }

    *out_patch = patch;
    return AIRY_SUCCESS;
}
