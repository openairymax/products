// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file cupolas_signature.c
 * @brief Code signature verification implementation.
 */

#include "cupolas_signature.h"

#include "platform.h"
#include "cupolas_error.h"
#include "airy_memory.h"
#include "utils/cupolas_utils.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef CUPOLAS_USE_OPENSSL
#include <openssl/ec.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rsa.h>
#include <openssl/sha.h>
#include <openssl/x509.h>
#endif

struct cupolas_signature {
    cupolas_sig_algo_t algo;
    uint8_t *data;
    size_t len;
    uint64_t timestamp;
    char *signer_id;
};

typedef struct {
    char *signer_cn;
    char *public_key_pem;
    bool is_trusted;
} trusted_signer_t;

static struct {
    bool initialized;
    cupolas_sig_config_t config;
    trusted_signer_t *trusted_signers;
    size_t trusted_count;
    size_t trusted_capacity;
    airy_rwlock_t lock;
} g_sig_ctx = {0};

int cupolas_signature_init(const cupolas_sig_config_t *config)
{
    if (g_sig_ctx.initialized) {
        return CUPOLAS_SIG_OK;
    }

    AIRY_MEMSET(&g_sig_ctx, 0, sizeof(g_sig_ctx));

    if (config) {
        AIRY_MEMCPY(&g_sig_ctx.config, config, sizeof(cupolas_sig_config_t));
    } else {
        g_sig_ctx.config.check_cert_chain = true;
        g_sig_ctx.config.check_revocation = true;
        g_sig_ctx.config.check_timestamp = true;
        g_sig_ctx.config.allow_self_signed = false;
        g_sig_ctx.config.allow_expired_test = false;
        g_sig_ctx.config.max_chain_depth = 10;
        g_sig_ctx.config.crl_path = getenv("AIRY_CRL_PATH");
    }

    airy_rwlock_init(&g_sig_ctx.lock);

#ifdef CUPOLAS_USE_OPENSSL
    OpenSSL_add_all_algorithms();
    ERR_load_crypto_strings();
#endif

    g_sig_ctx.initialized = true;
    return CUPOLAS_SIG_OK;
}

void cupolas_signature_cleanup(void)
{
    if (!g_sig_ctx.initialized) {
        return;
    }

    airy_rwlock_wrlock(&g_sig_ctx.lock);

    if (g_sig_ctx.trusted_signers) {
        for (size_t i = 0; i < g_sig_ctx.trusted_count; i++) {
            AIRY_FREE(g_sig_ctx.trusted_signers[i].signer_cn);
            AIRY_FREE(g_sig_ctx.trusted_signers[i].public_key_pem);
        }
        AIRY_FREE(g_sig_ctx.trusted_signers);
    }

    airy_rwlock_unlock(&g_sig_ctx.lock);
    airy_rwlock_destroy(&g_sig_ctx.lock);

#ifdef CUPOLAS_USE_OPENSSL
    EVP_cleanup();
    ERR_free_strings();
#endif

    AIRY_MEMSET(&g_sig_ctx, 0, sizeof(g_sig_ctx));
}

int cupolas_signature_compute_hash(const char *file_path, uint8_t *hash_out)
{
    if (!file_path || !hash_out) {
        return CUPOLAS_SIG_INVALID;
    }

    FILE *f = fopen(file_path, "rb");
    if (!f) {
        return CUPOLAS_SIG_INVALID;
    }

#ifdef CUPOLAS_USE_OPENSSL
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
    SHA256_CTX sha256;
    SHA256_Init(&sha256);

    uint8_t buffer[8192];
    size_t bytes_read;

    while ((bytes_read = fread(buffer, 1, sizeof(buffer), f)) > 0) {
        SHA256_Update(&sha256, buffer, bytes_read);
    }

    SHA256_Final(hash_out, &sha256);
#pragma GCC diagnostic pop
#else
    fclose(f);
    return CUPOLAS_SIG_ALGO_UNSUPPORTED;
#endif

    fclose(f);
    return CUPOLAS_SIG_OK;
}

/* 已登记 signer 的逐一尝试：算法未随侧车保存，按支持集探测。
 * 任一组合验证通过即命中；持有读锁期间不修改登记表。 */
