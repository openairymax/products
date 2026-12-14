// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file cupolas_signature_label.c
 * @brief 签名结果码与算法名的可读投影，以及证书有效期判定。
 *
 * 与 cupolas_signature.c 的分界是「形态 vs 机制」：本文件只把枚举投影成
 * 人读字符串、把墙上时间与有效期区间换算成结果码，不碰密钥、哈希与信任
 * 存储；签名与验签留在机制侧。公开声明仍在 cupolas_signature.h。
 */

#include "cupolas_signature.h"

#include <time.h>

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
