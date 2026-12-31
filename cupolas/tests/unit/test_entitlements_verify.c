// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/*
 * test_entitlements_verify.c - Entitlements load-time signature verification
 *
 * Covers the fail-closed load path: a signature that verifies against the
 * configured trust anchor admits the file with is_verified set, while a
 * tampered payload, a missing trust anchor or a revoked key_id is rejected.
 */

#include "security/cupolas_entitlements.h"
#include "security/cupolas_entitlements_internal.h"

#include <openssl/bio.h>
#include <openssl/evp.h>
#include <openssl/pem.h>

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <io.h>
#define unlink _unlink
static void set_env(const char *key, const char *val)
{
    _putenv_s(key, val);
}
static void clr_env(const char *key)
{
    _putenv_s(key, "");
}
#else
#include <unistd.h>
static void set_env(const char *key, const char *val)
{
    setenv(key, val, 1);
}
static void clr_env(const char *key)
{
    unsetenv(key);
}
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

static const char *k_base =
    "agent_id: agent://test\n"
    "version: \"1.0\"\n"
    "not_before: 0\n"
    "not_after: 9999999999\n"
    "key_id: test-key\n";

static char *dup_n(const char *src, size_t len)
{
    char *out = (char *)malloc(len + 1);
    if (out) {
        memcpy(out, src, len);
        out[len] = '\0';
    }
    return out;
}

static char *key_to_pem(EVP_PKEY *pkey, bool priv)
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

/* 新建唯一临时文件并写入 text，返回 0 时 path 可用。 */
static int make_tmp(char *path, size_t cap, const char *text)
{
#ifdef _WIN32
    if (tmpnam_s(path, cap) != 0)
        return -1;
    FILE *fp = fopen(path, "wb");
    if (!fp)
        return -1;
    size_t len = strlen(text);
    int ok = fwrite(text, 1, len, fp) == len;
    fclose(fp);
    return ok ? 0 : -1;
#else
    const char *tpl = "/tmp/airy-ent-test-XXXXXX";
    if (cap <= strlen(tpl))
        return -1;
    strcpy(path, tpl);
    int fd = mkstemp(path);
    if (fd < 0)
        return -1;
    size_t len = strlen(text);
    ssize_t n = write(fd, text, len);
    close(fd);
    if (n != (ssize_t)len) {
        unlink(path);
        return -1;
    }
    return 0;
#endif
}

static char *b64_of(const unsigned char *data, size_t len)
{
    size_t cap = 4 * ((len + 2) / 3) + 1;
    char *out = (char *)malloc(cap);
    if (!out)
        return NULL;
    int n = EVP_EncodeBlock((unsigned char *)out, data, (int)len);
    if (n <= 0) {
        free(out);
        return NULL;
    }
    out[n] = '\0';
    return out;
}

/* 构造带 signature 字段的完整授权书内容（签名原文不含 signature 行）。 */
static char *signed_content(EVP_PKEY *pkey)
{
    char *priv = key_to_pem(pkey, true);
    if (!priv)
        return NULL;

    /* 未签名原文不能经 load_string() 载入（fail-closed），签名侧只需
     * 原文载荷，直接构造仅携带 raw_content 的临时上下文。 */
    cupolas_entitlements_t *ent = (cupolas_entitlements_t *)calloc(1, sizeof(*ent));
    if (!ent) {
        free(priv);
        return NULL;
    }
    ent->raw_content = dup_n(k_base, strlen(k_base));
    if (!ent->raw_content) {
        free(ent);
        free(priv);
        return NULL;
    }

    unsigned char sig[512];
    size_t sig_len = sizeof(sig);
    int rc = cupolas_entitlements_sign(ent, priv, (char *)sig, &sig_len);
    free(ent->raw_content);
    free(ent);
    free(priv);
    if (rc != CUPOLAS_ENT_OK)
        return NULL;

    char *b64 = b64_of(sig, sig_len);
    if (!b64)
        return NULL;

    size_t len = strlen(k_base) + strlen(b64) + 16;
    char *out = (char *)malloc(len);
    if (out)
        snprintf(out, len, "%ssignature: %s\n", k_base, b64);
    free(b64);
    return out;
}


