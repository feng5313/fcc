// ============================================================================
// adaptive_quality.cpp — 弱GPU自适应画质实现
//
// 状态机: level 0..15 单调降级 / 迟滞恢复。
// 帧时长EMA(α=1/30) vs 目标帧时长(60fps→16.67ms):
//   EMA > 目标×1.08 持续 → 降一档(冷却2.5s)
//   EMA < 目标×0.72 持续 → 升一档(冷却8s, 恢复后余量充足)
// ============================================================================
#include "adaptive_quality.h"

#include "config.h"
#include "log.h"
#ifdef FCC_USE_DX11
#include "dx11_context.h" // ::g_fastRenderMode
#endif

#include "particle/particle_system.h"
#include "particle/particle_ui.h"

#include <algorithm>
#include <cmath>
#include <unordered_map>
#include <unordered_set>

// 简单时间源(模式切换日志用, 不做帧率决策)
static double platformTimeNow();

#ifdef _WIN32
#include "photo_editor/editor.h" // isEditorActive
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

// ── 降级链定义 ──────────────────────────────────────────────────────────
// L1  阴影 off
// L2..L4  粒子数 1/2, 1/4, 1/8 (每emitter最低3)
// L5  水波 res ≤ 512
// L6  水波 res ≤ 256
// L7..L9  布料 div orig÷2/÷4/÷8 (最低16)
// L10..L12 柔体 div orig÷2/÷4/÷8 (最低32)
constexpr int kMaxLevel = 12;

// ── 状态 ────────────────────────────────────────────────────────────────
bool s_inited = false;
bool s_stress = false;
double s_targetFrameMs = 1000.0 / 60.0; // 16.67ms
double s_emaFrameMs = 0.0;
double s_lastDegradeT = -1e9;
double s_lastRecoverT = -1e9;
int s_level = 0;
int s_particleLevel = 0; // 0=全量 1=÷2 2=÷4 3=÷8
MeshDivHook s_meshHook = nullptr;

// 降级有效性追踪 — 记录每次降级前的EMA，若连续降级EMA无改善(瓶颈在降级链之外)
// 则停止继续降级(避免视觉白白损失)，并把恢复门槛从绝对值改为相对比较。
double s_emaAtLastDegrade = 0.0;   // 上次降级时刻的EMA
int s_ineffectiveDegrades = 0;     // 连续无效降级计数(EMA改善<3%)
bool s_degradeFuse = false;        // 降级熔断: 瓶颈在链外时停降, EMA显著改善才解除

// 特效级别模式 (None/Low/Mid/High/Auto)
int s_mode = (int)Mode::Auto;

// 原始值记录(首次降级时抓取, 恢复精确还原)
int s_origClothDiv = 0;
int s_origSbDiv = 0;
std::unordered_map<int, int> s_origMaxParticles; // emitterId → 原始 maxParticles
// orig表/档位应用与发射器集合的代际关联 (#2281 循环切档毒化根因):
// 旧实现用 s_lastEmitEpoch 差异触发重应用, 但 pl==0 期间 early-return
// 不更新该值 → 长时间高档后首次切低档, 陈旧 lastEpoch≠当前ep 误判
// "集合重建" → 用**已降级**的 max 重记 orig 表 → 高档恢复永远只回
// 降级值(实测 300/50/1 毒化成 38/6/3, 鸟群恒38只)。改为双戳记:
//   s_origEpoch    — orig 表记录时刻的 emittersEpoch (表有效性判据)
//   s_appliedEpoch — 档位缩放应用时刻的 emittersEpoch (应用幂等判据)
uint32_t s_origEpoch = 0;     // 0=表未盖章(空表)
uint32_t s_appliedEpoch = 0;  // 0=从未应用

// 以当前发射器 max 记录 orig 表并盖章 (调用前提: 当前值=真实原始值,
// 即全量档 pl==0, 或集合刚整体重建(sidecar重载/清空重加, 新发射器
// 携带原始配置))
void recordOrigTable() {
    auto *ps = particles::g_particleSystem;
    s_origMaxParticles.clear();
    for (int i = 0; i < ps->getEmitterCount(); i++)
        s_origMaxParticles[i] = ps->getEmitter(i).maxParticles;
    s_origEpoch = ps->emittersEpoch();
}

