// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file gccp_ocp.c
 * @brief GCCP 策略 OCP 求解域（products/cognition，O-103）。
 *
 * GCCP 契约（gccp.h）将目标澄清建模为最优控制问题：Q1 终态 → Φ 终端
 * 约束、Q2 起点 → x0、Q3 瓶颈 → U 控制约束、Q5 验收 → 终端校验。本域
 * 给出该模型的最小真实求解路径（区别于 gccp_heuristic.c 启发式快速
 * 通道），四个要素齐备：
 *
 *   - 状态/控制变量：双积分器 ẋ1 = x2、ẋ2 = u，控制约束
 *     u ∈ [u_min, u_max]，代价 J = ∫₀ᵀ u² dt（能量最小）；
 *   - 哈密顿函数：H = u² + λ1·x2 + λ2·u；
 *   - PMP：∂H/∂u = 2u + λ2 = 0 ⇒ 极值控制 u*(t) = clamp(−λ2/2)；
 *     协状态方程 λ̇1 = −∂H/∂x1 = 0、λ̇2 = −∂H/∂x2 = −λ1，增广系统
 *     (x, λ) 经 RK4 数值积分；
 *   - TPBVP + 终端约束检查：打靶法迭代协状态初值 λ(0) = (c1, c2)，
 *     无约束解析解暖启动 + 有限差分雅可比牛顿迭代（阻尼线搜索），
 *     |x1(T) − x1f| ≤ tol 且 |x2(T) − x2f| ≤ tol 判定可行。
 *
 * 生产接入（gccp.c probe 降级路径）：AIRY_GCCP_OCP=1 时以名义目标
 * （指令确定性派生集合点 + 控制预算）运行本求解器，按可行性修正降级
 * prefill 的置信度（confirm 阈值 0.6 消费该置信度）；配置关闭时零行为
 * 变化，启发式路径保留为快速通道。
 */

#include "gccp.h"
#include "gccp_internal.h"
#include "logging.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

/* 控制限幅投影 */
static double ocp_clamp(double v, double lo, double hi)
{
    if (v < lo)
        return lo;
    if (v > hi)
        return hi;
    return v;
}

double airy_gccp_ocp_pmp(double x2, double lambda1, double lambda2, double u_min, double u_max,
                         double *u_out)
{
    /* 驻点条件 ∂H/∂u = 2u + λ2 = 0，限幅投影到可行集 U */
    double u = ocp_clamp(-lambda2 / 2.0, u_min, u_max);
    if (u_out)
        *u_out = u;
    return u * u + lambda1 * x2 + lambda2 * u; /* H(u*) */
}

/* 增广系统右端 y = (x1, x2, λ1, λ2)，同时带出本点极值控制 */
static void ocp_rhs(const airy_gccp_ocp_problem_t *p, const double y[4], double dy[4],
                    double *u_out)
{
    double u = ocp_clamp(-y[3] / 2.0, p->u_min, p->u_max);
    dy[0] = y[1]; /* ẋ1 = x2 */
    dy[1] = u;    /* ẋ2 = u*(λ2) */
    dy[2] = 0.0;  /* λ̇1 = −∂H/∂x1 = 0 */
    dy[3] = -y[2];/* λ̇2 = −∂H/∂x2 = −λ1 */
    if (u_out)
        *u_out = u;
}

/* 打靶正向积分：λ(0) = (c1, c2)，RK4 数值积分增广状态-协状态系统至 T，
 * 同步以 RK4 阶段权重求积 J = ∫u²dt；带出终端增广状态与代价。 */
static void ocp_shoot(const airy_gccp_ocp_problem_t *p, double c1, double c2, double y_end[4],
                      double *cost_out)
{
    double h = p->t_horizon / (double)p->steps;
    double y[4] = {p->x1_0, p->x2_0, c1, c2};
    double cost = 0.0;
    for (size_t s = 0; s < p->steps; s++) {
        double k1[4], k2[4], k3[4], k4[4], tmp[4], u1, u2, u3, u4;
        ocp_rhs(p, y, k1, &u1);
        for (int i = 0; i < 4; i++)
            tmp[i] = y[i] + h * k1[i] / 2.0;
        ocp_rhs(p, tmp, k2, &u2);
        for (int i = 0; i < 4; i++)
            tmp[i] = y[i] + h * k2[i] / 2.0;
        ocp_rhs(p, tmp, k3, &u3);
        for (int i = 0; i < 4; i++)
            tmp[i] = y[i] + h * k3[i];
        ocp_rhs(p, tmp, k4, &u4);
        for (int i = 0; i < 4; i++)
            y[i] += h * (k1[i] + 2.0 * k2[i] + 2.0 * k3[i] + k4[i]) / 6.0;
        cost += h * (u1 * u1 + 2.0 * u2 * u2 + 2.0 * u3 * u3 + u4 * u4) / 6.0;
    }
    for (int i = 0; i < 4; i++)
        y_end[i] = y[i];
    if (cost_out)
        *cost_out = cost;
}

