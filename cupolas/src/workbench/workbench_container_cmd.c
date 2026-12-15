// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file workbench_container_cmd.c
 * @brief 容器模式命令层：镜像名安全校验、命令拆分与执行、运行时探测。
 *
 * 从 workbench_container.c 拆出的命令构造域。命令以 argv 形式直接交给
 * execvp，不经 /bin/sh；生命周期与状态管理仍留在 workbench_container.c。
 * 本模块为实验性备用实现，未纳入 cupolas 构建。
 */

#include "workbench_container_cmd.h"

#include "platform.h"
#include "security/cupolas_error.h"
#include "utils/cupolas_utils.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if AIRY_PLATFORM_WINDOWS
#include <windows.h>
#else
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#include "airy_memory.h"
#endif

/**
 * @brief Validate container image name for safe shell command construction
 * @param[in] image Image name string from user input
 * @return true if safe, false if potentially dangerous
 * @note Rejects characters that could enable command injection:
 *       ; | & ` $ ( ) < > { } [ ] ! # ~ \ ' " and non-printable chars
 */
bool wb_image_safe(const char *image)
{
    if (!image || !*image || strlen(image) > MAX_IMAGE_NAME_LEN) {
        return false;
    }

    const char *unsafe_chars = ";|&`$()<>{}[]!#~\\'\"\n\r\t";
    for (const char *p = image; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (c < 0x20 || c > 0x7E)
            return false;
        if (strchr(unsafe_chars, c))
            return false;
    }

    if (strchr(image, ' ') && (strstr(image, "$(") || strstr(image, "`"))) {
        return false;
    }

    return true;
}

container_runtime_t wb_detect_rt(void)
{
    if (container_runtime_is_available(CONTAINER_RUNTIME_DOCKER)) {
        return CONTAINER_RUNTIME_DOCKER;
    }
    if (container_runtime_is_available(CONTAINER_RUNTIME_RUNC)) {
        return CONTAINER_RUNTIME_RUNC;
    }
    return CONTAINER_RUNTIME_AUTO;
}

/**
 * @brief Split a command string into an argv array (shell-style, supports
 *        single/double quotes)
 *
 * Replaces popen/system shell calls. The split argv is passed directly to
 * execvp without going through /bin/sh, fundamentally eliminating command
 * injection risk.
 *
 * Supported syntax:
 * - Tokens separated by whitespace
 * - Content inside single quotes '...' kept verbatim
 * - Content inside double quotes "..." kept (no variable/command
 *   substitution in this function)
 *
 * @param[in,out] cmd Command string (modified in place; tokens point into
 *                    it)
 * @param[out]    argv Output argv array (pointer array into cmd's tokens)
 * @param[in]     max_args argv array capacity (including trailing NULL)
 * @return Number of tokens, -1 on failure
 */
int wb_cmd_split(char *cmd, char *argv[], int max_args)
{
    if (!cmd || !argv || max_args < 2)
        return AIRY_ERR_INVALID_PARAM;

    int argc = 0;
    char *p = cmd;
    while (*p && argc < max_args - 1) {

        while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')
            p++;
        if (!*p)
            break;

        char *token_start = p;
        char *write = p;
        while (*p && *p != ' ' && *p != '\t' && *p != '\n' && *p != '\r') {
            if (*p == '"') {
                p++;
                while (*p && *p != '"')
                    *write++ = *p++;
                if (*p == '"')
                    p++;
            } else if (*p == '\'') {
                p++;
                while (*p && *p != '\'')
                    *write++ = *p++;
                if (*p == '\'')
                    p++;
            } else {
                *write++ = *p++;
            }
        }
        *write = '\0';
        argv[argc++] = token_start;
        if (*p)
            p++;
    }
    argv[argc] = NULL;
    return argc;
}

/**
 * @brief Execute a command and capture output (argv form, no shell)
 *
 * @param cmd         Command string (split into argv in place)
 * @param timeout_ms  Timeout in milliseconds
 * @param output      Output buffer (may be NULL)
 * @param output_size Output buffer size
 * @return Exit code (0-255); -1 = failed to start; -2 = timed out
 *
 * @note The caller has already validated user input via wb_image_safe();
 *       the SEC-011 shell metacharacter check is not needed here because
 *       execvp does not go through a shell -- metachar characters are
 *       passed as literal arguments to the child process, with no
 *       injection risk.
 */
int wb_cmd_run(const char *cmd, int timeout_ms, char *output, size_t output_size)
{
    if (!cmd)
        return AIRY_EINVAL;

    char cmd_buf[MAX_COMMAND_LENGTH];
    AIRY_STRNCPY_TERM(cmd_buf, cmd, sizeof(cmd_buf));
    cmd_buf[sizeof(cmd_buf) - 1] = '\0';

    char *argv[64];
    int argc = wb_cmd_split(cmd_buf, argv, 64);
    if (argc < 1)
        return AIRY_EINVAL;

    return airy_process_run_capture(argv[0], (char *const *)argv, NULL, (uint32_t)timeout_ms,
                                    output, output_size);
}
