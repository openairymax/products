/* SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd. */
/* SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0 */

/**
 * @file svc_canary.c
 * @brief cupolas_d 金丝雀治理面（0.1.20 W6 策略侧适配器）。
 *
 * 将 products/canary 五态机挂载到 g_dpolicy 的 canary 挂载点，并以
 * 30s 对账周期驱动五态转移：灰度会话建立时执行 C0 爆炸半径申报。
 * 策略集无函数级 diff 度量来源，G30 静态判据（函数行数）不适用：
 * 宿主不向 admit 喂代理量（禁止冒充实测量），申报 lines=0 由账本
 * 标注 unmeasured，运行期风险由 K1-K6 门禁与 kill switch 兜底。
 * 影子→灰度与满级采纳前均先查门禁可判定性：
 * K1/K2 的度量源是引擎裁决观测（dpolicy_canary_obs_t）——会话期同一
 * 请求在新旧两集上各裁一次，K1 = 与基线裁决一致的比例，K2 = 旧集
 * 耗时/新集耗时；样本不足判据下限时显式报未知（K_UNKNOWN），会话驻留
 * 影子，不滚、不推进、告警一次。C2 阶梯
 * （10%→50%→100%，每级 ≥2h）满级经门禁后先 adopt（manifest 落盘）
 * 再 promote（引擎固化），保证崩溃窗口内两侧一致。kill switch 走
 * 500ms 分片快通道独立探测（不受 30s 对账周期约束），命中即 revert
 * + 回滚，最坏熔断时延约 1s。
 *
 * 度量出口：K1/K2/回滚耗时的唯一累加器在本文件，经 svc_canary_stat()
 * 只读导出给 policy.canary；RPC 层不得另立口径重算。
 *
 * 生命周期约定：实例与进程同寿命，终态（ROLLED/ADOPTED 收尾）后
 * 治理面静默，gate 放行传统固化路径，重启开新一轮——避免宿主在
 * 引擎锁内读到悬垂实例，route 热路径保持无锁。挂载点缺席即旁路。
 */
#include "cupolas_d_internal.h"
#include "dynamic_policy_engine.h"
#include "canary.h"
#include "canary_sha256.h"
/* 治理线程经线程抽象双腿解析：无调度器实现时走 platform_process.h
 * 别名，airy_core 传播 AIRY_USE_SCHEDULER_THREAD_IMPL 时声明由
 * corekern task.h 提供（线程纳入调度器任务表记账）。两腿原型一致，
 * 调用点无需区分（notify_d/gateway_d 同范式）。 */
#include "platform.h"
#include "platform_process.h"
#ifdef AIRY_USE_SCHEDULER_THREAD_IMPL
#include "task.h"
#endif
#include "svc_logger.h"

#include <cjson/cJSON.h>
#include <string.h>

#define CAN_TICK_SLICES 60
#define CAN_SLICE_MS 500u
/* 判据样本下限：宿主策略参数（A-3，机制核只收原始样本计数）。
 * 样本不足报未知而非按小样本噪声驱动回滚/推进。 */
#define CAN_MIN_SAMPLES 200u

static canary_t *g_can;
static airy_atomic_int_t g_run;
static airy_thread_t g_thr;
static uint64_t g_rb_ms;
static int g_hold_warned;

/* K1/K2 观测累计：observe 在引擎锁内写入，治理线程 30s 对账读取。
 * 只在灰度会话期累加——会话外引擎不做双集评估，热路径零开销。 */
static struct {
    airy_mtx_t mtx;
    uint64_t pairs;
    uint64_t diverge;
    uint64_t live_ns;
    uint64_t old_ns;
    int open;
} g_obs;

static const char *const CAN_FILES[] = { "policy.json" };

/* FNV-1a：subject|action|resource 三元组采样盐（同请求恒同侧） */
static uint32_t can_hash3(const char *s, const char *a, const char *r)
{
    const char *p[3] = { s, a, r };
    uint32_t h = 2166136261u;

    for (int i = 0; i < 3; i++) {
        for (const char *q = p[i] ? p[i] : ""; *q; q++) {
            h ^= (uint8_t)*q;
            h *= 16777619u;
        }
        h ^= (uint8_t)'|';
        h *= 16777619u;
    }
    return h;
}

/* 锁内回调：只读 canary 原子态与 ks 缓存，禁调 dpolicy_* 锁 API。
 * COMMIT 非 0 一律拒绝（灰度会话禁旁路固化）；ACTIVATE 返回 1 分流
 * 建立灰度会话，灰度进行中拒绝新 activate（防 snap 覆盖回滚锚点），
 * 治理面终态后放行传统路径。 */
