// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file cupolas_entitlements_crypto.c
 * @brief Entitlements signature verify/sign domain (OpenSSL).
 * @details 从 cupolas_entitlements.c 拆出的密码学职责域：模块生命周期
 *          （OpenSSL 全局初始化）、SHA-256 签名验证/生成与 fail-closed
 *          预仲裁检查。不接触解析/权限仲裁逻辑。
 */

#include "cupolas_entitlements_internal.h"

#include "audit/audit.h"
#include "cupolas_error.h"
#include "cupolas_internal.h"
#include "airy_memory.h"
#include "atomic_compat.h"

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rsa.h>
#include <openssl/sha.h>

static atomic_int g_initialized = 0;
static atomic_int g_anchor_mtx_inited = 0;
static airy_mtx_t g_anchor_mtx;
static int g_anchor_locked;
static char g_anchor_path[512];
static unsigned char g_anchor_digest[EVP_MAX_MD_SIZE];
static unsigned int g_anchor_digest_len;

#define ENT_FILE_LIMIT (1024u * 1024u)

static void ent_anchor_guard(void)
{
    int expected = 0;
    if (atomic_compare_exchange_strong_explicit(&g_anchor_mtx_inited, &expected, 1,
                                                memory_order_seq_cst, memory_order_seq_cst))
        airy_mtx_init(&g_anchor_mtx);
}

/* key_id 仅允许安全字符，杜绝路径穿越到目录外读取任意 PEM。 */
static int ent_safe_key_id(const char *id)
{
    if (!id || !id[0] || strlen(id) > 128 || strstr(id, ".."))
        return 0;
    for (const char *p = id; *p; p++) {
        char c = *p;
        int ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                 (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
        if (!ok)
            return 0;
    }
    return 1;
}

#ifndef _WIN32
#include <sys/stat.h>
/* 信任锚与密钥文件必须为绝对路径的普通文件（非符号链接），且不可被
 * 组/其他用户写入；目录同理。 */
static int ent_path_safe(const char *path, int want_dir)
{
    if (!path || path[0] != '/')
        return 0;
    struct stat st;
    if (lstat(path, &st) != 0)
        return 0;
    if (want_dir ? !S_ISDIR(st.st_mode) : !S_ISREG(st.st_mode))
        return 0;
    return (st.st_mode & (S_IWGRP | S_IWOTH)) == 0;
}
#else
static int ent_path_safe(const char *path, int want_dir)
{
    (void)want_dir;
    return path && path[0] != '\0';
}
#endif

/* 信任锚摘要锁定：同一进程生命周期内首次使用的锚文件路径与摘要被固定，
 * 后续验签必须命中同一锚且内容未被替换，避免运行期换锚自签。 */
static int ent_anchor_locked_ok(const char *path, const char *pem, size_t pem_len)
{
    unsigned char d[EVP_MAX_MD_SIZE];
    unsigned int dlen = 0;
    if (EVP_Digest(pem, pem_len, d, &dlen, EVP_sha256(), NULL) != 1 || dlen == 0)
        return 0;
    ent_anchor_guard();
    airy_mtx_lock(&g_anchor_mtx);
    int ok = 0;
    if (!g_anchor_locked) {
        if (strlen(path) < sizeof(g_anchor_path)) {
            snprintf(g_anchor_path, sizeof(g_anchor_path), "%s", path);
            AIRY_MEMCPY(g_anchor_digest, d, dlen);
            g_anchor_digest_len = dlen;
            g_anchor_locked = 1;
            ok = 1;
        }
    } else if (strcmp(g_anchor_path, path) == 0 && g_anchor_digest_len == dlen &&
               memcmp(g_anchor_digest, d, dlen) == 0) {
        ok = 1;
    }
    airy_mtx_unlock(&g_anchor_mtx);
    return ok;
}

/* 行首 key 匹配（允许前导/键后空白），命中返回 ':' 之后的值起点。 */
static const char *ent_value_of(const char *line, size_t len, const char *key)
{
    size_t klen = strlen(key);
    size_t i = 0;
    while (i < len && (line[i] == ' ' || line[i] == '\t'))
        i++;
    if (len - i <= klen || memcmp(line + i, key, klen) != 0)
        return NULL;
    i += klen;
    while (i < len && (line[i] == ' ' || line[i] == '\t'))
        i++;
    if (i >= len || line[i] != ':')
        return NULL;
    i++;
    while (i < len && (line[i] == ' ' || line[i] == '\t'))
        i++;
    return line + i;
}

char *cupolas_ent_field(const char *content, const char *key)
{
    if (!content || !key)
        return NULL;

    const char *p = content;
    while (*p) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        const char *v = ent_value_of(p, len, key);
        if (v) {
            const char *end = p + len;
            while (end > v && (end[-1] == '\r' || end[-1] == ' ' || end[-1] == '\t'))
                end--;
            size_t vlen = (size_t)(end - v);
            char *out = (char *)AIRY_MALLOC(vlen + 1);
            if (!out)
                return NULL;
            AIRY_MEMCPY(out, v, vlen);
            out[vlen] = '\0';
            return out;
        }
        if (!nl)
            break;
        p = nl + 1;
    }
    return NULL;
}

