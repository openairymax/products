// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file cupolas_signature_file.c
 * @brief 文件签名域：侧车签名读取、验签、签名者信息解析。
 *
 * 由 cupolas_signature.c 拆分（登记表/生命周期/数据签名保留在原文件）。
 * 侧车签名约定：<file>.sig，内容为原始签名字节；签名对象为文件内容的
 * SHA-256 摘要。算法不落盘，验签时按受支持算法集逐一探测。
 */

#include "cupolas_signature.h"
#include "cupolas_signature_internal.h"

#include "airy_memory.h"

#include <stdio.h>
#include <string.h>

#define SIG_READ_LIMIT (1024u * 1024u)

/* 读取整个侧车文件；不存在/超限/读失败返回 NULL。 */
static uint8_t *sig_read_all(const char *path, size_t *out_len)
{
    FILE *fp = fopen(path, "rb");
    if (!fp)
        return NULL;

    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        return NULL;
    }
    long size = ftell(fp);
    if (size <= 0 || (unsigned long)size > SIG_READ_LIMIT) {
        fclose(fp);
        return NULL;
    }
    if (fseek(fp, 0, SEEK_SET) != 0) {
        fclose(fp);
        return NULL;
    }

    uint8_t *buf = (uint8_t *)AIRY_MALLOC((size_t)size);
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

    *out_len = got;
    return buf;
}

/* 拼接 <file>.sig 路径；内存不足返回 NULL。 */
static char *sig_path_of(const char *path)
{
    size_t len = strlen(path);
    char *out = (char *)AIRY_MALLOC(len + sizeof(CUPOLAS_SIG_SUFFIX));
    if (!out)
        return NULL;
    AIRY_MEMCPY(out, path, len);
    AIRY_MEMCPY(out + len, CUPOLAS_SIG_SUFFIX, sizeof(CUPOLAS_SIG_SUFFIX));
    return out;
}

int cupolas_signature_verify_file(const char *file_path, const char *expected_signer,
                                  cupolas_sig_result_t *result)
{
    if (!file_path || !result)
        return CUPOLAS_SIG_INVALID;

    *result = CUPOLAS_SIG_NO_SIGNATURE;

    uint8_t hash[32] = {0};
    int ret = cupolas_signature_compute_hash(file_path, hash);
    if (ret != CUPOLAS_SIG_OK)
        return ret;

    char *sig_path = sig_path_of(file_path);
    if (!sig_path)
        return CUPOLAS_SIG_INVALID;

    size_t sig_len = 0;
    uint8_t *sig = sig_read_all(sig_path, &sig_len);
    AIRY_FREE(sig_path);
    if (!sig) {
        *result = CUPOLAS_SIG_NO_SIGNATURE;
        return CUPOLAS_SIG_NO_SIGNATURE;
    }

    char *cn = NULL;
    cupolas_sig_algo_t algo = CUPOLAS_SIG_ALGO_RSA_SHA256;
    ret = sig_verify_hash(hash, sig, sig_len, expected_signer, &cn, &algo);
    AIRY_FREE(sig);
    AIRY_FREE(cn);

    *result = (cupolas_sig_result_t)ret;
    return ret;
}

int cupolas_signature_get_signer_info(const char *file_path, cupolas_signer_info_t *info)
{
    if (!file_path || !info)
        return CUPOLAS_SIG_INVALID;

    AIRY_MEMSET(info, 0, sizeof(cupolas_signer_info_t));

    uint8_t hash[32] = {0};
    int ret = cupolas_signature_compute_hash(file_path, hash);
    if (ret != CUPOLAS_SIG_OK)
        return ret;

    char *sig_path = sig_path_of(file_path);
    if (!sig_path)
        return CUPOLAS_SIG_INVALID;

    size_t sig_len = 0;
    uint8_t *sig = sig_read_all(sig_path, &sig_len);
    AIRY_FREE(sig_path);
    if (!sig)
        return CUPOLAS_SIG_NO_SIGNATURE;

    char *cn = NULL;
    cupolas_sig_algo_t algo = CUPOLAS_SIG_ALGO_RSA_SHA256;
    ret = sig_verify_hash(hash, sig, sig_len, NULL, &cn, &algo);
    AIRY_FREE(sig);
    if (ret != CUPOLAS_SIG_OK) {
        AIRY_FREE(cn);
        return ret;
    }

    info->subject_cn = cn;
    info->algorithm = AIRY_STRDUP(cupolas_signature_algo_string(algo));
    if (!info->algorithm) {
        cupolas_signature_free_signer_info(info);
        return CUPOLAS_SIG_INVALID;
    }
    return CUPOLAS_SIG_OK;
}
