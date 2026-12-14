/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file cupolas_network_security_types.h
 * @brief 网络安全共享词汇：TLS/防火墙/HTTP/DNS 配置与统计结构。
 *
 * 本头只承载类型与枚举定义，由伞头 cupolas_network_security.h 统一包含；
 * 不含任何函数声明，避免调用方与实现单元产生声明分叉。
 */

#ifndef CUPOLAS_NETWORK_SECURITY_TYPES_H
#define CUPOLAS_NETWORK_SECURITY_TYPES_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief TLS version enumeration
 *
 * Design principles:
 * - Strong encryption: Only modern TLS versions
 * - Perfect forward secrecy: Ephemeral key exchange
 * - Certificate validation: Strict chain verification
 * - Cipher suite control: Only strong ciphers allowed
 */
typedef enum {
    CUPOLAS_TLS_AUTO = 0, /**< Auto-negotiate best version */
    CUPOLAS_TLS_1_2 = 1, /**< TLS 1.2 */
    CUPOLAS_TLS_1_3 = 2 /**< TLS 1.3 */
} cupolas_tls_version_t;

/**
 * @brief Certificate validation mode
 */
typedef enum {
    CUPOLAS_CERT_NONE = 0, /**< No validation */
    CUPOLAS_CERT_OPTIONAL, /**< Optional client cert */
    CUPOLAS_CERT_REQUIRED /**< Required client cert */
} cupolas_cert_mode_t;

/**
 * @brief Firewall action
 */
typedef enum {
    CUPOLAS_FW_ALLOW = 0, /**< Allow connection */
    CUPOLAS_FW_DENY, /**< Deny connection */
    CUPOLAS_FW_LOG, /**< Log only */
    CUPOLAS_FW_RATE_LIMIT /**< Rate limit */
} cupolas_fw_action_t;

/**
 * @brief Network protocol
 */
typedef enum {
    CUPOLAS_PROTO_ANY = 0, /**< Any protocol */
    CUPOLAS_PROTO_TCP, /**< TCP */
    CUPOLAS_PROTO_UDP, /**< UDP */
    CUPOLAS_PROTO_ICMP /**< ICMP */
} cupolas_proto_t;

/**
 * @brief Connection direction
 */
typedef enum {
    CUPOLAS_DIR_ANY = 0, /**< Any direction */
    CUPOLAS_DIR_INBOUND, /**< Inbound */
    CUPOLAS_DIR_OUTBOUND /**< Outbound */
} cupolas_direction_t;

/**
 * @brief TLS configuration
 */
typedef struct {
    cupolas_tls_version_t min_version; /**< Minimum TLS version */
    cupolas_tls_version_t max_version; /**< Maximum TLS version */

    char **cipher_suites; /**< Allowed cipher suites */
    size_t cipher_count; /**< Number of ciphers */

    const char *ca_file; /**< CA certificate file */
    const char *ca_path; /**< CA certificate path */
    const char *cert_file; /**< Certificate file */
    const char *key_file; /**< Private key file */

    cupolas_cert_mode_t verify_mode; /**< Verification mode */
    bool verify_hostname; /**< Verify hostname */
    bool verify_depth; /**< Verification depth */

    bool enable_ocsp_stapling; /**< Enable OCSP stapling */
    bool enable_sct; /**< Enable SCT */
    bool enable_session_tickets; /**< Enable session tickets */
    uint32_t session_cache_size; /**< Session cache size */
    bool enable_logging; /**< Enable logging */
    bool enable_audit; /**< Enable audit */
    char *ca_bundle_path; /**< CA bundle path */
    char *client_cert_path; /**< Client certificate path */
    char *client_key_path; /**< Client key path */
    struct {
        cupolas_tls_version_t min_version;
        cupolas_tls_version_t max_version;
    } tls;

    uint32_t handshake_timeout_ms; /**< Handshake timeout */
    uint32_t read_timeout_ms; /**< Read timeout */
    uint32_t write_timeout_ms; /**< Write timeout */

    bool enable_ids; /**< Enable IDS */
    struct {
        bool enforce_https;
        bool enable_dnssec;
        char dns_server[64];
        char **blocked_domains;
        size_t blocked_count;
        char **allowed_domains;
        size_t domain_count;
        size_t max_url_length;
        size_t max_body_size;
        char **allowed_methods;
        size_t method_count;
        char **forbidden_headers;
        size_t forbidden_count;
        bool hsts_enabled;
        uint32_t hsts_max_age;
    } http;
    struct {
        bool enable_dnssec;
        char upstream_server[64];
        char **blocked_domains;
        size_t blocked_count;
        char **allowed_domains;
        size_t domain_count;
    } dns;
} cupolas_tls_config_t;