// ── 粒子降级 ────────────────────────────────────────────────────────────
void applyParticleLevel(int pl) {
    auto *ps = particles::g_particleSystem;
    if (!ps) { s_particleLevel = pl; return; } // 未就绪: 记目标档(tick重试)
    const uint32_t ep = ps->emittersEpoch();
    const bool tableValid =
        !s_origMaxParticles.empty() && s_origEpoch == ep;
    // 幂等: 同档且表对当前集合有效(已应用) — 含集合未变时的重复setMode
    if (pl == s_particleLevel && tableValid && s_appliedEpoch == ep) return;

    if (pl > 0) {
        // 表缺失/过期(集合重建) → 以当前(重建后的原始配置)重记
        if (!tableValid) {
            recordOrigTable();
            dbgPrint("[aqDiag] 记录orig表(apply): %zu项 epoch=%u",
                     s_origMaxParticles.size(), s_origEpoch);
        }
        static const float kMul[4] = {1.0f, 0.5f, 0.25f, 0.125f};
        // 粒子面板开着时也写入 — 用户拖"最大粒子数"滑条会覆盖当前值
        // (覆盖的是面板的粒子数, 属用户意图; 下次切档重新应用档位值)
        for (int i = 0; i < ps->getEmitterCount(); i++) {
            auto it = s_origMaxParticles.find(i);
            int orig = (it != s_origMaxParticles.end())
                           ? it->second
                           : ps->getEmitter(i).maxParticles;
            int want = std::max((int)std::lround(orig * kMul[pl]), 3);
            if (ps->getEmitter(i).maxParticles != want)
                dbgPrint("[aqDiag] 应用缩放 pl=%d: em[%d] type=%d %d→%d (orig=%d%s)",
                         pl, i, ps->getEmitter(i).type,
                         ps->getEmitter(i).maxParticles, want, orig,
                         it != s_origMaxParticles.end() ? "" : " 表MISS!");
            ps->getEmitter(i).maxParticles = want;
        }
        // 降档时清除存量粒子 — maxParticles 只挡新出生(cs_emit.hlsl配额拒生),
        // 永生物种(飞鸟/鱼)存量不死=渲染成本不随档位下降(#2281 epyc实测:
        // 低档max=38/3 但 active 恒300 三分钟)。清场后发射器按新配额即时重发
        // (killTypeParticles 重发窗口兜杀, emitterAlive 计数随死亡回收恢复)。
        // 水波/雨/Splash 在 killTypeParticles 内部豁免(无持久粒子)。
        // owner线程路由(与 kill_type RPC 同模式): tick路径=owner直跑零开销,
        // setMode路径=RPC/lua线程投递。仅切档瞬间粒子清空再重生, 可接受。
        if (pl > s_particleLevel) {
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
        } else if (pl < s_particleLevel) {
            // 升档(配额变大): 即时补满 — 降档清场杀掉了存量, 按发射率
            // 慢慢回位在连续切档下永远追不上(实测循环切换高档只有~100/330
            // =风主"粒子只显示部分种类")。burst由GPU配额截断只补缺。
            ps->requestRefillBurst();
            if (particles::g_particleSystemFS)
                particles::g_particleSystemFS->requestRefillBurst();
        }
    } else if (tableValid) {
        // 恢复全量: 按orig表还原 (表有效=集合未重建)
        for (int i = 0; i < ps->getEmitterCount(); i++) {
            auto it = s_origMaxParticles.find(i);
            int orig = (it != s_origMaxParticles.end())
                           ? it->second
                           : ps->getEmitter(i).maxParticles;
            if (ps->getEmitter(i).maxParticles != orig)
                dbgPrint("[aqDiag] 还原全量: em[%d] type=%d %d→%d",
                         i, ps->getEmitter(i).type,
                         ps->getEmitter(i).maxParticles, orig);
            ps->getEmitter(i).maxParticles = orig;
        }
        // 恢复全量=升档: 同样即时补满
        ps->requestRefillBurst();
        if (particles::g_particleSystemFS)
            particles::g_particleSystemFS->requestRefillBurst();
    }
    // pl==0且表过期: 集合刚重建, 新发射器本就是原始配置 — 无需改写
    s_particleLevel = pl;
    s_appliedEpoch = ep;
}

