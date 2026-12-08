// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file cupolas_vault_keyring.c
 * @brief O-11：OS keyring 凭据后端（secret-service 优先，文件 0600 明确降级）。
 *
 * 首选后端经 secret-tool CLI 访问 secret-service（无编译期 libsecret 依赖，
 * 以 fork/exec 传参、不经 shell，避免口令进入 shell 变量或被 shell 展开）。
 * secret-tool 不可用、或运行时调用失败时，显式降级到文件后端：目录 0700、
 * 文件 0600，并通过日志告知部署方当前后端，不做静默替换。
 */

#include "cupolas_vault_keyring.h"

#include "airy_memory.h"
#include "logging.h"
#include "platform.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#include <direct.h>
#include <fcntl.h>
#include <io.h>
#include <sys/stat.h>
#include <sys/types.h>
#define KR_MKDIR(p) _mkdir(p)
#define KR_UNLINK(p) _unlink(p)
#define KR_CLOSE(fd) _close(fd)
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#define KR_MKDIR(p) mkdir((p), 0700)
#define KR_UNLINK(p) unlink(p)
#define KR_CLOSE(fd) close(fd)
#endif

#define KR_DIR_MAX 1024
#define KR_SECRET_MAX 512

static int g_keyring_backend = -1;

/* 逐级创建目录（保持既有目录权限，不递归 chmod）。 */
static int kr_ensure_dir(const char *path)
{
    char tmp[KR_DIR_MAX];
    size_t len;

    if (!path || !path[0])
        return -1;
    len = strlen(path);
    if (len >= sizeof(tmp))
        return -1;
    __builtin_memcpy(tmp, path, len + 1);

    for (size_t i = 1; i < len; i++) {
        if (tmp[i] != '/' && tmp[i] != '\\')
            continue;
        char saved = tmp[i];
        tmp[i] = '\0';
        if (KR_MKDIR(tmp) != 0 && errno != EEXIST) {
            tmp[i] = saved;
            return -1;
        }
        tmp[i] = saved;
    }
    if (KR_MKDIR(tmp) != 0 && errno != EEXIST)
        return -1;
    return 0;
}

/* keyring 目录：显式 CUPOLAS_KEYRING_DIR 优先，否则 config/cupolas/keyring。 */
static int kr_dir(char *out, size_t cap)
{
    const char *env = getenv("CUPOLAS_KEYRING_DIR");
    const char *base;

    if (env && env[0]) {
        if (snprintf(out, cap, "%s", env) >= (int)cap)
            return -1;
    } else {
        base = airy_config_dir();
        if (!base || !base[0])
            return -1;
        if (snprintf(out, cap, "%s/cupolas/keyring", base) >= (int)cap)
            return -1;
    }
    return kr_ensure_dir(out);
}

/* vault_id 归一为安全文件名，避免路径穿越。 */
static int kr_file_path(const char *vault_id, char *out, size_t cap)
{
    char dir[KR_DIR_MAX];
    char name[128];
    size_t j = 0;

    if (!vault_id || !vault_id[0])
        return -1;
    if (kr_dir(dir, sizeof(dir)) != 0)
        return -1;
    for (size_t i = 0; vault_id[i] && j + 1 < sizeof(name); i++) {
        char c = vault_id[i];
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.')
            name[j++] = c;
        else
            name[j++] = '_';
    }
    if (j == 0)
        return -1;
    name[j] = '\0';
    if (snprintf(out, cap, "%s/%s.secret", dir, name) >= (int)cap)
        return -1;
    return 0;
}

static int kr_write_all(int fd, const char *data, size_t len)
{
    size_t off = 0;
    while (off < len) {
#if defined(_WIN32)
        int n = _write(fd, data + off, (unsigned int)(len - off));
        if (n <= 0)
            return -1;
        off += (size_t)n;
#else
        ssize_t n = write(fd, data + off, len - off);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (n == 0)
            return -1;
        off += (size_t)n;
#endif
    }
    return 0;
}

/* 文件后端写入：O_CREAT 即 0600，避免先建后 chmod 的窗口期。 */
static int keyring_file_store(const char *vault_id, const char *secret)
{
    char path[KR_DIR_MAX + 128];
    int fd;

    if (kr_file_path(vault_id, path, sizeof(path)) != 0)
        return -1;
#if defined(_WIN32)
    fd = _open(path, _O_WRONLY | _O_CREAT | _O_TRUNC | _O_BINARY, _S_IREAD | _S_IWRITE);
#else
    fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd >= 0)
        (void)fchmod(fd, 0600);
#endif
    if (fd < 0)
        return -1;
    if (kr_write_all(fd, secret, strlen(secret)) != 0) {
        KR_CLOSE(fd);
        (void)KR_UNLINK(path);
        return -1;
    }
    KR_CLOSE(fd);
    return 0;
}

