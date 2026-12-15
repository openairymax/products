// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/*
 *
 * cupolas_network_security_probe.c - Network Security: TLS Connection Probe Domain
 */

/**
 * @file cupolas_network_security_probe.c
 * @brief 网络安全：对远端端点的 TLS 握手探测域。
 *
 * 承接真实连接的 TLS 握手探测与证书/主机名校验结果分类，以及 POSIX 平台
 * 上阻塞式 OpenSSL 握手期间的 SIGPIPE 屏蔽恢复逻辑。
 */

#include "cupolas_network_security_internal.h"

#ifndef _WIN32
#include <pthread.h>
#include <signal.h>
#endif

#ifndef _WIN32

/* 握手期屏蔽 SIGPIPE：对端先关连接时 SSL_connect 的写会触发它，默认处置杀进程。 */
static void net_sigpipe_restore(const sigset_t *saved)
{
    sigset_t pending, set;
    sigemptyset(&pending);
    sigemptyset(&set);
    sigaddset(&set, SIGPIPE);
    if (sigpending(&pending) == 0 && sigismember(&pending, SIGPIPE)) {
        int sig = 0;
        sigwait(&set, &sig);
    }
    pthread_sigmask(SIG_SETMASK, saved, NULL);
}

#endif /* !_WIN32 */

int cupolas_tls_check_connection(const char *hostname, uint16_t port, cupolas_cert_mode_t *result)
{
    if (!hostname || !result)
        return AIRY_ERR_UNKNOWN;

    *result = CUPOLAS_CERT_NONE;

    struct hostent *host = gethostbyname(hostname);
    if (!host) {
        *result = CUPOLAS_CERT_REQUIRED;
        return AIRY_ERR_UNKNOWN;
    }

    int sock = socket(AF_INET, SOCK_STREAM, 0);
    if (sock < 0) {
        *result = CUPOLAS_CERT_REQUIRED;
        return AIRY_ERR_UNKNOWN;
    }

    struct sockaddr_in addr;
    AIRY_MEMSET(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    /* gethostbyname may return IPv6 records (h_length=16) while sin_addr is
     * only 4 bytes; a full-length copy would overrun the stack. Only accept
     * AF_INET records with a matching length. */
    if (host->h_addrtype != AF_INET || host->h_length > (int)sizeof(addr.sin_addr)) {
#ifdef _WIN32
        closesocket(sock);
#else
        close(sock);
#endif
        *result = CUPOLAS_CERT_REQUIRED;
        return AIRY_ERR_UNKNOWN;
    }
    AIRY_MEMCPY(&addr.sin_addr, host->h_addr, host->h_length);

    int connect_result = connect(sock, (struct sockaddr *)&addr, sizeof(addr));
    if (connect_result != 0) {
#ifdef _WIN32
        closesocket(sock);
#else
        close(sock);
#endif
        *result = CUPOLAS_CERT_REQUIRED;
        return AIRY_ERR_UNKNOWN;
    }

    SSL *ssl = SSL_new(g_net_security.ssl_ctx);
    if (!ssl) {
#ifdef _WIN32
        closesocket(sock);
#else
        close(sock);
#endif
        *result = CUPOLAS_CERT_REQUIRED;
        return AIRY_ERR_UNKNOWN;
    }

    SSL_set_fd(ssl, sock);
    SSL_set_tlsext_host_name(ssl, hostname);

    /* 证书校验策略必须落到 SSL 对象上，否则 SSL_get_verify_result 永远是
     * X509_V_OK（未执行校验），"强校验"只是配置里的一个字段。 */
    if (g_net_security.manager.verify_mode != CUPOLAS_CERT_NONE)
        SSL_set_verify(ssl, SSL_VERIFY_PEER, NULL);
    if (g_net_security.manager.verify_hostname)
        SSL_set1_host(ssl, hostname);

    net_stat_bump(&g_net_security.stats.tls_handshakes);

#ifndef _WIN32
    sigset_t saved_mask, block_set;
    sigemptyset(&block_set);
    sigaddset(&block_set, SIGPIPE);
    pthread_sigmask(SIG_BLOCK, &block_set, &saved_mask);
#endif
    int ssl_result = SSL_connect(ssl);
#ifndef _WIN32
    net_sigpipe_restore(&saved_mask);
#endif
    if (ssl_result != 1) {
        net_stat_bump(&g_net_security.stats.tls_failures);
        int err = SSL_get_error(ssl, ssl_result);
        switch (err) {
        case SSL_ERROR_SSL:
            *result = CUPOLAS_CERT_REQUIRED;
            break;
        case SSL_ERROR_SYSCALL:
            *result = CUPOLAS_CERT_REQUIRED;
            break;
        default:
            *result = CUPOLAS_CERT_REQUIRED;
            break;
        }
        SSL_free(ssl);
#ifdef _WIN32
        closesocket(sock);
#else
        close(sock);
#endif
        return 0;
    }

    long verify = SSL_get_verify_result(ssl);
    if (verify != X509_V_OK) {
        *result = CUPOLAS_CERT_REQUIRED;
        if (verify == X509_V_ERR_HOSTNAME_MISMATCH)
            net_stat_bump(&g_net_security.stats.hostname_mismatches);
        else
            net_stat_bump(&g_net_security.stats.cert_errors);
    }

    SSL_free(ssl);
#ifdef _WIN32
    closesocket(sock);
#else
    close(sock);
#endif

    return 0;
}