// 粒子系统延迟就绪/重建时的档位重应用。
// setMode 可能早于粒子系统初始化(启动时应用持久化档位) — ps 为 null 时
// applyParticleLevel 只记了目标档; tick 里发现粒子系统已就绪(emitter>0)
// 但从未对当前集合应用过(s_appliedEpoch≠当前ep)则重应用一次。
// (#2281 I8) emitters 重建(sidecar 重载/场景重置/clear+重加)同样必须重
// 应用: 新 emitter 的 maxParticles=sidecar 原值, 幂等早退使降档缩放+清场
// 对新发射器永不生效 — xin S2 实测 active=300 恒饱和(预期38)的根因。
// 判据=emittersEpoch 与 s_appliedEpoch 失配(真实重建才触发, 杜绝旧实现
// 的陈旧lastEpoch误判→orig表毒化)。
void reapplyParticleLevelIfNeeded() {
    if (s_particleLevel == 0) return;
    auto *ps = particles::g_particleSystem;
    if (!ps || ps->getEmitterCount() == 0) return;
    const uint32_t ep = ps->emittersEpoch();
    if (ep == s_appliedEpoch && !s_origMaxParticles.empty()) return;
    dbgPrint("[aqDiag] 重应用触发: ep=%u applied=%u origEp=%u (real rebuild)",
             ep, s_appliedEpoch, s_origEpoch);
    for (int i = 0; i < ps->getEmitterCount(); i++)
        dbgPrint("[aqDiag]   em[%d] type=%d max=%d", i,
                 ps->getEmitter(i).type, ps->getEmitter(i).maxParticles);
    applyParticleLevel(s_particleLevel); // 表过期时内部自动重记+缩放+清场
    dbgPrint("[自适应画质] 粒子档位重应用(emittersEpoch=%u): %d/4\n",
             ep, s_particleLevel);
}

// ── 水波分辨率档位 ──────────────────────────────────────────────────────
// rippleResCap(): 0=不限制; 512; 256 (dx11_ripples 内部启发式默认可到1024)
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

// ── 幂等应用档位 ────────────────────────────────────────────────────────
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

    // 水波: L5→512 L6→256
    int rc = 0;
    if (lv >= 6) rc = 256;
    else if (lv == 5) rc = 512;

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

void applyLevel(int lv, double now) { applyLevelEx(lv, now, false); }

// 固定档位直接参数化 — 粒子倍率/水波cap/布料div/柔体div
//   低  = 粒子×1/8(最低3) 水波256 布料16 柔体32 阴影off
//   中  = 粒子×1/2(最低3) 水波512 布料÷2  柔体÷2  阴影off
//   高  = 全开(原始值)
void applyModeProfile() {
    double t = platformTimeNow();
    auto *ui = particles::g_particleUI;
    switch ((Mode)s_mode) {
        case Mode::None:
            // 特效全禁: 粒子渲染/更新/水波/布料柔体由 effectsDisabled() 旁路
            if (s_level != 0) applyLevelEx(0, t, true);
            // 清空全部活跃粒子(下一帧GL context内执行)
            if (ui) ui->requestKillAll();
            break;
        case Mode::Low:
            applyLevelEx(12, t, true); // 阴影off 粒子×1/8 水波256 布料16 柔体32
            break;
        case Mode::Mid:
            // L2 = 阴影off+粒子×1/2; 再单独覆盖水波512/布料÷2/柔体÷2
            applyLevelEx(2, t, true);
            if (s_origClothDiv == 0) s_origClothDiv = g_config.sbClothMeshDivisions;
            if (s_origSbDiv == 0) s_origSbDiv = g_config.sbMeshDivisions;
            setClothDiv(s_origClothDiv >> 1);
            setSbDiv(s_origSbDiv >> 1);
            s_rippleCap = 512;
            dbgPrint("[自适应画质] 特效:中 (阴影=off 粒子=×1/2 水波cap=512 布料div=%d 柔体div=%d)\n",
                     g_config.sbClothMeshDivisions, g_config.sbMeshDivisions);
            break;
        case Mode::High:
            applyLevelEx(0, t, true); // 全开=还原原始值(粒子×1)
            break;
        case Mode::Auto:
            // 还原全开基线, 由 tick 重新评估(EMA已有数据, 冷却后开始调整)
            applyLevelEx(0, t, true);
            s_lastDegradeT = -1e9;
            s_lastRecoverT = -1e9;
            s_emaAtLastDegrade = 0.0;
            s_ineffectiveDegrades = 0;
            s_degradeFuse = false; // 切换模式重置熔断
            break;
    }
}

} // namespace

