// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/*
 * test_audit_chain_commit.c - 审计链原子提交回归
 *
 * 覆盖：多线程并发写审计日志后落盘链连续性（prev_hash 等于前条 curr_hash），
 * 以及无效/失败提交不推进链尾（失败回滚语义）。
 */

#include "audit.h"
#include "audit_chain_internal.h"
#include "audit_queue.h"
#include "audit_rotator.h"
#include "platform.h"
#include "security/cupolas_error.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define k_threads 4
#define k_per_thread 40

typedef struct {
    audit_logger_t *logger;
    int id;
    int failed;
} worker_t;

static void *worker_main(void *arg)
{
    worker_t *w = (worker_t *)arg;
    for (int i = 0; i < k_per_thread; i++) {
        char agent[32];
        char action[32];
        snprintf(agent, sizeof(agent), "agent_%d_%d", w->id, i);
        snprintf(action, sizeof(action), "act_%d", i);
        if (audit_logger_log(w->logger, AUDIT_EVENT_PERMISSION, agent, action, "/res", NULL, 1) !=
            cupolas_OK) {
            w->failed++;
        }
    }
    return NULL;
}

static bool extract_hash(const char *line, const char *key, char out[65])
{
    const char *p = strstr(line, key);
    if (!p)
        return false;
    p += strlen(key);
    if (strlen(p) < 64)
        return false;
    memcpy(out, p, 64);
    out[64] = '\0';
    return true;
}

static void test_concurrent_chain(void)
{
    char dir[AIRY_PATH_MAX];
    char path[AIRY_PATH_MAX + 64];
    snprintf(dir, sizeof(dir), "%s/cupolas_audit_chain", airy_tmp_dir());
    assert(airy_mkdir_p(dir) == 0);
    snprintf(path, sizeof(path), "%s/%s.log", dir, "chain");
    remove(path);

    audit_logger_t *logger = audit_logger_create(dir, "chain", 0, 0);
    assert(logger != NULL);

    airy_thread_t threads[k_threads];
    worker_t workers[k_threads];
    for (int i = 0; i < k_threads; i++) {
        workers[i].logger = logger;
        workers[i].id = i;
        workers[i].failed = 0;
        assert(airy_platform_thread_create(&threads[i], worker_main, &workers[i]) == 0);
    }
    for (int i = 0; i < k_threads; i++) {
        airy_platform_thread_join(threads[i], NULL);
        assert(workers[i].failed == 0);
    }

    audit_logger_flush(logger);
    uint64_t total = 0;
    uint64_t failed = 0;
    for (int i = 0; i < 5000; i++) {
        audit_logger_stats(logger, &total, &failed);
        if (total + failed >= (uint64_t)(k_threads * k_per_thread))
            break;
        airy_sleep_ms(1);
    }
    assert(failed == 0);
    audit_logger_destroy(logger);

    FILE *f = fopen(path, "r");
    assert(f != NULL);
    char line[4096];
    char prev[65];
    char cur[65];
    char expect[65] = "0000000000000000000000000000000000000000000000000000000000000000";
    int lines = 0;
    while (fgets(line, sizeof(line), f)) {
        assert(extract_hash(line, "\"prev_hash\":\"", prev));
        assert(extract_hash(line, "\"curr_hash\":\"", cur));
        assert(strcmp(prev, expect) == 0);
        memcpy(expect, cur, sizeof(expect));
        lines++;
    }
    fclose(f);
    assert(lines == k_threads * k_per_thread);
    assert(total == (uint64_t)lines);
    remove(path);
}

static void test_commit_rollback(void)
{
    char dir[AIRY_PATH_MAX];
    char path[AIRY_PATH_MAX + 64];
    snprintf(dir, sizeof(dir), "%s/cupolas_audit_chain", airy_tmp_dir());
    assert(airy_mkdir_p(dir) == 0);

    audit_rotator_t *rotator = audit_rotator_create(dir, "rollback", 0, 0);
    assert(rotator != NULL);

    audit_entry_t *first = audit_entry_create(AUDIT_EVENT_SYSTEM, "a", "b", "c", "d", 1);
    audit_entry_t *second = audit_entry_create(AUDIT_EVENT_SYSTEM, "a", "b", "c", "d", 1);
    assert(first && second);
    assert(audit_chain_commit(rotator, first) == cupolas_OK);

    /* 写失败（空 rotator / 空条目）不得推进链尾。 */
    assert(audit_chain_commit(NULL, second) != cupolas_OK);
    assert(audit_chain_commit(rotator, NULL) != cupolas_OK);

    assert(audit_chain_commit(rotator, second) == cupolas_OK);
    assert(strcmp(second->prev_hash, first->curr_hash) == 0);

    audit_entry_destroy(first);
    audit_entry_destroy(second);
    audit_rotator_destroy(rotator);
    snprintf(path, sizeof(path), "%s/%s.log", dir, "rollback");
    remove(path);
}

int main(void)
{
    printf("=== Audit Chain Commit Tests ===\n");
    audit_chain_init();
    test_concurrent_chain();
    printf("[PASS] concurrent_chain\n");
    test_commit_rollback();
    printf("[PASS] commit_rollback\n");
    printf("=== All tests PASSED ===\n");
    return 0;
}