int sig_verify_hash(const uint8_t hash[32], const uint8_t *sig, size_t sig_len,
                    const char *expected_signer, char **out_cn,
                    cupolas_sig_algo_t *out_algo)
{
    static const cupolas_sig_algo_t algos[] = {
        CUPOLAS_SIG_ALGO_RSA_SHA256, CUPOLAS_SIG_ALGO_RSA_SHA384,
        CUPOLAS_SIG_ALGO_RSA_SHA512, CUPOLAS_SIG_ALGO_ECDSA_P256,
        CUPOLAS_SIG_ALGO_ECDSA_P384,
    };

    if (!g_sig_ctx.initialized || !hash || !sig || sig_len == 0)
        return CUPOLAS_SIG_INVALID;

    int rc = CUPOLAS_SIG_UNTRUSTED;
    airy_rwlock_rdlock(&g_sig_ctx.lock);
    for (size_t i = 0; i < g_sig_ctx.trusted_count && rc != CUPOLAS_SIG_OK; i++) {
        trusted_signer_t *ts = &g_sig_ctx.trusted_signers[i];
        if (!ts->is_trusted || !ts->public_key_pem)
            continue;
        if (expected_signer && (!ts->signer_cn || strcmp(ts->signer_cn, expected_signer) != 0))
            continue;
        for (size_t a = 0; a < sizeof(algos) / sizeof(algos[0]); a++) {
            if (cupolas_signature_verify_data(hash, 32, sig, sig_len, algos[a],
                                              ts->public_key_pem) == CUPOLAS_SIG_OK) {
                if (out_cn) {
                    *out_cn = ts->signer_cn ? AIRY_STRDUP(ts->signer_cn) : NULL;
                    if (ts->signer_cn && !*out_cn) {
                        rc = CUPOLAS_SIG_INVALID;
                        break;
                    }
                }
                if (out_algo)
                    *out_algo = algos[a];
                rc = CUPOLAS_SIG_OK;
                break;
            }
        }
    }
    airy_rwlock_unlock(&g_sig_ctx.lock);
    return rc;
}

#ifdef CUPOLAS_USE_OPENSSL
/* Digest ceremony shared by the verify and sign paths: decode the PEM key,
 * map the algorithm to a digest, then bind both into a fresh context. Keeping
 * this in one place stops the two directions from drifting apart.
 *
 * `sign` selects the direction and, with it, the key role: signing consumes a
 * private key, verifying a public key. On success the caller owns *key and
 * *ctx; on failure both are left untouched. */

static EVP_PKEY *sig_load_key(const char *pem, bool priv, int *err)
{
    BIO *bio = BIO_new_mem_buf(pem, -1);
    if (!bio) {
        *err = CUPOLAS_SIG_INVALID;
        return NULL;
    }

    EVP_PKEY *pkey = priv ? PEM_read_bio_PrivateKey(bio, NULL, NULL, NULL)
                          : PEM_read_bio_PUBKEY(bio, NULL, NULL, NULL);
    BIO_free(bio);
    if (!pkey) {
        *err = CUPOLAS_SIG_CERT_INVALID;
    }
    return pkey;
}

static const EVP_MD *sig_digest_for(cupolas_sig_algo_t algo)
{
    switch (algo) {
    case CUPOLAS_SIG_ALGO_RSA_SHA256:
    case CUPOLAS_SIG_ALGO_ECDSA_P256:
        return EVP_sha256();
    case CUPOLAS_SIG_ALGO_RSA_SHA384:
    case CUPOLAS_SIG_ALGO_ECDSA_P384:
        return EVP_sha384();
    case CUPOLAS_SIG_ALGO_RSA_SHA512:
        return EVP_sha512();
    default:
        return NULL;
    }
}

static cupolas_sig_result_t sig_begin(const char *pem, cupolas_sig_algo_t algo,
                                      bool sign, EVP_PKEY **key,
                                      EVP_MD_CTX **ctx)
{
    int err = CUPOLAS_SIG_INVALID;
    EVP_PKEY *pkey = sig_load_key(pem, sign, &err);
    if (!pkey) {
        return (cupolas_sig_result_t)err;
    }

    const EVP_MD *md = sig_digest_for(algo);
    if (!md) {
        EVP_PKEY_free(pkey);
        return CUPOLAS_SIG_ALGO_UNSUPPORTED;
    }

    EVP_MD_CTX *md_ctx = EVP_MD_CTX_new();
    if (!md_ctx) {
        EVP_PKEY_free(pkey);
        return CUPOLAS_SIG_INVALID;
    }

    int inited = sign ? EVP_DigestSignInit(md_ctx, NULL, md, NULL, pkey)
                      : EVP_DigestVerifyInit(md_ctx, NULL, md, NULL, pkey);
    if (inited != 1) {
        EVP_MD_CTX_free(md_ctx);
        EVP_PKEY_free(pkey);
        return CUPOLAS_SIG_INVALID;
    }

    *key = pkey;
    *ctx = md_ctx;
    return CUPOLAS_SIG_OK;
}
#endif