/* 签名原文：逐字节保留内容，仅剔除 signature 行（其值就是签名本身），
 * 保证签名/验签与文件里的 key_id 等字段全部绑定。 */
static char *ent_payload(const char *raw, size_t *out_len)
{
    size_t len = strlen(raw);
    char *out = (char *)AIRY_MALLOC(len + 1);
    if (!out)
        return NULL;

    size_t w = 0;
    const char *p = raw;
    while (*p) {
        const char *nl = strchr(p, '\n');
        size_t line_len = nl ? (size_t)(nl - p) : strlen(p);
        size_t copy_len = nl ? line_len + 1 : line_len;
        if (!ent_value_of(p, line_len, "signature")) {
            AIRY_MEMCPY(out + w, p, copy_len);
            w += copy_len;
        }
        if (!nl)
            break;
        p = nl + 1;
    }
    out[w] = '\0';
    *out_len = w;
    return out;
}

static char *ent_read_text(const char *path)
{
    FILE *fp = fopen(path, "rb");
    if (!fp)
        return NULL;
    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        return NULL;
    }
    long size = ftell(fp);
    if (size <= 0 || (unsigned long)size > ENT_FILE_LIMIT) {
        fclose(fp);
        return NULL;
    }
    if (fseek(fp, 0, SEEK_SET) != 0) {
        fclose(fp);
        return NULL;
    }
    char *buf = (char *)AIRY_MALLOC((size_t)size + 1);
    if (!buf) {
        fclose(fp);
        return NULL;
    }
    size_t got = fread(buf, 1, (size_t)size, fp);
    fclose(fp);
    if (got != (size_t)size) {
        AIRY_FREE(buf);
        return NULL;
    }
    buf[got] = '\0';
    return buf;
}

/* 签名值以 base64 存储；解码失败按签名无效处理。 */
static int ent_b64_decode(const char *text, char **out, size_t *out_len)
{
    if (!text || !out || !out_len) return CUPOLAS_ENT_SIGNATURE_INVALID;
    size_t in_len = strlen(text);
    if (in_len == 0 || in_len % 4 != 0) return CUPOLAS_ENT_SIGNATURE_INVALID;

    size_t pad = 0;
    while (pad < in_len && text[in_len - 1 - pad] == '=') pad++;
    if (pad > 2 || pad == in_len) return CUPOLAS_ENT_SIGNATURE_INVALID;

    unsigned char *buf = (unsigned char *)AIRY_MALLOC(in_len / 4 * 3 + 1);
    if (!buf)
        return CUPOLAS_ENT_PARSE_ERROR;

    int n = EVP_DecodeBlock(buf, (const unsigned char *)text, (int)in_len);
    if (n < 0 || (size_t)n < pad) {
        AIRY_FREE(buf);
        return CUPOLAS_ENT_SIGNATURE_INVALID;
    }
    n -= (int)pad;
    *out = (char *)buf;
    *out_len = (size_t)n;
    return CUPOLAS_ENT_OK;
}

/* 信任锚解析：key_id 指定密钥文件优先，否则用配置的单信任锚。
 * 均需通过来源校验（绝对路径、普通文件/目录、不可被他人写入）。 */
static char *ent_key_path(const cupolas_entitlements_t *ent)
{
    const char *dir = getenv("AIRY_ENTITLEMENTS_KEY_DIR");
    if (dir && dir[0] && ent->key_id && ent->key_id[0]) {
        if (!ent_safe_key_id(ent->key_id) || !ent_path_safe(dir, 1))
            return NULL;
        size_t len = strlen(dir) + strlen(ent->key_id) + sizeof("/.pem");
        char *path = (char *)AIRY_MALLOC(len);
        if (!path)
            return NULL;
        snprintf(path, len, "%s/%s.pem", dir, ent->key_id);
        if (!ent_path_safe(path, 0)) {
            AIRY_FREE(path);
            return NULL;
        }
        return path;
    }
    const char *anchor = getenv("AIRY_ENTITLEMENTS_TRUST_ANCHOR");
    if (anchor && anchor[0] && ent_path_safe(anchor, 0))
        return AIRY_STRDUP(anchor);
    return NULL;
}

