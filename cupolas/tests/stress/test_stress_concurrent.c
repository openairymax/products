// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/*
 * test_stress_concurrent.c - cupolas 并发压力用例（64 线程）
 *
 * 每条腿都带判据：线程起不来、返回值与策略期望不一致、审计条目丢失或
 * 计数不符、缓存命中为 0，任一发生即以非零退出。此前这里是「只打印」的
 * 形态——`main` 恒 0、断言只有 printf，红被 ctest 记成绿。
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <pthread.h>
#include <unistd.h>
#endif

#include "audit/audit.h"
#include "cupolas.h"
#include "permission/permission.h"

#include "platform.h"

#define STRESS_THREADS 64
#define PERM_OPS 10000
/* 审计腿的并发量刻意远小于队列上限（audit_logger 的 DEFAULT_QUEUE_SIZE
 * 为 10000）：本用例判的是「并发写入不丢、计数对得上」，不是队列容量；
 * 用超过容量的量去压，溢出丢弃会被误读成并发缺陷。 */
#define AUDIT_OPS 32

typedef struct {
    int id;
    int ops;
    int expect;
    audit_logger_t *audit;
    int ok;
    int bad;
    double lat_us;
} worker_t;

#ifdef _WIN32
typedef HANDLE thr_t;
#define THR_RET DWORD WINAPI
#else
typedef pthread_t thr_t;
#define THR_RET void *
#endif

static permission_engine_t *g_perm = NULL;

static THR_RET stress_worker(void *arg)
{
    worker_t *w = (worker_t *)arg;
    w->ok = 0;
    w->bad = 0;
    w->lat_us = 0.0;

    for (int i = 0; i < w->ops; i++) {
        uint64_t t0 = airy_time_ns();
        int rc;
        if (w->audit)
            rc = audit_logger_log_permission(w->audit, "stress_agent", "read", "resource", 1);
        else
            rc = permission_engine_check(g_perm, "test_agent", "read", "resource", NULL);
        w->lat_us += (double)(airy_time_ns() - t0) / 1000.0;

        if (rc == w->expect)
            w->ok++;
        else
            w->bad++;
    }

    w->lat_us /= (double)w->ops;
#ifdef _WIN32
    return 0;
#else
    return NULL;
#endif
}

static int spawn_one(thr_t *t, worker_t *w)
{
#ifdef _WIN32
    *t = CreateThread(NULL, 0, stress_worker, w, 0, NULL);
    return (*t != NULL) ? 0 : -1;
#else
    return (pthread_create(t, NULL, stress_worker, w) == 0) ? 0 : -1;
#endif
}

static void join_one(thr_t t)
{
#ifdef _WIN32
    WaitForSingleObject(t, INFINITE);
    CloseHandle(t);
#else
    pthread_join(t, NULL);
#endif
}

/* 返回启动失败的线程数；已启动的线程全部 join 完毕后才返回。 */
static int run_workers(worker_t *ws, thr_t *ts, int n)
{
    int live[STRESS_THREADS];
    int dead = 0;

    for (int i = 0; i < n; i++) {
        ws[i].id = i;
        live[i] = (spawn_one(&ts[i], &ws[i]) == 0);
        if (!live[i]) {
            printf("  thread %2d: failed to start\n", i);
            dead++;
        }
    }
    for (int i = 0; i < n; i++) {
        if (live[i])
            join_one(ts[i]);
    }
    return dead;
}

/* 腿 1：已下发 allow 规则下的并发检查必须恒允许。 */
static int leg_perm_allow(void)
{
    printf("\n=== permission checks (allow rule) ===\n");
    g_perm = permission_engine_create(NULL);
    if (!g_perm) {
        printf("  FAIL: permission_engine_create returned NULL\n");
        return 1;
    }
    int rc = permission_engine_add_rule(g_perm, "test_agent", "read", "resource", 1, 10);
    if (rc != cupolas_OK) {
        printf("  FAIL: add_rule rc=%d\n", rc);
        permission_engine_destroy(g_perm);
        g_perm = NULL;
        return 1;
    }

    worker_t ws[STRESS_THREADS];
    thr_t ts[STRESS_THREADS];
    memset(ws, 0, sizeof(ws));
    memset(ts, 0, sizeof(ts));
    for (int i = 0; i < STRESS_THREADS; i++) {
        ws[i].ops = PERM_OPS;
        ws[i].expect = 1;
    }

    int dead = run_workers(ws, ts, STRESS_THREADS);
    long long ok = 0, bad = 0;
    double lat = 0.0;
    for (int i = 0; i < STRESS_THREADS; i++) {
        ok += ws[i].ok;
        bad += ws[i].bad;
        lat += ws[i].lat_us;
    }
    printf("  ops=%lld ok=%lld bad=%lld avg_latency=%.2f us\n", ok + bad, ok, bad,
           lat / STRESS_THREADS);

    permission_engine_destroy(g_perm);
    g_perm = NULL;

    if (dead != 0 || ok + bad != (long long)STRESS_THREADS * PERM_OPS || bad != 0) {
        printf("  FAIL: dead_threads=%d bad_results=%lld\n", dead, bad);
        return 1;
    }
    return 0;
}

