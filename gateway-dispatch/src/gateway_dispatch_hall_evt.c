// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file gateway_dispatch_hall_evt.c
 * @brief hall 事件流存储聚合：目录遍历、事件提取、排序与 JSON-RPC 封装。
 */

#include "gateway_dispatch_hall_internal.h"

#include "gateway_hall_store.h"
#include "syscalls.h"

#include "hall_event.h"
#include "io.h"
#include "logging.h"
#include "platform.h"
#include "airy_dirent.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void hall_state_path(char *buf, size_t cap)
{
    /* 收敛到 data/agentrt/state（AIRY_HOME 路径体系），与写入方
     * work_hall_persist.c 一致。 */
    const char *data = airy_data_dir();
    if (data && data[0])
        snprintf(buf, cap, "%s/%s", data, GATEWAY_DISPATCH_HALL_STATE_REL);
    else
        snprintf(buf, cap, "%s", GATEWAY_DISPATCH_HALL_STATE_REL);
}

void hall_root(char *buf, size_t cap)
{
    const char *data = airy_data_dir();
    if (data && data[0])
        snprintf(buf, cap, "%s/%s", data, HALL_EVT_ROOT_REL);
    else
        snprintf(buf, cap, "%s", HALL_EVT_ROOT_REL);
}

/* ── JSON-RPC result envelope (shared by hall.* methods) ──────────── */

char *hall_respond(const cJSON *id, cJSON *result)
{
    cJSON *out = cJSON_CreateObject();
    if (!out) {
        cJSON_Delete(result);
        return NULL;
    }
    cJSON_AddStringToObject(out, "jsonrpc", "2.0");
    if (id && cJSON_IsNumber(id))
        cJSON_AddNumberToObject(out, "id", id->valuedouble);
    else
        cJSON_AddNullToObject(out, "id");
    cJSON_AddItemToObject(out, "result", result);
    char *s = cJSON_PrintUnformatted(out);
    cJSON_Delete(out);
    return s;
}

/* ── growable event array ─────────────────────────────────────────── */

typedef struct {
    char ts_utc[HALL_EVT_TS_LEN]; /* sort key 1 (fixed width, lexical) */
    unsigned long seq;            /* per-category counter (legacy fallback) */
    unsigned long long gseq;      /* sort key 2: ledger-wide write order */
    char *json;                   /* compact event JSON (OWNER) */
} gw_hall_evt_t;

typedef struct {
    gw_hall_evt_t *items;
    size_t count;
    size_t cap;
} gw_hall_evt_list_t;

static int gw_hall_evt_reserve(gw_hall_evt_list_t *l, size_t extra)
{
    if (l->count + extra <= l->cap)
        return 0;
    size_t ncap = l->cap ? l->cap * 2 : 64;
    while (ncap < l->count + extra)
        ncap *= 2;
    gw_hall_evt_t *ni = (gw_hall_evt_t *)AIRY_REALLOC(l->items, ncap * sizeof(*ni));
    if (!ni)
        return -1;
    l->items = ni;
    l->cap = ncap;
    return 0;
}

static void gw_hall_evt_push(gw_hall_evt_list_t *l, const char *ts_utc, unsigned long seq,
                             unsigned long long gseq, char *json)
{
    if (gw_hall_evt_reserve(l, 1) != 0) {
        AIRY_FREE(json);
        return;
    }
    gw_hall_evt_t *e = &l->items[l->count++];
    AIRY_STRNCPY_TERM(e->ts_utc, ts_utc ? ts_utc : "", sizeof(e->ts_utc));
    e->seq = seq;
    e->gseq = gseq;
    e->json = json;
}

/* Ordering: (ts_utc, gseq). gseq is the ledger-wide write counter, so it is
 * the only key that orders events written into different category
 * directories within the same millisecond. Legacy files without gseq fall
 * back to their per-directory seq (still correct within one category). */
