// SPDX-FileCopyrightText: 2025-2026 SPHARX Ltd.
// SPDX-License-Identifier: AGPL-3.0-or-later OR Apache-2.0

/**
 * @file gccp_internal.h
 * @brief GCCP 策略域内共享内部头（products/cognition，M5-4 迁出）。
 *
 * 声明 gccp.c（协议编排核心域）、gccp_llm_json.c（LLM 调用 + JSON 解析
 * 域）、gccp_heuristic.c（启发式降级域）之间跨文件共享的函数。仅 GCCP
 * 策略域内使用，不对外暴露；公共契约见 gccp_strategy.h / gccp.h。
 */

#ifndef AIRY_RT_GCCP_INTERNAL_H
#define AIRY_RT_GCCP_INTERNAL_H

#include "gccp_strategy.h"

#ifdef AIRY_HAS_CJSON
#include <cjson/cJSON.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* LLM 调用域（gccp_llm_json.c）：经补全闭包调用 LLM 并返回响应文本
 * （OWNER，调用方 AIRY_FREE）；闭包缺失或调用失败返回 NULL。响应的
 * 释放在本域内经 ops 注入表完成，调用方无需关心。 */
char *gccp_llm_call(airy_gccp_complete_fn complete, void *complete_ctx, const char *model,
                    const char *system_prompt, const char *user_input);

#ifdef AIRY_HAS_CJSON
/* 提取 cJSON 对象字符串字段（复制，BORROW→OWNER） */
char *gccp_json_field(cJSON *obj, const char *key);
/* 将 LLM 目标 JSON 应用到 goal 结构（字符串字段 OWNER 语义，可覆盖） */
void gccp_apply_json(airy_gccp_goal_t *goal, cJSON *obj);
/* 定位 LLM 输出中的 JSON 子串（剥离 ```json 围栏，OWNER，调用方 AIRY_FREE） */
char *gccp_find_json(const char *text);
#endif /* AIRY_HAS_CJSON */

/* 启发式降级域（gccp_heuristic.c）：无 LLM / 解析失败时的确定性降级路径 */
airy_gccp_goal_t *gccp_prefill(const char *input, size_t input_len);
airy_gccp_probe_t *gccp_heur_probe(const char *input, size_t input_len);
int gccp_is_simple(const char *input, size_t input_len);
airy_gccp_goal_t *gccp_heur_goal(const char *input, size_t input_len);

/* 动作分级（C-20）：probe 默认值反转的判据来源。分级只看指令文本中
 * 出现的动作词，按 priv > install > write > read > unknown 取最高档；
 * 只读强制不交互，写/装/提权强制确认，未知不覆盖模型判定。 */
typedef enum {
    GCCP_ACT_UNKNOWN = 0,
    GCCP_ACT_READ = 1,
    GCCP_ACT_WRITE = 2,
    GCCP_ACT_INSTALL = 3,
    GCCP_ACT_PRIV = 4
} gccp_act_t;

gccp_act_t gccp_act_class(const char *input, size_t input_len);

/* 非交互流水线回退：AIRY_GCCP_ASSUME_NO_INTERACTION 严格等于 "1" 时，
 * probe 一律强制 need_interaction=0 / question_count=0（绝不发问）。 */
int gccp_silent(void);

/* OCP 求解域（gccp_ocp.c，O-103）：目标澄清契约（gccp.h 的 Q1→Φ 终端
 * 约束 / Q2→x0 / Q3→U 约束 / Q5→终端校验）的最小真实最优控制求解路径。
 * 双积分器模型 ẋ1=x2、ẋ2=u、代价 ∫u²dt；PMP 极值控制 u*=clamp(−λ2/2)；
 * 增广状态-协状态系统经 RK4 数值积分；TPBVP 打靶法（解析暖启动 + 有限
 * 差分牛顿 + 阻尼线搜索）迭代 λ(0) 至终端约束满足。 */
typedef struct airy_gccp_ocp_problem_s {
    double x1_0;      /* 初始状态（位移） */
    double x2_0;      /* 初始状态（速度） */
    double x1_f;      /* 终端目标状态（位移） */
    double x2_f;      /* 终端目标状态（速度） */
    double t_horizon; /* 时间视界 T（>0） */
    double u_min;     /* 控制下界 */
    double u_max;     /* 控制上界（> u_min） */
    size_t steps;     /* RK4 步数（>0） */
    double tol;       /* 终端约束容差（≤0 取默认 1e-4） */
} airy_gccp_ocp_problem_t;

typedef struct airy_gccp_ocp_solution_s {
    double c1;              /* 打靶解 λ1(0) */
    double c2;              /* 打靶解 λ2(0) */
    double cost;            /* J = ∫u²dt（RK4 阶段求积） */
    int converged;          /* 打靶迭代收敛（残差∞范数 ≤ tol） */
    int feasible;           /* 终端约束检查通过（solve 填充） */
    size_t iterations;      /* 打靶迭代轮数 */
    double terminal_err_x1; /* 终端位移误差 x1(T)−x1f（带符号） */
    double terminal_err_x2; /* 终端速度误差 x2(T)−x2f（带符号） */
    double u_final;         /* 末段极值控制 u(T) */
} airy_gccp_ocp_solution_t;

/* PMP 极值控制：u* = clamp(−λ2/2, u_min, u_max)，返回哈密顿函数值
 * H(u*) = u*² + λ1·x2 + λ2·u*；u_out 带出极值控制（可 NULL）。 */
double airy_gccp_ocp_pmp(double x2, double lambda1, double lambda2, double u_min, double u_max,
                         double *u_out);

/* TPBVP 打靶法：λ(0) 解析暖启动 + 有限差分牛顿（阻尼线搜索），RK4 正向
 * 积分增广系统；收敛（残差∞范数 ≤ tol）返回 1，否则 0；解数据写入 sol。 */
int airy_gccp_ocp_tpbvp(const airy_gccp_ocp_problem_t *problem, airy_gccp_ocp_solution_t *sol);

/* OCP 求解总入口：参数校验 → 打靶 → 终端约束检查；非法输入 AIRY_EINVAL。 */
airy_err_t airy_gccp_ocp_solve(const airy_gccp_ocp_problem_t *problem,
                               airy_gccp_ocp_solution_t *sol);

/* probe 降级结果精修（gccp.c 降级路径调用）：AIRY_GCCP_OCP=1 时求解
 * 名义目标可达性，feasible 提升降级 prefill 置信度、不可达降低；
 * 配置关闭时零行为变化，启发式快速通道原样保留。 */
void gccp_ocp_refine(airy_gccp_probe_t *probe, const char *input, size_t input_len);

#ifdef __cplusplus
}
#endif

#endif /* AIRY_RT_GCCP_INTERNAL_H */