static int can_gate(dpolicy_canary_kind_t kind, void *ud)
{
    canary_state_t st;
    int busy;

    (void)ud;
    if (!g_can)
        return 0;
    st = canary_state(g_can);
    busy = st == CANARY_ST_SHADOW || st == CANARY_ST_CANARY;
    if (kind == DPOLICY_CANARY_COMMIT)
        return busy ? -1 : 0;
    if (kind == DPOLICY_CANARY_ACTIVATE) {
        if (busy)
            return -1;
        if (canary_ks_hit(g_can, airy_time_ms()))
            return -1;
        return st == CANARY_ST_NONE ? 1 : 0;
    }
    return 0;
}

static int can_route(const char *s, const char *a, const char *r, void *ud)
{
    (void)ud;
    if (!g_can)
        return 0;
    return canary_route(g_can, can_hash3(s, a, r));
}

/* K1/K2 观测源：引擎在灰度会话期于锁内回调，此处只做样本累加，
 * 不得回调任何引擎锁 API（否则自锁）。会话未开启即丢弃。 */
static void can_observe(const dpolicy_canary_obs_t *o, void *ud)
{
    (void)ud;
    if (!o)
        return;
    airy_mtx_lock(&g_obs.mtx);
    if (g_obs.open) {
        g_obs.pairs++;
        g_obs.diverge += o->diverge ? 1u : 0u;
        g_obs.live_ns += o->live_ns;
        g_obs.old_ns += o->old_ns;
    }
    airy_mtx_unlock(&g_obs.mtx);
}

/* 新会话复位：不同基线的样本不可混算，老样本会稀释新基线的真实
 * 一致率（K1）与耗时比（K2） */
static void can_obs_reset(void)
{
    airy_mtx_lock(&g_obs.mtx);
    g_obs.pairs = 0;
    g_obs.diverge = 0;
    g_obs.live_ns = 0;
    g_obs.old_ns = 0;
    airy_mtx_unlock(&g_obs.mtx);
}

/* ---- O-100 影子对比采样 ------------------------------------------
 * C1 影子态对真实流量并行求值旧运行集（baseline）与待激活暂存集
 * （candidate），累计一致/失配指标；canary_to_canary 以此为 C1→C2
 * 门禁的真实样本来源。输入为 "subject\0action\0resource" 打包串
 * （见 svc_canary_shadow_sample）。两个回调都在引擎锁外执行——
 * service.c 在 dpolicy_eval_match 返回后采样，不得在锁内再入引擎。 */
#define CAN_SHADOW_INPUT_MAX 512u

static int can_shadow_split(const void *in, size_t len, const char **s, const char **a,
                            const char **r)
{
    const char *p = (const char *)in;
    const char *n1;
    const char *n2;

    if (!in || len == 0)
        return -1;
    n1 = memchr(p, '\0', len);
    if (!n1)
        return -1;
    n2 = memchr(n1 + 1, '\0', (size_t)(p + len - (n1 + 1)));
    if (!n2)
        return -1;
    *s = p;
    *a = n1 + 1;
    *r = n2 + 1;
    return 0;
}

static int can_shadow_baseline(void *ud, const void *in, size_t len, int *decision)
{
    const char *s;
    const char *a;
    const char *r;
    int matched = 0;
    dpolicy_effect_t eff;

    (void)ud;
    if (!g_dpolicy || !decision || can_shadow_split(in, len, &s, &a, &r) != 0)
        return -1;
    eff = dpolicy_eval_match(g_dpolicy, s, a, r, NULL, &matched);
    /* 与执行面同口径：命中且 ALLOW 记 1，其余（含未命中）记 0 */
    *decision = (matched && eff == DPOLICY_EFFECT_ALLOW) ? 1 : 0;
    return 0;
}

static int can_shadow_candidate(void *ud, const void *in, size_t len, int *decision)
{
    const char *s;
    const char *a;
    const char *r;
    int matched = 0;
    dpolicy_effect_t eff;

    (void)ud;
    if (!g_dpolicy || !decision || can_shadow_split(in, len, &s, &a, &r) != 0)
        return -1;
    eff = dpolicy_eval_staged_match(g_dpolicy, s, a, r, &matched);
    *decision = (matched && eff == DPOLICY_EFFECT_ALLOW) ? 1 : 0;
    return 0;
}