/**
 * @brief Firewall rule structure
 */
typedef struct {
    char *rule_id; /**< Rule identifier */
    cupolas_proto_t protocol; /**< Protocol */
    cupolas_direction_t direction; /**< Direction */

    char *src_ip; /**< Source IP/CIDR */
    char *src_port; /**< Source port range */
    char *dst_ip; /**< Destination IP/CIDR */
    char *dst_port; /**< Destination port range */

    cupolas_fw_action_t action; /**< Action */
    bool log; /**< Enable logging */
    uint32_t rate_limit; /**< Rate limit (connections/sec) */

    uint64_t valid_from; /**< Valid from timestamp */
    uint64_t valid_until; /**< Valid until timestamp */

    char *description; /**< Rule description */
    char *src_ip_pattern; /**< Source IP pattern */
    char *dst_ip_pattern; /**< Destination IP pattern */
    char *host_pattern; /**< Host pattern */
    char *url_pattern; /**< URL pattern */
    bool enabled; /**< Rule enabled */
    uint16_t dst_port_start; /**< Destination port range start */
    uint16_t dst_port_end; /**< Destination port range end */
    uint16_t src_port_start; /**< Source port range start */
    uint16_t src_port_end; /**< Source port range end */
    int priority; /**< Rule priority */
    uint32_t burst_limit; /**< Burst limit for rate limiting */
} cupolas_fw_rule_t;

typedef struct {
    char local_ip[64];
    uint16_t local_port;
    char remote_ip[64];
    uint16_t remote_port;
    cupolas_proto_t protocol;
    bool is_encrypted;
    uint64_t bytes_sent;
    uint64_t bytes_received;
    uint64_t connect_time;
    char hostname[256];
    char cipher_suite[128];
    struct {
        bool enforce_https;
    } http;
} cupolas_connection_info_t;

/**
 * @brief Firewall configuration
 */
typedef struct {
    bool enable; /**< Enable firewall */
    cupolas_fw_action_t default_inbound; /**< Default inbound action */
    cupolas_fw_action_t default_outbound; /**< Default outbound action */

    cupolas_fw_rule_t *rules; /**< Rules array */
    size_t rule_count; /**< Number of rules */

    bool enable_logging; /**< Enable logging */
    bool enable_rate_limiting; /**< Enable rate limiting */

    uint32_t max_connections; /**< Maximum connections */
    uint32_t connection_timeout_ms; /**< Connection timeout */
} cupolas_firewall_config_t;

/**
 * @brief Network security statistics
 */
typedef struct {
    uint64_t total_connections;
    uint64_t active_connections;
    uint64_t tls_handshakes;
    uint64_t tls_failures;
    uint64_t firewall_blocks;
    uint64_t rate_limit_hits;
    uint64_t cert_errors;
    uint64_t hostname_mismatches;
    uint64_t dns_queries;
    uint64_t dns_blocked;
    uint64_t http_requests;
    uint64_t https_requests;
    uint64_t plaintext_blocked;
    uint64_t blocked_connections;
} cupolas_net_stats_t;

typedef cupolas_fw_rule_t cupolas_net_filter_rule_t;
typedef struct {
    bool enable_ids;
    cupolas_tls_config_t manager;
} cupolas_net_security_config_t;
typedef struct {
    bool enable_ids;
} cupolas_ids_config_t;
typedef struct {
    bool enable_dnssec;
    char upstream_server[64];
} cupolas_dns_security_config_t;
typedef struct {
    bool enforce_https;
    size_t max_url_length;
    size_t max_body_size;
    char **allowed_methods;
    size_t method_count;
    char **forbidden_headers;
    size_t forbidden_count;
} cupolas_http_security_config_t;

#ifdef __cplusplus
}
#endif

#endif /* CUPOLAS_NETWORK_SECURITY_TYPES_H */