int cupolas_signature_verify_data(const uint8_t *data, size_t data_len, const uint8_t *signature,
                                  size_t sig_len, cupolas_sig_algo_t algo, const char *public_key)
{
    if (!data || !signature || !public_key) {
        return CUPOLAS_SIG_INVALID;
    }

#ifdef CUPOLAS_USE_OPENSSL
    EVP_PKEY *pkey = NULL;
    EVP_MD_CTX *md_ctx = NULL;
    cupolas_sig_result_t rc = sig_begin(public_key, algo, false, &pkey, &md_ctx);
    if (rc != CUPOLAS_SIG_OK) {
        return rc;
    }

    int ret = CUPOLAS_SIG_INVALID;
    if (EVP_DigestVerify(md_ctx, signature, sig_len, data, data_len) == 1) {
        ret = CUPOLAS_SIG_OK;
    }

    EVP_MD_CTX_free(md_ctx);
    EVP_PKEY_free(pkey);
    return ret;
#else
    (void)data_len;
    (void)sig_len;
    (void)algo;
    return CUPOLAS_SIG_UNTRUSTED;
#endif
}

int cupolas_signature_verify_integrity(const char *file_path, const uint8_t *expected_hash)
{
    if (!file_path || !expected_hash) {
        return CUPOLAS_SIG_INVALID;
    }

    uint8_t actual_hash[32];
    int ret = cupolas_signature_compute_hash(file_path, actual_hash);
    if (ret != CUPOLAS_SIG_OK) {
        return ret;
    }

    if (memcmp(actual_hash, expected_hash, 32) != 0) {
        return CUPOLAS_SIG_TAMPERED;
    }

    return CUPOLAS_SIG_OK;
}

void cupolas_signature_free_signer_info(cupolas_signer_info_t *info)
{
    if (!info) {
        return;
    }

    AIRY_FREE(info->subject_cn);
    AIRY_FREE(info->subject_org);
    AIRY_FREE(info->subject_ou);
    AIRY_FREE(info->issuer_cn);
    AIRY_FREE(info->serial_number);
    AIRY_FREE(info->key_id);
    AIRY_FREE(info->algorithm);
    AIRY_MEMSET(info, 0, sizeof(cupolas_signer_info_t));
}

bool cupolas_signature_is_trusted_signer(const char *signer_cn)
{
    if (!signer_cn || !g_sig_ctx.initialized) {
        return false;
    }

    airy_rwlock_rdlock(&g_sig_ctx.lock);
    bool found = false;
    for (size_t i = 0; i < g_sig_ctx.trusted_count; i++) {
        if (strcmp(g_sig_ctx.trusted_signers[i].signer_cn, signer_cn) == 0) {
            found = g_sig_ctx.trusted_signers[i].is_trusted;
            break;
        }
    }
    airy_rwlock_unlock(&g_sig_ctx.lock);

    return found;
}

int cupolas_signature_add_trusted_signer(const char *signer_cn, const char *public_key)
{
    if (!signer_cn || !public_key || !g_sig_ctx.initialized) {
        return CUPOLAS_SIG_INVALID;
    }

    airy_rwlock_wrlock(&g_sig_ctx.lock);

    if (g_sig_ctx.trusted_count >= g_sig_ctx.trusted_capacity) {
        size_t new_capacity = g_sig_ctx.trusted_capacity == 0 ? 16 : g_sig_ctx.trusted_capacity * 2;
        trusted_signer_t *new_signers =
            AIRY_REALLOC(g_sig_ctx.trusted_signers, new_capacity * sizeof(trusted_signer_t));
        if (!new_signers) {
            airy_rwlock_unlock(&g_sig_ctx.lock);
            return CUPOLAS_SIG_INVALID;
        }
        g_sig_ctx.trusted_signers = new_signers;
        g_sig_ctx.trusted_capacity = new_capacity;
    }

    trusted_signer_t *ts = &g_sig_ctx.trusted_signers[g_sig_ctx.trusted_count];
    ts->signer_cn = AIRY_STRDUP(signer_cn);
    ts->public_key_pem = AIRY_STRDUP(public_key);
    ts->is_trusted = true;

    g_sig_ctx.trusted_count++;

    airy_rwlock_unlock(&g_sig_ctx.lock);
    return 0;
}