int svc_canary_shadow_sample(const char *subject, const char *action, const char *resource)
{
    char buf[CAN_SHADOW_INPUT_MAX];
    size_t ls;
    size_t la;
    size_t lr;
    size_t total;

    if (!g_can || !subject || !action || !resource)
        return 0;
    ls = strlen(subject) + 1;
    la = strlen(action) + 1;
    lr = strlen(resource) + 1;
    total = ls + la + lr;
    /* 超长请求不进影子样本：截断会改变判决语义，宁缺样本不造伪证 */
    if (total > sizeof(buf))
        return 0;
    AIRY_MEMCPY_SAFE(buf, subject, ls, sizeof(buf));
    AIRY_MEMCPY_SAFE(buf + ls, action, la, sizeof(buf) - ls);
    AIRY_MEMCPY_SAFE(buf + ls + la, resource, lr, sizeof(buf) - ls - la);
    return canary_shadow_eval(g_can, buf, total);
}

static const dpolicy_canary_ops_t g_ops = {
    .gate = can_gate,
    .route = can_route,
    .observe = can_observe,
    .user_data = NULL
};

/* 引擎运行集指纹：export JSON 串的 SHA-256，与 manifest 同源同算法 */
static int can_fp(uint8_t hash[32])
{
    char *json = NULL;

    if (!g_dpolicy || dpolicy_engine_export_policies_json(g_dpolicy, &json) != 0)
        return -1;
    sha256_buf(json, strlen(json), hash);
    cJSON_free(json);
    return 0;
}

/* 统一回滚：先恢复引擎旧集（会话未建立时无害），再落状态机终态。
 * 回滚耗时实测打点（K4 真值源，rb_secs=0 即未发生） */
static void can_roll(void)
{
    uint64_t t0 = airy_time_ms();

    if (g_dpolicy && dpolicy_canary_active(g_dpolicy) &&
        dpolicy_canary_revert(g_dpolicy) != 0)
        SVC_LOG_WARN("canary revert failed, engine session kept");
    if (canary_rollback(g_can) != 0)
        SVC_LOG_WARN("canary rollback deferred");
    g_rb_ms = airy_time_ms() - t0;
}

/* K1-K6 唯一采集点（INV-8）：K1/K2 取引擎双集评估的累计样本（样本
 * 低于下限即报未知，不以小样本噪声驱动决策）；K3 存活由 tick 背书；
 * K4 用最近一次回滚实测耗时（0=未发生）；K5/K6 走申报位 */
static int can_gates(canary_gates_t *g)
{
    uint64_t pairs, diverge, live_ns, old_ns;

    airy_mtx_lock(&g_obs.mtx);
    pairs = g_obs.pairs;
    diverge = g_obs.diverge;
    live_ns = g_obs.live_ns;
    old_ns = g_obs.old_ns;
    airy_mtx_unlock(&g_obs.mtx);

    g->ok_pm = 0u;
    g->perf_ppm = 0u;
    if (pairs >= CAN_MIN_SAMPLES) {
        g->ok_pm = (uint32_t)((pairs - diverge) * 10000u / pairs);
        if (live_ns > 0u) {
            /* K2 = 旧集耗时/新集耗时：新集更快则封顶 10000，
             * 慢于 5% 即跌破 CANARY_PERF_FLOOR */
            uint64_t ppm = old_ns * 10000u / live_ns;
            g->perf_ppm = (uint32_t)(ppm > 10000u ? 10000u : ppm);
        }
    }
    g->crashes = 0u;
    g->rb_secs = (uint32_t)(g_rb_ms / 1000u);
    g->flags = CANARY_G_EXPLAIN | CANARY_G_BOUNDARY;
    return canary_gates(g);
}

/* 不可判定处置：不滚、不推进，告警一次（新会话恢复可观测性） */
static void can_hold(void)
{
    if (!g_hold_warned) {
        g_hold_warned = 1;
        SVC_LOG_WARN("canary metrics unknown, holding stage");
    }
}

/* C0→C1：灰度会话建立信号（引擎 active 而状态机仍在 NONE/PROPOSED）。
 * 策略集无函数级 diff 度量来源，G30 静态判据不适用：不向 admit 喂
 * 代理量，爆炸半径全零申报（账本标注 unmeasured）。提案被拒属输入
 * 非法类：报错并降级为无灰度（治理面终态静默）。只推进到影子；
 * 影子→灰度由对账按门禁可判定性放行，新会话重置回滚观测与告警位 */
