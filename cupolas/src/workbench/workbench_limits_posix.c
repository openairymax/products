// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file workbench_limits_posix.c
 * @brief 资源限制 POSIX 平台层（Linux/macOS/其它 POSIX）。
 *
 * 硬约束走 setrlimit（内存地址空间、CPU 秒、进程数、文件大小、描述符）
 * 与 setpriority（CPU 权重映射 nice）；线程数没有跨 POSIX 内核上限，与
 * 超限终止一样由监控层（limits_check/limits_enforce）负责。用量采集在
 * Linux 读取 /proc/<pid>，macOS 走 Mach/getrusage/sysctl，其余 POSIX 回退
 * 到 getrusage 与描述符遍历。
 */

#include "workbench_limits_internal.h"

#include "security/cupolas_error.h"
#include "utils/cupolas_utils.h"

#include <dirent.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>

#if defined(AIRY_PLATFORM_MACOS) && AIRY_PLATFORM_MACOS
#include <mach/mach.h>
#include <sys/sysctl.h>
#endif

#define LIMITS_FD_SCAN_MAX 4096

static int set_rlimit(int resource, uint64_t value, limit_mode_t mode)
{
    if (mode == LIMIT_MODE_SOFT)
        return 0;
    struct rlimit cur;
    if (getrlimit(resource, &cur) != 0)
        return cupolas_ERROR_UNKNOWN;

    struct rlimit next = cur;
    if (value == 0) {
        next.rlim_cur = cur.rlim_max;
    } else {
        rlim_t want = (rlim_t)value;
        if (cur.rlim_max != RLIM_INFINITY && want > cur.rlim_max)
            want = cur.rlim_max;
        next.rlim_cur = want;
    }
    if (mode == LIMIT_MODE_HARD)
        next.rlim_max = next.rlim_cur;
    if (next.rlim_cur == cur.rlim_cur && next.rlim_max == cur.rlim_max)
        return 0;
    return setrlimit(resource, &next) == 0 ? 0 : cupolas_ERROR_PERMISSION;
}

static int set_cpu_limit(uint32_t limit_ms, limit_mode_t mode)
{
    if (mode == LIMIT_MODE_SOFT)
        return 0;
    if (limit_ms == 0)
        return set_rlimit(RLIMIT_CPU, 0, mode);
    uint64_t secs = ((uint64_t)limit_ms + 999ULL) / 1000ULL;
    return set_rlimit(RLIMIT_CPU, secs > 0 ? secs : 1, mode);
}

static int set_cpu_weight(uint32_t weight, limit_mode_t mode)
{
    if (mode == LIMIT_MODE_SOFT || weight == 0)
        return 0;
    if (weight < 1 || weight > 10000)
        return cupolas_ERROR_INVALID_ARG;
    long nice = 19 - (long)(((uint64_t)(weight - 1) * 39ULL) / 9999ULL);
    return setpriority(PRIO_PROCESS, 0, (int)nice) == 0 ? 0 : cupolas_ERROR_PERMISSION;
}

int limits_plat_apply(limit_context_t *ctx, limit_type_t type)
{
    switch (type) {
    case LIMIT_TYPE_MEMORY:
        return set_rlimit(RLIMIT_AS, ctx->memory_limit, ctx->memory_mode);
    case LIMIT_TYPE_CPU_TIME:
        return set_cpu_limit(ctx->cpu_time_limit_ms, ctx->cpu_time_mode);
    case LIMIT_TYPE_CPU_WEIGHT:
        return set_cpu_weight(ctx->cpu_weight, ctx->cpu_weight_mode);
    case LIMIT_TYPE_PROCESSES:
        return set_rlimit(RLIMIT_NPROC, ctx->processes_limit, ctx->processes_mode);
    case LIMIT_TYPE_FILE_SIZE:
        return set_rlimit(RLIMIT_FSIZE, ctx->file_size_limit, ctx->file_size_mode);
    case LIMIT_TYPE_FILE_DESCRIPTORS:
        return set_rlimit(RLIMIT_NOFILE, ctx->file_descriptors_limit,
                          ctx->file_descriptors_mode);
    default:
        /* 线程数无 POSIX 内核上限，由监控层判定与执行。 */
        return 0;
    }
}

int limits_plat_attach(limit_context_t *ctx)
{
    static const limit_type_t k_all[] = {
        LIMIT_TYPE_MEMORY,     LIMIT_TYPE_CPU_TIME,   LIMIT_TYPE_CPU_WEIGHT,
        LIMIT_TYPE_PROCESSES,  LIMIT_TYPE_THREADS,    LIMIT_TYPE_FILE_SIZE,
        LIMIT_TYPE_FILE_DESCRIPTORS,
    };
    ctx->attached_pid = getpid();
    int first_err = 0;
    for (size_t i = 0; i < sizeof(k_all) / sizeof(k_all[0]); i++) {
        int ret = limits_plat_apply(ctx, k_all[i]);
        if (ret != 0 && first_err == 0)
            first_err = ret;
    }
    return first_err;
}

