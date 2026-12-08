// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file cupolas_runtime_protection_check.c
 * @brief Enhanced Runtime Protection - policy check domain: CFI target
 *        registration / verification and seccomp syscall policy rules
 *        (functional domain after cupolas_runtime_protection.c split).
 * @author SPHARX Ltd. - Airymax Team

 */

#include "cupolas_runtime_protection.h"
#include "cupolas_runtime_protection_internal.h"

#include "airy_memory.h"
#include "platform.h"
#include "platform_sandbox.h"
#include "string_compat.h"

#include <string.h>

#ifndef _WIN32
#ifdef __linux__
#include <sys/prctl.h>
#include <sys/syscall.h>
#endif
#endif

#include "error.h"

#ifdef __linux__
/* syscall 名 → Linux syscall 号。seccomp BPF 只认号，策略表存的是名字；
 * 未收录的名字视为配置错误（fail-closed），不允许"规则存在但从未生效"。 */
typedef struct {
    const char *name;
    long nr;
} cupolas_syscall_nr_t;

static const cupolas_syscall_nr_t g_cupolas_syscall_nr[] = {
#ifdef __NR_read
    {"read", __NR_read},
#endif
#ifdef __NR_write
    {"write", __NR_write},
#endif
#ifdef __NR_open
    {"open", __NR_open},
#endif
#ifdef __NR_openat
    {"openat", __NR_openat},
#endif
#ifdef __NR_close
    {"close", __NR_close},
#endif
#ifdef __NR_stat
    {"stat", __NR_stat},
#endif
#ifdef __NR_fstat
    {"fstat", __NR_fstat},
#endif
#ifdef __NR_lstat
    {"lstat", __NR_lstat},
#endif
#ifdef __NR_newfstatat
    {"newfstatat", __NR_newfstatat},
#endif
#ifdef __NR_access
    {"access", __NR_access},
#endif
#ifdef __NR_faccessat
    {"faccessat", __NR_faccessat},
#endif
#ifdef __NR_mmap
    {"mmap", __NR_mmap},
#endif
#ifdef __NR_mprotect
    {"mprotect", __NR_mprotect},
#endif
#ifdef __NR_munmap
    {"munmap", __NR_munmap},
#endif
#ifdef __NR_madvise
    {"madvise", __NR_madvise},
#endif
#ifdef __NR_brk
    {"brk", __NR_brk},
#endif
#ifdef __NR_rt_sigaction
    {"rt_sigaction", __NR_rt_sigaction},
#endif
#ifdef __NR_rt_sigprocmask
    {"rt_sigprocmask", __NR_rt_sigprocmask},
#endif
#ifdef __NR_ioctl
    {"ioctl", __NR_ioctl},
#endif
#ifdef __NR_fcntl
    {"fcntl", __NR_fcntl},
#endif
#ifdef __NR_dup
    {"dup", __NR_dup},
#endif
#ifdef __NR_dup2
    {"dup2", __NR_dup2},
#endif
#ifdef __NR_pipe
    {"pipe", __NR_pipe},
#endif
#ifdef __NR_pipe2
    {"pipe2", __NR_pipe2},
#endif
#ifdef __NR_socket
    {"socket", __NR_socket},
#endif
#ifdef __NR_connect
    {"connect", __NR_connect},
#endif
#ifdef __NR_accept
    {"accept", __NR_accept},
#endif
#ifdef __NR_accept4
    {"accept4", __NR_accept4},
#endif
#ifdef __NR_bind
    {"bind", __NR_bind},
#endif
#ifdef __NR_listen
    {"listen", __NR_listen},
#endif
#ifdef __NR_sendto
    {"sendto", __NR_sendto},
#endif
#ifdef __NR_recvfrom
    {"recvfrom", __NR_recvfrom},
#endif
#ifdef __NR_sendmsg
    {"sendmsg", __NR_sendmsg},
#endif
#ifdef __NR_recvmsg
    {"recvmsg", __NR_recvmsg},
#endif
#ifdef __NR_setsockopt
    {"setsockopt", __NR_setsockopt},
#endif
#ifdef __NR_getsockopt
    {"getsockopt", __NR_getsockopt},
#endif
#ifdef __NR_clone
    {"clone", __NR_clone},
#endif
#ifdef __NR_fork
    {"fork", __NR_fork},
#endif
#ifdef __NR_vfork
    {"vfork", __NR_vfork},
#endif
#ifdef __NR_execve
    {"execve", __NR_execve},
#endif
#ifdef __NR_exit
    {"exit", __NR_exit},
#endif
#ifdef __NR_exit_group
    {"exit_group", __NR_exit_group},
#endif
#ifdef __NR_wait4
    {"wait4", __NR_wait4},
#endif
#ifdef __NR_getpid
    {"getpid", __NR_getpid},
#endif
#ifdef __NR_gettid
    {"gettid", __NR_gettid},
#endif
#ifdef __NR_futex
    {"futex", __NR_futex},
#endif
#ifdef __NR_epoll_create1
    {"epoll_create1", __NR_epoll_create1},
#endif
#ifdef __NR_epoll_ctl
    {"epoll_ctl", __NR_epoll_ctl},
#endif
#ifdef __NR_epoll_wait
    {"epoll_wait", __NR_epoll_wait},
#endif
#ifdef __NR_poll
    {"poll", __NR_poll},
#endif
#ifdef __NR_ppoll
    {"ppoll", __NR_ppoll},
#endif
#ifdef __NR_select
    {"select", __NR_select},
#endif
#ifdef __NR_clock_gettime
    {"clock_gettime", __NR_clock_gettime},
#endif
#ifdef __NR_nanosleep
    {"nanosleep", __NR_nanosleep},
#endif
#ifdef __NR_uname
    {"uname", __NR_uname},
#endif
#ifdef __NR_getcwd
    {"getcwd", __NR_getcwd},
#endif
#ifdef __NR_chdir
    {"chdir", __NR_chdir},
#endif
#ifdef __NR_mkdir
    {"mkdir", __NR_mkdir},
#endif
#ifdef __NR_rmdir
    {"rmdir", __NR_rmdir},
#endif
#ifdef __NR_unlink
    {"unlink", __NR_unlink},
#endif
#ifdef __NR_rename
    {"rename", __NR_rename},
#endif
#ifdef __NR_getrandom
    {"getrandom", __NR_getrandom},
#endif
#ifdef __NR_sched_yield
    {"sched_yield", __NR_sched_yield},
#endif
#ifdef __NR_ptrace
    {"ptrace", __NR_ptrace},
#endif
#ifdef __NR_bpf
    {"bpf", __NR_bpf},
#endif
#ifdef __NR_mount
    {"mount", __NR_mount},
#endif
#ifdef __NR_umount2
    {"umount2", __NR_umount2},
#endif
#ifdef __NR_unshare
    {"unshare", __NR_unshare},
#endif
#ifdef __NR_setns
    {"setns", __NR_setns},
#endif
#ifdef __NR_init_module
    {"init_module", __NR_init_module},
#endif
};

