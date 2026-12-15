// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file gateway_dispatch_hall_internal.h
 * @brief hall 事件提取与排序原语在派发面与事件存储单元间的内部契约。
 *
 * 类型与跨单元原语声明，供 gateway_dispatch_hall.c 与
 * gateway_dispatch_hall_evt.c 共享。
 */

#ifndef GATEWAY_DISPATCH_HALL_INTERNAL_H
#define GATEWAY_DISPATCH_HALL_INTERNAL_H

#include "gateway_dispatch_internal.h"
#include "hall_event.h"

#include <stddef.h>

typedef struct {
    char ts_utc[HALL_EVT_TS_LEN];
    unsigned long seq;
    unsigned long long gseq;
    char *json;
} gw_hall_evt_t;

typedef struct {
    gw_hall_evt_t *items;
    size_t count;
    size_t cap;
} gw_hall_evt_list_t;

void hall_state_path(char *buf, size_t cap);
void hall_root(char *buf, size_t cap);
char *hall_respond(const cJSON *id, cJSON *result);
void gw_hall_evt_sort(gw_hall_evt_list_t *l);
void gw_hall_evt_free_all(gw_hall_evt_list_t *l);
void hall_walk(const char *dir, int depth, const char *tenant_filter,
               const char *task_filter, const char *cat_filter,
               gw_hall_evt_list_t *out);

#endif /* GATEWAY_DISPATCH_HALL_INTERNAL_H */
