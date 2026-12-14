/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file cupolas_network_security.h
 * @brief 网络安全伞头：TLS、防火墙与网络访问控制 API。
 *
 * 配置与统计结构定义在 cupolas_network_security_types.h；包含本头即得到
 * 类型与全部公共 API 声明。
 */

#ifndef CUPOLAS_NETWORK_SECURITY_H
#define CUPOLAS_NETWORK_SECURITY_H

#include "cupolas_network_security_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * Public API (one-to-one with the cupolas_network_security.c implementation)
 *
 * Legacy note: the old-generation APIs (cupolas_network_security_init,
 * cupolas_tls_*, cupolas_firewall_*, cupolas_cert_* -- 30 in total) were
 * only declared in this header with no implementation, so any caller
 * would fail at link time. The declarations are now aligned with the
 * implemented cupolas_net_* API, eliminating the declaration/implementation
 * split.
 * ============================================================================ */

/**
 * @brief Initialize the network security module (default TLS 1.2-1.3,
 *        enforced HTTPS, DNSSEC)
 * @param[in] manager Configuration (NULL for secure defaults)
 * @return 0 on success, negative on failure
 */
int cupolas_net_security_init(const cupolas_tls_config_t *manager);

/**
 * @brief Shut down the network security module
 */
void cupolas_net_security_cleanup(void);

/**
 * @brief Read the current security configuration
 * @param[out] manager Configuration output
 * @return 0 on success, negative on failure
 */
int cupolas_net_security_get_config(cupolas_tls_config_t *manager);

/**
 * @brief Configure the TLS policy (version/cipher suites/verify mode)
 * @param[in] manager Configuration (NULL for secure defaults)
 * @return 0 on success, negative on failure
 */
int cupolas_tls_configure(const cupolas_tls_config_t *manager);

/**
 * @brief Verify that a certificate file (path) matches the hostname
 * @param[in] cert_path Certificate file path
 * @param[in] hostname  Expected hostname
 * @param[out] result   Verification result (cupolas_cert_mode_t)
 * @return 0 on success, negative on failure
 */
int cupolas_tls_verify_cert(const char *cert_path, const char *hostname,
                            cupolas_cert_mode_t *result);

/**
 * @brief Verify a certificate chain (PEM in memory)
 * @param[in] cert_chain Certificate chain PEM
 * @param[in] chain_len  Certificate chain length
 * @param[out] result    Verification result
 * @return 0 on success, negative on failure
 */
int cupolas_tls_verify_cert_chain(const char *cert_chain, size_t chain_len,
                                  cupolas_cert_mode_t *result);

/**
 * @brief Actively connect and check the host's certificate validity
 * @param[in] hostname Hostname
 * @param[in] port     Port
 * @param[out] result  Verification result
 * @return 0 on success, negative on failure
 */
int cupolas_tls_check_connection(const char *hostname, uint16_t port, cupolas_cert_mode_t *result);

/**
 * @brief Get the list of supported cipher suites
 * @param[out] suites Suite array (caller must free)
 * @param[out] count  Number of suites
 * @return 0 on success, negative on failure
 */
int cupolas_tls_get_cipher_suites(char ***suites, size_t *count);

/**
 * @brief Check whether a cipher suite is secure
 * @param[in] suite Suite name
 * @return 1 if secure, 0 if not
 */
int cupolas_tls_is_cipher_secure(const char *suite);

/**
 * @brief Add a network filter rule
 * @param[in] rule Rule
 * @return 0 on success, negative on failure
 */
int cupolas_net_add_rule(const cupolas_net_filter_rule_t *rule);

/**
 * @brief Remove a network filter rule
 * @param[in] rule_id Rule ID
 * @return 0 on success, negative on failure
 */
int cupolas_net_remove_rule(const char *rule_id);

/**
 * @brief Update a network filter rule
 * @param[in] rule_id Rule ID
 * @param[in] rule    New rule
 * @return 0 on success, negative on failure
 */
int cupolas_net_update_rule(const char *rule_id, const cupolas_net_filter_rule_t *rule);

/**
 * @brief Get a single network filter rule
 * @param[in] rule_id Rule ID
 * @param[out] rule   Rule output
 * @return 0 on success, negative on failure
 */
int cupolas_net_get_rule(const char *rule_id, cupolas_net_filter_rule_t *rule);

/**
 * @brief List all network filter rules
 * @param[out] rules Rule array (caller frees)
 * @param[out] count Number of rules
 * @return 0 on success, negative on failure
 */
int cupolas_net_list_rules(cupolas_net_filter_rule_t **rules, size_t *count);

/**
 * @brief Network access decision (host+port+protocol+direction)
 * @return 0 to allow, negative to deny
 */