static int gw_hall_evt_before(const gw_hall_evt_t *a, const gw_hall_evt_t *b)
{
    int c = strcmp(a->ts_utc, b->ts_utc);
    if (c != 0)
        return c < 0;
    unsigned long long ga = a->gseq ? a->gseq : (unsigned long long)a->seq;
    unsigned long long gb = b->gseq ? b->gseq : (unsigned long long)b->seq;
    return ga < gb;
}

/* insertion sort by (ts_utc, gseq) — hall event counts are small (KBs) */
void gw_hall_evt_sort(gw_hall_evt_list_t *l)
{
    for (size_t i = 1; i < l->count; i++) {
        gw_hall_evt_t key = l->items[i];
        size_t j = i;
        while (j > 0 && gw_hall_evt_before(&key, &l->items[j - 1]))
            j--;
        if (j != i) {
            for (size_t k = i; k > j; k--)
                l->items[k] = l->items[k - 1];
            l->items[j] = key;
        }
    }
}

void gw_hall_evt_free_all(gw_hall_evt_list_t *l)
{
    for (size_t i = 0; i < l->count; i++)
        AIRY_FREE(l->items[i].json);
    AIRY_FREE(l->items);
    l->items = NULL;
    l->count = 0;
    l->cap = 0;
}

/* Scan one hall file: parse its name + build the event. Returns 0 when the
 * file contributed an event, -1 otherwise (skipped). */
static int hall_collect_file(const char *path, const char *name, gw_hall_evt_list_t *out)
{
    hall_evt_parts_t parts;
    if (hall_evt_parse(name, &parts) != 0)
        return -1;
    char ts_utc[HALL_EVT_TS_LEN];
    size_t tlen = parts.ts_utc_len;
    if (tlen >= sizeof(ts_utc))
        tlen = sizeof(ts_utc) - 1;
    AIRY_MEMCPY(ts_utc, parts.ts_utc, tlen);
    ts_utc[tlen] = '\0';

    char *json = hall_evt_flat_file(path);
    if (!json)
        return -1;
    /* gseq lives in the file header; the flatten step puts it ahead of
     * `content`, so the ledger-wide write counter is available without a
     * second parse. */
    gw_hall_evt_push(out, ts_utc, hall_evt_seq(name), hall_evt_gseq_of(json), json);
    return 0;
}

/* Recursively scan the hall root. Directory layout:
 *   <root>/<tenant>/<task>/<category>/events.json   (depth 0=root,1=tenant,2=task,3=cat)
 * `tenant_filter`/`task_filter`/`cat_filter` are optional exact matches
 * (NULL = any); files are collected into `out`. */

typedef struct {
    int depth;
    const char *tf, *kf, *cf;
    gw_hall_evt_list_t *out;
} hall_walk_ctx_t;

void hall_walk_visit(const char *dir, const char *name, const char *sub, void *ud)
{
    hall_walk_ctx_t *x = ud;
    if (x->depth == 3) {
        hall_collect_file(sub, name, x->out);
        return;
    }
    /* depth 0/1/2: subdirectories (tenant/task/category) */
    if ((x->depth == 0 && x->tf && strcmp(name, x->tf) != 0) ||
        (x->depth == 1 && x->kf && strcmp(name, x->kf) != 0) ||
        (x->depth == 2 && x->cf && strcmp(name, x->cf) != 0))
        return;
    hall_walk_ctx_t nx = *x;
    nx.depth++;
    gw_hall_dir_walk(sub, hall_walk_visit, &nx);
}

static void hall_walk(const char *dir, int depth, const char *tenant_filter,
                         const char *task_filter, const char *cat_filter, gw_hall_evt_list_t *out)
{
    hall_walk_ctx_t x = { depth, tenant_filter, task_filter, cat_filter, out };
    gw_hall_dir_walk(dir, hall_walk_visit, &x);
}

/* ── method implementations ───────────────────────────────────────── */

