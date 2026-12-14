// ============================================================================
// gen_seg_drive.h — gen 编译段文件级耗时进度驱动 (#2539)
// ============================================================================
// 风主令: 耗时记录的每个文件处理时间是进度参考标准 — 安装时每处理完
// 一个文件必须根据耗时参考更新进度。
//
// 背景(根因): 旧编译段进度 = 子进程 GENPROG 计数线性 frac(狂奔失真:
// 小文件先编完计数高占, 末尾大 shader 单条编译数十秒无输出 → 进度条
// 纹丝不动) + timeAdvance 段预算来自随包 timing(打包机缓存型全 HIT,
// 秒级失真 → 超预算贴段末停住)。逐文件耗时参考驱动彻底替代。
//
// 数据分层:
//  - 预算模式: 冷编译型实测段总时长(stageMs)可信 → f = done/budget,
//    budget = max(stageMs, 观测外推 done·m/n) — 每条完成按其耗时占比
//    精确推进(耗时参考标准的直接体现)。
//  - 估计模式: 无可信数据(首装/缓存型 timing) → f = done/(done+remain),
//    remain = (m-n-活跃)×avg, avg = max(实测命中均值, 本会话观测均值)
//    — 观测驱动天然免疫 HIT/MISS 形态失配。
//
// 事件源(runFccExeLogged 解析 gen 子进程日志行后喂入):
//  GENPROG 段转移 → onStage(编译段边界+可信预算); 同段 → calibrate
//    (计数仅作校准, 计数 frac 不驱动进度)
//  GENFILE START → onStart(当前条计时起点 + timing 单条实测预估)
//  GENFILE 完成  → onDone(参考耗时=timing 实测优先, 否则本条实际 ms)
//                  → fracAt 单调推进, 调用方立即上报进度
//  周期 tick(无新增日志) → fracAt(now) 编译中活性推进
//
// 不虚构(#2494风主令): 无任何参考数据时编译中不推进(仅 detail 活性);
// 完成事件建立观测后, 后续编译中按观测/实测预估推进(超预估贴住不超前)。
// 时间单位: 秒(事件时刻) / 毫秒(耗时)。
// ============================================================================
#pragma once

#include <algorithm>
#include <cmath>
#include <cstring>

namespace selfinst {

// 编译段 frac 边界 — 与 main_dx11.cpp genCompileNotify 段区间同步维护
// (#3435) jit_flush = gen 段末驱动 JIT 串行收取(UHD630 实测 785s, 占 gen
// 墙钟 86%) — 纳入文件级耗时驱动段; 粒子段 span 缩窄(实测仅~3s)腾位,
// 段末 0.45 < jit_flush 转移行 0.46(genProgress 单调严格递增要求)。
inline bool genCompileSegRange(const char* stage, double& base, double& span) {
    if (!stage) return false;
    if (strcmp(stage, "hlsl") == 0) { base = 0.06; span = 0.36; return true; }
    if (strcmp(stage, "particle_hlsl") == 0) { base = 0.42; span = 0.03; return true; }
    if (strcmp(stage, "jit_flush") == 0) { base = 0.46; span = 0.07; return true; }
    return false;
}

struct GenSegDrive {
    bool live = false;           // 当前处于编译段(hlsl/particle_hlsl)
    double base = 0, span = 0;   // 段 frac 边界(映射安装总进度)
    int m = 0;                   // 段内文件总数(GENPROG)
    int n = 0;                   // 已完成文件数
    double doneMs = 0;           // 已完成文件参考耗时累计
    double knownMs = 0;          // timing 实测命中部分累计
    int knownN = 0;
    double curT0 = -1;           // 当前条开始时刻(秒; <0=无活跃条)
    double curRefMs = 0;         // 当前条 timing 单条实测预估(0=无)
    double obsMaxMs = 0;         // 本会话已见最大单条耗时(含实测 ref)
    double budgetMs = 0;         // 预算模式段总时长(实测, 恒定基准)
    bool budgetMode = false;     // 冷编译型实测预算可信
    mutable double lastF = -1.0;  // (#风主令·进度条纹丝不动) 段内 frac 单调
                                   // 锁存: 时间推进的 frac 数学上必须单调不减,
                                   // 否则被 setProg 全局单调保护吞掉=冻结

    // 段转移(进入编译段: base/span 来自 genCompileSegRange; stageMs 仅在
    // 冷编译型实测(shMiss 门槛)时非 0 — 缓存型 HIT 秒级值会贴段末停住)。
    // n0 弃用(转移首行计数与其 GENFILE 完成行重复, onDone 自增为准)。
    void onStage(bool compileSeg, double base_, double span_, int m0,
                 double stageMs) {
        live = compileSeg;
        curT0 = -1;
        curRefMs = 0;
        if (!compileSeg) return;
        base = base_;
        span = span_;
        m = m0 > 0 ? m0 : 0;
        n = 0;
        doneMs = 0;
        knownMs = 0;
        knownN = 0;
        obsMaxMs = 0;
        budgetMs = stageMs > 0 ? stageMs : 0;
        budgetMode = stageMs > 0;
        lastF = -1.0;   // 新段重置单调锁存
    }

