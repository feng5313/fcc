// ============================================================================
// adaptive_quality.cpp — 特效级别与自动调节实现
//
// 自动模式状态机 (#2344):
//   档位 = 无(0)/低(1)/中(2)/高(3), 对应固定档 profile 参数。
//   1秒窗口平均帧率:
//     > 100fps → 升一档   < 36fps → 降一档
//     (#2562) 上限封顶档: 帧节奏睡到deadline→实测fps只能≤上限永不超过,
//     ">"恒不可满足(默认100上限=升档永久不可达, 降档后永不回升)。
//     上限∈[36,100]时升档信号改判"窗口均值贴住上限(≥上限×0.95)"
//     — 贴住=帧负载在预算内, 与">100"语义等价; 无上限路径不变。
//   来回调节检测: 连续2次方向反转(降-升-降 / 升-降-升) = 在两档间振荡
//   → 固定于振荡对中较低档位, 冻结自动决策(切换模式后重置)。
//   节奏: 启动2s宽限; 每次调整后2s冷却(网格/粒子重建稳定期)。
// ============================================================================
#include "adaptive_quality.h"

#include "config.h"
#include "log.h"
#include "dx11_context.h" // ::g_fastRenderMode

#include "particle/particle_system.h"
#include "particle/particle_ui.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <unordered_set>

// 简单时间源(模式切换日志用, 不做帧率决策)
static double platformTimeNow();

#ifdef _WIN32
#include "photo_editor/editor.h" // isEditorActive
#include "desktop_wallpaper.h"   // desktopWallpaperIsActive (#2562 壁纸硬上限100)
#include "platform_win32.h"      // platformWindowIsForeground (#3410 顶层独占门控)
#include <windows.h>
static double platformTimeNow() {
    static LARGE_INTEGER freq = {}, start = {};
    if (!freq.QuadPart) {
        QueryPerformanceFrequency(&freq);
        QueryPerformanceCounter(&start);
    }
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return (double)(now.QuadPart - start.QuadPart) / (double)freq.QuadPart;
}
#else
#include <chrono>
static double platformTimeNow() {
    using namespace std::chrono;
    return duration_cast<duration<double>>(steady_clock::now().time_since_epoch()).count();
}
#endif