void limits_plat_detach(limit_context_t *ctx)
{
    ctx->attached_pid = -1;
}

void limits_plat_release(limit_context_t *ctx)
{
    (void)ctx;
}

int limits_plat_stop(limit_context_t *ctx)
{
    if (ctx->attached_pid <= 0)
        return 0;
    return kill(ctx->attached_pid, SIGKILL) == 0 ? 1 : 0;
}

#if defined(AIRY_PLATFORM_LINUX) && AIRY_PLATFORM_LINUX

static const char *next_field(const char *p)
{
    while (*p && *p != ' ' && *p != '\t' && *p != '\n')
        p++;
    while (*p == ' ' || *p == '\t')
        p++;
    return p;
}

static uint64_t lin_cpu_ns(pid_t pid)
{
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/stat", (int)pid);
    FILE *f = fopen(path, "r");
    if (!f)
        return 0;
    char buf[1024];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = '\0';
    char *rp = strrchr(buf, ')');
    if (!rp)
        return 0;
    const char *p = rp + 1;
    while (*p == ' ')
        p++;
    /* 跳过 state..cmajflt 共 11 个字段，定位 utime/stime。 */
    for (int i = 0; i < 11 && *p; i++)
        p = next_field(p);
    char *end = NULL;
    unsigned long utime = strtoul(p, &end, 10);
    if (end == p)
        return 0;
    p = next_field(p);
    unsigned long stime = strtoul(p, &end, 10);
    if (end == p)
        return 0;
    long clk = sysconf(_SC_CLK_TCK);
    if (clk <= 0)
        return 0;
    return ((uint64_t)utime + (uint64_t)stime) * 1000000000ULL / (uint64_t)clk;
}

static size_t lin_mem_cur(pid_t pid)
{
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/statm", (int)pid);
    FILE *f = fopen(path, "r");
    if (!f)
        return 0;
    char line[128];
    if (!fgets(line, sizeof(line), f)) {
        fclose(f);
        return 0;
    }
    fclose(f);
    char *end = NULL;
    (void)strtoul(line, &end, 10);
    if (end == line)
        return 0;
    const char *p = end;
    while (*p == ' ')
        p++;
    char *end2 = NULL;
    unsigned long resident = strtoul(p, &end2, 10);
    long ps = sysconf(_SC_PAGESIZE);
    return (end2 != p && ps > 0) ? (size_t)resident * (size_t)ps : 0;
}

static size_t lin_mem_peak(pid_t pid)
{
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/status", (int)pid);
    FILE *f = fopen(path, "r");
    if (!f)
        return 0;
    char line[256];
    size_t peak = 0;
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, "VmHWM:", 6) != 0)
            continue;
        char *end = NULL;
        unsigned long kb = strtoul(line + 6, &end, 10);
        if (end != line + 6)
            peak = (size_t)kb * 1024u;
        break;
    }
    fclose(f);
    return peak;
}

static uint32_t lin_processes(pid_t pid)
{
    DIR *dir = opendir("/proc");
    if (!dir)
        return 1;
    uint32_t count = 1;
    struct dirent *de;
    while ((de = readdir(dir)) != NULL) {
        if (de->d_name[0] < '0' || de->d_name[0] > '9')
            continue;
        char path[64];
        snprintf(path, sizeof(path), "/proc/%s/stat", de->d_name);
        FILE *f = fopen(path, "r");
        if (!f)
            continue;
        char buf[512];
        size_t n = fread(buf, 1, sizeof(buf) - 1, f);
        fclose(f);
        buf[n] = '\0';
        char *rp = strrchr(buf, ')');
        if (!rp)
            continue;
        const char *p = rp + 1;
        while (*p == ' ')
            p++;
        p = next_field(p);
        char *end = NULL;
        long ppid = strtol(p, &end, 10);
        if (end != p && ppid == (long)pid)
            count++;
    }
    closedir(dir);
    return count;
}

static uint32_t lin_threads(pid_t pid)
{
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/task", (int)pid);
    DIR *dir = opendir(path);
    if (!dir)
        return 0;
    uint32_t count = 0;
    struct dirent *de;
    while ((de = readdir(dir)) != NULL) {
        if (de->d_name[0] != '.')
            count++;
    }
    closedir(dir);
    return count;
}

#endif /* AIRY_PLATFORM_LINUX */

#if defined(AIRY_PLATFORM_MACOS) && AIRY_PLATFORM_MACOS

static void mac_mem(resource_stats_t *stats)
{
    task_vm_info_data_t info;
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&info, &count) == KERN_SUCCESS)
        stats->memory_current = (size_t)info.phys_footprint;
}