/* 腿 2：并发审计写入不得丢条目，计数器必须与提交量对得上。 */
static int leg_audit_conc(void)
{
    printf("\n=== concurrent audit writes ===\n");
    const char *tmp = airy_tmp_dir();
    char dir[512];
    snprintf(dir, sizeof(dir), "%s/airy-cupolas-stress", tmp ? tmp : ".");

    audit_logger_t *audit = audit_logger_create(dir, "stress_audit", 0, 0);
    if (!audit) {
        printf("  FAIL: audit_logger_create(%s) returned NULL\n", dir);
        return 1;
    }

    worker_t ws[STRESS_THREADS];
    thr_t ts[STRESS_THREADS];
    memset(ws, 0, sizeof(ws));
    memset(ts, 0, sizeof(ts));
    for (int i = 0; i < STRESS_THREADS; i++) {
        ws[i].ops = AUDIT_OPS;
        ws[i].expect = 0;
        ws[i].audit = audit;
    }

    int dead = run_workers(ws, ts, STRESS_THREADS);

    long long rejected = 0;
    for (int i = 0; i < STRESS_THREADS; i++)
        rejected += ws[i].bad;

    const uint64_t want = (uint64_t)STRESS_THREADS * AUDIT_OPS;
    uint64_t logged = 0, failed = 0;
    /* 队列长度归零早于写入落盘，计数需要短暂收敛窗口；有界等待后仍不
     * 收敛即判红，不用 sleep 把竞态盖过去。 */
    for (int spin = 0; spin < 500; spin++) {
        audit_logger_flush(audit);
        audit_logger_stats(audit, &logged, &failed);
        if (logged + failed >= want)
            break;
        airy_sleep_ms(10);
    }
    audit_logger_stats(audit, &logged, &failed);
    audit_logger_destroy(audit);

    printf("  submitted=%llu logged=%llu failed=%llu rejected=%lld\n", (unsigned long long)want,
           (unsigned long long)logged, (unsigned long long)failed, rejected);
    if (dead != 0 || rejected != 0 || failed != 0 || logged + failed != want) {
        printf("  FAIL: dead_threads=%d audit entries lost\n", dead);
        return 1;
    }
    return 0;
}

/* 腿 3：无匹配规则时并发判定必须恒拒绝，且缓存确实承担了后续命中。 */
static int leg_cache_deny(void)
{
    printf("\n=== cache contention (no matching rule) ===\n");
    g_perm = permission_engine_create(NULL);
    if (!g_perm) {
        printf("  FAIL: permission_engine_create returned NULL\n");
        return 1;
    }
    /* 规则限定资源前缀 /data/*，而线程检查的资源是 "resource"，
     * 因此期望值恒为拒绝（0）；若出现 1，说明匹配器把不匹配当成了允许。 */
    permission_engine_add_rule(g_perm, "*", "read", "/data/*", 1, 5);

    worker_t ws[STRESS_THREADS];
    thr_t ts[STRESS_THREADS];
    memset(ws, 0, sizeof(ws));
    memset(ts, 0, sizeof(ts));
    for (int i = 0; i < STRESS_THREADS; i++) {
        ws[i].ops = PERM_OPS;
        ws[i].expect = 0;
    }

    int dead = run_workers(ws, ts, STRESS_THREADS);
    long long ok = 0, bad = 0;
    for (int i = 0; i < STRESS_THREADS; i++) {
        ok += ws[i].ok;
        bad += ws[i].bad;
    }

    uint64_t hits = 0, misses = 0;
    permission_engine_cache_stats(g_perm, &hits, &misses);
    permission_engine_destroy(g_perm);
    g_perm = NULL;

    printf("  ops=%lld deny=%lld unexpected=%lld cache_hits=%llu misses=%llu\n", ok + bad, ok,
           bad, (unsigned long long)hits, (unsigned long long)misses);
    if (dead != 0 || ok + bad != (long long)STRESS_THREADS * PERM_OPS || bad != 0) {
        printf("  FAIL: dead_threads=%d unexpected=%lld\n", dead, bad);
        return 1;
    }
    if (hits == 0) {
        printf("  FAIL: cache served no hit across %lld repeated identical checks\n", ok);
        return 1;
    }
    return 0;
}

int main(void)
{
    printf("========================================\n");
    printf("Cupolas Concurrent Stress Test Suite\n");
    printf("========================================\n");

    airy_err_t error = AIRY_OK;
    if (cupolas_init(NULL, &error) != AIRY_OK) {
        printf("FAIL: cupolas_init error=%d\n", (int)error);
        return 1;
    }

    int fails = 0;
    fails += leg_perm_allow();
    fails += leg_audit_conc();
    fails += leg_cache_deny();

    cupolas_cleanup();

    printf("\n=== stress suite: failed_legs=%d ===\n", fails);
    return fails ? 1 : 0;
}