static void can_seed(void)
{
    canary_blast_t b;

    g_rb_ms = 0;
    g_hold_warned = 0;
    can_obs_reset();
    b.module = "policy";
    b.files = CAN_FILES;
    b.nfiles = 1u;
    b.lines = 0; /* 无 diff 来源：unmeasured，不伪造行数 */
    b.fn_new = 0;
    b.fn_mod = 0;
    if (canary_propose(g_can, &b) != 0 || canary_to_shadow(g_can) != 0) {
        SVC_LOG_ERROR("canary proposal invalid, degrading to no canary");
        can_roll();
        return;
    }
    SVC_LOG_INFO("canary session entered shadow");
}

/* C2 判定：满级先查门禁可判定性——未知则冻结阶梯（不滚、不推进），
 * 已判失败即回滚，全绿先 adopt 后 promote（崩溃窗口一致）。
 * K3 存活由 tick 背书；K4 用回滚实测耗时；K5/K6 走申报位。 */
static void can_judge(uint64_t now)
{
    canary_gates_t g;
    uint8_t fp[32];
    int r = canary_step(g_can, now);
    int gr;

    if (r == -2)
        return;
    if (r == 0) {
        SVC_LOG_INFO("canary stage advanced to %u permille",
                     (unsigned)canary_permille(g_can));
        return;
    }
    if (r < 0) {
        can_roll();
        return;
    }
    gr = can_gates(&g);
    if (gr == CANARY_K_UNKNOWN) {
        can_hold();
        return;
    }
    if (gr != 0) {
        SVC_LOG_WARN("canary gates rejected (K%d), rolling back", -gr);
        can_roll();
        return;
    }
    if (can_fp(fp) != 0)
        return;
    if (canary_adopt(g_can, fp, now) != 0) {
        SVC_LOG_WARN("canary adopt failed, retrying");
        return;
    }
    if (dpolicy_canary_promote(g_dpolicy) != 0)
        SVC_LOG_WARN("canary promote pending, will retry");
    else
        SVC_LOG_INFO("canary adopted and promoted");
}

/* kill switch 快通道：逐片探测（ks TTL ≤1s），命中即停止一切演化写入。
 * 30s 对账周期只负责状态推进，不得成为熔断时延下界。 */
static void can_watch(void)
{
    canary_state_t st;

    if (!g_can)
        return;
    if (!canary_ks_hit(g_can, airy_time_ms()))
        return;
    st = canary_state(g_can);
    if (st == CANARY_ST_ROLLED &&
        !(g_dpolicy && dpolicy_canary_active(g_dpolicy)))
        return;
    SVC_LOG_WARN("canary kill switch hit, rolling back");
    can_roll();
}

static void can_reckon(void)
{
    canary_state_t st;
    canary_gates_t g;
    uint64_t now = airy_time_ms();
    int gr;

    if (!g_can || !g_dpolicy)
        return;
    st = canary_state(g_can);
    if (dpolicy_canary_active(g_dpolicy)) {
        if (st == CANARY_ST_NONE || st == CANARY_ST_PROPOSED)
            can_seed();
        else if (st == CANARY_ST_CANARY)
            can_judge(now);
        else if (st == CANARY_ST_SHADOW) {
            /* 影子→灰度门：不可判定驻留影子；已判失败不进灰度 */
            gr = can_gates(&g);
            if (gr == CANARY_K_UNKNOWN)
                can_hold();
            else if (gr != 0)
                can_roll();
            else if (canary_to_canary(g_can, now) == 0)
                SVC_LOG_INFO("canary session entered C2, 10%% canary");
        }
        else if (st == CANARY_ST_ADOPTED &&
                 dpolicy_canary_promote(g_dpolicy) != 0)
            SVC_LOG_WARN("canary promote pending, will retry");
    } else {
        if (st == CANARY_ST_SHADOW || st == CANARY_ST_CANARY) {
            SVC_LOG_WARN("canary engine session gone, rolling back");
            can_roll();
        } else if (st == CANARY_ST_ADOPTED) {
            uint8_t fp[32];

            if (can_fp(fp) == 0 && canary_verify(g_can, fp) == -2)
                SVC_LOG_WARN("canary manifest replay pending (base drift)");
        }
    }
}

static void *can_tick(void *arg)
{
    (void)arg;
    while (airy_atomic_load(&g_run)) {
        can_watch();
        can_reckon();
        for (int i = 0; i < CAN_TICK_SLICES && airy_atomic_load(&g_run); i++) {
            airy_sleep_ms(CAN_SLICE_MS);
            can_watch();
        }
    }
    return NULL;
}

