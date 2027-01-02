// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/*
 *
 * test_cupolas_core.c - cupolas Module Unit Tests
 */

/**
 * @file test_cupolas_core.c
 * @brief cupolas Module Unit Tests
 * @author SPHARX Ltd. - Airymax Team
 */

#include "platform.h"
#include "atomic_compat.h"
#include "airy_memory.h"
#include "../include/cupolas.h"
#include "../src/audit/audit.h"
#include "../src/permission/permission.h"
#include "../src/permission/permission_cache.h"
#include "../src/sanitizer/sanitizer.h"
#include "../src/workbench/workbench.h"
#include "../src/security/cupolas_error.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if !defined(_WIN32)
#include <strings.h>
#include <pthread.h>
#endif

#define TEST_PASS(name) printf("[PASS] %s\n", name)
#define TEST_FAIL(name, msg) printf("[FAIL] %s: %s\n", name, msg)

/* ============================================================================
 * 平台抽象层测试
 * ============================================================================ */

static void test_platform_mutex(void)
{
    airy_mtx_t mutex;

    assert(airy_mtx_init(&mutex) == CUPOLAS_OK);
    assert(airy_mtx_lock(&mutex) == CUPOLAS_OK);
    assert(airy_mtx_unlock(&mutex) == CUPOLAS_OK);
    airy_mtx_destroy(&mutex);

    TEST_PASS("platform_mutex");
}

static void test_platform_rwlock(void)
{
    airy_rwlock_t rwlock;

    assert(airy_rwlock_init(&rwlock) == CUPOLAS_OK);
    assert(airy_rwlock_rdlock(&rwlock) == CUPOLAS_OK);
    assert(airy_rwlock_unlock(&rwlock) == CUPOLAS_OK);
    assert(airy_rwlock_wrlock(&rwlock) == CUPOLAS_OK);
    assert(airy_rwlock_unlock(&rwlock) == CUPOLAS_OK);
    airy_rwlock_destroy(&rwlock);

    TEST_PASS("platform_rwlock");
}

static void test_platform_time(void)
{
    uint64_t wall1 = airy_time_wall_ms();
    assert(wall1 > 0);

    airy_sleep_ms(2);
    uint64_t wall2 = airy_time_wall_ms();
    assert(wall2 >= wall1);

    uint64_t mono = airy_time_ms();
    assert(mono > 0);

    TEST_PASS("platform_time");
}

static void test_platform_atomic(void)
{
    atomic_int val32 = 0;
    atomic_int64_t val64 = 0;

    assert(atomic_load_32(&val32, memory_order_seq_cst) == 0);
    atomic_store_32(&val32, 42, memory_order_seq_cst);
    assert(atomic_load_32(&val32, memory_order_seq_cst) == 42);
    assert(atomic_fetch_add_32(&val32, 1, memory_order_seq_cst) + 1 == 43);
    assert(atomic_load_32(&val32, memory_order_seq_cst) == 43);
    assert(atomic_fetch_sub_32(&val32, 1, memory_order_seq_cst) - 1 == 42);
    assert(atomic_load_32(&val32, memory_order_seq_cst) == 42);
    int expected = 42;
    assert(atomic_compare_exchange_strong_32(&val32, &expected, 100,
                                             memory_order_seq_cst,
                                             memory_order_seq_cst));
    assert(atomic_load_32(&val32, memory_order_seq_cst) == 100);

    atomic_store_64(&val64, 1000000, memory_order_seq_cst);
    assert(atomic_load_64(&val64, memory_order_seq_cst) == 1000000);
    assert(atomic_fetch_add_64(&val64, 500000, memory_order_seq_cst) +
           500000 == 1500000);
    assert(atomic_load_64(&val64, memory_order_seq_cst) == 1500000);

    TEST_PASS("platform_atomic");
}

static void test_platform_string(void)
{
    char *dup = AIRY_STRDUP("hello");
    assert(dup != NULL);
    assert(strcmp(dup, "hello") == 0);
    AIRY_FREE(dup);

    assert(strcasecmp("Hello", "HELLO") == 0);
    assert(strcasecmp("Hello", "World") != 0);

    TEST_PASS("platform_string");
}

