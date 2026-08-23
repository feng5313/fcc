// ============================================================================
// adaptive_quality.cpp — #7817 弱GPU自适应画质实现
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

#ifdef _WIN32
#include "photo_editor/editor.h" // isEditorActive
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

// 原始值记录(首次降级时抓取, 恢复精确还原)
int s_origClothDiv = 0;
int s_origSbDiv = 0;
std::unordered_map<int, int> s_origMaxParticles; // emitterId → 原始 maxParticles

// ── 粒子降级 ────────────────────────────────────────────────────────────
// 面板开着时 particle_ui.renderUI 每帧用 particleCount_ 覆盖写 maxParticles,
// 直接改 emitter 会被面板覆盖 → 面板可见时跳过粒子档位。
bool particlePanelVisible() {
    return particles::g_particleUI && particles::g_particleUI->isUIVisible();
}

void applyParticleLevel(int pl) {
    if (pl == s_particleLevel) return;
    auto *ps = particles::g_particleSystem;
    if (!ps) { s_particleLevel = pl; return; }

    if (pl > s_particleLevel && s_particleLevel == 0) {
        // 首次降级: 记录原始值
        s_origMaxParticles.clear();
        for (int i = 0; i < ps->getEmitterCount(); i++)
            s_origMaxParticles[i] = ps->getEmitter(i).maxParticles;
    }
    static const float kMul[4] = {1.0f, 0.5f, 0.25f, 0.125f};
    if (!particlePanelVisible()) {
        for (int i = 0; i < ps->getEmitterCount(); i++) {
            auto it = s_origMaxParticles.find(i);
            int orig = (it != s_origMaxParticles.end()) ? it->second
                                                        : ps->getEmitter(i).maxParticles;
            int want = std::max((int)std::lround(orig * kMul[pl]), 3);
            ps->getEmitter(i).maxParticles = want;
        }
    }
    s_particleLevel = pl;
}

// ── 水波分辨率档位 ──────────────────────────────────────────────────────
// rippleResCap(): 0=不限制; 512; 256 (dx11_ripples 内部启发式默认可到1024)
int s_rippleCap = 0;

// ── 网格密度档位 ────────────────────────────────────────────────────────
// 布料(全图布料 sbClothMeshDivisions, 最低16) / 柔体(sbMeshDivisions, 最低32)
void setClothDiv(int div) {
    int d = std::max(div, 16);
    if (g_config.sbClothMeshDivisions != d) g_config.sbClothMeshDivisions = d; // 触发rebuild快照
}
void setSbDiv(int div) {
    int d = std::max(div, 32);
    if (g_config.sbMeshDivisions != d) {
        g_config.sbMeshDivisions = d; // rebuild 用
        if (s_meshHook) s_meshHook(d); // 渲染网格同步重建
    }
}

// ── 幂等应用档位 ────────────────────────────────────────────────────────
void applyLevel(int lv, double now) {
    lv = std::clamp(lv, 0, kMaxLevel);
    if (lv == s_level) return;
    int prev = s_level;
    s_level = lv;

    // 阴影: L1 off, L0 on
    bool wantShadowOff = lv >= 1;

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
             wantShadowOff ? "off" : "on", pl, rc,
             g_config.sbClothMeshDivisions, g_config.sbMeshDivisions,
             now);
}

} // namespace

// ============================================================================
// 公开接口
// ============================================================================
static bool s_shadowOff = false;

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
}

bool shadowOff() { return s_shadowOff; }
int rippleResCap() { return s_rippleCap; }
bool active() { return s_level > 0; }
void setMeshDivHook(MeshDivHook hook) { s_meshHook = hook; }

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

    // EMA平滑 (τ≈0.5s @30帧窗口)
    double alpha = 1.0 / 30.0;
    s_emaFrameMs += alpha * (frameMs - s_emaFrameMs);

    // 压测两阶段: 阶段1(前20s)目标240fps驱动全链降级;
    //            阶段2(20s后)目标切回60fps → 帧率远超目标 → 验证逐档恢复
    bool stressPhase1 = s_stress && curTime < 20.0;
    if (s_stress)
        s_targetFrameMs = stressPhase1 ? (1000.0 / 240.0) : (1000.0 / 60.0);

    bool tooSlow = s_emaFrameMs > s_targetFrameMs * 1.08;
    bool fastEnough = s_emaFrameMs < s_targetFrameMs * 0.72;

    // 启动5秒内不动作(加载/首图/异步初始化期帧时长噪声大)
    if (curTime < 5.0) return;

    // 压测阶段1降级冷却缩短到1s(快速走完降级链)
    double degradeCooldown = s_stress ? 1.0 : 2.5;

    // 诊断: 每秒打印一次EMA (仅压测模式)
    static double s_lastDiag = 0.0;
    if (s_stress && curTime - s_lastDiag >= 1.0) {
        s_lastDiag = curTime;
        dbgPrint("[自适应画质] ema=%.2fms target=%.2fms tooSlow=%d L=%d\n",
                 s_emaFrameMs, s_targetFrameMs, (int)tooSlow, s_level);
    }

    if (tooSlow && s_level < kMaxLevel &&
        (curTime - s_lastDegradeT) > degradeCooldown) {
        s_lastDegradeT = curTime;
        // 升档后必须重新过冷却才能再降(防升降抖动)
        s_lastRecoverT = curTime - 4.0;
        applyLevel(s_level + 1, curTime);
        s_shadowOff = (s_level >= 1);
    } else if ((!s_stress || !stressPhase1) && fastEnough && s_level > 0 &&
               (curTime - s_lastRecoverT) > 8.0 &&
               (curTime - s_lastDegradeT) > 4.0) {
        s_lastRecoverT = curTime;
        applyLevel(s_level - 1, curTime);
        s_shadowOff = (s_level >= 1);
    }
}

} // namespace aq
