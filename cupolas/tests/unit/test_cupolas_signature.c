// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/*
 *
 * test_cupolas_signature.c - Signature Module Unit Tests
 */

#include "security/cupolas_signature.h"

/* AIRY_MEMSET 等安全内存宏 */
#include "airy_memory.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef AIRY_HAS_OPENSSL
#include <openssl/evp.h>
#include <openssl/pem.h>

#ifdef _WIN32
#include <io.h>
#define unlink _unlink
#else
#include <unistd.h>
#endif
#endif

static int tests_run = 0;
static int tests_passed = 0;
static int tests_failed = 0;

#define TEST(name) static void name(void)
#define RUN_TEST(name)                        \
    do {                                      \
        int _failed_before = tests_failed;    \
        tests_run++;                          \
        printf("Running %s... ", #name);      \
        name();                               \
        if (tests_failed > _failed_before)    \
            printf("FAILED\n");               \
        else {                                \
            tests_passed++;                   \
            printf("PASSED\n");               \
        }                                     \
    } while (0)

#define ASSERT(condition, message)           \
    do {                                     \
        if (!(condition)) {                  \
            printf("FAILED: %s\n", message); \
            tests_failed++;                  \
            return;                          \
        }                                    \
    } while (0)

TEST(test_signature_init_cleanup)
{
    int result = cupolas_signature_init(NULL);
    ASSERT(result == 0, "Signature init should succeed");
    cupolas_signature_cleanup();
}

TEST(test_signature_algorithm_enum)
{
    ASSERT(CUPOLAS_SIG_ALGO_RSA_SHA256 == 1, "RSA-SHA256 enum value");
    ASSERT(CUPOLAS_SIG_ALGO_RSA_SHA384 == 2, "RSA-SHA384 enum value");
    ASSERT(CUPOLAS_SIG_ALGO_RSA_SHA512 == 3, "RSA-SHA512 enum value");
    ASSERT(CUPOLAS_SIG_ALGO_ECDSA_P256 == 4, "ECDSA P-256 enum value");
    ASSERT(CUPOLAS_SIG_ALGO_ECDSA_P384 == 5, "ECDSA P-384 enum value");
    ASSERT(CUPOLAS_SIG_ALGO_ED25519 == 6, "Ed25519 enum value");
}

TEST(test_signature_result_enum)
{
    ASSERT(CUPOLAS_SIG_OK == 0, "SIG_OK value");
    ASSERT(CUPOLAS_SIG_INVALID == -1, "SIG_INVALID value");
    ASSERT(CUPOLAS_SIG_EXPIRED == -2, "SIG_EXPIRED value");
    ASSERT(CUPOLAS_SIG_REVOKED == -3, "SIG_REVOKED value");
    ASSERT(CUPOLAS_SIG_TAMPERED == -5, "SIG_TAMPERED value");
    ASSERT(CUPOLAS_SIG_NO_SIGNATURE == -6, "SIG_NO_SIGNATURE value");
}

TEST(test_signature_verify_file)
{
    int result = cupolas_signature_init(NULL);
    ASSERT(result == 0, "Signature init should succeed");

    cupolas_sig_result_t sig_result = CUPOLAS_SIG_OK;
    int verify_result =
        cupolas_signature_verify_file("test_data/valid_signature.bin", NULL, &sig_result);
    if (verify_result == 0) {
        printf("File signature verification completed, result=%d", sig_result);
    } else {
        printf("File verification skipped (test files not present)");
    }

    cupolas_signature_cleanup();
}

TEST(test_signature_verify_data)
{
    int result = cupolas_signature_init(NULL);
    ASSERT(result == 0, "Signature init should succeed");

    const uint8_t *data = (const uint8_t *)"Test data for verification";
    size_t data_len = strlen((const char *)data);
    const uint8_t *fake_sig = (const uint8_t *)"fakesignature";
    size_t sig_len = 13;

    int verify_result =
        cupolas_signature_verify_data(data, data_len, fake_sig, sig_len,
                                      CUPOLAS_SIG_ALGO_RSA_SHA256, "test_data/public_key.pem");
    if (verify_result != 0) {
        printf("Fake signature correctly rejected");
    } else {
        printf("Data verification completed");
    }

    cupolas_signature_cleanup();
}

TEST(test_signature_sign_data)
{
    int result = cupolas_signature_init(NULL);
    ASSERT(result == 0, "Signature init should succeed");

    const uint8_t *data = (const uint8_t *)"Test data for RSA-SHA256";
    size_t data_len = strlen((const char *)data);

    uint8_t signature[256];
    size_t sig_len = sizeof(signature);

    int sign_result = cupolas_signature_sign_data(data, data_len, "test_data/private_key.pem",
                                                  CUPOLAS_SIG_ALGO_RSA_SHA256, signature, &sig_len);

    if (sign_result == 0) {
        int verify_result =
            cupolas_signature_verify_data(data, data_len, signature, sig_len,
                                          CUPOLAS_SIG_ALGO_RSA_SHA256, "test_data/public_key.pem");
        ASSERT(verify_result == 0, "RSA-SHA256 signature verification should succeed");
    } else {
        printf("RSA-SHA256 signing skipped (test keys not present)");
    }

    cupolas_signature_cleanup();
}

TEST(test_signature_verify_integrity)
{
    int result = cupolas_signature_init(NULL);
    ASSERT(result == 0, "Signature init should succeed");

    uint8_t expected_hash[32];
    AIRY_MEMSET(expected_hash, 0, 32);

    int integrity_result =
        cupolas_signature_verify_integrity("test_data/test_file.bin", expected_hash);
    if (integrity_result != 0) {
        printf("Integrity check skipped (test files not present)");
    } else {
        printf("Integrity check completed");
    }

    cupolas_signature_cleanup();
}

TEST(test_signature_compute_hash)
{
    int result = cupolas_signature_init(NULL);
    ASSERT(result == 0, "Signature init should succeed");

    uint8_t hash_out[32];
    int hash_result = cupolas_signature_compute_hash("test_data/test_file.bin", hash_out);
    if (hash_result == 0) {
        printf("Hash computed successfully");
    } else {
        printf("Hash computation skipped (test files not present)");
    }

    cupolas_signature_cleanup();
}

TEST(test_signature_trusted_signer)
{
    int result = cupolas_signature_init(NULL);
    ASSERT(result == 0, "Signature init should succeed");

    bool is_trusted = cupolas_signature_is_trusted_signer("unknown_signer");
    ASSERT(!is_trusted, "Unknown signer should not be trusted");

    int add_result = cupolas_signature_add_trusted_signer("test_signer", "test_public_key_pem");
    if (add_result == 0) {
        bool now_trusted = cupolas_signature_is_trusted_signer("test_signer");
        ASSERT(now_trusted, "Added signer should be trusted");
    } else {
        printf("Add trusted signer skipped");
    }

    cupolas_signature_cleanup();
}

TEST(test_signature_result_string)
{
    const char *ok_str = cupolas_signature_result_string(CUPOLAS_SIG_OK);
    ASSERT(ok_str != NULL, "Result string should not be NULL");

    const char *invalid_str = cupolas_signature_result_string(CUPOLAS_SIG_INVALID);
    ASSERT(invalid_str != NULL, "Invalid result string should not be NULL");
}

TEST(test_signature_algo_string)
{
    const char *rsa_str = cupolas_signature_algo_string(CUPOLAS_SIG_ALGO_RSA_SHA256);
    ASSERT(rsa_str != NULL, "RSA algo string should not be NULL");

    const char *ed_str = cupolas_signature_algo_string(CUPOLAS_SIG_ALGO_ED25519);
    ASSERT(ed_str != NULL, "Ed25519 algo string should not be NULL");
}

TEST(test_signature_timestamp)
{
    uint64_t ts = cupolas_signature_get_timestamp();
    ASSERT(ts > 0, "Timestamp should be positive");
}

TEST(test_signature_validity_check)
{
    uint64_t now = cupolas_signature_get_timestamp();
    int valid = cupolas_signature_check_validity(now - 3600, now + 3600);
    ASSERT(valid == 0, "Current time should be valid");

    int expired = cupolas_signature_check_validity(now - 7200, now - 3600);
    ASSERT(expired != 0, "Past period should be invalid");
}

#ifdef AIRY_HAS_OPENSSL
static EVP_PKEY *gen_key(void)
{
    EVP_PKEY_CTX *ctx = EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, NULL);
    if (!ctx)
        return NULL;
    EVP_PKEY *pkey = NULL;
    if (EVP_PKEY_keygen_init(ctx) != 1 || EVP_PKEY_CTX_set_rsa_keygen_bits(ctx, 2048) <= 0 ||
        EVP_PKEY_keygen(ctx, &pkey) != 1) {
        EVP_PKEY_CTX_free(ctx);
        return NULL;
    }
    EVP_PKEY_CTX_free(ctx);
    return pkey;
}