static int cupolas_syscall_nr_of(const char *name, unsigned int *nr)
{
    if (!name || !nr)
        return -1;
    for (size_t i = 0; i < sizeof(g_cupolas_syscall_nr) / sizeof(g_cupolas_syscall_nr[0]); i++) {
        if (strcmp(g_cupolas_syscall_nr[i].name, name) == 0) {
            *nr = (unsigned int)g_cupolas_syscall_nr[i].nr;
            return 0;
        }
    }
    return -1;
}
#endif /* __linux__ */

int cupolas_cfi_enable(const cupolas_cfi_config_t *manager)
{
    if (!manager)
        return AIRY_EINVAL;

    g_runtime_prot.cfi_target_count = 0;
    g_runtime_prot.cfi_check_count = 0;
    g_runtime_prot.cfi_violation_count = 0;

    return 0;
}

int cupolas_cfi_register_target(void *source, void *target)
{
    if (!source || !target)
        return AIRY_EINVAL;

    airy_mtx_lock(&g_runtime_prot.lock);
    if (g_runtime_prot.cfi_target_count >= CUPOLAS_MAX_CFI_TARGETS) {
        airy_mtx_unlock(&g_runtime_prot.lock);
        return AIRY_EINVAL;
    }

    cfi_target_t *entry = &g_runtime_prot.cfi_targets[g_runtime_prot.cfi_target_count];
    entry->source = source;
    entry->target = target;
    entry->valid = 1;
    g_runtime_prot.cfi_target_count++;
    airy_mtx_unlock(&g_runtime_prot.lock);

    return 0;
}

