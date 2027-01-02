// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file test_cupolas_rpc_auth.c
 * @brief cupolas_d 管理面 RPC 凭据与主体推导真实性测试（B5-06）。
 *
 * 判据：
 *  - 无凭据/伪造凭据调用管理方法被拒，主体推导为 anonymous
 *  - 非管理能力凭据（含无能力位旧凭据）不得通过管理面校验
 *  - 携带 cap:cupolas.admin 的 gateway 凭据通过，主体推导为 gateway
 *  - 管理命令 add_rule 落审计（审计计数增长），缺主体一律拒绝
 */

#include "cupolas.h"
#include "cupolas_service.h"
#include "cupolas_rpc_auth.h"
#include "daemon_rpc_auth.h"
#include "daemon_security_dome.h"
#include "error.h"
#include "airy_memory.h"

#include <cjson/cJSON.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <unistd.h>
#else
#include <direct.h>
#include <process.h>
#endif

#define TEST_OK()                                                       \
    do {                                                                \
        printf("  %-46s ... ok\n", __func__);                           \
        return 0;                                                       \
    } while (0)

#define TEST_ASSERT(cond, msg)                                          \
    do {                                                                \
        if (!(cond)) {                                                  \
            printf("  %-46s ... FAIL: %s\n", __func__, msg);            \
            return -1;                                                  \
        }                                                               \
    } while (0)

static cupolas_service_t *g_svc;

static int t_no_cred(void)
{
    cJSON *p = cJSON_CreateObject();
    TEST_ASSERT(p != NULL, "json alloc");
    TEST_ASSERT(cupauth_admin(p) == 0, "missing credential accepted");
    TEST_ASSERT(strcmp(cupauth_subject(p), "anonymous") == 0, "subject not anonymous");
    cJSON_AddStringToObject(p, "_gw_tok", "bogus-token");
    TEST_ASSERT(cupauth_admin(p) == 0, "forged credential accepted");
    cJSON_Delete(p);
    TEST_OK();
}

static int t_wrong_cap(void)
{
    cJSON *p = cJSON_CreateObject();
    char *tok = rpc_gw_make();
    TEST_ASSERT(p != NULL && tok != NULL, "setup");
    cJSON_AddStringToObject(p, "_gw_tok", tok);
    AIRY_FREE(tok);
    TEST_ASSERT(cupauth_admin(p) == 0, "unscoped credential accepted");
    TEST_ASSERT(strcmp(cupauth_subject(p), "anonymous") == 0,
                "unscoped credential derived a subject");
    cJSON_Delete(p);

    p = cJSON_CreateObject();
    tok = rpc_gw_make_cap("cap:cupolas.call");
    TEST_ASSERT(p != NULL && tok != NULL, "base cap mint");
    cJSON_AddStringToObject(p, "_gw_tok", tok);
    AIRY_FREE(tok);
    TEST_ASSERT(cupauth_admin(p) == 0, "base capability passed admin guard");
    TEST_ASSERT(strcmp(cupauth_subject(p), "gateway") == 0,
                "base capability did not authenticate caller");
    cJSON_Delete(p);

    p = cJSON_CreateObject();
    tok = rpc_gw_make_cap("cap:other.perm");
    TEST_ASSERT(p != NULL && tok != NULL, "cap mint");
    cJSON_AddStringToObject(p, "_gw_tok", tok);
    AIRY_FREE(tok);
    TEST_ASSERT(cupauth_admin(p) == 0, "wrong capability accepted");
    cJSON_Delete(p);
    TEST_OK();
}

static int t_admin_audit(void)
{
    cJSON *p = cJSON_CreateObject();
    char *tok = rpc_gw_make_cap("cap:cupolas.admin");
    TEST_ASSERT(p != NULL && tok != NULL, "setup");
    cJSON_AddStringToObject(p, "_gw_tok", tok);
    AIRY_FREE(tok);
    TEST_ASSERT(cupauth_admin(p) == 1, "admin capability rejected");
    TEST_ASSERT(strcmp(cupauth_subject(p), "gateway") == 0, "subject not derived");

    cupolas_add_rule_params_t add = {.agent_id = "tadmin",
                                     .action = "read",
                                     .resource = "res-b506",
                                     .allow = 1,
                                     .priority = 5,
                                     .actor = cupauth_subject(p)};
    cupolas_add_rule_result_t res = {0};
    uint64_t before = 0;
    uint64_t after = 0;
    uint64_t failed = 0;

    TEST_ASSERT(cup_audit_stats(&before, &failed) == 0, "stats before");
    TEST_ASSERT(cupolas_service_add_rule(g_svc, &add, &res) == AIRY_SUCCESS && res.added == 1,
                "authorized add_rule failed");
    TEST_ASSERT(cupolas_service_audit_flush(g_svc, "gateway") == AIRY_SUCCESS, "audit flush");
    TEST_ASSERT(cup_audit_stats(&after, &failed) == 0 && after > before, "audit record missing");

    add.actor = NULL;
    TEST_ASSERT(cupolas_service_add_rule(g_svc, &add, &res) == AIRY_ERR_PERMISSION_DENIED,
                "missing actor accepted");
    cJSON_Delete(p);
    TEST_OK();
}

int main(void)
{
#ifdef _WIN32
    char home[512];
    const char *tmp = getenv("TEMP");
    snprintf(home, sizeof(home), "%s\\airy-cupolas-auth-%u", tmp ? tmp : ".",
             (unsigned)_getpid());
    _mkdir(home);
    _putenv_s("AIRY_HOME", home);
    _putenv_s("AIRY_VAULT_PASSWORD", "");
    _putenv_s("AIRY_ALLOW_EMPTY_VAULT", "1");
#else
    char home[] = "/tmp/airy-cupolas-auth-XXXXXX";
    if (mkdtemp(home)) {
        setenv("AIRY_HOME", home, 1);
    }
    unsetenv("AIRY_VAULT_PASSWORD");
    setenv("AIRY_ALLOW_EMPTY_VAULT", "1", 1);
#endif
    if (daemon_dome_init("cupolas_d") != AIRY_OK) {
        printf("daemon_dome_init failed\n");
        return 1;
    }
    g_svc = cupolas_service_create(NULL);
    if (!g_svc) {
        printf("cupolas_service_create failed\n");
        return 1;
    }

    int rc = 0;
    rc |= t_no_cred();
    rc |= t_wrong_cap();
    rc |= t_admin_audit();
    cupolas_service_destroy(g_svc);
    daemon_dome_cleanup();
    return rc == 0 ? 0 : 1;
}
