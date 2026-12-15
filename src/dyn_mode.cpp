// ============================================================================
// dyn_mode.cpp — 动态模式实现 (#3443)
//
// 状态源 = g_config.dynamicMode(持久化)。门控查询为纯函数(读档位)。
// 触发帧跟踪: 缩放静定(100ms稳定边沿)/天气参数代数变化/昼夜间隔到期,
// 主循环每帧 note* 置位, consumeTrigger 读取(不清), endFrame 统一清除。
// ============================================================================
#include "dyn_mode.h"

#include "config.h"
#include "settings_ui.h" // applyFpsMode / settingsSave

#include <algorithm>
#include <cmath> // std::abs(float) 缩放静定判据

namespace dynmode {

namespace {
// 缩放静定门槛(秒): showScale 稳定≥此值产生一次静定边沿 (#3443: 100ms)
constexpr double kZoomSettleSec = 0.1;
constexpr float kZoomChangeEps = 1e-4f;

// ── 触发源标志(主循环 note* 置位; consumeTrigger 读; endFrame 清) ──
bool s_paramChanged = false;
bool s_zoomSettled = false;
bool s_dayNightTick = false;

// ── 缩放静定跟踪 ──
float s_lastZoomScale = -1.0f;
double s_zoomLastChangeT = -1e9;
bool s_zoomLatched = false; // 本次静定已触发(防重复), 缩放再变化时复位

uint64_t s_lastParamsGen = 0;
} // namespace

void init() {
    int m = g_config.dynamicMode;
    if (m < (int)Mode::Static || m > (int)Mode::Dynamic) m = (int)Mode::Dynamic;
    g_config.dynamicMode = m;
    s_lastParamsGen = 0;
    s_lastZoomScale = -1.0f;
    s_zoomLatched = false;
    s_paramChanged = s_zoomSettled = s_dayNightTick = false;
    // (#16890) 启动即静态/节能档: 立即运行时强制垂直同步(见 enforceFpsOverride)
    enforceFpsOverride();
}

int mode() { return g_config.dynamicMode; }

void setMode(int m) {
    if (m < (int)Mode::Static || m > (int)Mode::Dynamic) m = (int)Mode::Dynamic;
    if (m == g_config.dynamicMode) return;
    g_config.dynamicMode = m;
    // (#16890风主令) 静态/节能档: 运行时强制垂直同步(不持久化 — 只改派生
    // 字段 vsync/maxFps, fpsMode 用户原值保持不动); 切回动态档: applyFpsMode
    // 按用户 fpsMode 重派生 = 恢复原设置。主循环每帧 enforceFpsOverride 重申。
    if (!isDynamic())
        enforceFpsOverride();
    else
        applyFpsMode(g_config.fpsMode);
    settingsSave();
}

const char* modeName(int m) {
    switch (m) {
        case (int)Mode::Static: return "静态";
        case (int)Mode::Eco:    return "节能";
        default:                return "动态";
    }
}

bool isStatic()   { return g_config.dynamicMode == (int)Mode::Static; }
bool isEco()      { return g_config.dynamicMode == (int)Mode::Eco; }
bool isDynamic()  { return g_config.dynamicMode == (int)Mode::Dynamic; }

bool timeSecAnimates()    { return isDynamic(); }
bool oceanSkyGated()      { return !isDynamic(); } // 静态/节能: 仅触发帧
bool allEffectsGated()    { return isStatic(); }   // 仅静态: 粒子/水波也仅触发帧
bool clothGated()         { return isStatic(); }   // (#3444) 仅静态: 禁用全图动感(运行时旁路, 不改clothEnabled; 节能/动态逐帧照常跑)
bool sbGated()            { return isStatic(); }   // (#3444) 仅静态: 局部物理不更新, 相关设置显示未启用且禁用(不改sbEnabled)
bool lineFxUpdateGate() {
    if (!isStatic()) return true;                       // 动态/节能: 逐帧(#3446风主令: 节能与动态模式效果一致, 移除30fps节流)
    return s_paramChanged;                              // 静态: 不更新(拖拽/缩放/昼夜tick均不驱动), 仅参数变化放行一帧
}
bool particlesSkipFadeIn(){ return isStatic(); }
// (#16890风主令) 静态/节能档: 运行时强制垂直同步+隐藏FPS显示(信息栏FPS段
// +设置窗FPS组)。不持久化: fpsMode 用户原值不动, 切回动态档恢复原设置。
bool fpsModeForcedVsync() { return !isDynamic(); }

// (#16890) 强制落地(幂等): 只写派生字段 vsync/maxFps(config.h: 不独立持久化),
// fpsMode(持久化字段)保持用户原值 → 落盘/重载不受影响。动态档不动 — 用户
// fpsMode 派生在切档瞬间由 setMode 恢复, 每帧重申会把用户非vsync档也覆盖。
void enforceFpsOverride() {
    if (!fpsModeForcedVsync()) return;
    g_config.vsync = true;
    g_config.maxFps = 1000;
}

double dayNightIntervalSec() {
    if (isStatic()) return 5.0;
    if (isEco())    return 1.0;
    return 0.0; // 动态: 逐帧连续
}

// ── 触发帧跟踪 ────────────────────────────────────────────────────────────
void noteZoomScale(float showScale, double nowSec) {
    if (s_lastZoomScale < 0.0f ||
        std::abs(showScale - s_lastZoomScale) > kZoomChangeEps) {
        // 缩放变化: 重置静定计时, 解除静定锁存
        s_lastZoomScale = showScale;
        s_zoomLastChangeT = nowSec;
        s_zoomLatched = false;
        return;
    }
    // 稳定≥门槛且未触发过 → 产生一次静定边沿
    if (!s_zoomLatched && (nowSec - s_zoomLastChangeT) >= kZoomSettleSec) {
        s_zoomSettled = true;
        s_zoomLatched = true;
    }
}

void noteParamsGen(uint64_t gen) {
    if (gen != s_lastParamsGen) {
        s_lastParamsGen = gen;
        s_paramChanged = true;
    }
}

void noteDayNightTick() { s_dayNightTick = true; }

bool consumeTrigger() {
    if (isDynamic()) return true; // 动态档无门控, 恒可更新
    // 昼夜间隔 tick 不驱动 timeSec: 海洋/云/星空仅参数变化/缩放静定触发更新;
    // 昼夜钟(g_cycleT)独立按1s/5s步进(天空光照每帧渲染照常更新)。
    return s_paramChanged || s_zoomSettled;
}

bool consumeRenderTrigger() {
    if (isDynamic()) return true;
    // (#3443) 渲染级触发: 昼夜 tick 计入 — 缓存类特效(pfx前缀缓存/海洋区域
    // 缓存)须按新光照重渲染重捕获; timeSec/仿真相位仍由 consumeTrigger 门控
    // (昼夜 tick 不推进波形/云图案相位, 只更新光照)。
    return s_paramChanged || s_zoomSettled || s_dayNightTick;
}

void endFrame() {
    s_paramChanged = s_zoomSettled = s_dayNightTick = false;
}

} // namespace dynmode