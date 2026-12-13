// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file test_cupolas_guards.c
 * @brief 校验守卫聚合层随安全穹顶建立与回收。
 */

#include "../include/cupolas.h"
#include "../src/guards/guard_core.h"
#include "../src/guards/guard_integration.h"
#include "../src/security/cupolas_error.h"

#include <assert.h>
#include <stdio.h>

#define TEST_PASS(name) printf("[PASS] %s\n", name)

/* 守卫管理器自身的生命周期：显式配置可建立、可查询、可回收且可重入。 */
static void test_guard_manager_lifecycle(void)
{
    guard_manager_config_t cfg = {0};
    cfg.max_guards = 4;
    cfg.max_pending_checks = 8;
    cfg.default_timeout_ms = 1000;

    assert(cupolas_guards_init(&cfg) == CUPOLAS_OK);
    assert(cupolas_guards_is_enabled() == 1);
    assert(cupolas_guards_get_manager() != NULL);

    assert(cupolas_guards_init(&cfg) == cupolas_ERROR_BUSY);

    cupolas_guards_cleanup();
    assert(cupolas_guards_is_enabled() == 0);
    assert(cupolas_guards_get_manager() == NULL);

    cupolas_guards_cleanup();
    assert(cupolas_guards_is_enabled() == 0);

    TEST_PASS("guard_manager_lifecycle");
}

/* 接线校验：cupolas_init 成功即意味着守卫聚合层已就绪，cleanup 对称回收。 */
static void test_dome_installs_guards(void)
{
    assert(cupolas_init(NULL, NULL) == cupolas_OK);
    assert(cupolas_guards_is_enabled() == 1);
    assert(cupolas_guards_get_manager() != NULL);

    cupolas_cleanup();
    assert(cupolas_guards_is_enabled() == 0);
    assert(cupolas_guards_get_manager() == NULL);

    TEST_PASS("dome_installs_guards");
}

/* 求值失败守卫：用于钉住"检查坏了不等于放行"的判定。 */
static int failing_check(void *priv, const guard_context_t *ctx, guard_result_t *result)
{
    (void)priv;
    (void)ctx;
    (void)result;
    return cupolas_ERROR_INVALID_ARG;
}

/* 故障闭合：已启用守卫求值失败时，聚合层必须给出阻断建议，而不是把错误
 * 记进计数后当作"没有风险"继续放行。 */
static void test_guard_error_blocks(void)
{
    guard_manager_config_t cfg = {0};
    cfg.max_guards = 4;
    cfg.max_pending_checks = 8;
    cfg.default_timeout_ms = 1000;
    assert(cupolas_guards_init(&cfg) == CUPOLAS_OK);

    guard_ops_t ops = {0};
    ops.check = failing_check;
    guard_t *guard = guard_create("failing", "always errors", GUARD_TYPE_RULE_BASED, &ops);
    assert(guard != NULL);
    guard->state = GUARD_STATE_ENABLED;
    assert(cupolas_guards_register_guard(guard) == CUPOLAS_OK);

    guard_result_t results[4] = {{0}};
    size_t actual = 0;
    assert(cupolas_guards_check("command_execution", "workbench", "system", NULL, 0, results, 4,
                                &actual) == CUPOLAS_OK);
    assert(actual == 1);
    assert(results[0].recommended_action == GUARD_ACTION_BLOCK);
    assert(results[0].risk_level >= RISK_LEVEL_MEDIUM);

    cupolas_guards_cleanup();
    TEST_PASS("guard_error_blocks");
}

int main(void)
{
    printf("=== cupolas guards unit tests ===\n");
    test_guard_manager_lifecycle();
    test_dome_installs_guards();
    test_guard_error_blocks();
    printf("All guard tests passed.\n");
    return 0;
}
