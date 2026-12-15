/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file workbench_container_cmd.h
 * @brief 容器模式命令层内部契约：镜像名校验、命令拆分与无 shell 执行、
 *        运行时探测。
 *
 * 生命周期与状态管理在 workbench_container.c，命令层在
 * workbench_container_cmd.c，两单元经本头共享命令长度上限与内部入口。
 * 本模块为实验性备用实现，未纳入 cupolas 构建。
 */

#ifndef CUPOLAS_WORKBENCH_CONTAINER_CMD_H
#define CUPOLAS_WORKBENCH_CONTAINER_CMD_H

#include "workbench_container.h"

#include <stdbool.h>
#include <stddef.h>

#define MAX_COMMAND_LENGTH 4096
#define MAX_IMAGE_NAME_LEN 256

bool wb_image_safe(const char *image);
int wb_cmd_split(char *cmd, char *argv[], int max_args);
int wb_cmd_run(const char *cmd, int timeout_ms, char *output, size_t output_size);
container_runtime_t wb_detect_rt(void);

#endif /* CUPOLAS_WORKBENCH_CONTAINER_CMD_H */
