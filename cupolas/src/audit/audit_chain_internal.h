/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/*
 *
 * audit_chain_internal.h - 审计哈希链域内部契约：链尾状态与封链入口
 */

#ifndef CUPOLAS_AUDIT_CHAIN_INTERNAL_H
#define CUPOLAS_AUDIT_CHAIN_INTERNAL_H

#include "audit_queue.h"
#include "audit_rotator.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 链尾互斥量初始化（幂等）。首个 logger 创建时调用一次即可。 */
void audit_chain_init(void);

/* 封链并写盘（原子提交）：锁内以全局链尾回填 entry->prev_hash、计算哈希，
 * 写盘成功才推进链尾；写盘失败保持链尾不变，保证磁盘日志与链状态一致。
 * 所有写路径（写线程与 OOM 兜底）统一经此入口，并发下封链顺序即落盘顺序。 */
int audit_chain_commit(audit_rotator_t *rotator, audit_entry_t *entry);

/* 重启恢复：从既有日志末条 curr_hash 回填全局链尾，保持跨进程链连续性。
 * log_dir/log_prefix 任一为空则视为无持久化面，直接返回。 */
void audit_chain_restore(const char *log_dir, const char *log_prefix);

#ifdef __cplusplus
}
#endif

#endif /* CUPOLAS_AUDIT_CHAIN_INTERNAL_H */