int cupolas_cfi_verify_transfer(void *source, void *target)
{
    if (!source || !target)
        return 0;

    airy_mtx_lock(&g_runtime_prot.lock);
    g_runtime_prot.cfi_check_count++;
    g_runtime_prot.stats.total_checks++;

    for (size_t i = 0; i < g_runtime_prot.cfi_target_count; i++) {
        cfi_target_t *entry = &g_runtime_prot.cfi_targets[i];
        if (entry->source == source && entry->target == target && entry->valid) {
            airy_mtx_unlock(&g_runtime_prot.lock);
            return 1;
        }
    }

    g_runtime_prot.cfi_violation_count++;
    g_runtime_prot.stats.cfi_violations++;
    airy_mtx_unlock(&g_runtime_prot.lock);

    cupolas_record_violation(CUPOLAS_VIOLATION_CONTROL_FLOW, "Invalid control flow transfer", NULL);

    return 0;
}

int cupolas_cfi_get_stats(uint64_t *checks, uint64_t *violations)
{
    if (!checks || !violations)
        return AIRY_EINVAL;
    airy_mtx_lock(&g_runtime_prot.lock);
    *checks = g_runtime_prot.cfi_check_count;
    *violations = g_runtime_prot.cfi_violation_count;
    airy_mtx_unlock(&g_runtime_prot.lock);
    return 0;
}