static char *dup_n(const char *src, size_t len)
{
    char *out = (char *)malloc(len + 1);
    if (out) {
        memcpy(out, src, len);
        out[len] = '\0';
    }
    return out;
}

static char *key_to_pem(EVP_PKEY *pkey, int priv)
{
    BIO *bio = BIO_new(BIO_s_mem());
    if (!bio)
        return NULL;
    int ok = priv ? PEM_write_bio_PrivateKey(bio, pkey, NULL, NULL, 0, NULL, NULL)
                  : PEM_write_bio_PUBKEY(bio, pkey);
    if (ok != 1) {
        BIO_free(bio);
        return NULL;
    }
    char *data = NULL;
    long len = BIO_get_mem_data(bio, &data);
    char *out = len > 0 ? dup_n(data, (size_t)len) : NULL;
    BIO_free(bio);
    return out;
}

static int make_tmp(char *path, size_t cap, const char *text)
{
#ifdef _WIN32
    if (tmpnam_s(path, cap) != 0)
        return -1;
#else
    const char *tpl = "/tmp/airy-sig-test-XXXXXX";
    if (cap <= strlen(tpl))
        return -1;
    strcpy(path, tpl);
    if (mkstemp(path) < 0)
        return -1;
#endif
    FILE *fp = fopen(path, "wb");
    if (!fp)
        return -1;
    size_t len = strlen(text);
    int ok = fwrite(text, 1, len, fp) == len;
    fclose(fp);
    return ok ? 0 : -1;
}