/* ============================================================================
 * 权限模块测试
 * ============================================================================ */

static void test_permission_engine(void)
{
    permission_engine_t *engine = permission_engine_create(NULL);
    assert(engine != NULL);

    assert(permission_engine_add_rule(engine, "agent1", "read", "/data/*", 1, 100) == cupolas_OK);
    assert(permission_engine_add_rule(engine, "agent1", "write", "/data/*", 0, 100) == cupolas_OK);
    assert(permission_engine_add_rule(engine, "*", "read", "/public/*", 1, 50) == cupolas_OK);

    assert(permission_engine_check(engine, "agent1", "read", "/data/file.txt", NULL) == 1);
    assert(permission_engine_check(engine, "agent1", "write", "/data/file.txt", NULL) == 0);
    assert(permission_engine_check(engine, "agent2", "read", "/public/info.txt", NULL) == 1);

    permission_engine_destroy(engine);

    TEST_PASS("permission_engine");
}

static void test_permission_cache(void)
{
    cache_manager_t *cache = cache_manager_create(100, 60000);
    assert(cache != NULL);

    assert(cache_manager_get(cache, "agent1", "read", "/data", NULL) == -1);

    cache_manager_put(cache, "agent1", "read", "/data", NULL, 1);
    assert(cache_manager_get(cache, "agent1", "read", "/data", NULL) == 1);

    cache_manager_clear(cache);
    assert(cache_manager_get(cache, "agent1", "read", "/data", NULL) == -1);

    cache_manager_destroy(cache);

    TEST_PASS("permission_cache");
}

/* ============================================================================
 * 审计模块测试
 * ============================================================================ */

static void test_audit_queue(void)
{
    audit_queue_t *queue = audit_queue_create(100);
    assert(queue != NULL);

    audit_entry_t *entry1 =
        audit_entry_create(AUDIT_EVENT_PERMISSION, "agent1", "read", "/data", NULL, 1);
    assert(entry1 != NULL);

    /* audit_queue_push 必须从 assert() 中拆出：-DNDEBUG（Release）构建下
     * assert 展开为 ((void)0)，整个表达式不求值，entry1 既未入队也未释放，
     * 而 audit_queue_destroy 仅释放队列内条目，entry1 因此泄漏。
     * push 失败时显式释放 entry1 避免悬挂。同理拆出 try_pop，
     * 确保 entry2 始终被正确释放。 */
    int push_ret = audit_queue_push(queue, entry1);
    assert(push_ret == cupolas_OK);
    if (push_ret != cupolas_OK) {
        audit_entry_destroy(entry1);
    }
    assert(audit_queue_size(queue) == 1);

    audit_entry_t *entry2 = NULL;
    int pop_ret = audit_queue_try_pop(queue, &entry2);
    assert(pop_ret == cupolas_OK);
    assert(entry2 != NULL);
    if (entry2) {
        assert(strcmp(entry2->agent_id, "agent1") == 0);
        audit_entry_destroy(entry2);
    }

    audit_queue_destroy(queue);

    TEST_PASS("audit_queue");
}

/* ============================================================================
 * 净化器模块测试
 * ============================================================================ */

static void test_sanitizer(void)
{
    sanitizer_t *san = sanitizer_create(NULL);
    assert(san != NULL);

    char output[256];
    sanitize_context_t ctx;
    sanitizer_default_context(&ctx);

    assert(sanitizer_sanitize(san, "hello world", output, sizeof(output), &ctx) == SANITIZE_OK);
    assert(strcmp(output, "hello world") == 0);

    ctx.level = SANITIZE_LEVEL_HIGH;
    assert(sanitizer_sanitize(san, "<script>alert(1)</script>", output, sizeof(output), &ctx) ==
           SANITIZE_REJECTED);

    ctx.level = SANITIZE_LEVEL_MEDIUM;
    assert(sanitizer_sanitize(san, "<script>", output, sizeof(output), &ctx) == SANITIZE_MODIFIED);

    sanitizer_destroy(san);

    TEST_PASS("sanitizer");
}

