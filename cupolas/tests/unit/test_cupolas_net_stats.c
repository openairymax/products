// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/*
 *
 * test_cupolas_net_stats.c - Network Security Statistics Wiring Tests
 *
 * 判据（0.1.21 §45.91 / Gate 53）：cupolas_net_stats_t 里的每个计数都必须
 * 在真实的决策点上自增，否则对外 RPC 报出的统计恒为初值。本用例逐条驱动
 * 真实路径（防火墙拒绝、限速配额、证书链解析失败、主机名不匹配、TLS 握手
 * 失败），断言计数与决策结果同时成立——只断言计数会漏掉「计数对了但策略
 * 没生效」，只断言策略会漏掉「策略生效但统计空转」。
 */

#include "../../src/security/cupolas_network_security.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/x509.h>

#ifndef _WIN32
#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#define NET_ASSERT(cond, name, msg)          \
    do {                                     \
        if (!(cond)) {                       \
            printf("[FAIL] %s: %s\n", name, msg); \
            fail_count++;                    \
        } else {                             \
            printf("[PASS] %s\n", name);     \
            pass_count++;                    \
        }                                    \
    } while (0)

static int fail_count;
static int pass_count;

static void reset_rule(cupolas_net_filter_rule_t *rule, const char *id, const char *host,
                       cupolas_fw_action_t action)
{
    memset(rule, 0, sizeof(*rule));
    rule->rule_id = (char *)id;
    rule->host_pattern = (char *)host;
    rule->action = action;
    rule->enabled = true;
}

static void test_firewall_blocks(void)
{
    cupolas_net_filter_rule_t rule;
    cupolas_net_stats_t stats;

    cupolas_net_reset_stats();
    reset_rule(&rule, "deny-1", "blocked.example", CUPOLAS_FW_DENY);
    NET_ASSERT(cupolas_net_add_rule(&rule) == 0, "net_rule_add_deny", "add deny rule");

    int allowed = cupolas_net_check_access("blocked.example", 443, CUPOLAS_PROTO_UDP, "outbound");
    cupolas_net_get_stats(&stats);

    NET_ASSERT(allowed == 0, "net_deny_blocks", "deny rule must intercept the connection");
    NET_ASSERT(stats.blocked_connections == 1, "net_deny_blocked_count",
               "blocked_connections must count the interception");
    NET_ASSERT(stats.firewall_blocks == 1, "net_deny_firewall_count",
               "firewall_blocks must count rule-based denial");

    cupolas_net_remove_rule("deny-1");
}

static void test_rate_limit(void)
{
    cupolas_net_filter_rule_t rule;
    cupolas_net_stats_t stats;

    cupolas_net_reset_stats();
    reset_rule(&rule, "rl-1", "limited.example", CUPOLAS_FW_RATE_LIMIT);
    rule.rate_limit = 1;
    NET_ASSERT(cupolas_net_add_rule(&rule) == 0, "net_rule_add_limit", "add rate-limit rule");

    int first = cupolas_net_check_access("limited.example", 443, CUPOLAS_PROTO_UDP, "outbound");
    int second = cupolas_net_check_access("limited.example", 443, CUPOLAS_PROTO_UDP, "outbound");
    cupolas_net_get_stats(&stats);

    NET_ASSERT(first == 1, "net_limit_first_pass", "first request inside quota must pass");
    NET_ASSERT(second == 0, "net_limit_second_block", "request over quota must be denied");
    NET_ASSERT(stats.rate_limit_hits == 1, "net_limit_hits",
               "rate_limit_hits must count the over-quota denial");
    NET_ASSERT(stats.blocked_connections == 1, "net_limit_blocked_count",
               "blocked_connections must include rate-limit denial");

    cupolas_net_remove_rule("rl-1");
}

static void test_default_deny(void)
{
    cupolas_net_stats_t stats;

    cupolas_net_reset_stats();
    int allowed = cupolas_net_check_access("unlisted.example", 443, CUPOLAS_PROTO_UDP, "outbound");
    cupolas_net_get_stats(&stats);

    NET_ASSERT(allowed == 0, "net_default_deny", "no matching allow rule must fail closed");
    NET_ASSERT(stats.blocked_connections == 1, "net_default_deny_count",
               "default deny must be counted");
    NET_ASSERT(stats.firewall_blocks == 0, "net_default_deny_not_rule",
               "default deny is not a rule block");
}

static void test_chain_parse_error(void)
{
    cupolas_net_stats_t stats;
    cupolas_cert_mode_t mode = CUPOLAS_CERT_NONE;
    const char *junk = "-----BEGIN CERTIFICATE-----\nAAAA\n-----END CERTIFICATE-----\n";

    cupolas_net_reset_stats();
    cupolas_tls_verify_cert_chain(junk, strlen(junk), &mode);
    cupolas_net_get_stats(&stats);

    NET_ASSERT(mode == CUPOLAS_CERT_REQUIRED, "net_chain_rejects", "unparsable chain must not verify");
    NET_ASSERT(stats.cert_errors == 1, "net_chain_cert_errors",
               "cert_errors must count the unparsable chain");
}

#ifndef _WIN32

