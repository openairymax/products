/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/*
 * cupolas_entitlements_internal.h - 内部共享头（entitlements 三模块域）
 *
 * 公共头 cupolas_entitlements.h 保持不透明（struct cupolas_entitlements
 * 仅在此处补全），供 core/parse/crypto 三个实现文件共享结构体与跨模块
 * 内部接口，避免在公共 API 中暴露实现细节。
 */

#ifndef CUPOLAS_ENTITLEMENTS_INTERNAL_H
#define CUPOLAS_ENTITLEMENTS_INTERNAL_H

#include "cupolas_entitlements.h"

#include "platform.h"
#include "atomic_compat.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 完整结构定义（公共头保持不透明） */
struct cupolas_entitlements {
    cupolas_entitlements_info_t info;
    char *raw_content;
    char *signature;
    char *key_id;
    size_t sig_len;
    uint64_t load_time;
    int is_verified;
    airy_mtx_t lock;
};

/* parse 模块（cupolas_entitlements_parse.c） */
void cupolas_free_string_array(char **arr, size_t count);
int cupolas_parse_entitlements_content(const char *content, cupolas_entitlements_info_t *info);

/* 顶层字段抽取：返回 `key: value` 的值（OWNER，调用方 AIRY_FREE）；
 * 未命中/内存不足返回 NULL。 */
char *cupolas_ent_field(const char *content, const char *key);

/**
 * @brief 载入时的签名自校验：解析 signature（base64），解析信任锚并验签。
 *
 * 无 signature 字段或空签名返回 CUPOLAS_ENT_SIGNATURE_INVALID（fail-closed）；
 * 有签名但无信任锚、key 被吊销或验签失败时返回错误，调用方须释放对象。
 *
 * @param entitlements 已完成内容解析的授权书
 * @param signature_b64 文件中的 signature 字段值；NULL/空表示未签名
 * @return CUPOLAS_ENT_OK 或错误码
 */
int cupolas_ent_autoverify(cupolas_entitlements_t *entitlements, const char *signature_b64);

/* crypto 模块（cupolas_entitlements_crypto.c）：fail-closed 预仲裁检查
 * （签名已校验且处于有效期内，否则一律拒绝）。 */
int entitlements_verified_valid(cupolas_entitlements_t *entitlements);

#ifdef __cplusplus
}
#endif

#endif /* CUPOLAS_ENTITLEMENTS_INTERNAL_H */
