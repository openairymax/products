// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/*
 *
 * cupolas.c - AgentRT Security Dome Lifecycle (Facade)
 *
 * 本文件只负责穹顶的建立与回收：初始化状态机、四层保护组件的创建顺序、
 * 失败回收与清理。查询、净化、命令执行分别在 cupolas_api.c 与
 * cupolas_exec.c，三者共享 cupolas_internal.h 的状态布局。
 */

#include "platform_misc.h"
#include "atomic_compat.h"
#include "cupolas.h"

#include "cupolas_internal.h"
#include "error.h"
#include "platform.h"
#include "security/cupolas_error.h"
#include "utils/cupolas_utils.h"

#include <stdio.h>

/* N3 fix: DCLP guards the concurrent cupolas_init() entry.
 * State machine: 0 = uninitialized, 2 = initializing, 1 = ready.
 * CAS ensures only one thread runs the initialization; the others spin
 * until the state becomes 1. Follows the DCLP pattern of core_init.c. */
#define CUPOLAS_INIT_SPIN_MAX_RETRIES 10000000UL

cupolas_state_t g_cupolas = {0};

static atomic_int g_cupolas_init_state = 0;

static void config_defaults(cupolas_internal_config_t *cfg)
{
    if (!cfg)
        return;
    __builtin_memset(cfg, 0, sizeof(*cfg));
    /* 默认路径必须走运行期 AIRY_HOME 路径系统
     * （airy_config_dir()/airy_log_dir()，由 airy_paths_init() 依
     * $AIRY_HOME 解析并导出 $AIRY_CONFIG_DIR/$AIRY_LOG_DIR），而非
     * 编译期宏 AIRY_CONFIG_DIR/AIRY_LOG_DIR（= /etc/agentrt、
     * /var/log/agentrt）。若按编译期路径加载 permission_rules.yaml，
     * 部署到 $AIRY_HOME 下时该文件不存在 → 规则为空 → fail-closed
     * 拒绝所有工具。 */
#ifdef _WIN32
    snprintf(cfg->permission_rules_path, sizeof(cfg->permission_rules_path),
             "%s\\cupolas\\permission_rules.yaml", airy_config_dir());
    snprintf(cfg->audit_log_dir, sizeof(cfg->audit_log_dir), "%s\\cupolas", airy_log_dir());
#else
    snprintf(cfg->permission_rules_path, sizeof(cfg->permission_rules_path),
             "%s/cupolas/permission_rules.yaml", airy_config_dir());
    snprintf(cfg->audit_log_dir, sizeof(cfg->audit_log_dir), "%s/cupolas", airy_log_dir());
#endif
}

static void config_cleanup(cupolas_internal_config_t *cfg)
{
    if (!cfg)
        return;
    cupolas_memset_s(cfg, sizeof(*cfg));
}

/* init 失败回收机制件：按依赖逆序幂等回收已建组件，NULL 字段跳过。 */
static void cupolas_init_reclaim(void)
{
    if (g_cupolas.audit) {
        audit_logger_destroy(g_cupolas.audit);
        g_cupolas.audit = NULL;
    }
    if (g_cupolas.san) {
        sanitizer_destroy(g_cupolas.san);
        g_cupolas.san = NULL;
    }
    if (g_cupolas.perm) {
        permission_engine_destroy(g_cupolas.perm);
        g_cupolas.perm = NULL;
    }
}

/* calloc 失败统一收尾机制件：OOM 出参、幂等回收、解锁销锁、复位初始化状态。 */
static int cupolas_init_fail(const char *what, airy_err_t *error)
{
    if (error)
        *error = AIRY_ERR_OUT_OF_MEMORY;
    cupolas_init_reclaim();

    airy_mtx_unlock(&g_cupolas.lock);
    airy_rwlock_destroy(&g_cupolas.exec_lock);
    airy_mtx_destroy(&g_cupolas.lock);

    atomic_store_32(&g_cupolas_init_state, 0, memory_order_seq_cst);
    CUPOLAS_LOG_ERROR("cupolas_init: %s failed", what);
    return cupolas_ERR_OUT_OF_MEMORY;
}

