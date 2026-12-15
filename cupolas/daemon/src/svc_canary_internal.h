/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file svc_canary_internal.h
 * @brief svc_canary 治理面与影子采样域的内部共享声明。
 */

#ifndef AIRY_RT_DAEMON_SVC_CANARY_INTERNAL_H
#define AIRY_RT_DAEMON_SVC_CANARY_INTERNAL_H

#include "canary.h"

/* 治理面唯一 canary 句柄（定义于 svc_canary.c，生命周期同进程）；
 * 影子采样入口按空指针判旁路，off 后不悬垂。 */
extern canary_t *g_can;

/* 影子域装配：接线 C1 影子策略回调与宿主影子采样钩子。 */
void can_sh_attach(void);

#endif /* AIRY_RT_DAEMON_SVC_CANARY_INTERNAL_H */