    // 同段 GENPROG 计数校准 — n 的唯一更新通道: GENPROG 行与其 GENFILE
    // 完成行成对到达(gen 侧 genCompileNotify 先 genProgress 后 GENFILE),
    // 若 onDone 亦自增则每条 +2; GENFILE 丢行(窗口截断)时 done 同步丢,
    // n 与 done 恒一致。只增(计数单调)。
    void calibrate(int n0, int m0) {
        if (!live) return;
        if (m0 > 0) m = m0;
        if (n0 > n) n = n0;
    }

    // GENFILE START: 编译开始(计时起点 + 单条实测预估)
    void onStart(double now, double refMs) {
        if (!live) return;
        curT0 = now;
        curRefMs = refMs > 0 ? refMs : 0;
    }

    // GENFILE 完成: 参考耗时 ref(timing 实测)优先, act(本条实际 ms)兜底。
    // 不动 n(calibrate 独占 — 成对行防重复计数, 见其注释)。
    void onDone(double refMs, double actMs) {
        if (!live) return;
        double r = (refMs > 0 ? refMs : (actMs > 0 ? actMs : 0));
        doneMs += r;
        if (refMs > 0) { knownMs += refMs; ++knownN; }
        if (r > obsMaxMs) obsMaxMs = r;
        curT0 = -1;
        curRefMs = 0;
    }

    double avgKnown() const { return knownN > 0 ? knownMs / knownN : 0.0; }
    double avgObs() const { return n > 0 ? doneMs / n : 0.0; }
    double avgRef() const { return std::max(avgKnown(), avgObs()); }

    // 段内耗时比例 0..1; 非编译段/未初始化返回 -1
    // (#风主令·纹丝不动修复) 三条数学不变式:
    //   ① 时间单调: 返回值 ≥ lastF(锁存) — 单条爬升/完成跳变/估计→预算切换
    //     一律不回退, 否则被安装器 setProg 全局单调保护吞掉=进度冻结。
    //   ② 单条编译中持续爬升: s(el)=1-exp(-el/pr) 对数渐近(pr=单条预估,
    //     ref 实测优先, 否则 max(obsMax, avg·1.25, 15s 下限)) — el 超预估
    //     后仍缓慢前进(3pr→95%), 永不贴死; 旧实现 min(el,ref) 贴顶=冻结、
    //     无观测 f≡1/m 恒定=冻结。
    //   ③ remain 均值静态化: avg=max(avgRef,obsMax) 不含当前条 el —
    //     旧 avg=max(...,cur) 使 el 主导时 f 对 el 导数<0(数学回退)被
    //     单调保护吞掉=冻结。
    // 零观测兜底: f=(n+s)/m(计数+条内渐近) — 无任何参考时进度条仍随
    // 已耗时缓慢前进(15s 下限预估, 首条大 shader 冷编不再纹丝不动)。
    double fracAt(double now) const {
        if (!live || m <= 0) return -1.0;
        const bool active = (curT0 >= 0 && n < m);
        double s = 0.0;           // 当前条内完成比例(渐近, <1)
        double prMs = 0.0;        // 当前条预估耗时
        if (active) {
            double el = (now - curT0) * 1000.0;
            if (el < 0) el = 0;
            prMs = curRefMs;
            if (!(prMs > 0))
                prMs = std::max(std::max(obsMaxMs, avgRef() * 1.25),
                                15000.0);
            s = 1.0 - std::exp(-el / prMs);
        }
        const double cur = s * prMs;              // 渐近贡献(<pr)
        const double done = doneMs + cur;
        const int remainN = m - n - (active ? 1 : 0);
        double f;
        // 预算模式(冷编译型实测, 接线层 missForm 已把关): f=done/budget
        // 精确单调; 观测超预算(打包机→慢机分发漂移)贴段末 1.0 等段转移
        // (detail 计数/文件活性仍刷新, 且该机本轮 timing 落盘后下次安装
        // 即为本机实测自愈)。不做均值外推 — 分布不均时外推预算虚高数十
        // 倍, f 被冻结在低位比贴段末更糟。
        const double avgStatic = std::max(avgRef(), obsMaxMs);
        if (budgetMode && budgetMs > 0) {
            f = done / budgetMs;
        } else if (avgStatic > 0.0) {
            if (remainN <= 0) {
                f = 1.0;
            } else {
                f = done / (done + (double)remainN * avgStatic);
            }
        } else {
            // 零观测: 计数 + 条内渐近(不虚构总量, 仅时间维爬升)
            f = ((double)n + s) / (double)m;
        }
        if (f < 0.0) f = 0.0;
        if (f > 1.0) f = 1.0;
        if (f < lastF) f = lastF;   // ① 单调锁存
        lastF = f;
        return f;
    }

    // 映射安装总进度 frac; 非编译段返回 -1
    double absFracAt(double now) const {
        double f = fracAt(now);
        return f < 0.0 ? -1.0 : base + span * f;
    }
};

}  // namespace selfinst