static char *with_signature(const char *content, const char *sig)
{
    const char *at = strstr(content, "signature:");
    if (!at)
        return NULL;
    size_t head = (size_t)(at - content);
    size_t len = head + strlen("signature: ") + strlen(sig) + 2;
    char *out = (char *)malloc(len);
    if (out)
        snprintf(out, len, "%.*ssignature: %s\n", (int)head, content, sig);
    return out;
}

static void clear_env(void)
{
    clr_env("AIRY_ENTITLEMENTS_TRUST_ANCHOR");
    clr_env("AIRY_ENTITLEMENTS_KEY_DIR");
    clr_env("AIRY_ENTITLEMENTS_REVOKED");
}

TEST(test_signed_entitlements_verify)
{
    clear_env();
    cupolas_entitlements_init();

    EVP_PKEY *pkey = gen_key();
    ASSERT(pkey != NULL, "RSA key generation should succeed");

    char *pub = key_to_pem(pkey, false);
    char *content = signed_content(pkey);
    char pub_path[512];
    ASSERT(pub != NULL && content != NULL, "signing prerequisites should be available");
    ASSERT(make_tmp(pub_path, sizeof(pub_path), pub) == 0, "public key file should be writable");
    set_env("AIRY_ENTITLEMENTS_TRUST_ANCHOR", pub_path);

    cupolas_entitlements_t *ent = NULL;
    int rc = cupolas_entitlements_load_string(content, &ent);
    ASSERT(rc == CUPOLAS_ENT_OK, "signed entitlements should load");
    ASSERT(ent->is_verified == 1, "signature should be verified at load time");
    ASSERT(ent->key_id && strcmp(ent->key_id, "test-key") == 0, "key_id should be parsed");
    cupolas_entitlements_free(ent);

    unlink(pub_path);
    free(content);
    free(pub);
    EVP_PKEY_free(pkey);
    clear_env();
    cupolas_entitlements_cleanup();
}

TEST(test_tampered_entitlements_rejected)
{
    clear_env();
    cupolas_entitlements_init();

    EVP_PKEY *pkey = gen_key();
    ASSERT(pkey != NULL, "RSA key generation should succeed");
    char *pub = key_to_pem(pkey, false);
    char *content = signed_content(pkey);
    char pub_path[512];
    ASSERT(pub != NULL && content != NULL, "signing prerequisites should be available");
    ASSERT(make_tmp(pub_path, sizeof(pub_path), pub) == 0, "public key file should be writable");
    set_env("AIRY_ENTITLEMENTS_TRUST_ANCHOR", pub_path);

    char *tampered = dup_n(content, strlen(content));
    ASSERT(tampered != NULL, "tampered copy should allocate");
    char *ver = strstr(tampered, "version: \"1.0\"");
    ASSERT(ver != NULL, "version field should be present");
    ver[10] = '9';

    cupolas_entitlements_t *ent = NULL;
    int rc = cupolas_entitlements_load_string(tampered, &ent);
    ASSERT(rc == CUPOLAS_ENT_SIGNATURE_INVALID, "tampered payload must be rejected");
    ASSERT(ent == NULL, "rejected load must not yield a context");

    free(tampered);
    unlink(pub_path);
    free(content);
    free(pub);
    EVP_PKEY_free(pkey);
    clear_env();
    cupolas_entitlements_cleanup();
}

TEST(test_missing_trust_anchor_rejected)
{
    clear_env();
    cupolas_entitlements_init();

    EVP_PKEY *pkey = gen_key();
    ASSERT(pkey != NULL, "RSA key generation should succeed");
    char *content = signed_content(pkey);
    ASSERT(content != NULL, "signed content should be available");

    cupolas_entitlements_t *ent = NULL;
    int rc = cupolas_entitlements_load_string(content, &ent);
    ASSERT(rc == CUPOLAS_ENT_SIGNATURE_INVALID, "signed file without anchor must be rejected");
    ASSERT(ent == NULL, "rejected load must not yield a context");

    free(content);
    EVP_PKEY_free(pkey);
    clear_env();
    cupolas_entitlements_cleanup();
}