int cupolas_seccomp_enable(const cupolas_seccomp_config_t *manager)
{
    if (!manager)
        return AIRY_EINVAL;

    airy_mtx_lock(&g_runtime_prot.lock);
    g_runtime_prot.seccomp_rule_count = 0;
    g_runtime_prot.seccomp_allowed_count = 0;
    g_runtime_prot.seccomp_denied_count = 0;

    if (manager->allowed_syscalls) {
        for (size_t i = 0; i < manager->syscall_count &&
                           g_runtime_prot.seccomp_rule_count < CUPOLAS_MAX_SECCOMP_RULES;
             i++) {
            seccomp_rule_internal_t *rule =
                &g_runtime_prot.seccomp_rules[g_runtime_prot.seccomp_rule_count];
            rule->syscall_name = AIRY_STRDUP(manager->allowed_syscalls[i]);
            rule->action = 0;
            rule->arg_index = 0;
            rule->arg_value = 0;
            rule->op[0] = '\0';
            g_runtime_prot.seccomp_rule_count++;
        }
    }

    if (manager->denied_syscalls) {
        for (size_t i = 0; i < manager->denied_count &&
                           g_runtime_prot.seccomp_rule_count < CUPOLAS_MAX_SECCOMP_RULES;
             i++) {
            seccomp_rule_internal_t *rule =
                &g_runtime_prot.seccomp_rules[g_runtime_prot.seccomp_rule_count];
            rule->syscall_name = AIRY_STRDUP(manager->denied_syscalls[i]);
            rule->action = 1;
            rule->arg_index = 0;
            rule->arg_value = 0;
            rule->op[0] = '\0';
            g_runtime_prot.seccomp_rule_count++;
        }
    }

#ifdef __linux__
    /* 把策略表翻译成 BPF 规则：名字必须能映射到 __NR_*，否则规则永远
     * 无法生效（此前只调 PR_SET_NO_NEW_PRIVS，从未安装过滤器）。 */
    airy_seccomp_rule_t bpf_rules[CUPOLAS_MAX_SECCOMP_RULES];
    size_t bpf_count = 0;
    int default_allow = (manager->default_action == 0) ? 1 : 0;
    for (size_t i = 0; i < g_runtime_prot.seccomp_rule_count; i++) {
        unsigned int nr = 0;
        if (cupolas_syscall_nr_of(g_runtime_prot.seccomp_rules[i].syscall_name, &nr) != 0) {
            airy_mtx_unlock(&g_runtime_prot.lock);
            return AIRY_EINVAL;
        }
        bpf_rules[bpf_count].syscall_nr = nr;
        bpf_rules[bpf_count].allow =
            (g_runtime_prot.seccomp_rules[i].action == 0) ? 1 : 0;
        bpf_count++;
    }
#endif
    airy_mtx_unlock(&g_runtime_prot.lock);

#ifdef __linux__
    if (bpf_count == 0 && !default_allow) {
        /* 默认拒绝却没有任何白名单：一旦装过滤器进程立即失去全部系统调用。 */
        return AIRY_EINVAL;
    }
    /* 即使没有任何规则也安装过滤器：只有 arch 校验的过滤器仍是真实的
     * 第二道门（/proc/self/status 的 Seccomp: 2），否则 enable_seccomp=1
     * 却零规则时是静默 no-op，后续 deny 也不会生效。 */
    if (airy_seccomp_install(bpf_rules, bpf_count, default_allow) != 0)
        return AIRY_EINVAL;
#endif

    return 0;
}

int cupolas_seccomp_allow(const char *syscall_name)
{
    if (!syscall_name)
        return AIRY_EINVAL;

    airy_mtx_lock(&g_runtime_prot.lock);
    if (g_runtime_prot.seccomp_rule_count >= CUPOLAS_MAX_SECCOMP_RULES) {
        airy_mtx_unlock(&g_runtime_prot.lock);
        return AIRY_EINVAL;
    }

    seccomp_rule_internal_t *rule =
        &g_runtime_prot.seccomp_rules[g_runtime_prot.seccomp_rule_count];
    rule->syscall_name = AIRY_STRDUP(syscall_name);
    rule->action = 0;
    rule->arg_index = 0;
    rule->arg_value = 0;
    rule->op[0] = '\0';
    g_runtime_prot.seccomp_rule_count++;
    airy_mtx_unlock(&g_runtime_prot.lock);

    return 0;
}

int cupolas_seccomp_deny(const char *syscall_name)
{
    if (!syscall_name)
        return AIRY_EINVAL;

    airy_mtx_lock(&g_runtime_prot.lock);
    if (g_runtime_prot.seccomp_rule_count >= CUPOLAS_MAX_SECCOMP_RULES) {
        airy_mtx_unlock(&g_runtime_prot.lock);
        return AIRY_EINVAL;
    }

    seccomp_rule_internal_t *rule =
        &g_runtime_prot.seccomp_rules[g_runtime_prot.seccomp_rule_count];
    rule->syscall_name = AIRY_STRDUP(syscall_name);
    rule->action = 1;
    rule->arg_index = 0;
    rule->arg_value = 0;
    rule->op[0] = '\0';
    g_runtime_prot.seccomp_rule_count++;
    airy_mtx_unlock(&g_runtime_prot.lock);

    return 0;
}