int cupolas_net_check_access(const char *host, uint16_t port, cupolas_proto_t protocol,
                             const char *direction);

/**
 * @brief URL access decision (scheme/host/port/path, all dimensions)
 * @return 0 to allow, negative to deny
 */
int cupolas_net_check_url(const char *url, const char *method);

/**
 * @brief Configure the HTTP security policy
 * @return 0 on success, negative on failure
 */
int cupolas_http_configure(const cupolas_http_security_config_t *manager);

/**
 * @brief Validate an HTTP request (method/url/headers/body_size)
 * @return 0 to allow, negative to deny
 */
int cupolas_http_validate_request(const char *method, const char *url, const char **headers,
                                  size_t header_count, size_t body_size);

/**
 * @brief Append security headers to a response (HSTS/CSP etc.)
 * @return 0 on success, negative on failure
 */
int cupolas_http_add_security_headers(const char **headers, size_t header_count,
                                      size_t max_headers);

/**
 * @brief Check whether a URL is safe
 * @return 1 if safe, 0 if not
 */
int cupolas_http_is_url_safe(const char *url);

/**
 * @brief Configure the DNS security policy
 * @return 0 on success, negative on failure
 */
int cupolas_dns_configure(const cupolas_dns_security_config_t *manager);

/**
 * @brief Secure DNS resolution (constrained by the domain whitelist)
 * @return 0 on success, negative on failure
 */
int cupolas_dns_resolve(const char *hostname, char *ip_out, size_t ip_len);

/**
 * @brief Check whether a domain is allowed to be resolved
 * @return 1 if allowed, 0 if denied
 */
int cupolas_dns_is_domain_allowed(const char *domain);

/**
 * @brief Verify the DNSSEC signature of a domain
 * @return 0 if verified, negative on failure/unsigned
 */
int cupolas_dns_verify_dnssec(const char *domain);

/**
 * @brief Get the list of active connections
 * @return 0 on success, negative on failure
 */
int cupolas_net_get_connections(cupolas_connection_info_t **connections, size_t *count);

/**
 * @brief Close a specific connection
 * @return 0 on success, negative on failure
 */
int cupolas_net_close_connection(const char *local_ip, uint16_t local_port, const char *remote_ip,
                                 uint16_t remote_port);

/**
 * @brief Get network security statistics
 * @return 0 on success, negative on failure
 */
int cupolas_net_get_stats(cupolas_net_stats_t *stats);

/**
 * @brief Reset network security statistics
 */
void cupolas_net_reset_stats(void);

/**
 * @brief Enable/disable intrusion detection (IDS)
 * @return 0 on success, negative on failure
 */
int cupolas_net_ids_enable(bool enabled);

/**
 * @brief Run anomaly detection on a connection
 * @return 0 if normal, negative if anomalous
 */
int cupolas_net_detect_anomaly(const cupolas_connection_info_t *connection);

/**
 * @brief Register an IDS alert callback
 * @return 0 on success, negative on failure
 */
int cupolas_net_ids_set_callback(void (*callback)(const char *alert_type, const char *details,
                                                  const cupolas_connection_info_t *conn));

/**
 * @brief Parse a URL (scheme/host/port/path)
 * @return 0 on success, negative on failure
 */
int cupolas_net_parse_url(const char *url, char *scheme, char *host, uint16_t *port, char *path);

/**
 * @brief Check whether an IP is inside a CIDR range
 * @return 1 if inside, 0 if not
 */
int cupolas_net_ip_in_cidr(const char *ip, const char *cidr);

/**
 * @brief Validate an IP address format
 * @return 0 if valid, negative if invalid
 */
int cupolas_net_validate_ip(const char *ip);

/**
 * @brief Validate a port number range
 * @return 0 if valid, negative if invalid
 */
int cupolas_net_validate_port(uint16_t port);

/**
 * @brief TLS version string
 * @return Static string (do not free)
 */
const char *cupolas_tls_version_string(cupolas_tls_version_t version);

/**
 * @brief Protocol string
 * @return Static string (do not free)
 */
const char *cupolas_proto_string(cupolas_proto_t protocol);

/**
 * @brief Certificate validation mode string
 * @return Static string (do not free)
 */
const char *cupolas_cert_str(cupolas_cert_mode_t mode);

/**
 * @brief Firewall action string
 * @return Static string (do not free)
 */
const char *cupolas_fw_str(cupolas_fw_action_t action);

/**
 * @brief Connection direction string
 * @return Static string (do not free)
 */
const char *cupolas_dir_str(cupolas_direction_t direction);

#ifdef __cplusplus
}
#endif

#endif /* CUPOLAS_NETWORK_SECURITY_H */
