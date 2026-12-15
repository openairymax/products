// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file service_net.c
 * @brief 服务网络访问控制域：防火墙规则登记、访问判定与网络统计。
 */

#include "airy_memory.h"
#include "error.h"

#include "cupolas_service.h"
#include "service_int.h"

#include "cupolas.h"
#include "cupolas_error.h"
#include "cupolas_network_security.h"
#include "svc_logger.h"

#include <cjson/cJSON.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int parse_port_range(const char *port_str, uint16_t *start, uint16_t *end)
{
    if (!port_str || !*port_str || !start || !end)
        return -1;
    long p1 = strtol(port_str, NULL, 10);
    if (p1 < 0 || p1 > 65535)
        return -1;
    const char *dash = strchr(port_str, '-');
    if (dash) {
        long p2 = strtol(dash + 1, NULL, 10);
        if (p2 < 0 || p2 > 65535 || p2 < p1)
            return -1;
        *start = (uint16_t)p1;
        *end = (uint16_t)p2;
    } else {
        *start = (uint16_t)p1;
        *end = (uint16_t)p1;
    }
    return 0;
}

int cupolas_service_net_add_rule(cupolas_service_t *svc,
                                 const cupolas_net_add_rule_params_t *params,
                                 cupolas_net_add_rule_result_t *out)
{
    if (!svc || !params || !out)
        return AIRY_ERR_INVALID_PARAM;
    if (!params->rule_id)
        return AIRY_ERR_INVALID_PARAM;

    cupolas_net_filter_rule_t rule;
    AIRY_MEMSET(&rule, 0, sizeof(rule));
    rule.rule_id = (char *)params->rule_id;
    rule.description = (char *)(params->description ? params->description : "");
    rule.src_ip_pattern = (char *)(params->src_ip ? params->src_ip : "*");
    rule.dst_ip_pattern = (char *)(params->dst_ip ? params->dst_ip : "*");
    rule.host_pattern = NULL;
    rule.url_pattern = NULL;
    rule.protocol = (cupolas_proto_t)params->protocol;
    rule.direction = (cupolas_direction_t)params->direction;
    rule.action = (cupolas_fw_action_t)params->action;
    rule.priority = params->priority;
    rule.enabled = true;

    if (parse_port_range(params->src_port, &rule.src_port_start, &rule.src_port_end) != 0 &&
        params->src_port) {
        SVC_LOG_WARN("cupolas.net_add_rule: invalid src_port '%s'", params->src_port);
        out->added = 0;
        out->err = AIRY_ERR_INVALID_PARAM;
        return AIRY_ERR_INVALID_PARAM;
    }
    if (parse_port_range(params->dst_port, &rule.dst_port_start, &rule.dst_port_end) != 0 &&
        params->dst_port) {
        SVC_LOG_WARN("cupolas.net_add_rule: invalid dst_port '%s'", params->dst_port);
        out->added = 0;
        out->err = AIRY_ERR_INVALID_PARAM;
        return AIRY_ERR_INVALID_PARAM;
    }

    int rc = cupolas_net_add_rule(&rule);
    if (rc != 0) {
        SVC_LOG_ERROR("cupolas.net_add_rule failed: rule_id=%s rc=%d", params->rule_id, rc);
        out->added = 0;
        out->err = rc;
        return AIRY_ERR_UNKNOWN;
    }

    out->added = 1;
    out->err = 0;
    SVC_LOG_INFO("cupolas.net_add_rule: rule_id=%s proto=%d dir=%d action=%d", params->rule_id,
                 params->protocol, params->direction, params->action);
    return AIRY_SUCCESS;
}

int cupolas_service_net_check_access(cupolas_service_t *svc,
                                     const cupolas_net_check_access_params_t *params,
                                     cupolas_net_check_access_result_t *out)
{
    if (!svc || !params || !out)
        return AIRY_ERR_INVALID_PARAM;
    if (!params->host)
        return AIRY_ERR_INVALID_PARAM;

    const char *direction = params->direction ? params->direction : "outbound";
    int rc = cupolas_net_check_access(params->host, params->port, (cupolas_proto_t)params->protocol,
                                      direction);
    if (rc == 0) {
        out->allowed = 1;
    } else if (rc < 0) {

        out->allowed = 0;
        out->err = rc;
        return AIRY_ERR_PERMISSION_DENIED;
    } else {
        out->allowed = 0;
    }
    out->err = 0;
    SVC_LOG_INFO("cupolas.net_check_access: host=%s port=%u proto=%d dir=%s -> %s", params->host,
                 params->port, params->protocol, direction, out->allowed ? "allowed" : "denied");
    return AIRY_SUCCESS;
}

char *cupolas_service_net_get_stats_json(cupolas_service_t *svc)
{
    if (!svc)
        return NULL;

    cupolas_net_stats_t stats;
    AIRY_MEMSET(&stats, 0, sizeof(stats));
    int rc = cupolas_net_get_stats(&stats);
    if (rc != 0)
        return NULL;

    cJSON *obj = cJSON_CreateObject();
    if (!obj)
        return NULL;
    cJSON_AddNumberToObject(obj, "total_connections", (double)stats.total_connections);
    cJSON_AddNumberToObject(obj, "active_connections", (double)stats.active_connections);
    cJSON_AddNumberToObject(obj, "tls_handshakes", (double)stats.tls_handshakes);
    cJSON_AddNumberToObject(obj, "tls_failures", (double)stats.tls_failures);
    cJSON_AddNumberToObject(obj, "firewall_blocks", (double)stats.firewall_blocks);
    cJSON_AddNumberToObject(obj, "rate_limit_hits", (double)stats.rate_limit_hits);
    cJSON_AddNumberToObject(obj, "cert_errors", (double)stats.cert_errors);
    cJSON_AddNumberToObject(obj, "hostname_mismatches", (double)stats.hostname_mismatches);
    cJSON_AddNumberToObject(obj, "dns_queries", (double)stats.dns_queries);
    cJSON_AddNumberToObject(obj, "dns_blocked", (double)stats.dns_blocked);
    cJSON_AddNumberToObject(obj, "http_requests", (double)stats.http_requests);
    cJSON_AddNumberToObject(obj, "https_requests", (double)stats.https_requests);
    cJSON_AddNumberToObject(obj, "plaintext_blocked", (double)stats.plaintext_blocked);
    cJSON_AddNumberToObject(obj, "blocked_connections", (double)stats.blocked_connections);

    char *json = cJSON_PrintUnformatted(obj);
    cJSON_Delete(obj);
    SVC_LOG_INFO("cupolas.net_get_stats: total=%llu active=%llu",
                 (unsigned long long)stats.total_connections,
                 (unsigned long long)stats.active_connections);
    return json;
}
