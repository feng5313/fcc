// =====================================================================================
// gen_seg_drive_tests.cpp — (#2539) 编译段文件级耗时进度驱动单元测试
// =====================================================================================
// 独立 main，不引 gtest，不接入 CMake 主目标（与 tests/updater 同款方式）。
// 纯头文件逻辑（src/gen_seg_drive.h 无平台依赖），直接包含验证。
//
// 覆盖（对应修复的根因链）：
//   1. 冷装无任何 timing（估计模式）：
//      - 首条完成前编译中不虚构（frac=0）
//      - 每条完成事件单调推进；n=m 时 f=1
//      - 编译中已耗时计入（活性），不超数学上界 done/(done+remain)
//   2. 冷编译型实测（预算模式）：
//      - f=done/budget 按耗时占比（非计数线性）：单条大文件占段大头时
//        f 早期即大幅推进（耗时参考标准的直接验证）
//      - 超预算贴段末（≤1 不超前）；观测外推抬升预算（机器变慢场景）
//   3. 缓存型 timing（HIT 秒级失真）：估计模式免疫 — 观测驱动 f 正常推进
//   4. 单条实测预估：编译中 elapsed<curRef 线性、>curRef 贴住不超前
//   5. 计数通道：GENPROG calibrate 独占 n（成对行不重复计数）、只增
//   6. 段边界映射：absFracAt = base+span*f；非编译段 -1
//   7. 单调性：任意事件序列 fracAt 不回退（多次采样验证）
//
// 编译运行：见 tests/selfinst/README.md
// =====================================================================================
#include <cstdio>
#include <cstring>

#include "../../src/gen_seg_drive.h"

using selfinst::GenSegDrive;
using selfinst::genCompileSegRange;

// ---------------------------------------------------------------- 微型断言框架
static int g_pass = 0, g_fail = 0;
static void chk(bool ok, const char* expr, int line) {
    if (ok) { g_pass++; return; }
    g_fail++;
    printf("  [FAIL] line %d: %s\n", line, expr);
}
#define CHECK(cond) chk((cond) ? true : false, #cond, __LINE__)
#define CHECK_EQ_D(a, b) do { \
    double _va = (double)(a), _vb = (double)(b); \
    chk(_va > _vb - 1e-9 && _va < _vb + 1e-9, #a " == " #b, __LINE__); \
    if (!(_va > _vb - 1e-9 && _va < _vb + 1e-9)) \
        printf("        got=%.9g want=%.9g\n", _va, _vb); \
} while (0)

// 近似: 误差 < eps
static bool near(double a, double b, double eps) { return a > b - eps && a < b + eps; }

