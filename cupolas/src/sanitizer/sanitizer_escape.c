// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file sanitizer_escape.c
 * @brief 净化器字符转义原语与公开转义接口。
 */

#include "sanitizer_internal.h"

#include "security/cupolas_error.h"

#ifndef LOG_ERROR
#include "logging.h"
#endif

#include <ctype.h>
#include <stdio.h>
#include <string.h>

static bool try_escape_html(char c, char *output, size_t *out_pos, size_t output_size,
                            const sanitize_context_t *ctx)
{
    if (ctx->allow_html)
        return false;

    if (c == '<') {
        if (*out_pos + 4 >= output_size)
            return false;
        __builtin_memcpy(output + *out_pos, "&lt;", 4);
        *out_pos += 4;
        return true;
    }
    if (c == '>') {
        if (*out_pos + 4 >= output_size)
            return false;
        __builtin_memcpy(output + *out_pos, "&gt;", 4);
        *out_pos += 4;
        return true;
    }
    if (c == '&') {
        if (*out_pos + 5 >= output_size)
            return false;
        __builtin_memcpy(output + *out_pos, "&amp;", 5);
        *out_pos += 5;
        return true;
    }
    return false;
}

static bool try_escape_sql(char c, char *output, size_t *out_pos, size_t output_size,
                           const sanitize_context_t *ctx)
{
    if (ctx->allow_sql)
        return false;

    if (c == '\'') {
        if (*out_pos + 2 >= output_size)
            return false;
        output[(*out_pos)++] = '\'';
        output[(*out_pos)++] = '\'';
        return true;
    }
    return false;
}

static bool is_shell_special(char c)
{
    return (c == '\\' || c == '\'' || c == '\"' || c == '`' || c == '$' || c == '|' || c == '&' ||
            c == ';' || c == '(' || c == ')' || c == '{' || c == '}');
}

static bool try_escape_shell(char c, char *output, size_t *out_pos, size_t output_size,
                             const sanitize_context_t *ctx)
{
    if (ctx->allow_shell)
        return false;

    if (is_shell_special(c)) {
        if (*out_pos + 2 >= output_size)
            return false;
        output[(*out_pos)++] = '\\';
        output[(*out_pos)++] = c;
        return true;
    }
    return false;
}

int san_escape_rules(const char *input, char *output, size_t output_size,
                     const sanitize_context_t *ctx)
{
    if (!input || !output || output_size == 0)
        return cupolas_ERROR_INVALID_ARG;

    size_t in_len = strlen(input);
    size_t out_pos = 0;

    for (size_t i = 0; i < in_len; i++) {
        char c = input[i];

        if (try_escape_html(c, output, &out_pos, output_size, ctx))
            continue;
        if (try_escape_sql(c, output, &out_pos, output_size, ctx))
            continue;
        if (try_escape_shell(c, output, &out_pos, output_size, ctx))
            continue;

        if (c == '<' || c == '>' || c == '&' || c == '"' || c == '\'' || c == '|' || c == '$' ||
            c == '`' || c == '\\' || c == ';') {
            if (out_pos + 1 < output_size) {
                output[out_pos++] = '?';
            }
            continue;
        }

        if (out_pos + 1 < output_size) {
            output[out_pos++] = c;
        }
    }

    output[out_pos < output_size ? out_pos : output_size - 1] = '\0';
    return cupolas_OK;
}

int sanitizer_escape_html(const char *input, char *output, size_t output_size)
{
    if (!input || !output || output_size == 0) {
        AIRY_LOG_ERROR(
            "sanitizer_escape_html: NULL/invalid parameter - input=%p, output=%p, output_size=%zu",
            (void *)input, (void *)output, output_size);
        return cupolas_ERROR_INVALID_ARG;
    }

    size_t in_len = strlen(input);
    size_t out_pos = 0;

    for (size_t i = 0; i < in_len && out_pos < output_size - 1; i++) {
        char c = input[i];
        switch (c) {
        case '<':
            if (out_pos + 4 >= output_size)
                goto overflow;
            __builtin_memcpy(output + out_pos, "&lt;", 4);
            out_pos += 4;
            break;
        case '>':
            if (out_pos + 4 >= output_size)
                goto overflow;
            __builtin_memcpy(output + out_pos, "&gt;", 4);
            out_pos += 4;
            break;
        case '&':
            if (out_pos + 5 >= output_size)
                goto overflow;
            __builtin_memcpy(output + out_pos, "&amp;", 5);
            out_pos += 5;
            break;
        case '"':
            if (out_pos + 6 >= output_size)
                goto overflow;
            __builtin_memcpy(output + out_pos, "&quot;", 6);
            out_pos += 6;
            break;
        case '\'':
            if (out_pos + 6 >= output_size)
                goto overflow;
            __builtin_memcpy(output + out_pos, "&#39;", 5);
            out_pos += 5;
            break;
        default:
            output[out_pos++] = c;
            break;
        }
    }

    output[out_pos] = '\0';
    return cupolas_OK;

overflow:
    AIRY_LOG_WARN("sanitizer_escape_html: output buffer overflow - input_len=%zu, output_size=%zu",
             strlen(input), output_size);
    output[out_pos] = '\0';
    return cupolas_ERROR_OVERFLOW;
}