static void test_sanitizer_escape(void)
{
    char output[256];

    sanitizer_escape_html("<script>", output, sizeof(output));
    assert(strcmp(output, "&lt;script&gt;") == 0);

    sanitizer_escape_sql("test'value", output, sizeof(output));
    assert(strstr(output, "''") != NULL);

    sanitizer_escape_shell("hello world", output, sizeof(output));
    assert(strstr(output, "\\x20") != NULL);

    TEST_PASS("sanitizer_escape");
}

/* ============================================================================
 * 工位模块测试
 * ============================================================================ */

static void test_workbench_config(void)
{
    workbench_config_t manager;
    workbench_default_config(&manager);

    assert(manager.timeout_ms > 0);
    assert(manager.max_output_size > 0);
    assert(manager.redirect_stdout == true);

    TEST_PASS("workbench_config");
}

static void test_workbench_create_destroy(void)
{
    workbench_t *wb = workbench_create(NULL);
    assert(wb != NULL);
    assert(workbench_get_state(wb) == WORKBENCH_STATE_IDLE);
    workbench_destroy(wb);

    TEST_PASS("workbench_create_destroy");
}

/* ============================================================================
 * 核心模块测试
 * ============================================================================ */

static void test_cupolas_init_cleanup(void)
{
    assert(cupolas_init(NULL, NULL) == cupolas_OK);
    const char *ver = cupolas_version();
    assert(ver != NULL && ver[0] != '\0');
#ifdef AIRYRT_VERSION
    assert(strcmp(ver, AIRYRT_VERSION) == 0);
#endif
    cupolas_cleanup();

    TEST_PASS("cupolas_init_cleanup");
}

static void test_cupolas_permission(void)
{
    assert(cupolas_init(NULL, NULL) == cupolas_OK);

    assert(cupolas_add_permission_rule("test_agent", "read", "/test/*", 1, 100) == cupolas_OK);
    assert(cupolas_check_permission("test_agent", "read", "/test/file.txt", NULL) == 1);

    cupolas_cleanup();

    TEST_PASS("cupolas_permission");
}

static void test_cupolas_sanitize(void)
{
    assert(cupolas_init(NULL, NULL) == cupolas_OK);

    char output[256];
    assert(cupolas_sanitize_input("hello", output, sizeof(output)) == cupolas_OK);
    assert(strcmp(output, "hello") == 0);

    cupolas_cleanup();

    TEST_PASS("cupolas_sanitize");
}

/* 执行失败路径：不存在的可执行文件不得让调用方读到未初始化结果。
 * POSIX 下 execvp 失败以 127 退出（结果已填充）；Windows 下
 * CreateProcess 失败使 workbench_execute 返回错误且不写结果，此时
 * 必须由调用层兜底为 exit_code=-1 并安全释放结果。 */
static void test_cupolas_execute_failure(void)
{
    assert(cupolas_init(NULL, NULL) == cupolas_OK);
    assert(cupolas_add_permission_rule("system", "command_execution", "workbench", 1,
                                       1000000) == 0);

    char out[64] = {0};
    char err[64] = {0};
    int exit_code = 0;
    char *argv[] = {(char *)"airymax-no-such-binary-0xdead", NULL};
    int ret = cupolas_execute_command("system", "airymax-no-such-binary-0xdead", argv,
                                      &exit_code, out, sizeof(out), err, sizeof(err));

    if (ret == cupolas_OK) {
        assert(exit_code != 0);
    } else {
        assert(exit_code == -1);
    }

    cupolas_cleanup();

    TEST_PASS("cupolas_execute_failure");
}

/* 能力门：无放行规则的执行必须拒绝；PEP 模式不持有本地策略，
 * 同样不提供本地执行路径。 */