/* 组件装配段：调用方已持 g_cupolas.lock 且已解除 0->2 的 CAS 竞争。 */
static int dome_construct(int with_perm, airy_err_t *error)
{
    /* pep 模式不构造本地 permission 引擎——策略
     * 唯一持有者为 PDP（cupolas_d）；本地仅保留 sanitizer/workbench/audit。 */
    if (with_perm) {
        g_cupolas.perm = permission_engine_create(
            g_cupolas.config.permission_rules_path[0] ? g_cupolas.config.permission_rules_path :
                                                        NULL);
        if (!g_cupolas.perm) {
            return cupolas_init_fail("calloc permission engine", error);
        }
    }

    g_cupolas.san = sanitizer_create(NULL);
    if (!g_cupolas.san) {
        return cupolas_init_fail("calloc sanitizer", error);
    }

    g_cupolas.audit =
        audit_logger_create(g_cupolas.config.audit_log_dir[0] ? g_cupolas.config.audit_log_dir :
                                                                ".",
                            "cupolas_audit", CUPOLAS_DEFAULT_AUDIT_MAX_FILE_SIZE,
                            CUPOLAS_DEFAULT_AUDIT_MAX_FILES);
    if (!g_cupolas.audit) {
        return cupolas_init_fail("calloc audit_logger", error);
    }

    /* 守卫聚合层随安全穹顶一同建立：无守卫注册时检查返回零结果，行为与
     * 未接线前等价；有注册即参与阻断判定。BUSY 表示外部已初始化，沿用。 */
    guard_manager_config_t guard_cfg;
    __builtin_memset(&guard_cfg, 0, sizeof(guard_cfg));
    guard_cfg.max_guards = 32;
    guard_cfg.max_pending_checks = 64;
    guard_cfg.enable_priority_scheduling = true;
    guard_cfg.default_timeout_ms = 5000;
    int guard_rc = cupolas_guards_init(&guard_cfg);
    if (guard_rc != CUPOLAS_OK && guard_rc != cupolas_ERROR_BUSY) {
        return cupolas_init_fail("init guard manager", error);
    }
    return CUPOLAS_OK;
}

/* 等待态线程：CAS 竞争失败后自旋，直到发布 ready 或初始化方回退。 */
static int dome_wait_ready(airy_err_t *error)
{
    if (atomic_load_32(&g_cupolas_init_state, memory_order_seq_cst) == 1) {
        return CUPOLAS_OK;
    }

    unsigned long spin_count = 0;
    while (atomic_load_32(&g_cupolas_init_state, memory_order_seq_cst) == 2) {
        airy_sleep_us(1);
        if (++spin_count >= CUPOLAS_INIT_SPIN_MAX_RETRIES) {
            /* V4.0-S3 fix: on timeout do not CAS-reset 2->0, only fail.
             * The V3.0-N2 CAS 2->0 reset raced: after a timed-out thread
             * reset state=0, a third thread could CAS 0->2 and start a
             * second initialization. Keeping state=2 prevents new threads
             * from entering the init path; the final state is decided by
             * the initializing thread (store 1 on success, 0 on failure). */
            if (error)
                *error = AIRY_ERR_TIMEOUT;
            CUPOLAS_LOG_ERROR("cupolas_init: init spin-wait timed out after %lu retries",
                              spin_count);
            return cupolas_ERR_STATE_ERROR;
        }
    }
    /* V3.0-N1 fix: after spinning out, verify state == 1. If state == 0
     * the initializing thread failed (stored 0 on the error path); the
     * waiter must not return CUPOLAS_OK, or the caller would operate on
     * an uninitialized security dome. */
    if (atomic_load_32(&g_cupolas_init_state, memory_order_seq_cst) != 1) {
        if (error)
            *error = AIRY_ERR_SYS_NOT_INIT;
        CUPOLAS_LOG_ERROR("cupolas_init: initialization failed by other thread (state=0)");
        return cupolas_ERR_STATE_ERROR;
    }
    return CUPOLAS_OK;
}