static int keyring_file_load(const char *vault_id, char **out_secret)
{
    char path[KR_DIR_MAX + 128];
    char buf[KR_SECRET_MAX];
    size_t total = 0;
    int fd;

    if (!out_secret)
        return -1;
    *out_secret = NULL;
    if (kr_file_path(vault_id, path, sizeof(path)) != 0)
        return -1;
#if defined(_WIN32)
    fd = _open(path, _O_RDONLY | _O_BINARY);
#else
    fd = open(path, O_RDONLY);
#endif
    if (fd < 0)
        return -1;

    for (;;) {
        if (total >= sizeof(buf) - 1)
            break;
#if defined(_WIN32)
        int n = _read(fd, buf + total, (unsigned int)(sizeof(buf) - 1 - total));
#else
        ssize_t n = read(fd, buf + total, sizeof(buf) - 1 - total);
#endif
        if (n < 0) {
#if !defined(_WIN32)
            if (errno == EINTR)
                continue;
#endif
            KR_CLOSE(fd);
            return -1;
        }
        if (n == 0)
            break;
        total += (size_t)n;
    }
    KR_CLOSE(fd);

    while (total > 0 && (buf[total - 1] == '\n' || buf[total - 1] == '\r'))
        total--;
    if (total == 0)
        return -1;

    char *s = (char *)AIRY_MALLOC(total + 1);
    if (!s)
        return -1;
    __builtin_memcpy(s, buf, total);
    s[total] = '\0';
    *out_secret = s;
    return 0;
}

static int keyring_file_delete(const char *vault_id)
{
    char path[KR_DIR_MAX + 128];

    if (kr_file_path(vault_id, path, sizeof(path)) != 0)
        return -1;
    if (KR_UNLINK(path) != 0 && errno != ENOENT)
        return -1;
    return 0;
}

#if !defined(_WIN32)

/* 在 PATH 中探测 secret-tool 可执行文件（不派生进程、不经 shell）。 */
static int secret_tool_available(void)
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

static int secret_service_store(const char *vault_id, const char *secret)
{
    const char *argv[] = {"secret-tool", "store", "--label=Cupolas Vault",
                          "service", "cupolas-vault", "vault", vault_id, NULL};
    return secret_tool_run(argv, secret, NULL, 0, NULL);
}

static int secret_service_load(const char *vault_id, char **out_secret)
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

static int secret_service_delete(const char *vault_id)
{
    const char *argv[] = {"secret-tool", "clear", "service", "cupolas-vault",
                          "vault", vault_id, NULL};
    return secret_tool_run(argv, NULL, NULL, 0, NULL);
}

#else /* _WIN32 */

static int secret_tool_available(void)
{
    return 0;
}

#endif /* !_WIN32 */

cupolas_keyring_backend_t cupolas_keyring_backend_select(void)
{
    if (g_keyring_backend >= 0)
        return (cupolas_keyring_backend_t)g_keyring_backend;

    const char *env = getenv("CUPOLAS_KEYRING_BACKEND");
    int sel;
    int explicit_secret = (env && strncmp(env, "secret", 6) == 0);

    if (env && (strcmp(env, "file") == 0 || strcmp(env, "FILE") == 0)) {
        sel = CUPOLAS_KEYRING_BACKEND_FILE;
    } else if (secret_tool_available()) {
        sel = CUPOLAS_KEYRING_BACKEND_SECRET_SERVICE;
    } else {
        sel = CUPOLAS_KEYRING_BACKEND_FILE;
        if (explicit_secret)
            AIRY_LOG_WARN("keyring: secret-service requested but secret-tool missing, "
                          "using file+0600 fallback");
        else
            AIRY_LOG_DEBUG("keyring: secret-tool unavailable, using file+0600 fallback");
    }

    g_keyring_backend = sel;
    return (cupolas_keyring_backend_t)sel;
}

const char *cupolas_keyring_backend_name(void)
{
    switch (cupolas_keyring_backend_select()) {
    case CUPOLAS_KEYRING_BACKEND_SECRET_SERVICE:
        return "secret-service";
    case CUPOLAS_KEYRING_BACKEND_FILE:
        return "file";
    default:
        return "none";
    }
}

int cupolas_keyring_store(const char *vault_id, const char *secret)
{
    if (!vault_id || !secret || !secret[0])
        return -1;
#if !defined(_WIN32)
    if (cupolas_keyring_backend_select() == CUPOLAS_KEYRING_BACKEND_SECRET_SERVICE) {
        if (secret_service_store(vault_id, secret) == 0)
            return 0;
        AIRY_LOG_WARN("keyring: secret-service store failed, falling back to file+0600");
    }
#endif
    return keyring_file_store(vault_id, secret);
}

int cupolas_keyring_load(const char *vault_id, char **out_secret)
{
    if (!vault_id || !out_secret)
        return -1;
    *out_secret = NULL;
#if !defined(_WIN32)
    if (cupolas_keyring_backend_select() == CUPOLAS_KEYRING_BACKEND_SECRET_SERVICE) {
        if (secret_service_load(vault_id, out_secret) == 0)
            return 0;
        if (*out_secret) {
            AIRY_FREE(*out_secret);
            *out_secret = NULL;
        }
        AIRY_LOG_WARN("keyring: secret-service load failed, falling back to file+0600");
    }
#endif
    return keyring_file_load(vault_id, out_secret);
}

int cupolas_keyring_delete(const char *vault_id)
{
    if (!vault_id)
        return -1;
#if !defined(_WIN32)
    if (cupolas_keyring_backend_select() == CUPOLAS_KEYRING_BACKEND_SECRET_SERVICE)
        (void)secret_service_delete(vault_id);
#endif
    return keyring_file_delete(vault_id);
}

/* 公共便捷封装（cupolas_vault.h 声明）：remember/forget/backend_name。 */
int cupolas_vault_keyring_remember(const char *vault_id, const char *secret)
{
    return cupolas_keyring_store(vault_id, secret);
}

int cupolas_vault_keyring_forget(const char *vault_id)
{
    return cupolas_keyring_delete(vault_id);
}

const char *cupolas_vault_keyring_backend_name(void)
{
    return cupolas_keyring_backend_name();
}
