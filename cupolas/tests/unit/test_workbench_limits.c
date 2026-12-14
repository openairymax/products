// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/*
 * test_workbench_limits.c - 资源限制：统计、模式判定、回调与 ENFORCED 终止
 */

#include "workbench_limits.h"

#include "platform.h"

#include <assert.h>
#include <stdio.h>
#include <time.h>

#if AIRY_PLATFORM_WINDOWS
#include <windows.h>
#else
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

static int g_cb_count;
static limit_type_t g_cb_type;
static limit_status_t g_cb_status;
static int g_cb_fd = -1;

static void on_exceeded(limit_type_t type, limit_status_t status, void *user_data)
{
    g_cb_count++;
    g_cb_type = type;
    g_cb_status = status;
#if !AIRY_PLATFORM_WINDOWS
    if (user_data) {
        int fd = *(int *)user_data;
        char c = 'K';
        ssize_t n = write(fd, &c, 1);
        (void)n;
    }
#else
    (void)user_data;
#endif
}

static void burn_cpu_ms(int ms)
{
    clock_t start = clock();
    clock_t target = (clock_t)((long)ms * CLOCKS_PER_SEC / 1000);
    while (clock() - start < target) {
    }
}

static void test_stats_soft_check(void)
{
    limit_context_t *ctx = limits_create(0, 0, 0);
    assert(ctx);
    assert(limits_is_available());

    resource_stats_t st;
    assert(limits_get_stats(ctx, &st) == 0);
    assert(st.memory_current > 0);
    assert(st.processes_current >= 1);
    assert(st.threads_current >= 1);
    assert(st.file_descriptors_current >= 1);

    limits_set_exceeded_callback(ctx, on_exceeded, NULL);
    assert(limits_set_cpu_time(ctx, 1, LIMIT_MODE_SOFT) == 0);
    burn_cpu_ms(30);
    assert(limits_get_stats(ctx, &st) == 0 && st.cpu_time_ns > 1000000ULL);

    g_cb_count = 0;
    limit_status_t status = LIMIT_STATUS_KILLED;
    assert(limits_check(ctx, LIMIT_TYPE_CPU_TIME, &status));
    assert(status == LIMIT_STATUS_SOFT_EXCEEDED);
    assert(g_cb_count == 1);
    assert(g_cb_type == LIMIT_TYPE_CPU_TIME);
    assert(g_cb_status == LIMIT_STATUS_SOFT_EXCEEDED);

    status = LIMIT_STATUS_KILLED;
    assert(!limits_check(ctx, LIMIT_TYPE_MEMORY, &status));
    assert(status == LIMIT_STATUS_OK);
    limits_destroy(ctx);
}

static void test_mirror_and_no_os_limit(void)
{
    limit_context_t *ctx = limits_create(0, 0, 0);
    assert(ctx);
    assert(limits_set_memory(ctx, (size_t)512 << 20, LIMIT_MODE_SOFT) == 0);
    assert(limits_set_cpu_time(ctx, 250, LIMIT_MODE_SOFT) == 0);
    assert(limits_set_cpu_weight(ctx, 500, LIMIT_MODE_SOFT) == 0);
    assert(limits_set_processes(ctx, 2, LIMIT_MODE_SOFT) == 0);
    assert(limits_set_threads(ctx, 2, LIMIT_MODE_SOFT) == 0);
    assert(limits_set_file_size(ctx, 1024, LIMIT_MODE_SOFT) == 0);
    assert(limits_set_file_descriptors(ctx, 16, LIMIT_MODE_SOFT) == 0);
    assert(limits_set_cpu_weight(ctx, 0, LIMIT_MODE_SOFT) != 0);

    resource_stats_t st;
    assert(limits_get_stats(ctx, &st) == 0);
    assert(st.memory_limit == ((size_t)512 << 20));
    assert(st.cpu_weight == 500);
    assert(st.processes_limit == 2);
    assert(st.threads_limit == 2);
    assert(st.file_size_limit == 1024);
    assert(st.file_descriptors_limit == 16);
    limits_destroy(ctx);
}

static void test_attach_detach(void)
{
    limit_context_t *ctx = limits_create(0, 0, 0);
    assert(ctx);
    assert(limits_attach(ctx) == 0);
    limits_detach(ctx);

    resource_stats_t st;
    assert(limits_get_stats(ctx, &st) == 0);
    assert(st.processes_current >= 1);
    limits_destroy(ctx);
}

static void test_enforce_noop(void)
{
    limit_context_t *ctx = limits_create(0, 0, 0);
    assert(ctx);
    assert(limits_enforce(ctx) == 0);
    limits_destroy(ctx);
}

#if !AIRY_PLATFORM_WINDOWS

static void child_busy_loop(limit_context_t *ctx)
{
    for (;;) {
        volatile unsigned long acc = 0;
        for (int i = 0; i < 2000; i++)
            acc += (unsigned long)i;
        (void)acc;
        limits_enforce(ctx);
    }
}

static void test_enforced_kill(void)
{
    int pfd[2];
    assert(pipe(pfd) == 0);
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        close(pfd[0]);
        limit_context_t *ctx = limits_create(0, 0, 0);
        if (!ctx)
            _exit(2);
        g_cb_fd = pfd[1];
        limits_set_exceeded_callback(ctx, on_exceeded, &g_cb_fd);
        if (limits_set_cpu_time(ctx, 100, LIMIT_MODE_ENFORCED) != 0)
            _exit(3);
        if (limits_attach(ctx) != 0)
            _exit(4);
        child_busy_loop(ctx);
        _exit(5);
    }

    close(pfd[1]);
    struct pollfd p = {.fd = pfd[0], .events = POLLIN};
    char buf = 0;
    int ready = poll(&p, 1, 10000);
    assert(ready == 1);
    assert(read(pfd[0], &buf, 1) == 1);
    close(pfd[0]);

    int wstatus = 0;
    assert(waitpid(pid, &wstatus, 0) == pid);
    assert(buf == 'K');
    assert(WIFSIGNALED(wstatus));
    assert(WTERMSIG(wstatus) == SIGKILL);
}

#endif /* !AIRY_PLATFORM_WINDOWS */

int main(void)
{
    test_stats_soft_check();
    test_mirror_and_no_os_limit();
    test_attach_detach();
    test_enforce_noop();
#if !AIRY_PLATFORM_WINDOWS
    test_enforced_kill();
#endif
    printf("workbench_limits tests passed\n");
    return 0;
}