namespace aq {

namespace {

// ── 降级链定义(档位profile的内部实现粒度) ─────────────────────────────────
// L1  阴影 off
// L2..L4  粒子数 1/2, 1/4, 1/8 (每emitter最低3)
// L5  水波 res ≤ 1024
// L6  水波 res ≤ 512  (#2419: 高度场仿真是便宜资源 — 512²仿真+注入≤4GB/s,
//      弱核显占比<10%; 旧256致交互波环2texel钳位+法线过平滑=视觉模糊根因,
//      档位真正的开销大头 ps_render 风微波 ALU 已由烘焙纹理化根治)
// L7..L9  布料 div orig÷2/÷4/÷8 (最低16)
// L10..L12 柔体 div orig÷2/÷4/÷8 (最低32)
constexpr int kMaxLevel = 12;

// ── 自动调节规则参数 (#2344) ─────────────────────────────────────────────
constexpr double kUpFps = 100.0;        // 1秒平均帧率高于此值 → 升一档
constexpr double kDownFps = 36.0;       // 1秒平均帧率低于此值 → 降一档
constexpr double kStartGraceSec = 2.0;  // 启动宽限(加载期帧率噪声)
constexpr double kAdjCooldownSec = 2.0; // 调整后冷却(网格/粒子重建稳定期)
// (#2562) 封顶档贴住容差: pacing落点只能≤上限(高定时器亚毫秒~普通定时器
// 数毫秒抖动), 均值≥上限×此系数 = 持续贴住 = 帧负载在预算内(升档等效信号)
constexpr double kCapPinTolerance = 0.95;

// (#2654) 主循环帧率治理镜像: mediaMode内容fps节流(vsync/内容fps封顶)
// 的最终targetFrameTime反算上限, <=0=无上限。主线程每帧写(relaxed)。
// 30fps内容播放时1秒平均30fps是节流结果而非过载 → 降档阈值须收紧。
std::atomic<double> s_contentCapFps{0.0};

// (#2655) 启动 shader 预热期特效抑制门(selfinst::startupShaderWarm 置/清):
// 冷缓存时特效全禁旁路, 后台 gen 子进程编完(含驱动JIT)解除 — 根治 Intel/iGPU
// 老驱动冷编译大 shader 数十秒/条期间主线程上屏等待 GPU 队列的启动卡死。
std::atomic<bool> s_warmPending{false};

// (#3410) 非顶层后台动态内容粒子负载削减门(主线程每帧写, scaleParticleMax读)。
std::atomic<bool> s_bgLoadReduced{false};

// (#2562) 生效帧率上限(帧节奏口径, 镜像主循环帧率治理块 main_dx11
// "帧率限制"段): 配置派生 maxFps(>0且<1000哨兵=有上限) + 壁纸进程硬上限
// min(config,100)。覆盖率分档(20/10fps)不纳入 — 均低于降档阈值36,
// 决策由降档主导, 维持原行为。返回0=无上限。
double effectiveCapFps() {
    double cap = (g_config.maxFps > 0 && g_config.maxFps < 1000)
                     ? (double)g_config.maxFps : 0.0;
#ifdef _WIN32
    if (desktopWallpaperIsActive() && (cap <= 0.0 || cap > 100.0))
        cap = 100.0;
#endif
    // (#2654) mediaMode节流上限(内容fps/vsync封顶)并入: 取更严者。
    // 内容30fps播放时实际帧率天花板=30, 统计口径必须按此解读。
    double cc = s_contentCapFps.load(std::memory_order_relaxed);
    if (cc > 0.0 && (cap <= 0.0 || cc < cap)) cap = cc;
    return cap;
}

// (#2562) 有效升档判据: 上限把测量封顶在阈值及以下时(">阈值"恒不可满足),
// 用"窗口均值≥cap×容差"(贴住上限)作等效升档信号; 无上限/上限高于阈值时
// 维持严格 avgFps>kUpFps 语义。返回true=pin模式, threshold=有效阈值。
bool upPinModeThreshold(double& threshold) {
    double cap = effectiveCapFps();
    if (cap >= kDownFps && cap <= kUpFps) {
        threshold = cap * kCapPinTolerance;
        return true;
    }
    threshold = kUpFps;
    return false;
}

// ── 状态 ────────────────────────────────────────────────────────────────
bool s_inited = false;
bool s_stress = false;
int s_level = 0;
int s_particleLevel = 0; // 0=全量 1=÷2 2=÷4 3=÷8
MeshDivHook s_meshHook = nullptr;

// 特效级别模式 (None/Low/Mid/High/Auto)
int s_mode = (int)Mode::Auto;

// ── 自动模式状态(主线程写; autoFx/autoFixed 供安装线程读 → atomic) ──
std::atomic<int> s_autoFx{(int)Mode::High}; // 自动模式当前档位 0..3
std::atomic<bool> s_autoFixed{false};       // 来回调节已固定, 冻结决策
int s_autoBaseline = (int)Mode::High;       // 起步档(安装程序=低, 普通=高)
// 来回调节检测: 滚动记录最近两次调节的方向/起点/时刻,
// 最近三次方向严格交替(A,B,A)且时间连续(≤100s) = 在两档间弹跳。
int s_lastAdjDir = 0;      // 上次调节方向 +1升/-1降/0无
int s_lastAdjFrom = -1;    // 上次调节的起始档位
double s_lastAdjT = 0.0;   // 上次调节时刻(冷却+交替时效判据)
int s_prevDir2 = 0;        // 上上次调节方向(交替检测窗口)
double s_prevDir2T = 0.0;  // 上上次调节时刻

// ── 1秒窗口帧率统计 ──
int s_winFrames = 0;
double s_winElapsed = 0.0;
double s_lastWinFps = 0.0; // 最近完成窗口的平均帧率(诊断)

// 原始值记录(首次降级时抓取, 恢复精确还原)
int s_origClothDiv = 0;
int s_origSbDiv = 0;
// (#2529) 粒子档位: 期望值/生效值分离 — aq 不再改写 em.maxParticles,
// 缩放由粒子系统上传侧按 scaleParticleMax() 即时计算(语义见头文件)。
// s_particleLevel 主线程写(setMode), owner线程读 — 对齐int读写不撕裂,
// 最坏滞后一档一帧(无害; 旧架构同为跨线程直写 emitters_)。

// ── 粒子档位 ────────────────────────────────────────────────────────────
void applyParticleLevel(int pl) {
    auto *ps = particles::g_particleSystem;
    if (!ps) { s_particleLevel = pl; return; } // 未就绪: 记目标档(上传时缩放即时生效)
    if (pl == s_particleLevel) return; // 幂等: 缩放是上传时计算, 对任意集合/新增发射器天然生效
    const int old = s_particleLevel;
    s_particleLevel = pl;
    if (pl > old) {
        // 降档时清除存量粒子 — 配额只挡新出生(cs_emit 7单元配额拒生),
        // 永生物种(飞鸟/鱼)存量不死=渲染成本不随档位下降(#2281 epyc实测:
        // 低档max=38/3 但 active 恒300 三分钟)。清场后发射器按新配额即时重发
        // (killTypeParticles 重发窗口兜杀, emitterAlive 计数随死亡回收恢复)。
        // 水波/雨/Splash 在 killTypeParticles 内部豁免(无持久粒子)。
        // owner线程路由(与 kill_type RPC 同模式): tick路径=owner直跑零开销,
        // setMode路径=RPC/lua线程投递。仅切档瞬间粒子清空再重生, 可接受。
        std::unordered_set<int> killTypes;
        for (int i = 0; i < ps->getEmitterCount(); i++) {
            int t = ps->getEmitter(i).type;
            if (t >= 0) killTypes.insert(t);
        }
        for (int t : killTypes)
            particles::particleRunOnOwner([t] {
                if (particles::g_particleSystem)
                    particles::g_particleSystem->killTypeParticles(t);
                if (particles::g_particleSystemFS)
                    particles::g_particleSystemFS->killTypeParticles(t);
            });
    } else {
        // 升档(配额变大): 即时补满 — 降档清场杀掉了存量, 按发射率
        // 慢慢回位在连续切档下永远追不上(实测循环切换高档只有~100/330
        // =风主"粒子只显示部分种类")。burst由GPU配额截断只补缺;
        // 降水类(雨/雪雹)在 uploadEmitterData burst 消费侧豁免(#2529:
        // 顶部出生带一帧满员=天降爆弹, 高发射率自然回位无需burst)。
        ps->requestRefillBurst();
        if (particles::g_particleSystemFS)
            particles::g_particleSystemFS->requestRefillBurst();
    }
}

// ── 水波分辨率档位 ──────────────────────────────────────────────────────
// rippleResCap(): 0=不限制; 1024; 512 (#2419 重标定: 高度场仿真带宽便宜,
// 真瓶颈在渲染层风微波 ALU — 已烘焙纹理化; res 下限抬到 512 保交互波质量)
int s_rippleCap = 0;

// ── 网格密度档位 ────────────────────────────────────────────────────────
// 布料(全图布料 sbClothMeshDivisions, 最低16) / 柔体(sbMeshDivisions, 最低32)
// setSbDiv 同时记录 s_pendingSbMeshDiv — meshHook 未就绪时
// (setMode 早于渲染后端初始化), checkSoftBodyRebuild 按 pending 重建 g_mesh。
int s_pendingSbMeshDiv = 0;
void setClothDiv(int div) {
    int d = std::max(div, 16);
    if (g_config.sbClothMeshDivisions != d) g_config.sbClothMeshDivisions = d; // 触发rebuild快照
}
void setSbDiv(int div) {
    int d = std::max(div, 32);
    if (g_config.sbMeshDivisions != d) {
        g_config.sbMeshDivisions = d; // rebuild 用
        s_pendingSbMeshDiv = d;
        if (s_meshHook) s_meshHook(d); // 渲染网格同步重建(hook未就绪则靠pending)
    }
}

// ── 幂等应用链档位 ──────────────────────────────────────────────────────
// force=true: 直接设置目标档(固定档位切换用); false: 常规升降档
// 阴影开关状态(s_shadowOff)唯一同步点: 自动tick升降档/固定档位切换/
// 启动档位应用全部经由本函数 → 档位与阴影状态永不脱节。
bool s_shadowOff = false;
void applyLevelEx(int lv, double now, bool force) {
    lv = std::clamp(lv, 0, kMaxLevel);
    // 阴影: L1 off, L0 on — 置于早退前, 幂等调用也重同步状态
    s_shadowOff = (lv >= 1);
    if (lv == s_level) return;
    int prev = s_level;
    s_level = lv;

    // 粒子: L2-4
    int pl = 0;
    if (lv >= 2) pl = std::min(lv - 1, 3); // L2→1(÷2) L3→2(÷4) L4→3(÷8)

    // 水波: L5→1024 L6→512 (#2419 重标定: 高度场res不再是档位开销来源,
    // 真瓶颈=ps_render风微波每像素ALU已烘焙纹理化; res过低反而伤害交互波质量)
    int rc = 0;
    if (lv >= 6) rc = 512;
    else if (lv == 5) rc = 1024;

    // 布料: L7-9 ÷2/÷4/÷8 (最低16); 恢复到 L<7 时还原原始值
    if (lv >= 7) {
        if (s_origClothDiv == 0) s_origClothDiv = g_config.sbClothMeshDivisions;
        setClothDiv(s_origClothDiv >> std::min(lv - 6, 3));
    } else if (s_origClothDiv > 0) {
        setClothDiv(s_origClothDiv);
    }

    // 柔体: L10-12 ÷2/÷4/÷8 (最低32); 恢复到 L<10 时还原原始值
    if (lv >= 10) {
        if (s_origSbDiv == 0) s_origSbDiv = g_config.sbMeshDivisions;
        setSbDiv(s_origSbDiv >> std::min(lv - 9, 3));
    } else if (s_origSbDiv > 0) {
        setSbDiv(s_origSbDiv);
    }

    applyParticleLevel(pl);
    s_rippleCap = rc;

    dbgPrint("[自适应画质] %s L%d→L%d (阴影=%s 粒子=%d/4 水波cap=%d 布料div=%d 柔体div=%d) @%.1fs\n",
             lv > prev ? "降级" : "恢复", prev, lv,
             s_shadowOff ? "off" : "on", pl, rc,
             g_config.sbClothMeshDivisions, g_config.sbMeshDivisions,
             now);
}

// ── 档位 profile — 粒子倍率/水波cap/布料div/柔体div/阴影 ────────────────
//   无  = 特效全禁(渲染旁路+清粒子)
//   低  = 粒子×1/4(#2553) 水波512 布料16 柔体32 阴影off  (链L12+粒子档覆盖)
//   中  = 粒子×1/2 水波1024 布料÷2 柔体÷2 阴影off      (链L2+覆盖)
//   高  = 全开(原始值)                                    (链L0)
void applyFxProfile(int fx) {
    fx = std::clamp(fx, 0, 3);
    double t = platformTimeNow();
    auto *ui = particles::g_particleUI;
    switch ((Mode)fx) {
        case Mode::None:
            // 特效全禁: 粒子渲染/更新/水波/布料柔体由 effectsDisabled() 旁路
            if (s_level != 0) applyLevelEx(0, t, true);
            // 清空全部活跃粒子(下一帧GL context内执行)
            if (ui) ui->requestKillAll();
            break;
        case Mode::Low:
            // L12 = 阴影off 水波512 布料16 柔体32; 粒子档单独覆盖(#2553 风主令:
            // 低档粒子=高特效1/4, L12默认÷8过狠)
            applyLevelEx(12, t, true);
            applyParticleLevel(2);
            dbgPrint("[自适应画质] 特效:低 (阴影=off 粒子=×1/4 水波cap=%d 布料div=%d 柔体div=%d)\n",
                     s_rippleCap, g_config.sbClothMeshDivisions, g_config.sbMeshDivisions);
            break;
        case Mode::Mid:
            // L2 = 阴影off+粒子×1/2; 再单独覆盖水波1024/布料÷2/柔体÷2
            applyLevelEx(2, t, true);
            if (s_origClothDiv == 0) s_origClothDiv = g_config.sbClothMeshDivisions;
            if (s_origSbDiv == 0) s_origSbDiv = g_config.sbMeshDivisions;
            setClothDiv(s_origClothDiv >> 1);
            setSbDiv(s_origSbDiv >> 1);
            s_rippleCap = 1024;
            dbgPrint("[自适应画质] 特效:中 (阴影=off 粒子=×1/2 水波cap=1024 布料div=%d 柔体div=%d)\n",
                     g_config.sbClothMeshDivisions, g_config.sbMeshDivisions);
            break;
        case Mode::High:
            applyLevelEx(0, t, true); // 全开=还原原始值(粒子×1)
            break;
        case Mode::Auto:
            break; // 不可达(上方clamp到0..3)
    }
}

void applyModeProfile() {
    if ((Mode)s_mode == Mode::Auto) applyFxProfile(s_autoFx.load());
    else applyFxProfile(s_mode);
}

// 自动调节追踪器复位(进入自动模式/固定后调用)
// keepFixed=true: 保留 s_autoFixed(固定落定时刻)
void resetAutoTrackers(double now, bool keepFixed) {
    s_winFrames = 0;
    s_winElapsed = 0.0;
    s_lastAdjDir = 0;
    s_lastAdjFrom = -1;
    s_lastAdjT = now;
    s_prevDir2 = 0;
    s_prevDir2T = 0.0;
    if (!keepFixed) s_autoFixed.store(false);
}

const char* fxName(int fx) {
    static const char* names[4] = {"无", "低", "中", "高"};
    return (fx >= 0 && fx <= 3) ? names[fx] : "?";
}

// 自动模式档位调整(主线程)
//   target=目标档位 dir=+1升/-1降 fps=触发窗口的平均帧率
// 来回调节检测: 最近三次调节方向严格交替(降-升-降 / 升-降-升)且每次
// 距今≤100s = 在两档间弹跳(边界档帧率跨阈值的单步振荡) → 固定于振荡对
// 中较低档 min(上次起点, 当前档)。多步同向阶段(图片内容切换/性能缓变)
// 天然不触发(连续同向打破交替); 缓变热节流(半周期≤100s)同样可检出。
void adjustAuto(int target, int dir, double fps, double now) {
    int cur = s_autoFx.load();
    const bool recent1 =
        s_lastAdjDir != 0 && (now - s_lastAdjT) <= 100.0;
    const bool recent2 =
        s_prevDir2 != 0 && (now - s_prevDir2T) <= 100.0;
    if (recent1 && recent2 && s_prevDir2 != s_lastAdjDir &&
        dir == s_prevDir2) {
        int low = std::min(s_lastAdjFrom, cur); // 振荡对中的低档
        dbgPrint("[自适应画质] 检测到来回调节, 固定档位: %s (1s平均 %.1ffps)\n",
                 fxName(low), fps);
        s_autoFx.store(low);
        applyFxProfile(low);
        s_autoFixed.store(true);
        resetAutoTrackers(now, /*keepFixed=*/true);
        return;
    }
    // 滚动记录: 上次 → 上上次, 本次 → 上次
    s_prevDir2 = s_lastAdjDir;
    s_prevDir2T = s_lastAdjT;
    s_lastAdjDir = dir;
    s_lastAdjFrom = cur;
    s_lastAdjT = now;
    s_autoFx.store(target);
    applyFxProfile(target);
    dbgPrint("[自适应画质] 自动调节 %s: %s→%s (1s平均 %.1ffps)\n",
             dir > 0 ? "升档" : "降档", fxName(cur), fxName(target), fps);
}

} // namespace

// ============================================================================
// 公开接口
// ============================================================================
// (s_shadowOff 声明已上移至匿名namespace applyLevelEx 之前 — 档位唯一同步点)

void init(bool stressTest, bool installerMode) {
    s_stress = stressTest;
    // (#2678/#2706风主令) 特效默认关闭门槛(不超过 Intel HD Graphics 520/无卡)
    // 自动档起步=无特效 — 该级硬件特效跑不动, 起步档即自动档最终值; 旧版普通
    // 运行一律高起步 → xin"自动识别为高特效"+特效跑不动卡死。门槛外维持原分叉:
    // 安装=低试探收敛(实测fps定档), 普通=高起步。
    if (dx11FxLowEndGpu()) {
        s_autoBaseline = (int)Mode::None;
    } else {
        s_autoBaseline = installerMode ? (int)Mode::Low : (int)Mode::High;
    }
    s_autoFx.store(s_autoBaseline);
    s_inited = true;
    dbgPrint("[自适应画质] 启用 自动起步档=%s%s\n", fxName(s_autoBaseline),
             s_stress ? " (压测模式)" : "");
    applyModeProfile(); // 持久化的模式立即生效
    resetAutoTrackers(platformTimeNow(), false);
}

// 特效全禁判定: 固定档=无, 或自动模式降到无档; (#2655) 预热期恒禁
static bool effectsDisabledCore() {
    if (s_warmPending.load(std::memory_order_relaxed)) return true;
    if ((Mode)s_mode == Mode::None) return true;
    return (Mode)s_mode == Mode::Auto && s_autoFx.load() == 0;
}

bool shadowOff() {
    // 无档=特效全禁(含阴影); 其余按级别
    if (effectsDisabledCore()) return true;
    return s_shadowOff;
}
int rippleResCap() {
    if (effectsDisabledCore()) return 64; // 最低(实际不跑: shouldRun已旁路)
    return s_rippleCap;
}
bool active() { return s_level > 0; }
bool effectsDisabled() { return effectsDisabledCore(); }

void setWarmPending(bool on) { s_warmPending.store(on, std::memory_order_relaxed); }
bool warmPending() { return s_warmPending.load(std::memory_order_relaxed); }

// 特效全禁时 MSAA 无意义(平面图片+quad, 无三角形边缘), 旁路 resolve
bool msaaOff() { return effectsDisabledCore(); }
int mode() { return s_mode; }

// (#3410) 非顶层后台动态内容特效档位封顶(低档): 天空/海洋/水波按档查询分辨率/
// 步数(每帧, 无rebuild风暴), 封顶低档压低其每帧渲染成本缓解双开GPU争用;
// 回顶层 setBackgroundLoadReduced(false) 自动恢复全档。
static int bgCapTier(int m) {
    if (s_bgLoadReduced.load(std::memory_order_relaxed) && m > (int)Mode::Low)
        return (int)Mode::Low;
    return m;
}

int autoFx() {
    int m = ((Mode)s_mode != Mode::Auto) ? s_mode : s_autoFx.load();
    return bgCapTier(m);
}

bool autoFixed() {
    return (Mode)s_mode == Mode::Auto && s_autoFixed.load();
}

// (#2361) 无GPU(VM/快速渲染模式)上用户显式固定档(低/中/高, 安装向导勾选
// "强制开启"解锁后用户自行切换)=授权软件光栅运行可运行的shader特效;
// Auto/无=维持基准旁路。fastRenderBypass/tick门/粒子init门控共用此判据。
static bool fastFxAllowedCore() {
    return s_mode >= (int)Mode::Low && s_mode <= (int)Mode::High;
}

// (#2361) 公开判据 — dx11粒子init门控等跨模块查询(见adaptive_quality.h)
bool userFxAuthorized() { return fastFxAllowedCore(); }

// (#2361) 粒子池容量(按当前档位): 与粒子发射器缩放档同源(低×1/4(#2553) 中×1/2)。
// initParticleUI 建 g_particleSystem 时取值一次定死(禁动态扩容); 快速渲染
// 机(WARP)全量104万池=GPU分配/更新风暴=设备楔死根因(实测画面冻结), 低档
// 262144 池(≈32MB)是弱机安全基线。发射器配额缩放由上传侧 scaleParticleMax
// 即时应用(#2529), 与池容量天然对齐。
int particlePoolCap() {
    int m = ((Mode)s_mode == Mode::Auto) ? s_autoFx.load() : s_mode;
    switch ((Mode)m) {
        case Mode::Low:  return 262144;   // 1048576/4 (#2553: 低档粒子=高特效1/4)
        case Mode::Mid:  return 524288;   // 1048576/2
        default:         return 1048576;  // 高/自动=全量
    }
}

// (#2529) 粒子档位缩放(公开: 粒子系统上传侧消费, 见头文件注释) —
// want=期望maxParticles → 当前档生效值(pl 0/1/2/3 = ×1/0.5/0.25/0.125)
// 下限=min(want,3): 缩放仅对被压低的大值兜底3防塌缩; 用户显式小值(1~2)
// 是构图意图(如流光光影单光源), 恒不放大 — 旧下限恒3把max=1抬成3,
// 设置最大粒子数1实测同屏3个粒子(#2584)
int scaleParticleMax(int want) {
    static const float kMul[4] = {1.0f, 0.5f, 0.25f, 0.125f};
    int base = std::max((int)std::lround(want * kMul[s_particleLevel & 3]), std::min(want, 3));
    // (#3410) 非顶层后台动态内容: 粒子配额额外×0.25, 压低后台GPU负载缓解双开争用
    // (上传侧每帧消费无rebuild风暴; 回顶层 setBackgroundLoadReduced(false) 自动恢复)。
    if (s_bgLoadReduced.load(std::memory_order_relaxed))
        base = std::max((int)std::lround(base * 0.25f), std::min(want, 3));
    return base;
}

void setBackgroundLoadReduced(bool on) {
    s_bgLoadReduced.store(on, std::memory_order_relaxed);
}

// 特效级别切换禁止: 安装程序写入的硬件性能不足标志(未勾选"开启特效"的
// 显式硬件锁)。(#2361) 勾选解锁后用户可自行切换档位(无→低/中/高/自动,
// 风主钦定: 强制开启=解锁切换权, 不是默认低档); VM快速渲染模式旁路态显示
// "特效:无"由 fastRenderBypass 承担, 不再额外锁切换。
bool fxSwitchLocked() {
    return g_config.fxHwInsufficient;
}

int effectiveMode() {
    int m = ((Mode)s_mode != Mode::Auto) ? s_mode : s_autoFx.load();
    return bgCapTier(m);  // (#3410) 非顶层后台封顶低档(天空/海洋/水波分辨率/步数)
}

// 链档位(tooltip 显示): 无=12 低=7(低档渲染区间) 中=2 高=0
int currentLevel() {
    if (effectsDisabledCore()) return kMaxLevel;
    if ((Mode)s_mode == Mode::Auto) {
        static const int map[4] = {kMaxLevel, 7, 2, 0};
        return map[s_autoFx.load()];
    }
    return s_level;
}


// 无GPU(快速渲染模式)查询 — 信息栏特效开关按实际状态显示/禁切换。
// g_fastRenderMode 声明于 dx11_context.h(整体在 FCC_USE_DX11 内), GL 构建恒 false。
// (#2361) 仅Auto/无档维持更底层旁路; 用户显式固定档(向导强制开启)=授权软件光栅
// 运行可运行的shader特效(体验较差承诺), 信息栏显示/切换锁跟随真实档位。
bool fastRenderBypass() {
    return ::g_fastRenderMode && !fastFxAllowedCore();
}
void setMeshDivHook(MeshDivHook hook) { s_meshHook = hook; }

void setContentCapFps(double fps) {
    s_contentCapFps.store(fps > 0.0 ? fps : 0.0, std::memory_order_relaxed);
}

void setMode(int m) {
    if (m < 0 || m > (int)Mode::Auto) m = (int)Mode::Auto;
    if (m == s_mode) return;
    int prev = s_mode;
    s_mode = m;
    static const char* names[5] = {"无", "低", "中", "高", "自动"};
    dbgPrint("[aqDiag] setMode(%d %s) 入口 level=%d pLv=%d\n",
             m, names[m], s_level, s_particleLevel);
    if ((Mode)m == Mode::Auto) {
        // 延续切换前的固定档起步(连续性, 避免弱机重复过载试探);
        // 前值无效(如首启)回基线
        int start = (prev >= 0 && prev <= 3) ? prev : s_autoBaseline;
        s_autoFx.store(start);
        applyModeProfile();
        resetAutoTrackers(platformTimeNow(), false);
        dbgPrint("[自适应画质] 自动模式起步档=%s\n", fxName(start));
    } else {
        applyModeProfile();
    }
}

void tick(double /*frameSec*/, double curTime) {
    if (!s_inited) return;
#ifdef _WIN32
    // (#3410) 自动调节仅顶层独占时开启: 非顶层(被其他窗口/应用覆盖)时帧率被
    // 节流/遮挡失真, 据此升降档必误判(双开fcc后台实例被降档→振荡混乱)。
    // 壁纸模式窗口非前台属正常独占态, 不冻结。冻结期重置窗口统计, 防陈旧
    // 数据污染回顶层后的首个决策窗口。
    if (!platformWindowIsForeground() && !desktopWallpaperIsActive()) {
        s_winFrames = 0;
        s_winElapsed = 0.0;
        return;
    }
#endif
    // 无GPU环境(非用户显式授权档): 物理已全禁用, 无可降级
    // (#2361) 向导强制开启的固定档(低/中/高)恢复tick(粒子延迟重应用等);
    // Auto/无档维持基准旁路
    if (::g_fastRenderMode && !fastFxAllowedCore()) return;
    // (#2354风主00:49令) UPLW 呈现路径(①Intel真GPU: staging回读病态 24-54ms
    // 主导帧间隔; ②WARP: 软件光栅渲染本身慢) — avgFps 都不能反映可补救的
    // 性能, 自动降档只会把用户硬件一路降到"无特效"(风主: win10特效高也
    // 有15fps可接受/xin不是低性能硬件)。自动决策停用; 固定档/粒子重应用
    // 等非决策逻辑照常, 用户手动档位不受影响。
    if (dx11UplwActive()) return;
#ifdef _WIN32
    // 编辑器模式: 渲染管线完全不同(编辑器自己管网格), 不干预
    if (editor::isEditorActive()) return;
#endif

    // ── 真实帧间隔 = 本帧开始时刻 - 上帧开始时刻 ──
    // (含 vsync/maxFps 的 hpWaitUntil 睡眠 — 帧内工作时长测不到节流,
    //  必须用帧起点差分; 这正是 g_viewer.fps 的口径)
    static double s_prevFrameStart = 0.0;
    if (s_prevFrameStart <= 0.0) {
        s_prevFrameStart = curTime;
        return;
    }
    double frameMs = (curTime - s_prevFrameStart) * 1000.0;
    s_prevFrameStart = curTime;

    // 异常帧(窗口遮挡/系统休眠/断点): 丢弃不进窗口
    if (frameMs <= 0.0 || frameMs > 200.0) return;

    // ── 1秒窗口平均帧率 ──
    s_winFrames++;
    s_winElapsed += frameMs / 1000.0;
    if (s_winElapsed < 1.0) return;
    double avgFps = (double)s_winFrames / s_winElapsed;
    s_lastWinFps = avgFps;
    s_winFrames = 0;
    s_winElapsed = 0.0;

    // 诊断: 每窗口打印一次(仅压测模式)
    if (s_stress)
        dbgPrint("[自适应画质] win fps=%.1f 档=%s fixed=%d\n",
                 avgFps, fxName(s_autoFx.load()), (int)s_autoFixed.load());

    // 决策仅自动模式且未固定(#7822: 固定档位冻结自动决策)
    if ((Mode)s_mode != Mode::Auto) return;
    if (s_autoFixed.load()) return;
    // 启动宽限(加载/首图期帧率噪声大) + 调整后冷却(重建稳定期)
    if (curTime < kStartGraceSec) return;
    if (curTime - s_lastAdjT < kAdjCooldownSec) return;

    // 压测两阶段: 阶段1(前20s)强制降档驱动至无; 阶段2强制升档驱动至高
    // — 验证档位profile全链(粒子缩放/清场补满/网格重建/渲染档)切换正确;
    //   相位边界单次反转(降→升)不构成严格交替, 不会误触发来回调节固定
    bool stressPhase1 = s_stress && curTime < 20.0;
    // (#2562) 封顶档(默认100上限)测不出">阈值"——升档改判贴住上限等效信号
    double upThreshold = kUpFps;
    bool pinMode = upPinModeThreshold(upThreshold);
    bool wantUp = s_stress ? !stressPhase1
              : pinMode    ? (avgFps >= upThreshold)
                           : (avgFps > kUpFps);
    // (#2654) 降档阈值感知节流上限: 内容被mediaMode节流(如30fps视频)时
    // 1秒平均30fps是节流结果≠过载 — 阈值收紧到cap×0.9, 贴住节流上限
    // (含pacing落点容差)不降档; 无上限(0)维持原36fps语义。
    double downThreshold = kDownFps;
    {
        double cap = effectiveCapFps();
        if (cap > 0.0) downThreshold = std::min(kDownFps, cap * 0.9);
    }
    bool wantDown = s_stress ? stressPhase1 : (avgFps < downThreshold);

    int cur = s_autoFx.load();
    if (wantDown && cur > 0) {
        adjustAuto(cur - 1, -1, avgFps, curTime);
    } else if (wantUp && cur < (int)Mode::High) {
        adjustAuto(cur + 1, +1, avgFps, curTime);
    }
}

// 柔体渲染网格密度 pending (公开接口 — 匿名namespace外的包装)
int pendingSbMeshDiv() { return s_pendingSbMeshDiv; }
void clearPendingSbMeshDiv() { s_pendingSbMeshDiv = 0; }

// 诊断快照(性能面板)
DiagState diagState() {
    DiagState d;
    d.level = s_level;
    d.autoFx = ((Mode)s_mode == Mode::Auto) ? s_autoFx.load() : s_mode;
    d.autoFixed = s_autoFixed.load();
    d.windowFps = (float)s_lastWinFps;
    double upThreshold = kUpFps;
    d.capPinned = upPinModeThreshold(upThreshold); // (#2562) 有效阈值(封顶档=cap×容差)
    d.upFps = (float)upThreshold;
    {   // (#2654) 降档阈值同感知节流上限(诊断口径与决策一致)
        double cap = effectiveCapFps();
        d.downFps = (float)((cap > 0.0) ? std::min(kDownFps, cap * 0.9)
                                        : kDownFps);
    }
    d.particleLevel = s_particleLevel;
    d.rippleCap = s_rippleCap;
    return d;
}

} // namespace aq