// ============================================================================
// 公开接口
// ============================================================================
// (s_shadowOff 声明已上移至匿名namespace applyLevelEx 之前 — 档位唯一同步点)

void init(double targetFps, bool stressTest) {
    s_stress = stressTest;
    // 压测两阶段: 阶段1(5~20s)目标240fps(真机不可达)驱动全链降级;
    // 阶段2(20s后)目标切回60fps验证逐档恢复(见 tick)
    if (targetFps <= 1.0) targetFps = 60.0;
    if (s_stress) targetFps = 240.0;
    s_targetFrameMs = 1000.0 / targetFps;
    s_inited = true;
    s_emaFrameMs = s_targetFrameMs; // 从目标值起步, 避免启动期误判
    dbgPrint("[自适应画质] 启用 目标=%.0ffps%s\n",
             1000.0 / s_targetFrameMs, s_stress ? " (压测模式)" : "");
    applyModeProfile(); // 持久化的模式立即生效
}

bool shadowOff() {
    // 无档=特效全禁(含阴影); 其余按级别
    if ((Mode)s_mode == Mode::None) return true;
    return s_shadowOff;
}
int rippleResCap() {
    if ((Mode)s_mode == Mode::None) return 64; // 最低(实际不跑: shouldRun已旁路)
    return s_rippleCap;
}
bool active() { return s_level > 0; }
bool effectsDisabled() { return (Mode)s_mode == Mode::None; }

// 特效全禁时 MSAA 无意义(平面图片+quad, 无三角形边缘), 旁路 resolve
bool msaaOff() { return (Mode)s_mode == Mode::None; }
int mode() { return s_mode; }

int effectiveMode() {
    if ((Mode)s_mode != Mode::Auto) return s_mode;
    // Auto: 按降级级别映射等效渲染档 (跳变档 L2→Mid, L7→Low)
    if (s_level >= 7) return (int)Mode::Low;
    if (s_level >= 2) return (int)Mode::Mid;
    return (int)Mode::High;
}

// 等效渲染跳变档: 降到 L2/L7 时天空云RT/海洋档位等渲染成本大幅变化
// (effectiveMode 映射), 与链内微调档(纯阴影/粒子/水波)不同质。
static bool isRenderJumpLevel(int lv) { return lv == 2 || lv == 7; }
int currentLevel() {
    if ((Mode)s_mode == Mode::None) return kMaxLevel;
    return s_level;
}
float emaFrameMs() { return (float)s_emaFrameMs; }

// 无GPU(快速渲染模式)查询 — 信息栏特效开关按实际状态显示/禁切换。
// g_fastRenderMode 声明于 dx11_context.h(整体在 FCC_USE_DX11 内), GL 构建恒 false。
bool fastRenderBypass() {
#ifdef FCC_USE_DX11
    return ::g_fastRenderMode;
#else
    return false;
#endif
}
void setMeshDivHook(MeshDivHook hook) { s_meshHook = hook; }

void setMode(int m) {
    if (m < 0 || m > (int)Mode::Auto) m = (int)Mode::Auto;
    if (m == s_mode) return;
    s_mode = m;
    static const char* names[5] = {"无", "低", "中", "高", "自动"};
    dbgPrint("[aqDiag] setMode(%d %s) 入口 level=%d pLv=%d origN=%zu\n",
             m, names[m], s_level, s_particleLevel, s_origMaxParticles.size());
    applyModeProfile();
}