/* 打靶残差 r(c) = (x1(T) − x1f, x2(T) − x2f) */
static void ocp_residual(const airy_gccp_ocp_problem_t *p, double c1, double c2, double r[2],
                         double *cost_out, double y_end[4])
{
    double y[4], cost = 0.0;
    ocp_shoot(p, c1, c2, y, &cost);
    r[0] = y[0] - p->x1_f;
    r[1] = y[1] - p->x2_f;
    if (cost_out)
        *cost_out = cost;
    if (y_end) {
        for (int i = 0; i < 4; i++)
            y_end[i] = y[i];
    }
}

/* 残差∞范数 */
static double ocp_norm_inf(const double r[2])
{
    double a = fabs(r[0]), b = fabs(r[1]);
    return a > b ? a : b;
}

int airy_gccp_ocp_tpbvp(const airy_gccp_ocp_problem_t *p, airy_gccp_ocp_solution_t *sol)
{
    if (!p || !sol || !(p->t_horizon > 0.0) || p->steps == 0 || !(p->u_max > p->u_min))
        return 0;

    /* 无约束解析解暖启动：u(t) = (c1·t − c2)/2 代入双积分器终端映射
     *   x1(T) − x1_0 − x2_0·T = c1·T³/12 − c2·T²/4
     *   x2(T) − x2_0          = c1·T²/4 − c2·T/2
     * 解 2×2 线性方程组（det = T⁴/48 ≠ 0）得初值猜 (c1, c2)。 */
    double T = p->t_horizon;
    double dp = p->x1_f - p->x1_0 - p->x2_0 * T;
    double dv = p->x2_f - p->x2_0;
    double c1 = (-24.0 * dp + 12.0 * T * dv) / (T * T * T);
    double c2 = (4.0 * T * dv - 12.0 * dp) / (T * T);

    double tol = p->tol > 0.0 ? p->tol : 1e-4;
    const size_t max_iter = 40;

    double r[2], cost = 0.0, y_end[4];
    ocp_residual(p, c1, c2, r, &cost, y_end);

    int converged = 0;
    size_t iters = 0;
    for (; iters < max_iter; iters++) {
        if (ocp_norm_inf(r) <= tol) {
            converged = 1;
            break;
        }
        /* 有限差分雅可比（扰动随初值幅度缩放） */
        double e1 = 1e-5 * (fabs(c1) > 1.0 ? fabs(c1) : 1.0);
        double e2 = 1e-5 * (fabs(c2) > 1.0 ? fabs(c2) : 1.0);
        double r1[2], r2[2];
        ocp_residual(p, c1 + e1, c2, r1, NULL, NULL);
        ocp_residual(p, c1, c2 + e2, r2, NULL, NULL);
        double j11 = (r1[0] - r[0]) / e1, j12 = (r2[0] - r[0]) / e2;
        double j21 = (r1[1] - r[1]) / e1, j22 = (r2[1] - r[1]) / e2;
        double det = j11 * j22 - j12 * j21;
        if (fabs(det) < 1e-12)
            break; /* 雅可比奇异（限幅饱和区），终止迭代 */
        double d1 = (r[0] * j22 - r[1] * j12) / det; /* Δc = J⁻¹·r */
        double d2 = (j11 * r[1] - j21 * r[0]) / det;
        /* 阻尼线搜索：残差不降则步长减半，4 次仍不降终止 */
        double step = 1.0;
        int accepted = 0;
        for (int ls = 0; ls < 4; ls++) {
            double nc1 = c1 - step * d1, nc2 = c2 - step * d2;
            double nr[2], ncost = 0.0, ny[4];
            ocp_residual(p, nc1, nc2, nr, &ncost, ny);
            if (ocp_norm_inf(nr) < ocp_norm_inf(r)) {
                c1 = nc1;
                c2 = nc2;
                for (int i = 0; i < 2; i++)
                    r[i] = nr[i];
                for (int i = 0; i < 4; i++)
                    y_end[i] = ny[i];
                cost = ncost;
                accepted = 1;
                break;
            }
            step *= 0.5;
        }
        if (!accepted)
            break;
    }
    /* 线搜索末轮可能已达标：最终终端约束检查 */
    if (!converged && ocp_norm_inf(r) <= tol)
        converged = 1;

    sol->c1 = c1;
    sol->c2 = c2;
    sol->cost = cost;
    sol->converged = converged;
    sol->iterations = iters;
    sol->terminal_err_x1 = y_end[0] - p->x1_f;
    sol->terminal_err_x2 = y_end[1] - p->x2_f;
    sol->u_final = ocp_clamp(-y_end[3] / 2.0, p->u_min, p->u_max);
    return converged;
}

