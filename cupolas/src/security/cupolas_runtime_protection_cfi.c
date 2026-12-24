// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file cupolas_runtime_protection_cfi.c
 * @brief 运行时保护 - CFI 域：控制流目标注册、跳转校验与统计。
 *        从 cupolas_runtime_protection_check.c 按功能域拆出，与 seccomp
 *        系统调用策略域分文件维护。
 * @author SPHARX Ltd. - Airymax Team
 */

#include "cupolas_runtime_protection.h"
#include "cupolas_runtime_protection_internal.h"

#include "error.h"
#include "logging.h"

int cupolas_cfi_enable(const cupolas_cfi_config_t *manager)
{
    if (!manager || !manager->enable_cfi)
        return AIRY_EINVAL;
    if (manager->cfi_level < 1 || manager->cfi_level > 3)
        return AIRY_EINVAL;
    if (manager->enable_safestack || manager->enable_shadow_stack ||
        manager->enable_ibt || manager->enable_cet) {
        AIRY_LOG_WARN("cupolas: CFI hardware/compiler features requested but not provided");
        return AIRY_ERR_NOT_SUPPORTED;
    }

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
