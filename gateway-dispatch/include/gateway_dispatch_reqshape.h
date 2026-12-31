/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/*
 * @file gateway_dispatch_reqshape.h
 * @brief 隔离 HTTP 包装与裸 JSON 请求体，并拒绝短于协议头的输入。
 */

#ifndef AIRY_GATEWAY_DISPATCH_REQSHAPE_H
#define AIRY_GATEWAY_DISPATCH_REQSHAPE_H

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    const char *method;
    const char *path;
    const char *body;
} gateway_dispatch_req_view_t;

/* 返回 0 表示请求长度足够并可安全解析，-1 表示非法短请求。 */
int gateway_dispatch_req_shape(const void *request, gateway_dispatch_req_view_t *view);

#ifdef __cplusplus
}
#endif

#endif
