// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file cupolas_vault_keyring_secret.c
 * @brief O-11：secret-service 凭据后端（经 secret-tool CLI，无编译期 libsecret 依赖）。
 *
 * 以 fork/exec 传参、不经 shell：口令只经 stdin/stdout 管道，不进入 shell 变量、
 * 不被 shell 展开。探测与 exec 都在此文件；后端选择与降级策略在
 * cupolas_vault_keyring.c（失败即显式降级到文件后端并记日志）。
 *
 * _WIN32 无 secret-service 概念，只保留探测桩（恒 0），选择逻辑据此走文件后端。
 */

#include "cupolas_vault_keyring_internal.h"

#include "airy_memory.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if !defined(_WIN32)

#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#endif /* !_WIN32 */

#if !defined(_WIN32)

/* 在 PATH 中探测 secret-tool 可执行文件（不派生进程、不经 shell）。 */
int secret_tool_available(void)
{
    const char *path = getenv("PATH");
    char buf[KR_DIR_MAX];

    if (!path || !path[0])
        return 0;
    const char *p = path;
    while (*p) {
        const char *sep = strchr(p, ':');
        size_t dlen = sep ? (size_t)(sep - p) : strlen(p);
        if (dlen > 0 && dlen + 16 < sizeof(buf)) {
            snprintf(buf, sizeof(buf), "%.*s/secret-tool", (int)dlen, p);
            if (access(buf, X_OK) == 0)
                return 1;
        }
        if (!sep)
            break;
        p = sep + 1;
    }
    return 0;
}

/* exec secret-tool：参数数组直传，口令只经 stdin/stdout 管道。 */
static int secret_tool_run(const char *const argv[], const char *input, char *out,
                           size_t out_cap, size_t *out_len)
{
    int in_pipe[2] = {-1, -1};
    int out_pipe[2] = {-1, -1};
    pid_t pid;
    int status = 0;

    if (input && pipe(in_pipe) != 0)
        return -1;
    if (out && pipe(out_pipe) != 0) {
        if (input) {
            close(in_pipe[0]);
            close(in_pipe[1]);
        }
        return -1;
    }

    pid = fork();
    if (pid < 0) {
        if (input) {
            close(in_pipe[0]);
            close(in_pipe[1]);
        }
        if (out) {
            close(out_pipe[0]);
            close(out_pipe[1]);
        }
        return -1;
    }

    if (pid == 0) {
        if (input) {
            dup2(in_pipe[0], STDIN_FILENO);
            close(in_pipe[0]);
            close(in_pipe[1]);
        } else {
            int devnull = open("/dev/null", O_RDONLY);
            if (devnull >= 0) {
                dup2(devnull, STDIN_FILENO);
                close(devnull);
            }
        }
        if (out) {
            dup2(out_pipe[1], STDOUT_FILENO);
            close(out_pipe[1]);
            close(out_pipe[0]);
        } else {
            int devnull = open("/dev/null", O_WRONLY);
            if (devnull >= 0) {
                dup2(devnull, STDOUT_FILENO);
                close(devnull);
            }
        }
        execvp(argv[0], (char *const *)argv);
        _exit(127);
    }

    if (input) {
        close(in_pipe[0]);
        if (kr_write_all(in_pipe[1], input, strlen(input)) != 0) {
            close(in_pipe[1]);
            if (out) {
                close(out_pipe[0]);
                close(out_pipe[1]);
            }
            return -1;
        }
        close(in_pipe[1]);
    }
    if (out) {
        size_t total = 0;
        close(out_pipe[1]);
        while (total + 1 < out_cap) {
            ssize_t n = read(out_pipe[0], out + total, out_cap - 1 - total);
            if (n < 0) {
                if (errno == EINTR)
                    continue;
                break;
            }
            if (n == 0)
                break;
            total += (size_t)n;
        }
        char drain[128];
        while (read(out_pipe[0], drain, sizeof(drain)) > 0) {
        }
        close(out_pipe[0]);
        out[total] = '\0';
        if (out_len)
            *out_len = total;
    }

    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
        return -1;
    return 0;
}

int secret_service_store(const char *vault_id, const char *secret)
{
    const char *argv[] = {"secret-tool", "store", "--label=Cupolas Vault",
                          "service", "cupolas-vault", "vault", vault_id, NULL};
    return secret_tool_run(argv, secret, NULL, 0, NULL);
}

int secret_service_load(const char *vault_id, char **out_secret)
{
    const char *argv[] = {"secret-tool", "lookup", "service", "cupolas-vault",
                          "vault", vault_id, NULL};
    char buf[KR_SECRET_MAX];
    size_t len = 0;

    if (!out_secret)
        return -1;
    *out_secret = NULL;
    if (secret_tool_run(argv, NULL, buf, sizeof(buf), &len) != 0 || len == 0)
        return -1;
    while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == '\r'))
        len--;
    if (len == 0)
        return -1;
    char *s = (char *)AIRY_MALLOC(len + 1);
    if (!s)
        return -1;
    __builtin_memcpy(s, buf, len);
    s[len] = '\0';
    *out_secret = s;
    return 0;
}

int secret_service_delete(const char *vault_id)
{
    const char *argv[] = {"secret-tool", "clear", "service", "cupolas-vault",
                          "vault", vault_id, NULL};
    return secret_tool_run(argv, NULL, NULL, 0, NULL);
}

#else /* _WIN32 */

int secret_tool_available(void)
{
    return 0;
}

#endif /* !_WIN32 */