static void test_cupolas_execute_gate(void)
{
    char *argv[] = {(char *)"true", NULL};
    int exit_code = 0;

    assert(cupolas_init(NULL, NULL) == cupolas_OK);
    assert(cupolas_add_permission_rule("system", "command_execution", "workbench", 0,
                                       1000000) == 0);
    exit_code = 0;
    assert(cupolas_execute_command("system", "true", argv, &exit_code, NULL, 0, NULL, 0) ==
           cupolas_ERR_PERMISSION_DENIED);
    assert(exit_code == -1);
    cupolas_cleanup();

    assert(cupolas_init_pep(NULL, NULL) == cupolas_OK);
    exit_code = 0;
    assert(cupolas_execute_command("system", "true", argv, &exit_code, NULL, 0, NULL, 0) ==
           cupolas_ERR_PERMISSION_DENIED);
    assert(exit_code == -1);
    cupolas_cleanup();

    TEST_PASS("cupolas_execute_gate");
}

#ifndef _WIN32
typedef struct {
    int ret;
    int exit_code;
} exec_slot_t;

static void *exec_long_sleep(void *arg)
{
    exec_slot_t *slot = (exec_slot_t *)arg;
    char *argv[] = {(char *)"sleep", (char *)"2", NULL};
    slot->ret =
        cupolas_execute_command("system", "sleep", argv, &slot->exit_code, NULL, 0, NULL, 0);
    return NULL;
}

/* 并发执行：首个命令占用 workbench 时，第二个执行者必须立即收到
 * BUSY，而不是在全局锁上等待前者结束。 */
static void test_cupolas_execute_concurrent(void)
{
    assert(cupolas_init(NULL, NULL) == cupolas_OK);
    assert(cupolas_add_permission_rule("system", "command_execution", "workbench", 1,
                                       1000000) == 0);

    exec_slot_t slot = {999, 999};
    pthread_t tid;
    assert(pthread_create(&tid, NULL, exec_long_sleep, &slot) == 0);
    airy_sleep_ms(100);

    char *argv[] = {(char *)"true", NULL};
    uint64_t start = airy_time_ms();
    int exit_code = 0;
    int ret = 0;
    for (int i = 0; i < 50; i++) {
        ret = cupolas_execute_command("system", "true", argv, &exit_code, NULL, 0, NULL, 0);
        if (ret == cupolas_ERROR_BUSY) {
            break;
        }
        airy_sleep_ms(10);
    }
    uint64_t elapsed = airy_time_ms() - start;

    assert(pthread_join(tid, NULL) == 0);
    assert(slot.ret == cupolas_OK);
    assert(slot.exit_code == 0);
    assert(ret == cupolas_ERROR_BUSY);
    assert(exit_code == -1);
    assert(elapsed < 1000);

    cupolas_cleanup();

    TEST_PASS("cupolas_execute_concurrent");
}
#endif

/* ============================================================================
 * 主测试入口
 * ============================================================================ */

int main(int argc, char *argv[])
{
    (void)argc;
    (void)argv;

    printf("========================================\n");
    printf("cupolas Module Unit Tests\n");
    printf("========================================\n\n");

    printf("--- Platform Tests ---\n");
    test_platform_mutex();
    test_platform_rwlock();
    test_platform_time();
    test_platform_atomic();
    test_platform_string();

    printf("\n--- Permission Tests ---\n");
    test_permission_engine();
    test_permission_cache();

    printf("\n--- Audit Tests ---\n");
    test_audit_queue();

    printf("\n--- Sanitizer Tests ---\n");
    test_sanitizer();
    test_sanitizer_escape();

    printf("\n--- Workbench Tests ---\n");
    test_workbench_config();
    test_workbench_create_destroy();

    printf("\n--- Core Tests ---\n");
    test_cupolas_init_cleanup();
    test_cupolas_permission();
    test_cupolas_sanitize();
    test_cupolas_execute_failure();
    test_cupolas_execute_gate();
#ifndef _WIN32
    test_cupolas_execute_concurrent();
#endif

    printf("\n========================================\n");
    printf("All tests passed!\n");
    printf("========================================\n");

    return 0;
}