int svc_canary_on(void)
{
    uint8_t fp[32];

    if (!g_dpolicy || g_can)
        return -1;
    canary_ks_env("AIRY_CUPOLAS_CANARY_KILL");
    if (canary_new(&g_can, airy_runtime_dir(), "policy") != 0)
        return -1;
    /* O-100：C1 影子期真实流量对比接线（旧运行集 vs 待激活暂存集） */
    canary_shadow_policy(g_can, can_shadow_baseline, can_shadow_candidate, NULL);
    cupolas_service_set_shadow_sampler(svc_canary_shadow_sample);
    /* 启动对账：上次采纳的 manifest 与当前基线比对，漂移即标记待重放 */
    if (can_fp(fp) == 0 && canary_verify(g_can, fp) == -2)
        SVC_LOG_WARN("canary manifest replay pending (base drift)");
    /* 观测锁先于挂载初始化：挂载后引擎可能在任意线程回调 observe */
    if (airy_mtx_init(&g_obs.mtx) != 0)
        goto fail;
    can_obs_reset();
    g_obs.open = 1;
    if (dpolicy_set_canary_ops(g_dpolicy, &g_ops) != 0) {
        g_obs.open = 0;
        airy_mtx_destroy(&g_obs.mtx);
        goto fail;
    }
    airy_atomic_store(&g_run, 1);
    if (airy_thread_create(&g_thr, can_tick, NULL) != 0) {
        airy_atomic_store(&g_run, 0);
        g_obs.open = 0;
        dpolicy_set_canary_ops(g_dpolicy, NULL);
        airy_mtx_destroy(&g_obs.mtx);
        goto fail;
    }
    SVC_LOG_INFO("canary governor online (policy)");
    return 0;
fail:
    canary_free(g_can);
    g_can = NULL;
    return -1;
}

void svc_canary_off(void)
{
    if (!g_can)
        return;
    /* 时序强制：先 revert（ops 挂载时 set NULL 会被会话检查拒绝，
     * 且 NULL 后 revert 返回 -2 将永久悬挂 shadow），再停线程，最后
     * 摘挂载点并释放——join 后 gate/route 不再被调，free 无竞态 */
    if (g_dpolicy && dpolicy_canary_active(g_dpolicy))
        dpolicy_canary_revert(g_dpolicy);
    airy_atomic_store(&g_run, 0);
    airy_thread_join(g_thr, NULL);
    if (g_dpolicy)
        dpolicy_set_canary_ops(g_dpolicy, NULL);
    /* 摘挂载点后引擎不再回调 observe，此处销毁无竞态 */
    g_obs.open = 0;
    airy_mtx_destroy(&g_obs.mtx);
    canary_free(g_can);
    g_can = NULL;
    SVC_LOG_INFO("canary governor offline");
}

/* 只读快照：K1/K2 累加器归治理面私有，RPC 层不得重算，否则出现
 * 两套口径。gate 取 can_gates 的判定（green / unknown / K1-K6），与
 * 推进/回滚决策同源。 */
static const char *can_state_str(canary_state_t st)
{
    switch (st) {
    case CANARY_ST_PROPOSED:
        return "proposed";
    case CANARY_ST_SHADOW:
        return "shadow";
    case CANARY_ST_CANARY:
        return "canary";
    case CANARY_ST_ADOPTED:
        return "adopted";
    case CANARY_ST_ROLLED:
        return "rolled";
    case CANARY_ST_NONE:
    default:
        return "none";
    }
}

static const char *can_gate_str(int gr)
{
    static const char *const kn[] = { "K1", "K2", "K3", "K4", "K5", "K6" };
    int idx = -gr - 2;

    if (gr == 0)
        return "green";
    if (gr == CANARY_K_UNKNOWN)
        return "unknown";
    return (idx >= 0 && idx < 6) ? kn[idx] : "invalid";
}

int svc_canary_stat(svc_canary_snap_t *out)
{
    canary_gates_t g;

    if (!out)
        return -1;
    *out = (svc_canary_snap_t){ 0 };
    if (!g_can)
        return -1;
    out->state = can_state_str(canary_state(g_can));
    out->permille = canary_permille(g_can);
    out->ks_hit = canary_ks_hit(g_can, airy_time_ms());
    out->gate = can_gate_str(can_gates(&g));
    out->ok_pm = g.ok_pm;
    out->perf_ppm = g.perf_ppm;
    out->rb_secs = g.rb_secs;
    airy_mtx_lock(&g_obs.mtx);
    out->samples = g_obs.pairs;
    out->diverge = g_obs.diverge;
    airy_mtx_unlock(&g_obs.mtx);
    canary_counts(g_can, &out->routed_total, &out->routed_picked);
    return 0;
}