void tick(double /*frameSec*/, double curTime) {
    if (!s_inited) return;
#ifdef FCC_USE_DX11
    // 无GPU环境: 物理已全禁用, 无可降级
    if (::g_fastRenderMode) return;
#endif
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

    // 异常帧(窗口遮挡/系统休眠/断点): 丢弃不进EMA
    if (frameMs <= 0.0 || frameMs > 200.0) return;

    // 启动噪声治理 — 预加载器后台解码大图(DCT 6000x4000)会把主循环
    // 单帧拖到 100~220ms, EMA(τ≈0.5s)需数秒消化, 导致稳态误判过早降级。
    // 对 >3×目标 的帧降低权重(1/8), 尖峰仍可见但不再淹没稳态。
    double alpha = 1.0 / 30.0;
    if (frameMs > s_targetFrameMs * 3.0) alpha = 1.0 / 240.0;
    s_emaFrameMs += alpha * (frameMs - s_emaFrameMs);

    // 粒子系统延迟就绪 → 重应用档位(幂等, 成功一次后空转)
    reapplyParticleLevelIfNeeded();

    // ── 启动期快速降档通道 (#2233) ──
    // EMA(τ≈0.5s)在低帧率下需30+帧爬升(5fps≈6s), 叠加下方5s启动门禁
    // 与2.5s降档冷却 = 出图后GPU实时过载(4K全特效 sky+ocean 51ms/帧)
    // 掉帧持续5~8s才充分降档 — "出图后卡顿几秒"的根因。
    // 连续8帧>目标×1.6 视为实时过载(区别于解码尖峰: 后台解码大图是
    // 单帧100~220ms尖峰非连续慢), 立即降一档, 冷却1s。异常帧(>200ms)
    // 已被上方丢弃不进计数; EMA照常更新供稳态决策/面板显示。
    {
        static int s_overloadRun = 0;
        const bool autoMode = (Mode)s_mode == Mode::Auto;
        if (autoMode && frameMs > s_targetFrameMs * 1.6) {
            if (++s_overloadRun >= 8 && s_level < kMaxLevel &&
                !s_degradeFuse &&
                (curTime - s_lastDegradeT) > 1.0) {
                s_overloadRun = 0;
                s_lastDegradeT = curTime;
                s_lastRecoverT = curTime - 4.0;
                s_emaAtLastDegrade = s_emaFrameMs;
                s_ineffectiveDegrades = 0;
                dbgPrint("[自适应画质] 启动快速降档: 连续过载(EMA %.1fms "
                         "目标%.1fms) L%d→L%d\n",
                         s_emaFrameMs, s_targetFrameMs, s_level, s_level + 1);
                applyLevel(s_level + 1, curTime);
            }
        } else {
            s_overloadRun = 0;
        }
    }
    // 压测两阶段: 阶段1(前20s)目标240fps驱动全链降级;
    //            阶段2(20s后)目标切回60fps → 帧率远超目标 → 验证逐档恢复
    bool stressPhase1 = s_stress && curTime < 20.0;
    if (s_stress)
        s_targetFrameMs = stressPhase1 ? (1000.0 / 240.0) : (1000.0 / 60.0);

    bool tooSlow = s_emaFrameMs > s_targetFrameMs * 1.08;
    // 恢复条件: EMA低于目标×0.85时升档 — 60Hz核显/4K合成下EMA稳态可达
    // 15~17ms, ×0.72(=12ms)不可达会导致降档后永不恢复; 与降档阈值(×1.08)
    // 之间保留迟滞带(升15%/降18%)防升降抖动。
    bool fastEnough = s_emaFrameMs < s_targetFrameMs * 0.85;

    // 启动5秒内不动作(加载/首图/异步初始化期帧时长噪声大)
    if (curTime < 5.0) return;

    // #7822: 固定档位(无/低/中/高)时冻结自动决策(EMA照常更新供hover显示)
    if ((Mode)s_mode != Mode::Auto) return;

    // 压测阶段1降级冷却缩短到1s(快速走完降级链)
    double degradeCooldown = s_stress ? 1.0 : 2.5;

    // 诊断: 每秒打印一次EMA (仅压测模式)
    static double s_lastDiag = 0.0;
    if (s_stress && curTime - s_lastDiag >= 1.0) {
        s_lastDiag = curTime;
        dbgPrint("[自适应画质] ema=%.2fms target=%.2fms tooSlow=%d L=%d\n",
                 s_emaFrameMs, s_targetFrameMs, (int)tooSlow, s_level);
    }

    if (tooSlow && !s_degradeFuse && s_level < kMaxLevel &&
        (curTime - s_lastDegradeT) > degradeCooldown) {
        // 降级有效性检测 — 上次降级已生效(超过1个EMA时间常数)且本次
        // EMA相对上次降级时改善<3% → 瓶颈在降级链之外(如4K DComp合成/核显
        // Present), 继续降级只损失画质不涨帧。连续2次无效→熔断+回退一级。
        // (#2316) 等效渲染跳变档(L2→Mid/L7→Low渲染)除外: 天空云RT/海洋
        // 档位成本大幅变化, EMA需更长时间收敛, 且改善通常远超3%。
        if (s_emaAtLastDegrade > 0.0 &&
            (curTime - s_lastDegradeT) > 1.0 &&
            !isRenderJumpLevel(s_level) &&
            s_emaFrameMs > s_emaAtLastDegrade * 0.97) {
            s_ineffectiveDegrades++;
            if (s_ineffectiveDegrades >= 2) {
                // (#2316) 回退不越过跳变档: L2/L7 回退会把天空/海洋渲染
                // 成本跳回高档, 帧率立刻恶化 — 白损画质无收益, 保持当前档。
                const bool rollback = s_level > 0 && !isRenderJumpLevel(s_level);
                dbgPrint("[自适应画质] 降级无效(EMA %.2f→%.2fms 无改善, 瓶颈在降级链外), "
                         "熔断降级%s L%d\n",
                         s_emaAtLastDegrade, s_emaFrameMs,
                         rollback ? "并回退一级" : "(跳变档保持)", s_level);
                s_ineffectiveDegrades = 0;
                s_degradeFuse = true; // 熔断: 不再自动降级(防L(n)↔L(n-1)震荡)
                s_lastRecoverT = curTime;
                s_lastDegradeT = curTime;
                if (rollback) {
                    applyLevel(s_level - 1, curTime);
                }
                return;
            }
        } else {
            s_ineffectiveDegrades = 0; // 有效降级: 清零
        }
        s_lastDegradeT = curTime;
        // 升档后必须重新过冷却才能再降(防升降抖动)
        s_lastRecoverT = curTime - 4.0;
        s_emaAtLastDegrade = s_emaFrameMs;
        applyLevel(s_level + 1, curTime);
    } else if ((!s_stress || !stressPhase1) && fastEnough && s_level > 0 &&
               (curTime - s_lastRecoverT) > 8.0 &&
               (curTime - s_lastDegradeT) > 4.0) {
        s_lastRecoverT = curTime;
        s_emaAtLastDegrade = 0.0; // 恢复后重置有效性基准
        s_ineffectiveDegrades = 0;
        // EMA回到快区间 → 场景已变(切图/GPU空闲), 解除熔断
        if (s_degradeFuse && s_emaFrameMs < s_targetFrameMs * 0.80) {
            s_degradeFuse = false;
            dbgPrint("[自适应画质] EMA=%.2fms 显著改善, 解除降级熔断\n", s_emaFrameMs);
        }
        applyLevel(s_level - 1, curTime);
    } else if (s_degradeFuse && tooSlow) {
        // 熔断期间帧时长再次显著恶化(如新图物理重建/粒子启动) → 解除熔断允许再降
        if (s_emaFrameMs > s_targetFrameMs * 1.5) {
            s_degradeFuse = false;
            s_ineffectiveDegrades = 0;
            s_emaAtLastDegrade = 0.0;
            dbgPrint("[自适应画质] EMA=%.2fms 显著恶化, 解除降级熔断\n", s_emaFrameMs);
        }
    }
}

// 柔体渲染网格密度 pending (公开接口 — 匿名namespace外的包装)
int pendingSbMeshDiv() { return s_pendingSbMeshDiv; }
void clearPendingSbMeshDiv() { s_pendingSbMeshDiv = 0; }

// 诊断快照(性能面板) — 熔断/无效降级/EMA基准/目标帧时长
DiagState diagState() {
    DiagState d;
    d.level = s_level;
    d.degradeFuse = s_degradeFuse;
    d.ineffectiveDegrades = s_ineffectiveDegrades;
    d.emaAtLastDegrade = s_emaAtLastDegrade;
    d.targetFrameMs = s_targetFrameMs;
    d.particleLevel = s_particleLevel;
    d.rippleCap = s_rippleCap;
    return d;
}

} // namespace aq