int sanitizer_escape_sql(const char *input, char *output, size_t output_size)
{
    if (!input || !output || output_size == 0) {
        AIRY_LOG_ERROR(
            "sanitizer_escape_sql: NULL/invalid parameter - input=%p, output=%p, output_size=%zu",
            (void *)input, (void *)output, output_size);
        return cupolas_ERROR_INVALID_ARG;
    }

    size_t in_len = strlen(input);
    size_t out_pos = 0;

    for (size_t i = 0; i < in_len && out_pos < output_size - 1; i++) {
        char c = input[i];
        switch (c) {
        case '\'':
            if (out_pos + 2 >= output_size)
                goto overflow;
            output[out_pos++] = '\'';
            output[out_pos++] = '\'';
            break;
        case '\\':
            if (out_pos + 2 >= output_size)
                goto overflow;
            output[out_pos++] = '\\';
            output[out_pos++] = '\\';
            break;
        case '\0':
            if (out_pos + 2 >= output_size)
                goto overflow;
            output[out_pos++] = '\\';
            output[out_pos++] = '0';
            break;
        case '\n':
            if (out_pos + 2 >= output_size)
                goto overflow;
            output[out_pos++] = '\\';
            output[out_pos++] = 'n';
            break;
        case '\r':
            if (out_pos + 2 >= output_size)
                goto overflow;
            output[out_pos++] = '\\';
            output[out_pos++] = 'r';
            break;
        default:
            output[out_pos++] = c;
            break;
        }
    }

    output[out_pos] = '\0';
    return cupolas_OK;

overflow:
    AIRY_LOG_WARN("sanitizer_escape_sql: output buffer overflow - input_len=%zu, output_size=%zu",
             strlen(input), output_size);
    output[out_pos] = '\0';
    return cupolas_ERROR_OVERFLOW;
}

int sanitizer_escape_shell(const char *input, char *output, size_t output_size)
{
    if (!input || !output || output_size == 0) {
        AIRY_LOG_ERROR(
            "sanitizer_escape_shell: NULL/invalid parameter - input=%p, output=%p, output_size=%zu",
            (void *)input, (void *)output, output_size);
        return cupolas_ERROR_INVALID_ARG;
    }

    size_t in_len = strlen(input);
    size_t out_pos = 0;

    for (size_t i = 0; i < in_len && out_pos < output_size - 1; i++) {
        char c = input[i];
        if (isalnum((unsigned char)c) || c == '-' || c == '_' || c == '.' || c == '/') {
            output[out_pos++] = c;
        } else {
            if (out_pos + 4 >= output_size)
                goto overflow;
            out_pos +=
                snprintf(output + out_pos, output_size - out_pos, "\\x%02x", (unsigned char)c);
        }
    }

    output[out_pos] = '\0';
    return cupolas_OK;

overflow:
    AIRY_LOG_WARN("sanitizer_escape_shell: output buffer overflow - input_len=%zu, output_size=%zu",
             strlen(input), output_size);
    output[out_pos] = '\0';
    return cupolas_ERROR_OVERFLOW;
}

int sanitizer_escape_path(const char *input, char *output, size_t output_size)
{
    if (!input || !output || output_size == 0) {
        AIRY_LOG_ERROR(
            "sanitizer_escape_path: NULL/invalid parameter - input=%p, output=%p, output_size=%zu",
            (void *)input, (void *)output, output_size);
        return cupolas_ERROR_INVALID_ARG;
    }

    size_t in_len = strlen(input);
    size_t out_pos = 0;

    for (size_t i = 0; i < in_len && out_pos < output_size - 1; i++) {
        char c = input[i];
        if (isalnum((unsigned char)c) || c == '-' || c == '_' || c == '.' || c == '/' ||
            c == '\\' || c == ':') {
            output[out_pos++] = c;
        } else {
            if (out_pos + 4 >= output_size)
                goto overflow;
            out_pos +=
                snprintf(output + out_pos, output_size - out_pos, "%%%02X", (unsigned char)c);
        }
    }

    output[out_pos] = '\0';
    return cupolas_OK;

overflow:
    AIRY_LOG_WARN("sanitizer_escape_path: output buffer overflow - input_len=%zu, output_size=%zu",
             strlen(input), output_size);
    output[out_pos] = '\0';
    return cupolas_ERROR_OVERFLOW;
}