int cupolas_signature_sign_file(const char *file_path, const char *private_key,
                                cupolas_sig_algo_t algo, uint8_t *signature_out, size_t *sig_len)
{
    if (!file_path || !private_key || !signature_out || !sig_len) {
        return CUPOLAS_SIG_INVALID;
    }

    uint8_t hash[32] = {0};
    int ret = cupolas_signature_compute_hash(file_path, hash);
    if (ret != CUPOLAS_SIG_OK) {
        return ret;
    }

    return cupolas_signature_sign_data(hash, 32, private_key, algo, signature_out, sig_len);
}

int cupolas_signature_sign_data(const uint8_t *data, size_t data_len, const char *private_key,
                                cupolas_sig_algo_t algo, uint8_t *signature_out, size_t *sig_len)
{
    if (!data || !private_key || !signature_out || !sig_len) {
        return CUPOLAS_SIG_INVALID;
    }

#ifdef CUPOLAS_USE_OPENSSL
    EVP_PKEY *pkey = NULL;
    EVP_MD_CTX *md_ctx = NULL;
    cupolas_sig_result_t rc = sig_begin(private_key, algo, true, &pkey, &md_ctx);
    if (rc != CUPOLAS_SIG_OK) {
        return rc;
    }

    int ret = CUPOLAS_SIG_INVALID;
    size_t required_len = *sig_len;
    if (EVP_DigestSign(md_ctx, signature_out, &required_len, data, data_len) == 1) {
        *sig_len = required_len;
        ret = CUPOLAS_SIG_OK;
    }

    EVP_MD_CTX_free(md_ctx);
    EVP_PKEY_free(pkey);
    return ret;
#else
    (void)data_len;
    (void)algo;
    if (sig_len)
        *sig_len = 0;
    return CUPOLAS_SIG_ALGO_UNSUPPORTED;
#endif
}

const char *cupolas_signature_result_string(cupolas_sig_result_t result)
{
    switch (result) {
    case CUPOLAS_SIG_OK:
        return "Signature valid";
    case CUPOLAS_SIG_INVALID:
        return "Signature invalid";
    case CUPOLAS_SIG_EXPIRED:
        return "Signature expired";
    case CUPOLAS_SIG_REVOKED:
        return "Signature revoked";
    case CUPOLAS_SIG_UNTRUSTED:
        return "Untrusted signer";
    case CUPOLAS_SIG_TAMPERED:
        return "Code tampered";
    case CUPOLAS_SIG_NO_SIGNATURE:
        return "No signature found";
    case CUPOLAS_SIG_CERT_INVALID:
        return "Invalid certificate";
    case CUPOLAS_SIG_CERT_EXPIRED:
        return "Certificate expired";
    case CUPOLAS_SIG_ALGO_UNSUPPORTED:
        return "Unsupported algorithm";
    default:
        return "Unknown error";
    }
}

const char *cupolas_signature_algo_string(cupolas_sig_algo_t algo)
{
    switch (algo) {
    case CUPOLAS_SIG_ALGO_RSA_SHA256:
        return "RSA-SHA256";
    case CUPOLAS_SIG_ALGO_RSA_SHA384:
        return "RSA-SHA384";
    case CUPOLAS_SIG_ALGO_RSA_SHA512:
        return "RSA-SHA512";
    case CUPOLAS_SIG_ALGO_ECDSA_P256:
        return "ECDSA-P256";
    case CUPOLAS_SIG_ALGO_ECDSA_P384:
        return "ECDSA-P384";
    case CUPOLAS_SIG_ALGO_ED25519:
        return "Ed25519";
    default:
        return "Unknown";
    }
}

uint64_t cupolas_signature_get_timestamp(void)
{
    return (uint64_t)time(NULL);
}

int cupolas_signature_check_validity(uint64_t not_before, uint64_t not_after)
{
    uint64_t now = cupolas_signature_get_timestamp();

    if (now < not_before) {
        return CUPOLAS_SIG_CERT_INVALID;
    }

    if (now > not_after) {
        return CUPOLAS_SIG_CERT_EXPIRED;
    }

    return CUPOLAS_SIG_OK;
}