int main() {
    printf("gen_seg_drive tests (#2539)\n");

    // ---------------------------------------------------------------- 1. 冷装无数据（估计模式）
    {
        printf("[1] 冷装无 timing — 观测驱动\n");
        GenSegDrive d;
        // 未初始化
        CHECK(near(d.fracAt(0.0), -1.0, 1e-12));
        CHECK(near(d.absFracAt(0.0), -1.0, 1e-12));
        // 进入 hlsl 段(m=53), 无预算(缓存型/无 timing)
        d.onStage(true, 0.06, 0.36, 53, 0.0);
        CHECK(d.live);
        // 首条编译中(无任何观测/实测): 零观测兜底 f=(n+s)/m — 15s 下限
        // 预估的条内渐近爬升(不虚构总量, 首条大 shader 冷编也有活性)
        d.onStart(0.0, 0.0);
        double f0 = d.fracAt(10.0);
        CHECK(f0 > 0.0);
        CHECK(f0 < 0.02);   // (0+1-exp(-10/15))/53 ≈ 0.0092
        // 首条完成(实际 60s) → done=60000, n=1(calibrate)
        d.onDone(0.0, 60000.0);
        d.calibrate(1, 53);
        double f1 = d.fracAt(60.0);
        CHECK(f1 > 0.0);   // 每处理完一个文件必须推进
        CHECK(f1 < 1.0);
        // 编译中活性: 第二条 START 后已耗时计入(估计模式无封顶, 渐近推进)
        d.onStart(60.0, 0.0);
        double fTick = d.fracAt(61.0);
        CHECK(fTick > f1);   // 已耗时 1s → f 增
        // 不超数学上界: done/(done+remain), remain=51×avg(=60000)
        double upper = 61000.0 / (61000.0 + 51.0 * 60000.0);
        CHECK(fTick <= upper + 1e-9);
        // 逐条完成单调推进
        double prev = f1;
        for (int i = 2; i <= 10; i++) {
            d.onDone(0.0, 1000.0);
            d.calibrate(i, 53);
            double f = d.fracAt(60.0 + (double)i);
            CHECK(f >= prev - 1e-12);
            prev = f;
        }
        CHECK(prev > f1);
        // 全部完成(n=m, 无活跃条) → f=1
        for (int i = 11; i <= 53; i++) {
            d.onDone(0.0, 100.0);
            d.calibrate(i, 53);
        }
        CHECK(near(d.fracAt(120.0), 1.0, 1e-12));
        CHECK(near(d.absFracAt(120.0), 0.06 + 0.36, 1e-9));  // 段末边界
    }

    // ---------------------------------------------------------------- 2. 冷编译型实测（预算模式）
    {
        printf("[2] 冷编译型实测 — 预算模式(耗时参考标准)\n");
        GenSegDrive d;
        d.onStage(true, 0.06, 0.36, 53, 100000.0);  // hlsl 段实测总长 100s
        CHECK(d.budgetMode);
        // 首条大文件实测 60s → f = 60000/100000 = 0.6 (非计数 1/53≈0.019)
        d.onDone(60000.0, 60500.0);
        d.calibrate(1, 53);
        CHECK(near(d.fracAt(1.0), 0.6, 1e-12));
        CHECK(near(d.absFracAt(1.0), 0.06 + 0.36 * 0.6, 1e-12));
        // 计数线性会得 1/53=0.0189 — 断言差距(耗时参考 vs 计数)
        CHECK(d.fracAt(1.0) > 30.0 * (1.0 / 53.0));
        // 编译中单条实测预估: 第二条 ref=30000, el=15s → 渐近 s=1-e^(-0.5),
        // cur=s·pr=11804 (对数渐近非线性封顶 — 超预估后仍缓慢前进不贴死)
        d.onStart(1.0, 30000.0);
        double sA = 1.0 - std::exp(-15000.0 / 30000.0);
        double f16 = d.fracAt(16.0);
        double sB = 1.0 - std::exp(-45000.0 / 30000.0);
        double f46 = d.fracAt(46.0);
        CHECK(near(f16, (60000.0 + sA * 30000.0) / 100000.0, 1e-12));
        // el 超预估(45s > 30s) → s=1-e^(-1.5)=0.777, 渐近推进仍前进
        CHECK(near(f46, (60000.0 + sB * 30000.0) / 100000.0, 1e-12));
        CHECK(f46 > f16);   // 不贴死(取值后比较 — 重复调用同 now 受
                            // 锁存影响, 见不变式①)
        // 逐条推进单调(数据匹配场景全程平滑); 完成值回落被单调锁存吸收
        // (不变式①: 时间推进 frac 不回退, 否则被 setProg 全局单调保护
        // 吞掉=冻结) — 测试侧同步跟踪锁存值精确验证
        double prev = 0.0;
        bool mono = true;
        double doneAcc = 60000.0;
        double lockF = (60000.0 + sB * 30000.0) / 100000.0;  // 编译中高点
        for (int i = 2; i <= 30; i++) {   // 每条实测 1000ms, 未超预算
            d.onDone(1000.0, 1050.0);
            d.calibrate(i, 53);
            doneAcc += 1000.0;
            double f = d.fracAt((double)i);
            double fraw = doneAcc / 100000.0;
            if (fraw < lockF) fraw = lockF;
            lockF = fraw;
            CHECK(near(f, fraw, 1e-12));
            if (f < prev - 1e-12) mono = false;
            prev = f;
        }
        CHECK(mono);
        CHECK(near(prev, 89000.0 / 100000.0, 1e-12));   // 解锁后精确(done>锁存)
        // 观测超预算(分发到慢机) → 贴段末 1.0 等段转移(detail 活性 +
        // 该机 timing 落盘后下次安装自愈), 不做均值外推
        for (int i = 31; i <= 53; i++) {
            d.onDone(5000.0, 5100.0);
            d.calibrate(i, 53);
        }
        CHECK(near(d.fracAt(100.0), 1.0, 1e-12));
    }

    // ---------------------------------------------------------------- 3. 缓存型 timing 免疫
    {
        printf("[3] 缓存型(HIT 失真) — 估计模式免疫\n");
        GenSegDrive d;
        // stageBudgetMs 形态把关在 GenFracWarp(接线侧), 这里验证:
        // 失真预算不传(budget=0) → 估计模式, HIT 秒级流也逐条推进
        d.onStage(true, 0.06, 0.36, 53, 0.0);
        CHECK(!d.budgetMode);
        double prev = -1;
        for (int i = 1; i <= 53; i++) {
            d.onDone(0.0, 0.5);   // 每条 0.5ms(缓存 HIT)
            d.calibrate(i, 53);
            double f = d.fracAt((double)i * 0.001);
            CHECK(f >= prev - 1e-12);
            prev = f;
        }
        CHECK(near(prev, 1.0, 1e-9));   // n=m → 收敛段末(不贴死)
    }

    // ---------------------------------------------------------------- 4. 混合参考 + 已知均值主导
    {
        printf("[4] 混合参考 — 实测均值抬高估计\n");
        GenSegDrive d;
        d.onStage(true, 0.06, 0.36, 4, 0.0);
        // 1 条有实测(ref=60000), 其余无: known 均值 60000 vs 观测均值低
        d.onDone(60000.0, 60000.0);
        d.calibrate(1, 4);
        d.onDone(0.0, 100.0);   // 第二条快
        d.calibrate(2, 4);
        // avgRef = max(60000, (60100)/2=30050) = 60000 — known 主导保守
        // 编译中第三条(无 ref): pr=max(obsMax=60000, avgRef·1.25=75000,
        // 15s)=75000, s=1-e^(-1000/75000), cur=s·pr(渐近非线性)
        d.onStart(2.0, 0.0);
        double s4 = 1.0 - std::exp(-1000.0 / 75000.0);
        double f = d.fracAt(3.0);
        double expect = (60100.0 + s4 * 75000.0) /
                        (60100.0 + s4 * 75000.0 + 1.0 * 60000.0);
        CHECK(near(f, expect, 1e-6));
    }

    // ---------------------------------------------------------------- 5. 计数通道独占
    {
        printf("[5] 计数通道 — calibrate 独占 n\n");
        GenSegDrive d;
        d.onStage(true, 0.06, 0.36, 10, 0.0);
        // 成对行: GENPROG(n=1) → GENFILE 完成 — onDone 不动 n, calibrate 设 1
        d.onDone(0.0, 5000.0);
        d.calibrate(1, 10);
        CHECK_EQ_D(d.n, 1);
        // 乱序(GENFILE 先): onDone 后 n 仍 0, calibrate(1) 补
        GenSegDrive e;
        e.onStage(true, 0.06, 0.36, 10, 0.0);
        e.onDone(0.0, 5000.0);
        CHECK_EQ_D(e.n, 0);
        e.calibrate(1, 10);
        CHECK_EQ_D(e.n, 1);
        // calibrate 只增(乱序回放不回退)
        e.calibrate(1, 10);
        CHECK_EQ_D(e.n, 1);
        e.calibrate(3, 10);
        CHECK_EQ_D(e.n, 3);
        e.calibrate(2, 10);
        CHECK_EQ_D(e.n, 3);
    }

    // ---------------------------------------------------------------- 6. 段转移/边界
    {
        printf("[6] 段转移与非编译段\n");
        GenSegDrive d;
        d.onStage(true, 0.06, 0.36, 53, 0.0);
        d.onDone(1000.0, 1000.0);
        d.calibrate(1, 53);
        CHECK(d.fracAt(1.0) > 0.0);
        // 转出(pump_init): live=false, frac=-1, 活跃条清理
        d.onStart(1.0, 500.0);
        double b, sp;
        CHECK(!genCompileSegRange("pump_init", b, sp));   // 非编译段
        d.onStage(false, 0.0, 0.0, 0, 0.0);
        CHECK(!d.live);
        CHECK(near(d.fracAt(2.0), -1.0, 1e-12));
        CHECK(near(d.absFracAt(2.0), -1.0, 1e-12));
        CHECK(d.curT0 < 0);
        // 再入编译段全量重置
        d.onStage(true, 0.42, 0.10, 38, 50000.0);
        CHECK_EQ_D(d.n, 0);
        CHECK_EQ_D(d.m, 38);
        CHECK(near(d.doneMs, 0.0, 1e-12));
        CHECK(d.budgetMode);
        // genCompileSegRange 边界(#3435: 粒子段 span 0.10→0.03 腾位,
        // jit_flush 0.46..0.53 = 段末驱动 JIT 串行收取段)
        CHECK(genCompileSegRange("hlsl", b, sp) && near(b, 0.06, 1e-9) &&
              near(sp, 0.36, 1e-9));
        CHECK(genCompileSegRange("particle_hlsl", b, sp) && near(b, 0.42, 1e-9) &&
              near(sp, 0.03, 1e-9));
        CHECK(genCompileSegRange("jit_flush", b, sp) && near(b, 0.46, 1e-9) &&
              near(sp, 0.07, 1e-9));
        CHECK(!genCompileSegRange("setup_config", b, sp));
        CHECK(!genCompileSegRange(nullptr, b, sp));
        CHECK(!genCompileSegRange("h", b, sp));   // 撕裂残名不误匹配
    }

    // ---------------------------------------------------------------- 7. 真实场景回放
    {
        printf("[7] 场景回放 — 53条(前50小+末3大)\n");
        GenSegDrive d;
        d.onStage(true, 0.06, 0.36, 53, 0.0);
        double t = 0.0;
        double prev = 0.0;
        bool mono = true;
        for (int i = 1; i <= 50; i++) {   // 小文件 1ms
            d.onStart(t, 0.0);
            t += 0.001;
            d.onDone(0.0, 1.0);
            d.calibrate(i, 53);
            double f = d.fracAt(t);
            if (f < prev - 1e-12) mono = false;
            prev = f;
        }
        CHECK(mono);   // 小文件期每完成必推进(≈i/53)
        CHECK(near(prev, 50.0 / 53.0, 1e-9));
        // 大文件编译中: 小文件先行(50×1ms)致静态均值低估 → f 贴高位渐近
        // (s<1 永不达 1, 单调锁存; setProg 全局单调+detail 计数/文件/
        // 已耗时活性兜底 — 相比旧版纹丝不动仍为实质改进)
        double fMid = d.fracAt(t + 30.0);
        CHECK(fMid > 0.9);
        CHECK(fMid < 1.0);
        t += 60.0;
        d.onDone(0.0, 60000.0);
        d.calibrate(51, 53);
        double f51 = d.fracAt(t);
        CHECK(f51 >= fMid - 1e-12);   // 均值修正回落被锁存吸收(不回退)
        d.onDone(0.0, 60000.0);
        d.calibrate(52, 53);
        double f52 = d.fracAt(t);
        CHECK(f52 >= f51 - 1e-12);   // 不回退
        d.onDone(0.0, 60000.0);
        d.calibrate(53, 53);
        CHECK(near(d.fracAt(t), 1.0, 1e-9));   // 收敛段末
        // 大文件编译 60s 期间活性可观: 渐近爬升非静止(单调不减)
        GenSegDrive g;
        g.onStage(true, 0.06, 0.36, 53, 0.0);
        for (int i = 1; i <= 50; i++) { g.onDone(0.0, 1.0); g.calibrate(i, 53); }
        g.onStart(0.05, 0.0);
        double fA = g.fracAt(0.06);
        double fB = g.fracAt(60.0);
        CHECK(fB >= fA);    // 渐近爬升(活性)
        CHECK(fB > fA);     // 60s 已耗显著推进
        CHECK(fB < 1.0);    // 渐近未达 1
    }

    printf("gen_seg_drive tests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