static uint32_t mac_processes(pid_t pid)
{
    int mib[3] = {CTL_KERN, KERN_PROC, KERN_PROC_ALL};
    size_t len = 0;
    if (sysctl(mib, 3, NULL, &len, NULL, 0) != 0 || len == 0)
        return 1;
    struct kinfo_proc *procs = (struct kinfo_proc *)AIRY_MALLOC(len);
    if (!procs)
        return 1;
    uint32_t count = 1;
    if (sysctl(mib, 3, procs, &len, NULL, 0) == 0) {
        size_t n = len / sizeof(struct kinfo_proc);
        for (size_t i = 0; i < n; i++) {
            if (procs[i].kp_eproc.e_ppid == pid)
                count++;
        }
    }
    AIRY_FREE(procs);
    return count;
}

static uint32_t mac_threads(pid_t pid)
{
    if (pid != getpid())
        return 1;
    thread_act_array_t list = NULL;
    mach_msg_type_number_t count = 0;
    if (task_threads(mach_task_self(), &list, &count) != KERN_SUCCESS)
        return 0;
    for (mach_msg_type_number_t i = 0; i < count; i++)
        mach_port_deallocate(mach_task_self(), list[i]);
    vm_deallocate(mach_task_self(), (vm_address_t)list, count * sizeof(thread_act_t));
    return (uint32_t)count;
}

#endif /* AIRY_PLATFORM_MACOS */

static uint32_t posix_fd_count(pid_t pid)
{
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/fd", (int)pid);
    DIR *dir = opendir(path);
    if (dir) {
        uint32_t count = 0;
        struct dirent *de;
        while ((de = readdir(dir)) != NULL) {
            if (de->d_name[0] != '.')
                count++;
        }
        closedir(dir);
        return count;
    }
    long max = sysconf(_SC_OPEN_MAX);
    if (max <= 0 || max > LIMITS_FD_SCAN_MAX)
        max = LIMITS_FD_SCAN_MAX;
    uint32_t count = 0;
    for (int fd = 0; fd < (int)max; fd++) {
        if (fcntl(fd, F_GETFD) != -1)
            count++;
    }
    return count;
}

static size_t posix_file_size(pid_t pid)
{
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/fd", (int)pid);
    DIR *dir = opendir(path);
    size_t best = 0;
    if (dir) {
        struct dirent *de;
        while ((de = readdir(dir)) != NULL) {
            if (de->d_name[0] == '.')
                continue;
            char link[96];
            snprintf(link, sizeof(link), "%s/%s", path, de->d_name);
            struct stat st;
            if (stat(link, &st) == 0 && S_ISREG(st.st_mode) && (size_t)st.st_size > best)
                best = (size_t)st.st_size;
        }
        closedir(dir);
        return best;
    }
    long max = sysconf(_SC_OPEN_MAX);
    if (max <= 0 || max > LIMITS_FD_SCAN_MAX)
        max = LIMITS_FD_SCAN_MAX;
    for (int fd = 0; fd < (int)max; fd++) {
        struct stat st;
        if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && (size_t)st.st_size > best)
            best = (size_t)st.st_size;
    }
    return best;
}

void limits_plat_usage(limit_context_t *ctx, resource_stats_t *stats)
{
    pid_t pid = ctx->attached_pid > 0 ? ctx->attached_pid : getpid();
    struct rusage ru;
    if (getrusage(RUSAGE_SELF, &ru) == 0) {
        uint64_t sec = (uint64_t)ru.ru_utime.tv_sec + (uint64_t)ru.ru_stime.tv_sec;
        uint64_t usec = (uint64_t)ru.ru_utime.tv_usec + (uint64_t)ru.ru_stime.tv_usec;
        stats->cpu_time_ns = sec * 1000000000ULL + usec * 1000ULL;
#if defined(AIRY_PLATFORM_MACOS) && AIRY_PLATFORM_MACOS
        stats->memory_peak = (size_t)ru.ru_maxrss;
        stats->memory_current = stats->memory_peak;
#else
        stats->memory_peak = (size_t)ru.ru_maxrss * 1024u;
        stats->memory_current = stats->memory_peak;
#endif
        stats->processes_current = 1;
        stats->threads_current = 1;
    }

#if defined(AIRY_PLATFORM_LINUX) && AIRY_PLATFORM_LINUX
    if (pid != getpid())
        stats->cpu_time_ns = lin_cpu_ns(pid);
    size_t mem = lin_mem_cur(pid);
    if (mem > 0)
        stats->memory_current = mem;
    size_t peak = lin_mem_peak(pid);
    if (peak > 0)
        stats->memory_peak = peak;
    stats->processes_current = lin_processes(pid);
    stats->threads_current = lin_threads(pid);
#elif defined(AIRY_PLATFORM_MACOS) && AIRY_PLATFORM_MACOS
    if (pid == getpid())
        mac_mem(stats);
    stats->processes_current = mac_processes(pid);
    stats->threads_current = mac_threads(pid);
#endif

    stats->file_descriptors_current = posix_fd_count(pid);
    stats->file_size_current = posix_file_size(pid);
}