static int write_self_signed(const char *path, const char *cn)
{
    EVP_PKEY_CTX *kctx = EVP_PKEY_CTX_new_id(EVP_PKEY_EC, NULL);
    if (!kctx)
        return -1;

    EVP_PKEY *key = NULL;
    X509 *cert = NULL;
    FILE *fp = NULL;
    int rc = -1;

    if (EVP_PKEY_keygen_init(kctx) <= 0 ||
        EVP_PKEY_CTX_set_ec_paramgen_curve_nid(kctx, NID_X9_62_prime256v1) <= 0 ||
        EVP_PKEY_keygen(kctx, &key) <= 0)
        goto done;

    cert = X509_new();
    if (!cert)
        goto done;

    X509_set_version(cert, 2);
    ASN1_INTEGER_set(X509_get_serialNumber(cert), 1);
    X509_gmtime_adj(X509_getm_notBefore(cert), -3600);
    X509_gmtime_adj(X509_getm_notAfter(cert), 3600);
    X509_set_pubkey(cert, key);

    X509_NAME *name = X509_get_subject_name(cert);
    if (!X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC, (const unsigned char *)cn, -1, -1, 0))
        goto done;
    X509_set_issuer_name(cert, name);

    if (!X509_sign(cert, key, EVP_sha256()))
        goto done;

    fp = fopen(path, "w");
    if (!fp)
        goto done;
    PEM_write_X509(fp, cert);
    fclose(fp);
    fp = NULL;
    rc = 0;

done:
    if (fp)
        fclose(fp);
    X509_free(cert);
    EVP_PKEY_free(key);
    EVP_PKEY_CTX_free(kctx);
    return rc;
}

static void test_hostname_mismatch(void)
{
    cupolas_net_stats_t stats;
    cupolas_cert_mode_t mode = CUPOLAS_CERT_NONE;
    char path[] = "cupolas_net_stats_cert_XXXXXX";
    int fd = mkstemp(path);
    if (fd < 0) {
        printf("[FAIL] net_cert_fixture: cannot create a temporary certificate\n");
        fail_count++;
        return;
    }
    close(fd);

    if (write_self_signed(path, "good.local") != 0) {
        printf("[FAIL] net_cert_fixture: cannot generate a self-signed certificate\n");
        fail_count++;
        unlink(path);
        return;
    }

    cupolas_net_reset_stats();
    int rc = cupolas_tls_verify_cert(path, "other.local", &mode);
    cupolas_net_get_stats(&stats);

    NET_ASSERT(rc == 0 && mode != CUPOLAS_CERT_NONE, "net_hostname_rejects",
               "a certificate issued for another host must not verify");
    NET_ASSERT(stats.hostname_mismatches == 1, "net_hostname_mismatch_count",
               "hostname_mismatches must count the mismatch");
    NET_ASSERT(stats.cert_errors == 0, "net_hostname_not_cert_error",
               "a hostname mismatch is not a certificate error");

    unlink(path);
}

static void *accept_once(void *arg)
{
    int listen_fd = *(int *)arg;
    int fd = accept(listen_fd, NULL, NULL);
    if (fd >= 0)
        close(fd);
    return NULL;
}

static void test_handshake_failure(void)
{
    cupolas_net_stats_t stats;

    int listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd < 0) {
        printf("[FAIL] net_handshake_socket: cannot create a listening socket\n");
        fail_count++;
        return;
    }

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;

    socklen_t len = sizeof(addr);
    if (bind(listen_fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(listen_fd, 1) != 0 ||
        getsockname(listen_fd, (struct sockaddr *)&addr, &len) != 0) {
        printf("[FAIL] net_handshake_socket: cannot bind the loopback listener\n");
        fail_count++;
        close(listen_fd);
        return;
    }

    pthread_t worker;
    if (pthread_create(&worker, NULL, accept_once, &listen_fd) != 0) {
        printf("[FAIL] net_handshake_socket: cannot start the accept worker\n");
        fail_count++;
        close(listen_fd);
        return;
    }

    cupolas_net_reset_stats();
    cupolas_cert_mode_t mode = CUPOLAS_CERT_NONE;
    cupolas_tls_check_connection("127.0.0.1", ntohs(addr.sin_port), &mode);
    pthread_join(worker, NULL);
    close(listen_fd);

    cupolas_net_get_stats(&stats);
    NET_ASSERT(stats.tls_handshakes == 1, "net_handshake_count",
               "an attempted handshake must be counted");
    NET_ASSERT(stats.tls_failures == 1, "net_handshake_failure_count",
               "a broken handshake must be counted as a failure");
}

#endif /* !_WIN32 */

int main(void)
{
    printf("\n========================================\n");
    printf("cupolas Network Security Statistics Tests\n");
    printf("========================================\n");

    if (cupolas_net_security_init(NULL) != 0) {
        printf("[FAIL] net_init: cannot initialise the network security module\n");
        return 1;
    }

    test_firewall_blocks();
    test_rate_limit();
    test_default_deny();
    test_chain_parse_error();
#ifndef _WIN32
    test_hostname_mismatch();
    test_handshake_failure();
#endif

    cupolas_net_security_cleanup();

    printf("\n========================================\n");
    printf("Total Passed: %d\n", pass_count);
    printf("Total Failed: %d\n", fail_count);
    printf("========================================\n");

    return fail_count > 0 ? 1 : 0;
}