/* 吊销清单：按空白/逗号分隔 key_id。配置了清单但路径不安全或不可读时
 * 按 fail-closed 视为已吊销，不再跳过检查。 */
static int ent_revoked(const char *key_id)
{
    const char *path = getenv("AIRY_ENTITLEMENTS_REVOKED");
    if (!path || !path[0])
        return 0;
    if (!ent_path_safe(path, 0))
        return 1;

    char *text = ent_read_text(path);
    if (!text)
        return 1;
    if (!key_id || !key_id[0]) {
        AIRY_FREE(text);
        return 0;
    }

    int revoked = 0;
    char *save = NULL;
    for (char *tok = strtok_r(text, " \t\r\n,", &save); tok; tok = strtok_r(NULL, " \t\r\n,", &save)) {
        if (strcmp(tok, key_id) == 0) {
            revoked = 1;
            break;
        }
    }
    AIRY_FREE(text);
    return revoked;
}

/* 授权验签拒绝必须留审计痕迹，且不得记录签名内容本身。 */
static void ent_audit_reject(const char *detail)
{
    if (!g_cupolas.audit)
        return;
    audit_logger_log(g_cupolas.audit, AUDIT_EVENT_PERMISSION, "cupolas",
                     "entitlement_verify", "signature", detail, -1);
}

int cupolas_ent_autoverify(cupolas_entitlements_t *entitlements, const char *signature_b64)
{
    if (!entitlements)
        return CUPOLAS_ENT_INVALID;
    if (!signature_b64 || !signature_b64[0]) {
        ent_audit_reject("empty signature");
        return CUPOLAS_ENT_SIGNATURE_INVALID;
    }

    char *sig = NULL;
    size_t sig_len = 0;
    int rc = ent_b64_decode(signature_b64, &sig, &sig_len);
    if (rc != CUPOLAS_ENT_OK) {
        ent_audit_reject("malformed signature");
        return rc;
    }

    if (ent_revoked(entitlements->key_id)) {
        AIRY_FREE(sig);
        return CUPOLAS_ENT_SIGNATURE_INVALID;
    }

    char *key_path = ent_key_path(entitlements);
    if (!key_path) {
        AIRY_FREE(sig);
        return CUPOLAS_ENT_SIGNATURE_INVALID;
    }
    char *pem = ent_read_text(key_path);
    if (!pem || !ent_anchor_locked_ok(key_path, pem, strlen(pem))) {
        AIRY_FREE(pem);
        AIRY_FREE(key_path);
        AIRY_FREE(sig);
        return CUPOLAS_ENT_SIGNATURE_INVALID;
    }
    AIRY_FREE(key_path);

    AIRY_FREE(entitlements->signature);
    entitlements->signature = sig;
    entitlements->sig_len = sig_len;

    rc = cupolas_entitlements_verify(entitlements, pem);
    AIRY_FREE(pem);
    return rc;
}

int cupolas_entitlements_init(void)
{
    int expected = 0;
    if (atomic_compare_exchange_strong_explicit(&g_initialized, &expected, 1, memory_order_seq_cst,
                                                memory_order_seq_cst)) {
        OpenSSL_add_all_algorithms();
        ERR_load_crypto_strings();
    }
    return 0;
}

void cupolas_entitlements_cleanup(void)
{
    if (!atomic_load_explicit(&g_initialized, memory_order_acquire))
        return;

    EVP_cleanup();
    ERR_free_strings();

    if (atomic_load_explicit(&g_anchor_mtx_inited, memory_order_acquire)) {
        airy_mtx_lock(&g_anchor_mtx);
        g_anchor_locked = 0;
        g_anchor_path[0] = '\0';
        g_anchor_digest_len = 0;
        airy_mtx_unlock(&g_anchor_mtx);
    }

    atomic_store_explicit(&g_initialized, 0, memory_order_seq_cst);
}

