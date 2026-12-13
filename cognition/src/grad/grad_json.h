// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file grad_json.h
 * @brief GRAD 拼接缓冲（JSON 视图序列化的域内分片接口）。
 *
 * pbuf 是「估算容量 + 溢出兜底」的定长拼接缓冲：写满即置 over 位，由调用
 * 方按 AIRY_E2BIG 整体失败，不做逐段重分配。修补域（grad_patch.c 的
 * patch_emit）与视图序列化域（grad_json.c）都要逐段落字，故实现只有一份，
 * 放独立头文件供两侧共用——单文件行数上限不该以复制实现为代价。
 *
 * 仅 grad 域内部可见，不进公共契约头。
 */

#ifndef AIRY_GRAD_JSON_H
#define AIRY_GRAD_JSON_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    char *buf;
    size_t cap;
    size_t len;
    int over;
} pbuf_t;

void pbuf_init(pbuf_t *b, size_t cap);
void pbuf_puts(pbuf_t *b, const char *s);
void pbuf_putc(pbuf_t *b, char c);
void pbuf_put_i64(pbuf_t *b, int64_t v);
void pbuf_put_u32(pbuf_t *b, uint32_t v);
void pbuf_puts_esc(pbuf_t *b, const char *s);

#endif /* AIRY_GRAD_JSON_H */
