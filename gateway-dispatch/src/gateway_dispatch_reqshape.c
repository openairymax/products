// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/*
 * @file gateway_dispatch_reqshape.c
 * @brief 请求封装形态判定：短请求拒绝，定长魔数拷贝前先验证可读长度。
 */

#include "gateway_dispatch_reqshape.h"

#include "http_gateway.h"

#include <stdint.h>
#include <string.h>

int gateway_dispatch_req_shape(const void *request, gateway_dispatch_req_view_t *view)
{
    if (!request || !view)
        return -1;

    const unsigned char *raw = (const unsigned char *)request;
    size_t probe = 0;
    while (probe < sizeof(uint32_t) && raw[probe] != 0)
        probe++;
    if (probe < sizeof(uint32_t))
        return -1;

    view->method = "POST";
    view->path = NULL;
    view->body = (const char *)request;

    if (raw[0] != '{' && raw[0] != '[') {
        uint32_t magic = 0;
        __builtin_memcpy(&magic, request, sizeof(magic));
        if (magic == GATEWAY_HTTP_REQUEST_MAGIC) {
            const gateway_http_request_t *http =
                (const gateway_http_request_t *)request;
            view->method = http->method ? http->method : "POST";
            view->path = http->path;
            view->body = http->body ? http->body : "";
        }
    }
    return 0;
}