int cupolas_entitlements_verify(cupolas_entitlements_t *entitlements, const char *public_key)
{
    if (!entitlements || !public_key)
        return CUPOLAS_ENT_INVALID;
    if (!entitlements->signature || entitlements->sig_len == 0)
        return CUPOLAS_ENT_SIGNATURE_INVALID;

    BIO *bio = BIO_new_mem_buf(public_key, -1);
    if (!bio)
        return CUPOLAS_ENT_SIGNATURE_INVALID;

    EVP_PKEY *pkey = PEM_read_bio_PUBKEY(bio, NULL, NULL, NULL);
    BIO_free(bio);

    if (!pkey)
        return CUPOLAS_ENT_SIGNATURE_INVALID;

    EVP_MD_CTX *md_ctx = EVP_MD_CTX_new();
    if (!md_ctx) {
        EVP_PKEY_free(pkey);
        return CUPOLAS_ENT_SIGNATURE_INVALID;
    }

    int result = CUPOLAS_ENT_SIGNATURE_INVALID;

    size_t payload_len = 0;
    char *payload = ent_payload(entitlements->raw_content, &payload_len);
    if (payload && EVP_DigestVerifyInit(md_ctx, NULL, EVP_sha256(), NULL, pkey) == 1) {
        if (EVP_DigestVerify(md_ctx, (unsigned char *)entitlements->signature,
                             entitlements->sig_len, (unsigned char *)payload,
                             payload_len) == 1) {
            result = CUPOLAS_ENT_OK;
            entitlements->is_verified = 1;
        }
    }
    AIRY_FREE(payload);

    EVP_MD_CTX_free(md_ctx);
    EVP_PKEY_free(pkey);

    return result;
}

int cupolas_entitlements_sign(cupolas_entitlements_t *entitlements, const char *private_key,
                              char *signature_out, size_t *sig_len)
{
    if (!entitlements || !private_key || !signature_out || !sig_len)
        return CUPOLAS_ENT_INVALID;

    BIO *bio = BIO_new_mem_buf(private_key, -1);
    if (!bio)
        return CUPOLAS_ENT_PARSE_ERROR;

    EVP_PKEY *pkey = PEM_read_bio_PrivateKey(bio, NULL, NULL, NULL);
    BIO_free(bio);

    if (!pkey)
        return CUPOLAS_ENT_PARSE_ERROR;

    EVP_MD_CTX *md_ctx = EVP_MD_CTX_new();
    if (!md_ctx) {
        EVP_PKEY_free(pkey);
        return CUPOLAS_ENT_PARSE_ERROR;
    }

    int result = CUPOLAS_ENT_PARSE_ERROR;

    size_t payload_len = 0;
    char *payload = ent_payload(entitlements->raw_content, &payload_len);
    if (payload && EVP_DigestSignInit(md_ctx, NULL, EVP_sha256(), NULL, pkey) == 1) {
        size_t req_len = 0;

        if (EVP_DigestSign(md_ctx, NULL, &req_len, (unsigned char *)payload, payload_len) == 1) {
            if (*sig_len >= req_len) {
                if (EVP_DigestSign(md_ctx, (unsigned char *)signature_out, sig_len,
                                   (unsigned char *)payload, payload_len) == 1) {
                    result = CUPOLAS_ENT_OK;

                    AIRY_FREE(entitlements->signature);
                    entitlements->signature = (char *)AIRY_MALLOC(*sig_len);
                    if (entitlements->signature) {
                        AIRY_MEMCPY(entitlements->signature, signature_out, *sig_len);
                        entitlements->sig_len = *sig_len;
                    }
                }
            }
        }
    }
    AIRY_FREE(payload);

    EVP_MD_CTX_free(md_ctx);
    EVP_PKEY_free(pkey);

    return result;
}

bool cupolas_entitlements_is_signed(cupolas_entitlements_t *entitlements)
{
    if (!entitlements)
        return false;
    return entitlements->signature != NULL && entitlements->sig_len > 0;
}

/* Unified pre-arbitration check (fail-closed): entitlements must have
 * passed signature verification (is_verified==1) and still be within their
 * validity period. Unverified/tampered/expired entitlements are always
 * rejected -- signature validation and permission arbitration must not be
 * decoupled, otherwise arbitration would proceed on tampered entitlements
 * (a security flaw). */
int entitlements_verified_valid(cupolas_entitlements_t *entitlements)
{
    if (!entitlements)
        return 0;
    if (!entitlements->is_verified)
        return 0;
    return cupolas_entitlements_check_validity(entitlements) == CUPOLAS_ENT_OK;
}