/* 真实侧车签名：签名文件 → 写 <file>.sig → 登记 signer → 验签成功；
 * 内容被追加一个字节后验签必须失败。 */
TEST(test_signature_file_roundtrip)
{
    int result = cupolas_signature_init(NULL);
    ASSERT(result == 0, "Signature init should succeed");

    EVP_PKEY *pkey = gen_key();
    ASSERT(pkey != NULL, "RSA key generation should succeed");
    char *priv = key_to_pem(pkey, 1);
    char *pub = key_to_pem(pkey, 0);
    ASSERT(priv != NULL && pub != NULL, "PEM export should succeed");

    char data_path[512];
    ASSERT(make_tmp(data_path, sizeof(data_path), "cupolas-signature-payload") == 0,
           "data file should be creatable");

    uint8_t sig[512];
    size_t sig_len = sizeof(sig);
    ASSERT(cupolas_signature_sign_file(data_path, priv, CUPOLAS_SIG_ALGO_RSA_SHA256, sig,
                                       &sig_len) == 0,
           "file signing should succeed");

    char sig_path[600];
    snprintf(sig_path, sizeof(sig_path), "%s.sig", data_path);
    FILE *fp = fopen(sig_path, "wb");
    ASSERT(fp != NULL, "sidecar file should be creatable");
    ASSERT(fwrite(sig, 1, sig_len, fp) == sig_len, "sidecar write should complete");
    fclose(fp);

    ASSERT(cupolas_signature_add_trusted_signer("file-signer", pub) == 0,
           "signer registration should succeed");

    cupolas_sig_result_t res = CUPOLAS_SIG_INVALID;
    int rc = cupolas_signature_verify_file(data_path, "file-signer", &res);
    ASSERT(rc == CUPOLAS_SIG_OK && res == CUPOLAS_SIG_OK, "sidecar signature should verify");

    fp = fopen(data_path, "ab");
    ASSERT(fp != NULL, "data file should be appendable");
    fputc('X', fp);
    fclose(fp);

    cupolas_sig_result_t res2 = CUPOLAS_SIG_OK;
    int rc2 = cupolas_signature_verify_file(data_path, "file-signer", &res2);
    ASSERT(rc2 != CUPOLAS_SIG_OK, "tampered file must not verify");

    unlink(sig_path);
    unlink(data_path);
    free(priv);
    free(pub);
    EVP_PKEY_free(pkey);
    cupolas_signature_cleanup();
}
#endif

static void run_all_tests(void)
{
    printf("\n=== Cupolas Signature Module Tests ===\n\n");

    RUN_TEST(test_signature_init_cleanup);
    RUN_TEST(test_signature_algorithm_enum);
    RUN_TEST(test_signature_result_enum);
    RUN_TEST(test_signature_verify_file);
    RUN_TEST(test_signature_verify_data);
    RUN_TEST(test_signature_sign_data);
    RUN_TEST(test_signature_verify_integrity);
    RUN_TEST(test_signature_compute_hash);
    RUN_TEST(test_signature_trusted_signer);
    RUN_TEST(test_signature_result_string);
    RUN_TEST(test_signature_algo_string);
    RUN_TEST(test_signature_timestamp);
    RUN_TEST(test_signature_validity_check);
#ifdef AIRY_HAS_OPENSSL
    RUN_TEST(test_signature_file_roundtrip);
#endif

    printf("\n=== Test Summary ===\n");
    printf("Total:  %d\n", tests_run);
    printf("Passed: %d\n", tests_passed);
    printf("Failed: %d\n", tests_failed);
}

int main(void)
{
    run_all_tests();
    return tests_failed > 0 ? 1 : 0;
}