static int cupolas_init_ex(const char *config_path, airy_err_t *error, int with_perm)
{
    CUPOLAS_LOG_INFO("cupolas_init%s: initializing security dome (config=%s)",
                     with_perm ? "" : "_pep", config_path ? config_path : "default");

    if (atomic_load_32(&g_cupolas_init_state, memory_order_seq_cst) == 1) {
        return CUPOLAS_OK;
    }

    int expected = 0;
    if (!atomic_compare_exchange_strong_32(&g_cupolas_init_state, &expected, 2,
                                           memory_order_seq_cst, memory_order_seq_cst)) {
        return dome_wait_ready(error);
    }

    __builtin_memset(&g_cupolas, 0, sizeof(g_cupolas));

    if (airy_mtx_init(&g_cupolas.lock) != 0) {
        if (error)
            *error = AIRY_ERR_IO;
        CUPOLAS_LOG_ERROR("cupolas_init: mutex init failed");

        atomic_store_32(&g_cupolas_init_state, 0, memory_order_seq_cst);
        return cupolas_ERR_UNKNOWN;
    }

    if (airy_rwlock_init(&g_cupolas.exec_lock) != 0) {
        if (error)
            *error = AIRY_ERR_IO;
        CUPOLAS_LOG_ERROR("cupolas_init: exec rwlock init failed");

        airy_mtx_destroy(&g_cupolas.lock);
        atomic_store_32(&g_cupolas_init_state, 0, memory_order_seq_cst);
        return cupolas_ERR_UNKNOWN;
    }

    airy_mtx_lock(&g_cupolas.lock);
    config_defaults(&g_cupolas.config);

    int rc = dome_construct(with_perm, error);
    if (rc != CUPOLAS_OK) {
        return rc;
    }

    g_cupolas.initialized = 1;
    airy_mtx_unlock(&g_cupolas.lock);

    /* N3 fix: publish the ready state (2->1) to wake up spinning threads.
     * Must happen after unlock so waiters observe initialized=1 and state=1
     * consistently. */
    atomic_store_32(&g_cupolas_init_state, 1, memory_order_seq_cst);

    if (with_perm)
        CUPOLAS_LOG_INFO(
            "cupolas_init: security dome ready (permission+sanitizer+workbench+audit)");
    else
        CUPOLAS_LOG_INFO(
            "cupolas_init_pep: security dome ready (sanitizer+workbench+audit; "
            "permission owned by PDP)");
    return CUPOLAS_OK;
}

int cupolas_init(const char *config_path, airy_err_t *error)
{
    return cupolas_init_ex(config_path, error, 1);
}

int cupolas_init_pep(const char *config_path, airy_err_t *error)
{
    return cupolas_init_ex(config_path, error, 0);
}

void cupolas_cleanup(void)
{
    if (!g_cupolas.initialized) {
        return;
    }

    CUPOLAS_LOG_INFO("cupolas_cleanup: shutting down security dome...");
    /* 写锁等待所有在途命令执行退出后再回收 workbench，避免 UAF。 */
    airy_rwlock_wrlock(&g_cupolas.exec_lock);
    airy_mtx_lock(&g_cupolas.lock);

    if (g_cupolas.audit) {
        audit_logger_flush(g_cupolas.audit);
        audit_logger_destroy(g_cupolas.audit);
        g_cupolas.audit = NULL;
        CUPOLAS_LOG_INFO("cupolas_cleanup: [OK] audit logger destroyed");
    }

    if (g_cupolas.wb) {
        workbench_destroy(g_cupolas.wb);
        g_cupolas.wb = NULL;
        CUPOLAS_LOG_INFO("cupolas_cleanup: [OK] workbench destroyed");
    }

    if (g_cupolas.san) {
        sanitizer_destroy(g_cupolas.san);
        g_cupolas.san = NULL;
        CUPOLAS_LOG_INFO("cupolas_cleanup: [OK] sanitizer destroyed");
    }

    if (g_cupolas.perm) {
        permission_engine_destroy(g_cupolas.perm);
        g_cupolas.perm = NULL;
        CUPOLAS_LOG_INFO("cupolas_cleanup: [OK] permission engine destroyed");
    }

    cupolas_guards_cleanup();
    CUPOLAS_LOG_INFO("cupolas_cleanup: [OK] guard manager destroyed");

    config_cleanup(&g_cupolas.config);

    g_cupolas.initialized = 0;
    airy_mtx_unlock(&g_cupolas.lock);
    airy_rwlock_unlock(&g_cupolas.exec_lock);

    airy_rwlock_destroy(&g_cupolas.exec_lock);
    airy_mtx_destroy(&g_cupolas.lock);

    atomic_store_32(&g_cupolas_init_state, 0, memory_order_seq_cst);
    CUPOLAS_LOG_INFO("cupolas_cleanup: security dome shutdown complete");
}