airy_err_t airy_gccp_ocp_solve(const airy_gccp_ocp_problem_t *p, airy_gccp_ocp_solution_t *sol)
{
    if (!p || !sol)
        return AIRY_EINVAL;
    if (!(p->t_horizon > 0.0) || p->steps == 0 || !(p->u_max > p->u_min))
        return AIRY_EINVAL;

    __builtin_memset(sol, 0, sizeof(*sol));
    airy_gccp_ocp_tpbvp(p, sol);

    /* 终端约束检查（独立裁决）：位移/速度终端误差均落在容差内才可行 */
    double tol = p->tol > 0.0 ? p->tol : 1e-4;
    sol->feasible = sol->converged && fabs(sol->terminal_err_x1) <= tol &&
                    fabs(sol->terminal_err_x2) <= tol;
    return AIRY_EOK;
}

void gccp_ocp_refine(airy_gccp_probe_t *probe, const char *input, size_t input_len)
{
    if (!probe || !probe->prefill)
        return;
    /* 配置门控：AIRY_GCCP_OCP 严格等于 "1" 时才启用名义目标可达性求解 */
    const char *env = getenv("AIRY_GCCP_OCP");
    if (!env || env[0] != '1' || env[1] != '\0')
        return;

    /* 指令 → 名义 OCP 问题（FNV-1a 确定性派生）：probe 阶段目标尚未
     * 澄清（Q1/Q2/Q5 正是 GCCP 要问的内容），此处评估的是"名义目标在
     * 控制预算下的可达性"这一目标良构性信号——同一指令派生恒定，
     * 集合点越远/预算越紧越难打靶收敛。 */
    unsigned long long h = 1469598103934665603ULL;
    for (size_t i = 0; i < input_len; i++) {
        h ^= (unsigned char)input[i];
        h *= 1099511628211ULL;
    }
    airy_gccp_ocp_problem_t p;
    __builtin_memset(&p, 0, sizeof(p));
    p.x1_0 = 0.0;
    p.x2_0 = 0.0;
    p.x1_f = 1.0 + (double)(h % 1000ULL) / 1000.0;          /* 标称位移 ∈ [1,2) */
    p.x2_f = 0.0;
    p.t_horizon = 4.0;
    p.u_min = -(0.4 + (double)((h >> 10) % 10ULL) / 10.0);  /* 控制预算 ∈ [0.4,1.3] */
    p.u_max = -p.u_min;
    p.steps = 64;
    p.tol = 1e-4;

    airy_gccp_ocp_solution_t sol;
    airy_err_t err = airy_gccp_ocp_solve(&p, &sol);
    if (err != AIRY_EOK) {
        AIRY_LOG_WARN("GCCP: OCP solve rejected (err=%d)", (int)err);
        return;
    }
    if (sol.feasible) {
        /* 可行：名义目标良构（预算内可达标）→ 提升降级置信度（封顶 1.0） */
        float c = probe->prefill->confidence + 0.15f;
        probe->prefill->confidence = c > 1.0f ? 1.0f : c;
        AIRY_LOG_INFO("GCCP: OCP feasible (J=%.6f, iters=%zu, ex1=%.2e, ex2=%.2e), confidence -> %.2f",
                      sol.cost, sol.iterations, sol.terminal_err_x1, sol.terminal_err_x2,
                      probe->prefill->confidence);
    } else {
        /* 不可达/未收敛：目标存在瓶颈信号 → 降低置信度（保底 0.0），
         * 保持 probe->need_interaction 不变（交互裁决仍归 probe_guard） */
        float c = probe->prefill->confidence - 0.10f;
        probe->prefill->confidence = c < 0.0f ? 0.0f : c;
        AIRY_LOG_WARN("GCCP: OCP infeasible (converged=%d, iters=%zu, ex1=%.2e, ex2=%.2e), confidence -> %.2f",
                      sol.converged, sol.iterations, sol.terminal_err_x1, sol.terminal_err_x2,
                      probe->prefill->confidence);
    }
}
