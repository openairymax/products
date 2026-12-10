// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file cupolas_signature_internal.h
 * @brief 签名模块内部接口：文件侧车签名校验与信任锚匹配。
 *
 * 文件签名域拆到 cupolas_signature_file.c，只保留一个跨文件入口：
 * 给定内容哈希，在已登记的可信 signer 中尝试验证，返回命中的 signer。
 */

#ifndef CUPOLAS_SIGNATURE_INTERNAL_H
#define CUPOLAS_SIGNATURE_INTERNAL_H

#include "cupolas_signature.h"

#include <stddef.h>
#include <stdint.h>

/* 侧车签名文件后缀：<被签名文件>.sig，内容为原始签名字节。 */
#define CUPOLAS_SIG_SUFFIX ".sig"

/**
 * @brief 用可信 signer 的公钥验证内容哈希。
 *
 * @param[in] hash 32 字节 SHA-256 摘要
 * @param[in] sig 签名字节
 * @param[in] sig_len 签名字节数
 * @param[in] expected_signer 期望的 signer CN；NULL 表示任意可信 signer
 * @param[out] out_cn 命中 signer 的 CN（OWNER，调用方 AIRY_FREE）
 * @param[out] out_algo 命中的签名算法（可为 NULL）
 * @return CUPOLAS_SIG_OK 命中；CUPOLAS_SIG_UNTRUSTED 无匹配；其他错误码
 */
int sig_verify_hash(const uint8_t hash[32], const uint8_t *sig, size_t sig_len,
                    const char *expected_signer, char **out_cn,
                    cupolas_sig_algo_t *out_algo);

#endif /* CUPOLAS_SIGNATURE_INTERNAL_H */