int cupolas_seccomp_add_rule(const char *syscall_name, uint32_t arg_index, const char *op,
                             uint64_t value, int action)
{
    if (!syscall_name || !op)
        return AIRY_EINVAL;

    /* BPF 后端按 syscall 号整条判决，无法表达参数约束。若默默登记为整条
     * 规则，调用方以为"仅当 arg 匹配才拦截"，实际会放宽/收紧整条系统调用：
     * 显式拒绝，避免策略名不符实（需要参数级过滤时先扩展 airy_seccomp_install）。 */
    if (op[0] != '\0' || arg_index != 0 || value != 0)
        return AIRY_EINVAL;

    airy_mtx_lock(&g_runtime_prot.lock);
    if (g_runtime_prot.seccomp_rule_count >= CUPOLAS_MAX_SECCOMP_RULES) {
        airy_mtx_unlock(&g_runtime_prot.lock);
        return AIRY_EINVAL;
    }

    seccomp_rule_internal_t *rule =
        &g_runtime_prot.seccomp_rules[g_runtime_prot.seccomp_rule_count];
    rule->syscall_name = AIRY_STRDUP(syscall_name);
    rule->action = action;
    rule->arg_index = arg_index;
    rule->arg_value = value;
    AIRY_STRNCPY_TERM(rule->op, op, sizeof(rule->op));
    rule->op[sizeof(rule->op) - 1] = '\0';
    g_runtime_prot.seccomp_rule_count++;
    airy_mtx_unlock(&g_runtime_prot.lock);

    return 0;
}

/* 决策核心：调用方持锁。返回 1=放行、0=拒绝，不记账、不落违规事件，
 * 供运行时检查与启用期策略自检共用。 */
static int seccomp_decide_locked(const char *syscall_name)
{
    if (!syscall_name)
        return 1;

    for (size_t i = 0; i < g_runtime_prot.seccomp_rule_count; i++) {
        seccomp_rule_internal_t *rule = &g_runtime_prot.seccomp_rules[i];
        if (strcmp(rule->syscall_name, syscall_name) == 0)
            return rule->action == 0 ? 1 : 0;
    }
    return g_runtime_prot.manager.seccomp.default_action == 0 ? 1 : 0;
}

int cupolas_seccomp_check(const char *syscall_name)
{
    if (!syscall_name)
        return 0;

    airy_mtx_lock(&g_runtime_prot.lock);
    g_runtime_prot.stats.total_checks++;
    int allowed = seccomp_decide_locked(syscall_name);
    if (allowed) {
        g_runtime_prot.seccomp_allowed_count++;
    } else {
        g_runtime_prot.seccomp_denied_count++;
        g_runtime_prot.stats.syscall_denied++;
    }
    airy_mtx_unlock(&g_runtime_prot.lock);
    if (!allowed)
        cupolas_record_violation(CUPOLAS_VIOLATION_SYSCALL, "Blocked syscall", syscall_name);
    return allowed;
}

/* 启用期自检：BPF 过滤器安装后，用同一决策表逐条复核「规则动作 == 期望
 * 判决」，表与过滤器不一致（重复名、空名、动作错位）时拒绝启用，避免
 * 宣称已生效而实际判决不同（O-75）。 */
int cupolas_seccomp_verify_policy(void)
{
    airy_mtx_lock(&g_runtime_prot.lock);
    int rc = 0;
    for (size_t i = 0; i < g_runtime_prot.seccomp_rule_count; i++) {
        seccomp_rule_internal_t *rule = &g_runtime_prot.seccomp_rules[i];
        int expected = rule->action == 0 ? 1 : 0;
        if (seccomp_decide_locked(rule->syscall_name) != expected) {
            rc = -1;
            break;
        }
    }
    airy_mtx_unlock(&g_runtime_prot.lock);
    return rc;
}

int cupolas_seccomp_get_stats(uint64_t *allowed, uint64_t *denied)
{
    if (!allowed || !denied)
        return AIRY_EINVAL;
    airy_mtx_lock(&g_runtime_prot.lock);
    *allowed = g_runtime_prot.seccomp_allowed_count;
    *denied = g_runtime_prot.seccomp_denied_count;
    airy_mtx_unlock(&g_runtime_prot.lock);
    return 0;
}