TEST(test_revoked_key_rejected)
{
    clear_env();
    cupolas_entitlements_init();

    EVP_PKEY *pkey = gen_key();
    ASSERT(pkey != NULL, "RSA key generation should succeed");
    char *pub = key_to_pem(pkey, false);
    char *content = signed_content(pkey);
    char pub_path[512];
    char rev_path[512];
    ASSERT(pub != NULL && content != NULL, "signing prerequisites should be available");
    ASSERT(make_tmp(pub_path, sizeof(pub_path), pub) == 0, "public key file should be writable");
    set_env("AIRY_ENTITLEMENTS_TRUST_ANCHOR", pub_path);

    snprintf(rev_path, sizeof(rev_path), "%s.rev", pub_path);
    ASSERT(make_tmp(rev_path, sizeof(rev_path), "test-key\n") == 0, "revocation list should be writable");
    set_env("AIRY_ENTITLEMENTS_REVOKED", rev_path);

    cupolas_entitlements_t *ent = NULL;
    int rc = cupolas_entitlements_load_string(content, &ent);
    ASSERT(rc == CUPOLAS_ENT_SIGNATURE_INVALID, "revoked key must be rejected");
    ASSERT(ent == NULL, "rejected load must not yield a context");

    unlink(rev_path);
    unlink(pub_path);
    free(content);
    free(pub);
    EVP_PKEY_free(pkey);
    clear_env();
    cupolas_entitlements_cleanup();
}

TEST(test_unsigned_entitlements_rejected)
{
    clear_env();
    cupolas_entitlements_init();

    cupolas_entitlements_t *ent = NULL;
    int rc = cupolas_entitlements_load_string(k_base, &ent);
    ASSERT(rc == CUPOLAS_ENT_SIGNATURE_INVALID,
           "unsigned entitlements must be rejected fail-closed");
    ASSERT(ent == NULL, "rejected entitlements must not be returned");

    clear_env();
    cupolas_entitlements_cleanup();
}


TEST(test_malformed_base64_signature_rejected)
{
    clear_env();
    cupolas_entitlements_init();

    EVP_PKEY *pkey = gen_key();
    ASSERT(pkey != NULL, "RSA key generation should succeed");
    char *pub = key_to_pem(pkey, false);
    char *content = signed_content(pkey);
    char pub_path[512];
    ASSERT(pub != NULL && content != NULL, "signing prerequisites should be available");
    ASSERT(make_tmp(pub_path, sizeof(pub_path), pub) == 0, "public key file should be writable");
    set_env("AIRY_ENTITLEMENTS_TRUST_ANCHOR", pub_path);

    const char *bad[] = {"", "A", "AA", "====", "A===", "AA=A", "A=A=",
                         "AAAA====", "!!!!", "////"};
    int bad_seen = 0;
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        char *malformed = with_signature(content, bad[i]);
        ASSERT(malformed != NULL, "malformed content should build");
        cupolas_entitlements_t *ent = NULL;
        int rc = cupolas_entitlements_load_string(malformed, &ent);
        if (rc != CUPOLAS_ENT_SIGNATURE_INVALID || ent != NULL)
            bad_seen++;
        cupolas_entitlements_free(ent);
        free(malformed);
    }
    ASSERT(bad_seen == 0, "malformed base64 signature must be rejected without crash");

    unlink(pub_path);
    free(content);
    free(pub);
    EVP_PKEY_free(pkey);
    clear_env();
    cupolas_entitlements_cleanup();
}

static void run_all_tests(void)
{
    printf("\n=== Cupolas Entitlements Signature Tests ===\n\n");

    RUN_TEST(test_signed_entitlements_verify);
    RUN_TEST(test_tampered_entitlements_rejected);
    RUN_TEST(test_missing_trust_anchor_rejected);
    RUN_TEST(test_revoked_key_rejected);
    RUN_TEST(test_unsigned_entitlements_rejected);
    RUN_TEST(test_malformed_base64_signature_rejected);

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
