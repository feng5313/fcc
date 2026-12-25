// ============================================================================
// weather_system.cpp — 天气/天空/海洋 共享参数与状态实现
//
// 依赖方向: weather_system (无渲染) ← dx11_sky / dx11_ocean / weather_panel;
//   per-image 持久化经 curve.cpp OverlayState.imageWeather ("weather" JSON节)。
// ============================================================================
#include "weather_system.h"

#include <atomic>
#include <cmath>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <algorithm>
#include <memory>
#include <string>
#include <vector>
#include <mutex>

#include <nlohmann/json.hpp>

#include "config.h"
#include "dyn_mode.h"          // 动态模式门控(#3443: 昼夜间隔/timeSec冻结)
#include "env.h"
#include "log.h"
#include "platform_time.h"
#include "viewer.h"          // g_viewer.screenW/H — 天气粒子发射几何 (#9642)

extern ViewerState g_viewer;

#include "fx_curve_mask.h"   // 地平线自动解析 (天空/水面 mask bounds)
#include "curve.h"           // hasSkySurfaceCurves — 天空特效开关派生 (#9750)
#include "particle/particle_system.h"   // 天气→粒子联动 (#9632)
#include "softbody_render.h"            // 微风/声浪原始力getter (#2441)
#include "dx11_context.h"               // g_fastRenderMode
#include "adaptive_quality.h"           // effectsDisabled(): 特效级别=无 #10189
#include <random>

// g_overlay (curve.cpp 定义) — 仅主线程访问 (面板/frameUpdate/load)
struct OverlayState;
extern OverlayState g_overlay;

// per-image 桥 (curve.cpp 定义; 全局作用域 — 勿置于 namespace weather 内)
bool weatherLoadFromOverlay(const std::string& path);
bool weatherSaveToOverlay(const std::string& path, const std::string& jsonStr);
std::string weatherCurrentImage();
extern void settingsSave();   // settings_ui.cpp: 全局 config 落盘

namespace weather {

namespace {

// (#3296/refine3 项9a) Params 快照原子交换: env setter(Lua/RPC 线程)跨线程
// 写 vs 渲染线程读=数据竞争+多字段不一致视图 → 写侧互斥拷贝-改-原子发布;
// 读侧 thread_local 持有快照(shared_ptr 保活, 引用在本线程下次调用前有效)
static std::mutex g_paramsWriteMx;
static std::shared_ptr<const Params> g_snap = std::make_shared<const Params>();
static std::atomic<uint64_t> g_publishGen{0};   // 发布代数(面板提交冲突检测)
State g_state;
float g_cycleT = -1.0f;            // autoCycle 运行钟(小时): ≥0 有效, -1=待播种。
                                   // 循环只推进本钟(派生进 State::timeOfDay),
                                   // 永不写 params.timeOfDay — 用户手设/落盘恒不被循环改动
double g_lastSaveCheck = 0.0;
std::string g_lastSavedJson;   // 与磁盘一致的最后序列化串 (变更检测)
bool g_liveApply = false;      // #2133 实时天气接管: weather.lua 应用期间
                               // per-image 落盘抑制(实时值=运行期覆盖,
                               // 关闭恢复用户值后解除 → 磁盘恒为手设)

float clampf(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }
float smoothstepf(float e0, float e1, float x) {
    float t = clampf((x - e0) / (e1 - e0), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

// Kasten-Young 简化气团 (与 shader skAirMass 同式)
float airMass(float cosZenith) {
    float c = cosZenith > -0.999f ? cosZenith : -0.999f;
    float t = 1.0f - c * c;
    if (t < 0.01f) t = 0.01f;
    return 1.0f / (c + 0.075f * powf(t, -1.253f) * 0.5f + 0.05f);
}

// 太阳方位/仰角 → 世界方向 (+Y上, +Z视线中心; 方位绕Y从+Z起向+X)
void yawElevToDir(float yawDeg, float elevDeg, float out[3]) {
    float yaw = yawDeg * 3.14159265f / 180.0f;
    float elev = elevDeg * 3.14159265f / 180.0f;
    out[0] = sinf(yaw) * cosf(elev);
    out[1] = sinf(elev);
    out[2] = cosf(yaw) * cosf(elev);
}

// Kasten-Young 气团 — 与 sky_common.hlsl skAirMass 严格同式 (#2675)
float airMassKY(float cosZenith) {
    float zDeg = acosf(clampf(cosZenith, -1.0f, 1.0f)) * 57.29578f;
    float denom = cosZenith + 0.50572f * powf(fmaxf(96.07995f - zDeg, 1.5f), -1.6364f);
    return 1.0f / fmaxf(denom, 0.02f);
}

} // namespace

const Params& params() {
    static thread_local std::shared_ptr<const Params> t_hold;
    t_hold = std::atomic_load(&g_snap);
    return *t_hold;
}
void mutateParams(const std::function<void(Params&)>& f) {
    std::lock_guard<std::mutex> lk(g_paramsWriteMx);
    Params p(*g_snap);
    f(p);
    std::atomic_store(&g_snap,
                      std::make_shared<const Params>(std::move(p)));
    g_publishGen.fetch_add(1, std::memory_order_relaxed);
}
uint64_t paramsPublishGen() {
    return g_publishGen.load(std::memory_order_relaxed);
}
const State& state() { return g_state; }

// ---- 大气同源标定 (常数与 sky_common.hlsl skTauAerosol/skPathCap 一致) ----
float tauAerosol(float turbidity) {
    return 0.030f * powf(fmaxf(turbidity, 0.0f), 1.3f);
}
// 地外天体能见度: 点源对比消光 τM×8 ×气团(封顶6.5) — 低仰角先熄, 浊度
// 拉满(τM0.6)时 e^{-8·0.6·am}→全灭 (#12675 风主令)
float astroVisibility(float turbidity, float dirY) {
    float am = fminf(airMassKY(fmaxf(dirY, 0.02f)), 6.5f);
    return expf(-tauAerosol(turbidity) * 8.0f * am);
}
// 浑浊对整体天空光照的衰减: 雾霾吸光压暗环境光 (turb2≈0.90 / 6≈0.48 / 10≈0.41)
float hazeAmbientMul(float turbidity) {
    return expf(-tauAerosol(turbidity) * 1.5f);
}

// 用户手设时刻唯一写入口: 持久化基线 + 运行钟同步 (autoCycle 立即从新时刻继续)
void setTimeOfDay(float t) {
    if (t < 0.0f) t = 0.0f;
    if (t >= 24.0f) t -= 24.0f * floorf(t / 24.0f);
    mutateParams([&](Params& p) { p.timeOfDay = t; });
    g_cycleT = t;   // autoCycle 关闭时帧循环会复位本钟, 无副作用
}

// #13708-3 (风主令: 拖动期间不应该更新系统缩略图): 拖动天球期间参数持续
// 变化, 若照常落盘 → saveToJson 每次强制缩略图重生成 = 卡死风暴。
// 拖动时刻标记, autoSaveIfChanged 静默期跳过, 静止后统一落盘一次。
static double g_lastSkyDragT = -1e9;

// #3029 天空拖动系统活跃 (最近 1.5s 内有 dragSun/dragStars/dragSkyTime 调用;
// 与 autoSaveIfChanged 静默窗同阈同源) — dx11_sky 据此区分连续拖动/离散编辑
bool skyDragActive(double now) {
    return now - g_lastSkyDragT < 1.5;
}

// #2762 白天右键拖动太阳 (input_handler 调用): 水平 dx=方位角增量。
// 灵敏度基准 (风主令): 水平拖动一图宽 (dispW) = 太阳方位转整轮 360°。
// #3029: 垂直分量已移交 dragSkyTime (24h 时间轮回) — 旧高度反解在日出/
// 日落线卡死无法跨昼夜, 时间轮回下太阳沿弧线连续沉升, 昼夜平滑切换。
void dragSun(float dxPx, float dispW) {
    if (dispW < 1.0f) return;
    mutateParams([&](Params& p) {
        p.sunAzimuth += dxPx * (360.0f / dispW);   // 拖右=太阳右移 (yaw+)
        p.sunAzimuth -= 360.0f * floorf(p.sunAzimuth / 360.0f);   // wrap [0,360)
    });
    g_lastSkyDragT = platformGetTime();
}

// #3029 (风主令) 垂直拖动=24小时轮回: 右键上下拖动平滑切换白天和星空。
// 拖下=时间前进, 一屏高 (dispH) = 整轮回 24h。走 setTimeOfDay →
// autoCycle/面板滑条/天色/星亮/光照全随时刻连续渐变 (渲染量均为 tod
// 周期函数, wrap 无跳变)。太阳方位冻结补偿 (同旧 dragSun 反解式):
// az 反向抵消 t 漂移引起的 yaw 变化 = 拖动中太阳只沿垂直弧线移动。
// 夜晚与 dragStars 叠加: 星空跟手转动 + 时间同步变化 (风主令)。
void dragSkyTime(float dyPx, float dispH) {
    if (dispH < 1.0f) return;
    const float t = g_state.timeOfDay;   // 生效时刻 (autoCycle=运行钟)
    float tNew = t + dyPx * (24.0f / dispH);   // 拖下=时间前进
    while (tNew >= 24.0f) tNew -= 24.0f;
    while (tNew < 0.0f) tNew += 24.0f;
    const float yawOld = (t - 12.0f) / 12.0f * 180.0f
                       + (params().sunAzimuth - 180.0f);
    float az = yawOld - (tNew - 12.0f) / 12.0f * 180.0f + 180.0f;
    az -= 360.0f * floorf(az / 360.0f);   // wrap [0,360)
    setTimeOfDay(tNew);
    mutateParams([&](Params& p) { p.sunAzimuth = az; });
    g_lastSkyDragT = platformGetTime();
}

// #2762 夜晚右键拖动星空: starYaw/starPitch 增量 — dx11_sky 天球旋转矩阵
// 左乘 Ru=RotX(pitch)·RotY(yaw), 星空/银河整体随指针转动。灵敏度同太阳:
// 水平拖一图宽 = 星空转整轮 360°。垂直分量与 dragSkyTime 叠加 (#3029):
// 星空跟手转动同时时间轮回 (昼夜切换)。g_lastSkyDragT 静默 (前述
// #13708-3 缩略图风暴)。
void dragStars(float dxPx, float dyPx, float dispW) {
    if (dispW < 1.0f) return;
    mutateParams([&](Params& p) {
        const float degPerPx = 360.0f / dispW;   // 一图宽=整轮 (与太阳同基准)
        p.starYaw += dxPx * degPerPx;            // +=图案右移
        p.starPitch += dyPx * degPerPx;          // +=图案下移
        if (p.starYaw > 180.0f) p.starYaw -= 360.0f;
        if (p.starYaw < -180.0f) p.starYaw += 360.0f;
        p.starPitch = (std::min)((std::max)(p.starPitch, -85.0f), 85.0f);
    });
    g_lastSkyDragT = platformGetTime();
}

// #2793 天球旋转矩阵唯一实现 (原 dx11_sky.cpp 内联构造迁出; 星场/行星/
// 月亮/星座连线共球同源消费, 消除双份实现漂移可能):
//   R = Ru(starYaw/starPitch)·A(theta(tod))·M0(纬35°基变换)
// 星场采样域 rq = R·rd (ps_sky rotM=本矩阵行), 恒星世界方向 = Rᵀ·sd
void celestialRotMatrix(float tod, float R[3][3], float R0Out[3][3]) {
    const float lat = 35.0f * 3.14159265f / 180.0f;
    const float sL = sinf(lat), cL = cosf(lat);
    const float M0[3][3] = { { 1, 0, 0 },
                             { 0, cL, sL },
                             { 0, sL, -cL } };
    const float wx = 0.0f, wy = sL, wz = -cL;      // 世界天轴(北天极)
    // 天球RA相位: θ = tod 连续函数 (24h周期, ×0.3角速度; Δ=0.5h tod24银河入画标定)
    float dtod = tod - 23.5f;
    if (dtod > 12.0f) dtod -= 24.0f;
    if (dtod < -12.0f) dtod += 24.0f;
    const float theta = -2.0f * 3.14159265f
                      - 0.3f * 2.0f * 3.14159265f / 24.0f * dtod;
    const float c = cosf(theta), s = sinf(theta), t = 1.0f - c;
    const float A[3][3] = {
        { c + wx * wx * t,      wx * wy * t - wz * s, wx * wz * t + wy * s },
        { wy * wx * t + wz * s, c + wy * wy * t,      wy * wz * t - wx * s },
        { wz * wx * t - wy * s, wz * wy * t + wx * s, c + wz * wz * t      },
    };
    float R0[3][3];
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++)
            R0[i][j] = A[i][0] * M0[0][j] + A[i][1] * M0[1][j] + A[i][2] * M0[2][j];
    if (R0Out) memcpy(R0Out, R0, sizeof(R0));
    memcpy(R, R0, sizeof(R0));
    // 用户拖转 Ru=RotX(pitch)·RotY(yaw) 世界系左乘 (与 dragStars 增量对应)
    const Params& p = params();
    if (p.starYaw != 0.0f || p.starPitch != 0.0f) {
        const float cy = cosf(p.starYaw * 3.14159265f / 180.0f);
        const float sy = sinf(p.starYaw * 3.14159265f / 180.0f);
        const float cp = cosf(p.starPitch * 3.14159265f / 180.0f);
        const float sp = sinf(p.starPitch * 3.14159265f / 180.0f);
        const float Ru[3][3] = {   // RotX(p)·RotY(y): 先绕Y(方位)再绕X(俯仰)
            { cy, 0.0f, sy },
            { sp * sy, cp, -sp * cy },
            { -cp * sy, sp, cp * cy },
        };
        float RuR[3][3];
        for (int i = 0; i < 3; i++)
            for (int j = 0; j < 3; j++)
                RuR[i][j] = Ru[i][0] * R0[0][j] + Ru[i][1] * R0[1][j] + Ru[i][2] * R0[2][j];
        memcpy(R, RuR, sizeof(RuR));
    }
}

// #2762 滚轮缩放天体盘 (input_handler 悬停调用): body 1=太阳/2=月亮;
// 步进=像素 (Shift=1px), px→度 基准=图片显示高对应 fovV (与天体屏幕渲染
// 尺寸同源 → 滚一格盘直径恰增减该像素数); 域 0.2~30 度。
void zoomSkyBody(int body, int dir, float stepPx, float dispH) {
    if (dir == 0 || dispH < 1.0f) return;
    if (body != 1 && body != 2) return;
    const float fovDeg = params().fovVRad() * 57.2957795f;
    const float dDeg = dir * (std::max)(stepPx, 0.1f) * fovDeg / dispH;
    mutateParams([&](Params& p) {
        float& dst = (body == 1) ? p.sunDiskSize : p.moonDiskSize;
        dst = (std::min)((std::max)(dst + dDeg, 0.2f), 30.0f);
    });
}

// ---------------------------------------------------------------------------
// (#15896) cloudCoverageRatio ↔ cloudCoverage 实测标定映射
// ---------------------------------------------------------------------------
// 旧语义 wc=cov·wb 的面积响应 S 形极陡 (GPU 实测: debug-server 渲染差分, 正午/
// 默认云几何/wind=0/evolve=0/dome 重建完成口径, 云判据=蓝优势度下降|强压暗):
//   cov 0.09→3% / 0.11→12% / 0.135→30% / 0.16→48% / 0.22→85% / 0.28→95%
//   / cov≥0.55 面积饱和≈满铺 — 旧滑条 0~1 的有效区间只有前 20% (语义不明根源)。
// 表 {ratio, cov} = 实测 A(cov) 的逆映射:
//   诚实段 ratio≤0.95: 滑条值 = 真实天空面积分数 (实测面积, 全档误差<2%);
//   尾段 ratio>0.95: 面积已满铺 (A≈1), cov 0.28→1.0 保留给风暴加浓 (密度/暗幕/
//   粒子 humidity/stormF 链全表达域可达), 实测面积恒≥滑条值 — 语义不夸大。
// 映射只动 CPU 写入口, shader/dx11_sky/粒子消费代码零改动, 云层特征不变。
// 标定条件=默认云几何参数 (云底600m/厚1600m/密度0.8), 他档下为近似单调映射。
static const float s_covRatioMap[][2] = {   // {ratio, cov} 两列均严格单调
    {0.000f, 0.000f}, {0.004f, 0.070f}, {0.012f, 0.080f}, {0.029f, 0.090f},
    {0.065f, 0.100f}, {0.121f, 0.110f}, {0.151f, 0.115f}, {0.221f, 0.125f},
    {0.261f, 0.130f}, {0.300f, 0.135f}, {0.340f, 0.140f}, {0.378f, 0.145f},
    {0.480f, 0.160f}, {0.546f, 0.170f}, {0.582f, 0.175f}, {0.693f, 0.190f},
    {0.760f, 0.200f}, {0.847f, 0.220f}, {0.903f, 0.240f}, {0.919f, 0.250f},
    {0.942f, 0.270f}, {0.950f, 0.280f},
    // 尾段: 满铺后风暴加浓 (面积≈1, 密度/暗度随 cov 上升)
    {0.960f, 0.330f}, {0.970f, 0.420f}, {0.980f, 0.550f}, {0.990f, 0.750f},
    {1.000f, 1.000f},
};
static const int kCovRatioN =
    (int)(sizeof(s_covRatioMap) / sizeof(s_covRatioMap[0]));

// 表正查: x=列0(ratio) → y=列1(cov); 二分 + 线性
static float covRatioLookup(float ratio) {
    ratio = clampf(ratio, 0.0f, 1.0f);
    if (ratio <= s_covRatioMap[0][0]) return s_covRatioMap[0][1];
    if (ratio >= s_covRatioMap[kCovRatioN - 1][0]) return s_covRatioMap[kCovRatioN - 1][1];
    int lo = 0, hi = kCovRatioN - 1;
    while (hi - lo > 1) {
        int mid = (lo + hi) / 2;
        if (s_covRatioMap[mid][0] <= ratio) lo = mid; else hi = mid;
    }
    float t = (ratio - s_covRatioMap[lo][0]) /
              (s_covRatioMap[hi][0] - s_covRatioMap[lo][0]);
    return s_covRatioMap[lo][1] + t * (s_covRatioMap[hi][1] - s_covRatioMap[lo][1]);
}

// 表逆查: x=列1(cov) → y=列0(ratio)
static float covRatioReverse(float cov) {
    cov = clampf(cov, 0.0f, 1.0f);
    if (cov <= s_covRatioMap[0][1]) return s_covRatioMap[0][0];
    if (cov >= s_covRatioMap[kCovRatioN - 1][1]) return s_covRatioMap[kCovRatioN - 1][0];
    int lo = 0, hi = kCovRatioN - 1;
    while (hi - lo > 1) {
        int mid = (lo + hi) / 2;
        if (s_covRatioMap[mid][1] <= cov) lo = mid; else hi = mid;
    }
    float t = (cov - s_covRatioMap[lo][1]) /
              (s_covRatioMap[hi][1] - s_covRatioMap[lo][1]);
    return s_covRatioMap[lo][0] + t * (s_covRatioMap[hi][0] - s_covRatioMap[lo][0]);
}

float coverageFromRatio(float ratio) { return covRatioLookup(ratio); }
float ratioFromCoverage(float cov)   { return covRatioReverse(cov); }

void setCloudCoverage(float cov) {
    mutateParams([&](Params& p) {
        p.cloudCoverage = clampf(cov, 0.0f, 1.0f);
        p.cloudCoverageRatio = covRatioReverse(p.cloudCoverage);
    });
}

void setCloudCoverageRatio(float ratio) {
    mutateParams([&](Params& p) {
        p.cloudCoverageRatio = clampf(ratio, 0.0f, 1.0f);
        p.cloudCoverage = covRatioLookup(p.cloudCoverageRatio);
    });
}

// 降水类型 → 云层合意下限 (#2525 风主令): 降水必出自厚实云层 —
// 雨=雨层云(阴, 偶有云隙) / 雪=蔽光层云(均匀亮灰, 光学较薄) /
// 冰雹=积雨云强对流(最厚最暗); 低于下限的"晴空降雨"视觉割裂。
// 只抬不压 (max 合并): 用户已设更厚的云不动。下限标定同 weather.lua
// cov→dens 关系 (0.35+cov×0.35)。
// #3135: 恢复 #2525 风主令原始下限 (雨0.65/雪0.70/雹0.85, 旧语义 cov 标定) —
// 0.85/0.90/0.75 系 #15862 面积语义标定值随 evil-merge 残留 (26d8ea1d0), 在
// 已恢复的旧语义下等效暗幕过浓 (1d0b0f954 已根修 shader 三文件, 此处补齐);
// 写入口改 setCloudCoverage 同步 cloudCoverageRatio (#15896)。
// #2528 风主令: 关(0)=停止降水 → 云量覆盖率/密度复位默认 (Params 默认值单一来源),
// 降水档遗留的阴云参数随之解除 (演进自 #2525 "关闭不回滚" 语义)。
void setPrecipKind(int k) {
    mutateParams([&](Params& p) {
        p.precipKind = k;
        if (g_liveApply) return;   // 实时天气接管: 不联动
        float covMin = 0.0f, denMin = 0.0f;
        switch (k) {
            case 1:  covMin = 0.65f; denMin = 0.60f; break;  // 雨
            case 3:  covMin = 0.70f; denMin = 0.55f; break;  // 雪
            case 4:  covMin = 0.85f; denMin = 0.80f; break;  // 冰雹
            default:
                if (k == 0) {   // 关: 复位云量默认 (#2528; 默认值单一来源)
                    Params d;
                    p.cloudCoverage = d.cloudCoverage;
                    p.cloudCoverageRatio = d.cloudCoverageRatio;
                    p.cloudDensity = d.cloudDensity;
                }
                return;         // 其他: 不联动
        }
        if (p.cloudCoverage < covMin) {
            p.cloudCoverage = covMin;
            p.cloudCoverageRatio = covRatioReverse(covMin);
        }
        if (p.cloudDensity < denMin) p.cloudDensity = denMin;
    });
}

// ---------------------------------------------------------------------------
// 字段级相等 (bool + float 分列比较, 避开 padding)
// ---------------------------------------------------------------------------
bool Params::operator==(const Params& o) const {
    return skyEnabled == o.skyEnabled && oceanEnabled == o.oceanEnabled &&
           timeOfDay == o.timeOfDay && autoCycle == o.autoCycle &&
           cycleSpeed == o.cycleSpeed && sunAzimuth == o.sunAzimuth &&
           sunMaxElev == o.sunMaxElev && moonPhase == o.moonPhase &&
            starIntensity == o.starIntensity && exposure == o.exposure &&
           starYaw == o.starYaw && starPitch == o.starPitch &&
           sunDiskSize == o.sunDiskSize && moonDiskSize == o.moonDiskSize &&
           turbidity == o.turbidity && fogDensity == o.fogDensity &&
           cloudCoverage == o.cloudCoverage &&
           cloudCoverageRatio == o.cloudCoverageRatio &&
           cloudDensity == o.cloudDensity &&
           cloudAltitude == o.cloudAltitude && cloudThickness == o.cloudThickness &&
           cloudWind == o.cloudWind && cloudWindDir == o.cloudWindDir &&
           cloudDetail == o.cloudDetail &&
           cloudEvolve == o.cloudEvolve &&
           cloudMouseBrush == o.cloudMouseBrush &&
           waveHeight == o.waveHeight && waveLength == o.waveLength &&
           waveChoppy == o.waveChoppy && waveDetail == o.waveDetail &&
             waveSpeed == o.waveSpeed && camHeight == o.camHeight &&
             camFov == o.camFov &&
             oceanWireframe == o.oceanWireframe &&
             oceanFlowAnim == o.oceanFlowAnim &&
           waterShallowR == o.waterShallowR && waterShallowG == o.waterShallowG &&
           waterShallowB == o.waterShallowB && waterDeepR == o.waterDeepR &&
           waterDeepG == o.waterDeepG && waterDeepB == o.waterDeepB &&
           foamAmount == o.foamAmount && reflectionStr == o.reflectionStr &&
           refractionStr == o.refractionStr && clarity == o.clarity &&
            sunGlitter == o.sunGlitter && rippleStr == o.rippleStr &&
              cloudShadow == o.cloudShadow &&
              shoreSlope == o.shoreSlope &&
              flowSpeed == o.flowSpeed && flowDir == o.flowDir &&
              horizonV == o.horizonV &&
             edgeFade == o.edgeFade && lightInfluence == o.lightInfluence &&
            edgeFadeSky == o.edgeFadeSky &&
            edgeFadeWater == o.edgeFadeWater &&
            precipKind == o.precipKind &&
           precipIntensity == o.precipIntensity && lightning == o.lightning &&
            snowAmount == o.snowAmount;
}

// ---------------------------------------------------------------------------
// 序列化 — 平面 JSON 字符串 (全字段写出; 读取端缺省容忍)
// timeOfDay=用户手设基线(autoCycle 运行钟不回写), 落盘零漂移
// ---------------------------------------------------------------------------
std::string paramsToJsonString(const Params& p) {
    nlohmann::json j;
    j["skyEnabled"] = p.skyEnabled;
    j["oceanEnabled"] = p.oceanEnabled;
    j["timeOfDay"] = p.timeOfDay;
    j["autoCycle"] = p.autoCycle;
    j["cycleSpeed"] = p.cycleSpeed;   // 分/秒
    j["sunAzimuth"] = p.sunAzimuth;
    j["sunMaxElev"] = p.sunMaxElev;
    j["moonPhase"] = p.moonPhase;
    j["starIntensity"] = p.starIntensity;
    j["starYaw"] = p.starYaw;        // #2762 星空整体转动 (右键拖动)
    j["starPitch"] = p.starPitch;
    j["sunDiskSize"] = p.sunDiskSize;    // #2762 滚轮缩放天体盘
    j["moonDiskSize"] = p.moonDiskSize;
    j["exposure"] = p.exposure;
    j["lightInfluence"] = p.lightInfluence;
    j["precipKind"] = p.precipKind;
    j["precipIntensity"] = p.precipIntensity;
    j["lightning"] = p.lightning;
    j["snowAmount"] = p.snowAmount;
    j["turbidity"] = p.turbidity;
    j["fogDensity"] = p.fogDensity;
    j["cloudCoverage"] = p.cloudCoverage;
    j["cloudCoverageRatio"] = p.cloudCoverageRatio;   // #15896 真实面积比
    j["cloudDensity"] = p.cloudDensity;
    j["cloudAltitude"] = p.cloudAltitude;
    j["cloudThickness"] = p.cloudThickness;
    j["cloudWind"] = p.cloudWind;
    j["cloudWindDir"] = p.cloudWindDir;
    j["cloudDetail"] = p.cloudDetail;
    j["cloudEvolve"] = p.cloudEvolve;
    j["cloudMouseBrush"] = p.cloudMouseBrush;   // #2663 云层鼠标轨迹交互
    j["waveHeight"] = p.waveHeight;
    j["waveLength"] = p.waveLength;
    j["waveChoppy"] = p.waveChoppy;
    j["waveDetail"] = p.waveDetail;
    j["waveSpeed"] = p.waveSpeed;
    j["camHeight"] = p.camHeight;
    j["camFov"] = p.camFov;          // #2412 相机垂直视角(度)
    j["oceanWireframe"] = p.oceanWireframe;
    j["oceanFlowAnim"] = p.oceanFlowAnim;
    j["waterShallowR"] = p.waterShallowR;
    j["waterShallowG"] = p.waterShallowG;
    j["waterShallowB"] = p.waterShallowB;
    j["waterDeepR"] = p.waterDeepR;
    j["waterDeepG"] = p.waterDeepG;
    j["waterDeepB"] = p.waterDeepB;
    j["foamAmount"] = p.foamAmount;
    j["reflectionStr"] = p.reflectionStr;
    j["refractionStr"] = p.refractionStr;
    j["clarity"] = p.clarity;
    j["sunGlitter"] = p.sunGlitter;
    j["cloudShadow"] = p.cloudShadow;
    j["rippleStr"] = p.rippleStr;
    j["shoreSlope"] = p.shoreSlope;
    j["flowSpeed"] = p.flowSpeed;      // #2209 水流平流
    j["flowDir"] = p.flowDir;
    j["horizonV"] = p.horizonV;
    j["edgeFade"] = p.edgeFade;
    j["edgeFadeSky"] = p.edgeFadeSky;      // #10112: 每种线框mask独立边缘融合
    j["edgeFadeWater"] = p.edgeFadeWater;
    return j.dump();
}

bool paramsFromJsonString(const std::string& s, Params& out) {
    if (s.empty()) return false;
    try {
        nlohmann::json j = nlohmann::json::parse(s);
        if (!j.is_object()) return false;
        auto getF = [&](const char* k, float d) {
            return j.contains(k) && j[k].is_number() ? (float)j[k] : d;
        };
        auto getI = [&](const char* k, int d) {
            return j.contains(k) && j[k].is_number() ? (int)(double)j[k] : d;
        };
        auto getB = [&](const char* k, bool d) {
            return j.contains(k) && j[k].is_boolean() ? (bool)j[k] : d;
        };
        out.skyEnabled = getB("skyEnabled", out.skyEnabled);
        out.oceanEnabled = getB("oceanEnabled", out.oceanEnabled);
        out.timeOfDay = getF("timeOfDay", out.timeOfDay);
        out.autoCycle = getB("autoCycle", out.autoCycle);
        out.cycleSpeed = getF("cycleSpeed", out.cycleSpeed);
        out.sunAzimuth = getF("sunAzimuth", out.sunAzimuth);
        out.sunMaxElev = getF("sunMaxElev", out.sunMaxElev);
        out.moonPhase = getF("moonPhase", out.moonPhase);
        out.starIntensity = getF("starIntensity", out.starIntensity);
        out.starYaw = getF("starYaw", out.starYaw);          // #2762 星空整体转动
        out.starPitch = getF("starPitch", out.starPitch);
        out.sunDiskSize = getF("sunDiskSize", out.sunDiskSize);      // #2762 天体盘
        out.moonDiskSize = getF("moonDiskSize", out.moonDiskSize);
        out.exposure = getF("exposure", out.exposure);
        out.lightInfluence = getF("lightInfluence", out.lightInfluence);
        out.turbidity = getF("turbidity", out.turbidity);
        out.fogDensity = getF("fogDensity", out.fogDensity);
        // (#15896) ratio 为权威 (滑条语义, 自愈不一致存档); 旧档无 ratio 字段 →
        // 读 cov 后反算 ratio (视觉零回归)
        if (j.contains("cloudCoverageRatio") && j["cloudCoverageRatio"].is_number()) {
            out.cloudCoverageRatio = (float)j["cloudCoverageRatio"];
            out.cloudCoverage = coverageFromRatio(out.cloudCoverageRatio);
        } else {
            out.cloudCoverage = getF("cloudCoverage", out.cloudCoverage);
            out.cloudCoverageRatio = ratioFromCoverage(out.cloudCoverage);
        }
        out.cloudDensity = getF("cloudDensity", out.cloudDensity);
        out.cloudAltitude = getF("cloudAltitude", out.cloudAltitude);
        out.cloudThickness = getF("cloudThickness", out.cloudThickness);
        out.cloudWind = (std::min)(getF("cloudWind", out.cloudWind), 1000.0f);  // 0~1000 (#9888)
        out.cloudWindDir = getF("cloudWindDir", out.cloudWindDir);
        out.cloudDetail = getF("cloudDetail", out.cloudDetail);
        out.cloudEvolve = (std::min)(getF("cloudEvolve", out.cloudEvolve), 1.0f);  // 0~1 (#2589 范围收窄, 旧档>1压到上限)
        {
            // #2663 云层鼠标轨迹交互 -1~1 (二十三轮风主令: 缺省 0.1;
            // 存档显式 0=用户手动关闭状态, 尊重不迁移)
            float b = getF("cloudMouseBrush", 0.1f);
            out.cloudMouseBrush = (std::max)(-1.0f, (std::min)(1.0f, b));
        }
        out.waveHeight = getF("waveHeight", out.waveHeight);
        out.waveLength = getF("waveLength", out.waveLength);
        out.waveChoppy = getF("waveChoppy", out.waveChoppy);
        out.waveDetail = getF("waveDetail", out.waveDetail);
        out.waveSpeed = getF("waveSpeed", out.waveSpeed);
        out.camHeight = getF("camHeight", out.camHeight);
        out.camFov = getF("camFov", out.camFov);   // #2412 相机垂直视角(度)
        out.oceanWireframe = getB("oceanWireframe", out.oceanWireframe);
        out.oceanFlowAnim = getB("oceanFlowAnim", out.oceanFlowAnim);
        out.waterShallowR = getF("waterShallowR", out.waterShallowR);
        out.waterShallowG = getF("waterShallowG", out.waterShallowG);
        out.waterShallowB = getF("waterShallowB", out.waterShallowB);
        out.waterDeepR = getF("waterDeepR", out.waterDeepR);
        out.waterDeepG = getF("waterDeepG", out.waterDeepG);
        out.waterDeepB = getF("waterDeepB", out.waterDeepB);
        out.foamAmount = getF("foamAmount", out.foamAmount);
        out.reflectionStr = getF("reflectionStr", out.reflectionStr);
        out.refractionStr = getF("refractionStr", out.refractionStr);
        out.clarity = getF("clarity", out.clarity);
        out.sunGlitter = getF("sunGlitter", out.sunGlitter);
        out.cloudShadow = getF("cloudShadow", out.cloudShadow);
        out.rippleStr = getF("rippleStr", out.rippleStr);
        out.shoreSlope = getF("shoreSlope", out.shoreSlope);
        out.flowSpeed = getF("flowSpeed", out.flowSpeed);   // #2209 水流平流
        out.flowDir = getF("flowDir", out.flowDir);
        out.horizonV = getF("horizonV", out.horizonV);
        out.edgeFade = getF("edgeFade", out.edgeFade);
        out.edgeFadeSky = getF("edgeFadeSky", out.edgeFadeSky);
        out.edgeFadeWater = getF("edgeFadeWater", out.edgeFadeWater);
        out.precipKind = getI("precipKind", out.precipKind);
        out.precipIntensity = getF("precipIntensity", out.precipIntensity);
        out.lightning = getF("lightning", out.lightning);
        out.snowAmount = getF("snowAmount", out.snowAmount);
        // 时刻规范化到 [0,24): 旧档漂移快照/手编 JSON 可能越界或非有限值
        if (std::isfinite(out.timeOfDay))
            out.timeOfDay -= 24.0f * floorf(out.timeOfDay / 24.0f);
        else
            out.timeOfDay = 8.0f;
        return true;
    } catch (...) {
        return false;
    }
}

// 桥式接口 (头文件前向声明风格) — 直接复用字符串实现
void* paramsToJsonBridge(const Params& p) {
    return new std::string(paramsToJsonString(p));
}
bool paramsFromJsonBridge(void* jv, Params& out) {
    if (!jv) return false;
    auto* s = (std::string*)jv;
    bool ok = paramsFromJsonString(*s, out);
    delete s;
    return ok;
}

// ---------------------------------------------------------------------------
// 用户自定义预设 (天空/海洋分域) — fcc.json weather.custom_presets:
//   {"sky":[{"name":..,"params":"{平面JSON}"},..],"ocean":[..]}
// 域隔离: 天空预设只存取天空域 (时间/昼夜/大气/云/降水/天际线/边缘融合),
// 海洋预设只存取海洋域 (波浪/水色/光学); 总开关不随预设。
// ---------------------------------------------------------------------------
namespace {
std::vector<CustomPreset> g_skyPresets;
std::vector<CustomPreset> g_oceanPresets;

// #3325 风主令: 内置预设 (安装版 fcc.json 钦定 4天空+4海洋) — 代码固定,
// 禁止改名/删除; 启动载入先播种, 用户档同名条目忽略 (代码版恒胜)
struct BuiltinPreset { const char* name; const char* paramsJson; };
const BuiltinPreset kBuiltinSky[] = {
    {"旭日东升", R"({"autoCycle":false,"camFov":62.0,"camHeight":10.0,"clarity":0.8999999761581421,"cloudAltitude":600.0,"cloudCoverage":0.14259999990463257,"cloudCoverageRatio":0.35976001620292664,"cloudDensity":0.800000011920929,"cloudDetail":0.11999999731779099,"cloudEvolve":0.18000000715255737,"cloudMouseBrush":0.10000000149011612,"cloudShadow":0.30000001192092896,"cloudThickness":1600.0,"cloudWind":80.0,"cloudWindDir":250.0,"cycleSpeed":50.0,"edgeFade":1.0,"edgeFadeSky":0.5,"edgeFadeWater":1.0,"exposure":1.0,"flowDir":0.0,"flowSpeed":0.0,"foamAmount":1.0,"fogDensity":0.15000000596046448,"horizonV":0.3400000035762787,"lightInfluence":1.0,"lightning":0.0,"moonDiskSize":1.2400000095367432,"moonPhase":0.6000000238418579,"oceanEnabled":false,"oceanWireframe":false,"precipIntensity":0.05000000074505806,"precipKind":0,"reflectionStr":0.33000001311302185,"refractionStr":1.0,"rippleStr":1.0,"shoreSlope":0.30000001192092896,"skyEnabled":false,"snowAmount":1.0,"starIntensity":1.3600000143051147,"starPitch":0.0,"starYaw":0.0,"sunAzimuth":233.4091796875,"sunDiskSize":2.166708469390869,"sunGlitter":0.33000001311302185,"sunMaxElev":36.0,"timeOfDay":6.55084228515625,"turbidity":0.0,"waterDeepB":0.1599999964237213,"waterDeepG":0.10000000149011612,"waterDeepR":0.012000000104308128,"waterShallowB":0.3799999952316284,"waterShallowG":0.41999998688697815,"waterShallowR":0.20000000298023224,"waveChoppy":1.0,"waveDetail":1.0,"waveHeight":0.1599999964237213,"waveLength":8.0,"waveSpeed":0.5})"},
    {"星月璀璨", R"({"autoCycle":false,"camFov":62.0,"camHeight":10.0,"clarity":0.8999999761581421,"cloudAltitude":600.0,"cloudCoverage":0.14394736289978027,"cloudCoverageRatio":0.3700000047683716,"cloudDensity":0.800000011920929,"cloudDetail":0.11999999731779099,"cloudEvolve":0.18000000715255737,"cloudMouseBrush":0.10000000149011612,"cloudShadow":0.30000001192092896,"cloudThickness":1600.0,"cloudWind":80.0,"cloudWindDir":250.0,"cycleSpeed":50.0,"edgeFade":1.0,"edgeFadeSky":0.5,"edgeFadeWater":1.0,"exposure":1.0,"flowDir":0.0,"flowSpeed":0.0,"foamAmount":1.0,"fogDensity":0.15000000596046448,"horizonV":0.3400000035762787,"lightInfluence":1.0,"lightning":0.0,"moonDiskSize":1.2400000095367432,"moonPhase":0.3400000035762787,"oceanEnabled":false,"oceanWireframe":false,"precipIntensity":1.0,"precipKind":0,"reflectionStr":0.33000001311302185,"refractionStr":1.0,"rippleStr":1.0,"shoreSlope":0.30000001192092896,"skyEnabled":false,"snowAmount":1.0,"starIntensity":1.2999999523162842,"starPitch":4.069260120391846,"starYaw":-7.1865339279174805,"sunAzimuth":156.37998962402344,"sunDiskSize":1.350000023841858,"sunGlitter":0.33000001311302185,"sunMaxElev":25.439998626708984,"timeOfDay":2.079521417617798,"turbidity":0.0,"waterDeepB":0.1599999964237213,"waterDeepG":0.10000000149011612,"waterDeepR":0.012000000104308128,"waterShallowB":0.3799999952316284,"waterShallowG":0.41999998688697815,"waterShallowR":0.20000000298023224,"waveChoppy":1.0,"waveDetail":1.0,"waveHeight":0.1599999964237213,"waveLength":8.0,"waveSpeed":0.5})"},
    {"晴空万里", R"({"autoCycle":false,"camFov":62.0,"camHeight":10.0,"clarity":0.8999999761581421,"cloudAltitude":106.0,"cloudCoverage":0.07750000059604645,"cloudCoverageRatio":0.010000000707805157,"cloudDensity":0.33000001311302185,"cloudDetail":0.0,"cloudEvolve":0.18000000715255737,"cloudMouseBrush":0.10000000149011612,"cloudShadow":0.30000001192092896,"cloudThickness":2330.0,"cloudWind":80.0,"cloudWindDir":250.0,"cycleSpeed":50.0,"edgeFade":1.0,"edgeFadeSky":0.5,"edgeFadeWater":1.0,"exposure":1.0,"flowDir":0.0,"flowSpeed":0.0,"foamAmount":1.0,"fogDensity":0.15000000596046448,"horizonV":0.3400000035762787,"lightInfluence":1.0,"lightning":0.0,"moonDiskSize":1.2400000095367432,"moonPhase":0.6000000238418579,"oceanEnabled":false,"oceanWireframe":false,"precipIntensity":1.0,"precipKind":0,"reflectionStr":0.33000001311302185,"refractionStr":1.0,"rippleStr":1.0,"shoreSlope":0.30000001192092896,"skyEnabled":false,"snowAmount":1.0,"starIntensity":1.3600000143051147,"starPitch":0.0,"starYaw":0.0,"sunAzimuth":226.902099609375,"sunDiskSize":1.350000023841858,"sunGlitter":0.33000001311302185,"sunMaxElev":36.0,"timeOfDay":9.023033142089844,"turbidity":0.0,"waterDeepB":0.1599999964237213,"waterDeepG":0.10000000149011612,"waterDeepR":0.012000000104308128,"waterShallowB":0.3799999952316284,"waterShallowG":0.41999998688697815,"waterShallowR":0.20000000298023224,"waveChoppy":1.0,"waveDetail":1.0,"waveHeight":0.1599999964237213,"waveLength":8.0,"waveSpeed":0.5})"},
    {"阴雨绵绵", R"({"autoCycle":false,"camFov":62.0,"camHeight":10.0,"clarity":0.8999999761581421,"cloudAltitude":106.0,"cloudCoverage":0.4020003080368042,"cloudCoverageRatio":0.968000054359436,"cloudDensity":0.6660000085830688,"cloudDetail":0.0,"cloudEvolve":0.18000000715255737,"cloudMouseBrush":0.10000000149011612,"cloudShadow":0.30000001192092896,"cloudThickness":1699.0,"cloudWind":80.0,"cloudWindDir":250.0,"cycleSpeed":50.0,"edgeFade":1.0,"edgeFadeSky":0.5,"edgeFadeWater":1.0,"exposure":1.0,"flowDir":0.0,"flowSpeed":0.0,"foamAmount":1.0,"fogDensity":0.15000000596046448,"horizonV":0.3400000035762787,"lightInfluence":1.0,"lightning":0.0,"moonDiskSize":1.2400000095367432,"moonPhase":0.6000000238418579,"oceanEnabled":false,"oceanWireframe":false,"precipIntensity":0.5,"precipKind":1,"reflectionStr":0.33000001311302185,"refractionStr":1.0,"rippleStr":1.0,"shoreSlope":0.30000001192092896,"skyEnabled":false,"snowAmount":1.0,"starIntensity":1.3600000143051147,"starPitch":0.0,"starYaw":0.0,"sunAzimuth":233.4390869140625,"sunDiskSize":1.350000023841858,"sunGlitter":0.33000001311302185,"sunMaxElev":36.0,"timeOfDay":9.545434951782227,"turbidity":0.0,"waterDeepB":0.1599999964237213,"waterDeepG":0.10000000149011612,"waterDeepR":0.012000000104308128,"waterShallowB":0.3799999952316284,"waterShallowG":0.41999998688697815,"waterShallowR":0.20000000298023224,"waveChoppy":1.0,"waveDetail":1.0,"waveHeight":0.1599999964237213,"waveLength":8.0,"waveSpeed":0.5})"},
};
const BuiltinPreset kBuiltinOcean[] = {
    {"冰川融雪", R"({"autoCycle":false,"camFov":90.0,"camHeight":15.600000381469727,"clarity":1.0,"cloudAltitude":600.0,"cloudCoverage":0.14259999990463257,"cloudCoverageRatio":0.36000001430511475,"cloudDensity":0.800000011920929,"cloudDetail":0.11999999731779099,"cloudEvolve":0.18000000715255737,"cloudMouseBrush":0.10000000149011612,"cloudShadow":0.0,"cloudThickness":1600.0,"cloudWind":80.0,"cloudWindDir":250.0,"cycleSpeed":50.0,"edgeFade":1.0,"edgeFadeSky":0.5,"edgeFadeWater":1.0,"exposure":1.0,"flowDir":318.0,"flowSpeed":1.5,"foamAmount":0.7999999523162842,"fogDensity":0.15000000596046448,"horizonV":0.3400000035762787,"lightInfluence":1.0,"lightning":0.0,"moonDiskSize":1.2400000095367432,"moonPhase":0.6000000238418579,"oceanEnabled":false,"oceanWireframe":false,"precipIntensity":1.0,"precipKind":0,"reflectionStr":0.1599999964237213,"refractionStr":0.5,"rippleStr":1.0,"shoreSlope":0.30000001192092896,"skyEnabled":false,"snowAmount":1.0,"starIntensity":1.3600000143051147,"starPitch":0.0,"starYaw":0.0,"sunAzimuth":200.0,"sunDiskSize":1.350000023841858,"sunGlitter":0.11999999731779099,"sunMaxElev":36.0,"timeOfDay":8.0,"turbidity":0.0,"waterDeepB":0.1899999976158142,"waterDeepG":0.13599994778633118,"waterDeepR":0.010000012814998627,"waterShallowB":0.5270000100135803,"waterShallowG":0.5045602321624756,"waterShallowR":0.15299999713897705,"waveChoppy":1.7999999523162842,"waveDetail":1.7999999523162842,"waveHeight":1.559999942779541,"waveLength":13.0,"waveSpeed":0.5600000023841858})"},
    {"池水微澜", R"({"autoCycle":false,"camFov":100.0,"camHeight":38.0,"clarity":1.0,"cloudAltitude":600.0,"cloudCoverage":0.14259999990463257,"cloudCoverageRatio":0.36000001430511475,"cloudDensity":0.800000011920929,"cloudDetail":0.11999999731779099,"cloudEvolve":0.18000000715255737,"cloudMouseBrush":0.10000000149011612,"cloudShadow":0.20999999344348907,"cloudThickness":1600.0,"cloudWind":80.0,"cloudWindDir":250.0,"cycleSpeed":50.0,"edgeFade":1.0,"edgeFadeSky":0.5,"edgeFadeWater":1.0,"exposure":1.0,"flowDir":286.0,"flowSpeed":0.0,"foamAmount":0.0,"fogDensity":0.15000000596046448,"horizonV":0.3400000035762787,"lightInfluence":1.0,"lightning":0.0,"moonDiskSize":1.2400000095367432,"moonPhase":0.6000000238418579,"oceanEnabled":false,"oceanWireframe":false,"precipIntensity":1.0,"precipKind":0,"reflectionStr":0.33000001311302185,"refractionStr":0.8700000047683716,"rippleStr":0.5099999904632568,"shoreSlope":0.09999999403953552,"skyEnabled":false,"snowAmount":1.0,"starIntensity":1.3600000143051147,"starPitch":0.0,"starYaw":0.0,"sunAzimuth":200.0,"sunDiskSize":1.350000023841858,"sunGlitter":0.17999999225139618,"sunMaxElev":36.0,"timeOfDay":8.0,"turbidity":0.0,"waterDeepB":0.1899999976158142,"waterDeepG":0.08199993520975113,"waterDeepR":0.010000012814998627,"waterShallowB":0.5270000100135803,"waterShallowG":0.39235979318618774,"waterShallowR":0.15299999713897705,"waveChoppy":0.0,"waveDetail":0.0,"waveHeight":0.07999999821186066,"waveLength":8.0,"waveSpeed":1.0})"},
    {"碧海惊涛", R"({"autoCycle":false,"camFov":90.0,"camHeight":15.600000381469727,"clarity":0.6599999666213989,"cloudAltitude":600.0,"cloudCoverage":0.14259999990463257,"cloudCoverageRatio":0.36000001430511475,"cloudDensity":0.800000011920929,"cloudDetail":0.11999999731779099,"cloudEvolve":0.18000000715255737,"cloudMouseBrush":0.10000000149011612,"cloudShadow":0.0,"cloudThickness":1600.0,"cloudWind":80.0,"cloudWindDir":250.0,"cycleSpeed":50.0,"edgeFade":1.0,"edgeFadeSky":0.5,"edgeFadeWater":1.0,"exposure":1.0,"flowDir":318.0,"flowSpeed":0.10000000149011612,"foamAmount":1.0399999618530273,"fogDensity":0.15000000596046448,"horizonV":0.3400000035762787,"lightInfluence":1.0,"lightning":0.0,"moonDiskSize":1.2400000095367432,"moonPhase":0.6000000238418579,"oceanEnabled":false,"oceanWireframe":false,"precipIntensity":1.0,"precipKind":0,"reflectionStr":0.1599999964237213,"refractionStr":0.3199999928474426,"rippleStr":1.0,"shoreSlope":0.6800000071525574,"skyEnabled":false,"snowAmount":1.0,"starIntensity":1.3600000143051147,"starPitch":0.0,"starYaw":0.0,"sunAzimuth":200.0,"sunDiskSize":1.350000023841858,"sunGlitter":0.11999999731779099,"sunMaxElev":36.0,"timeOfDay":8.0,"turbidity":0.0,"waterDeepB":0.1899999976158142,"waterDeepG":0.17920008301734924,"waterDeepR":0.010000012814998627,"waterShallowB":0.45967990159988403,"waterShallowG":0.5270000100135803,"waterShallowR":0.15299999713897705,"waveChoppy":2.0,"waveDetail":2.0,"waveHeight":6.0,"waveLength":36.0,"waveSpeed":0.3799999952316284})"},
    {"溪流潺潺", R"({"autoCycle":false,"camFov":90.0,"camHeight":15.600000381469727,"clarity":1.0,"cloudAltitude":600.0,"cloudCoverage":0.14259999990463257,"cloudCoverageRatio":0.36000001430511475,"cloudDensity":0.800000011920929,"cloudDetail":0.11999999731779099,"cloudEvolve":0.18000000715255737,"cloudMouseBrush":0.10000000149011612,"cloudShadow":0.0,"cloudThickness":1600.0,"cloudWind":80.0,"cloudWindDir":250.0,"cycleSpeed":50.0,"edgeFade":1.0,"edgeFadeSky":0.5,"edgeFadeWater":1.0,"exposure":1.0,"flowDir":318.0,"flowSpeed":6.5,"foamAmount":0.25999999046325684,"fogDensity":0.15000000596046448,"horizonV":0.3400000035762787,"lightInfluence":1.0,"lightning":0.0,"moonDiskSize":1.2400000095367432,"moonPhase":0.6000000238418579,"oceanEnabled":false,"oceanWireframe":false,"precipIntensity":1.0,"precipKind":0,"reflectionStr":0.1599999964237213,"refractionStr":0.11999999731779099,"rippleStr":1.0,"shoreSlope":0.30000001192092896,"skyEnabled":false,"snowAmount":1.0,"starIntensity":1.3600000143051147,"starPitch":0.0,"starYaw":0.0,"sunAzimuth":200.0,"sunDiskSize":1.350000023841858,"sunGlitter":0.11999999731779099,"sunMaxElev":36.0,"timeOfDay":8.0,"turbidity":0.0,"waterDeepB":0.1143999844789505,"waterDeepG":0.1899999976158142,"waterDeepR":0.010000012814998627,"waterShallowB":0.2801600694656372,"waterShallowG":0.5270000100135803,"waterShallowR":0.15299999713897705,"waveChoppy":0.8799999952316284,"waveDetail":0.25999999046325684,"waveHeight":0.2800000011920929,"waveLength":2.0,"waveSpeed":1.5})"},
};

// 天空域字段 (skySection 面板全部可调项)
void copySkyFields(Params& dst, const Params& src) {
    dst.timeOfDay = src.timeOfDay;
    dst.autoCycle = src.autoCycle;
    dst.cycleSpeed = src.cycleSpeed;
    dst.sunAzimuth = src.sunAzimuth;
    dst.sunMaxElev = src.sunMaxElev;
    dst.moonPhase = src.moonPhase;
    dst.starIntensity = src.starIntensity;
    dst.starYaw = src.starYaw;      // #2762 星空整体转动 (右键拖动)
    dst.starPitch = src.starPitch;
    dst.sunDiskSize = src.sunDiskSize;      // #2762 滚轮缩放天体盘
    dst.moonDiskSize = src.moonDiskSize;
    dst.exposure = src.exposure;
    dst.lightInfluence = src.lightInfluence;
    dst.precipKind = src.precipKind;
    dst.precipIntensity = src.precipIntensity;
    dst.lightning = src.lightning;
    dst.snowAmount = src.snowAmount;
    dst.turbidity = src.turbidity;
    dst.fogDensity = src.fogDensity;
    dst.cloudCoverage = src.cloudCoverage;
    dst.cloudCoverageRatio = src.cloudCoverageRatio;   // #15896 真实面积比
    dst.cloudDensity = src.cloudDensity;
    dst.cloudAltitude = src.cloudAltitude;
    dst.cloudThickness = src.cloudThickness;
    dst.cloudWind = src.cloudWind;
    dst.cloudWindDir = src.cloudWindDir;
    dst.cloudDetail = src.cloudDetail;
    dst.cloudEvolve = src.cloudEvolve;
    dst.cloudMouseBrush = src.cloudMouseBrush;   // #2663 云层轨迹交互
    dst.horizonV = src.horizonV;                 // 天空面板"天际线"(高级, 面板值=1-v)
    dst.edgeFadeSky = src.edgeFadeSky;           // 天空面板"边缘融合"(skySection 高级)
}

// 海洋域字段 (waterSection 面板可调项, 不含 oceanEnabled)
void copyOceanFields(Params& dst, const Params& src) {
    dst.waveHeight = src.waveHeight;
    dst.waveLength = src.waveLength;
    dst.waveChoppy = src.waveChoppy;
    dst.waveDetail = src.waveDetail;
    dst.waveSpeed = src.waveSpeed;
    dst.camHeight = src.camHeight;
    dst.camFov = src.camFov;        // #2412 相机垂直视角
    dst.waterShallowR = src.waterShallowR;
    dst.waterShallowG = src.waterShallowG;
    dst.waterShallowB = src.waterShallowB;
    dst.waterDeepR = src.waterDeepR;
    dst.waterDeepG = src.waterDeepG;
    dst.waterDeepB = src.waterDeepB;
    dst.foamAmount = src.foamAmount;
    dst.reflectionStr = src.reflectionStr;
    dst.refractionStr = src.refractionStr;
    dst.clarity = src.clarity;
    dst.sunGlitter = src.sunGlitter;
    dst.cloudShadow = src.cloudShadow;
    dst.rippleStr = src.rippleStr;
    dst.shoreSlope = src.shoreSlope;
    dst.flowSpeed = src.flowSpeed;   // #2209 水流平流 (海洋预设域)
    dst.flowDir = src.flowDir;
}

// (#2924风主令) 自动名 "基名NN" 两位补零: 取现有同名前缀最大N+1 (防删除后重名,
// 列表排序友好, 与图层"图层01"/矢量图"矢量图01"命名同风格)
std::string autoPresetName(const std::vector<CustomPreset>& ps, const char* base) {
    int maxN = 0;
    size_t bl = strlen(base);
    for (const auto& cp : ps) {
        if (cp.name.size() > bl && cp.name.compare(0, bl, base) == 0)
            maxN = (std::max)(maxN, atoi(cp.name.c_str() + bl));
    }
    char buf[64];
    snprintf(buf, sizeof(buf), "%s%02d", base, maxN + 1);
    return buf;
}
} // namespace

std::vector<CustomPreset>& skyPresets() { return g_skyPresets; }
std::vector<CustomPreset>& oceanPresets() { return g_oceanPresets; }

std::string customPresetsToJson() {
    auto dump = [](const std::vector<CustomPreset>& ps) {
        nlohmann::json a = nlohmann::json::array();
        for (const auto& cp : ps)
            a.push_back({{"name", cp.name}, {"params", cp.paramsJson}});
        return a;
    };
    nlohmann::json j;
    j["sky"] = dump(g_skyPresets);
    j["ocean"] = dump(g_oceanPresets);
    return j.dump();
}

bool loadCustomPresets(const std::string& json) {
    g_skyPresets.clear();
    g_oceanPresets.clear();
    // #3325 内置预设先播种 (代码固定, 用户档同名条目忽略)
    for (const auto& b : kBuiltinSky)
        g_skyPresets.push_back({b.name, b.paramsJson, true});
    for (const auto& b : kBuiltinOcean)
        g_oceanPresets.push_back({b.name, b.paramsJson, true});
    if (json.empty()) return true;
    try {
        nlohmann::json j = nlohmann::json::parse(json);
        if (!j.is_object()) return false;
        auto loadArr = [](const nlohmann::json& a, std::vector<CustomPreset>& out,
                          const BuiltinPreset* bl, size_t bn) {
            if (!a.is_array()) return;
            for (const auto& e : a) {
                if (!e.is_object()) continue;
                CustomPreset cp;
                if (e.contains("name") && e["name"].is_string())
                    cp.name = e["name"].get<std::string>();
                if (e.contains("params") && e["params"].is_string())
                    cp.paramsJson = e["params"].get<std::string>();
                if (cp.name.empty() || cp.paramsJson.empty()) continue;
                bool dupBuiltin = false;   // 同名内置 → 忽略 (代码版恒胜)
                for (size_t k = 0; k < bn; k++)
                    if (cp.name == bl[k].name) { dupBuiltin = true; break; }
                if (!dupBuiltin) out.push_back(std::move(cp));
            }
        };
        if (j.contains("sky"))
            loadArr(j["sky"], g_skyPresets, kBuiltinSky,
                    sizeof(kBuiltinSky) / sizeof(kBuiltinSky[0]));
        if (j.contains("ocean"))
            loadArr(j["ocean"], g_oceanPresets, kBuiltinOcean,
                    sizeof(kBuiltinOcean) / sizeof(kBuiltinOcean[0]));
        return true;
    } catch (...) {
        return false;
    }
}

void persistCustomPresets() {
    g_config.weatherCustomPresets = customPresetsToJson();
    settingsSave();
}

void saveSkyPreset(const char* name) {
    Params tmp;                   // 非域字段=默认值 (读取端缺省容忍)
    copySkyFields(tmp, params());
    g_skyPresets.push_back({
        name && *name ? name : autoPresetName(g_skyPresets, "天空"),
        paramsToJsonString(tmp)});
    persistCustomPresets();
}

void applySkyPreset(int idx) {
    if (idx < 0 || idx >= (int)g_skyPresets.size()) return;
    Params tmp;
    if (!paramsFromJsonString(g_skyPresets[idx].paramsJson, tmp)) return;
    mutateParams([&](Params& p) { copySkyFields(p, tmp); });   // 只覆盖天空域
    g_cycleT = -1.0f;               // 预设时刻成为新基线: 运行钟重新播种
    dbgPrint("[weather] 应用天空预设 '%s'\n", g_skyPresets[idx].name.c_str());
}

void deleteSkyPreset(int idx) {
    if (idx < 0 || idx >= (int)g_skyPresets.size()) return;
    if (g_skyPresets[idx].builtin) return;   // #3325 内置禁删
    g_skyPresets.erase(g_skyPresets.begin() + idx);
    persistCustomPresets();
}

void restoreSkyDefaults() {
    Params d;
    mutateParams([&](Params& p) { copySkyFields(p, d); });
    g_cycleT = -1.0f;   // 恢复默认后运行钟从默认时刻(8h)重新播种
}

void saveOceanPreset(const char* name) {
    Params tmp;
    copyOceanFields(tmp, params());
    g_oceanPresets.push_back({
        name && *name ? name : autoPresetName(g_oceanPresets, "海洋"),
        paramsToJsonString(tmp)});
    persistCustomPresets();
}

void applyOceanPreset(int idx) {
    if (idx < 0 || idx >= (int)g_oceanPresets.size()) return;
    Params tmp;
    if (!paramsFromJsonString(g_oceanPresets[idx].paramsJson, tmp)) return;
    mutateParams([&](Params& p) { copyOceanFields(p, tmp); });  // 只覆盖海洋域
    clampWaveCoupling();              // #10189: 旧预设可能存不合规组合
    dbgPrint("[weather] 应用海洋预设 '%s'\n", g_oceanPresets[idx].name.c_str());
}

void deleteOceanPreset(int idx) {
    if (idx < 0 || idx >= (int)g_oceanPresets.size()) return;
    if (g_oceanPresets[idx].builtin) return;   // #3325 内置禁删
    g_oceanPresets.erase(g_oceanPresets.begin() + idx);
    persistCustomPresets();
}

void restoreOceanDefaults() {
    Params d;
    mutateParams([&](Params& p) { copyOceanFields(p, d); });
    clampWaveCoupling();   // #10189 波陡约束 (默认值合规, 统一入口兜底)
}

// #10189 风主令: 波陡物理约束 — 波长下限 = 波高×2。H/L > 0.5 超过
// Stokes 极限陡度, FFT 位移场水平位移超过半波长会自交叠撕裂; 面板滑条/
// env 写入/预设应用/旧档加载全部写入口统一调用 (保存预设走 params()
// 快照, 参数已恒合规, 序列化路径无需处理)。
void clampWaveCoupling() {
    mutateParams([](Params& p) { clampWaveOn(p); });
}
void clampWaveOn(Params& p) {
    if (p.waveLength < p.waveHeight * 2.0f) p.waveLength = p.waveHeight * 2.0f;
}

// ---------------------------------------------------------------------------
// 每帧状态派生
// ---------------------------------------------------------------------------
// (#3450) 昼夜钟独立步进: 提取自 frameUpdate(自管真实时间, dt 不由调用方
// 传)。主循环每迭代开头统一调用(先于休眠门/渲染门, frozen=拖动冻结#2354)
// — 渲染迭代内 frameUpdate 设置 tick 标志会被同迭代末 endFrame 清除
// (寿命<1迭代, dx11RenderDue 静态门消费不到=tick 触发帧被吞); 统一在迭代
// 开头推进, 跳帧/渲染迭代都推钟, 标志跨迭代存活到静态门消费。
// 自管时间在两形态迭代间连续, 时间流速一致。
void dayNightStep(bool frozen) {
    const Params& p = params();   // thread_local 快照(与 frameUpdate 同口径)
    if (p.autoCycle) {
        if (g_cycleT < 0.0f) g_cycleT = p.timeOfDay;   // 待播种 → 从手设起循环
        // (#3443) 昼夜循环更新间隔: 动态=逐帧(间隔0), 节能=1s, 静态=5s。
        // 累计真实dt, 到间隔按累计量步进 g_cycleT(动态间隔0→逐帧, 与旧行为等价);
        // 节能/静态步进时 noteDayNightTick 触发天空重渲染(光照更新)。
        static double s_dnLastT = 0.0;
        static double s_dnAccum = 0.0;
        const double now = platformGetTime();
        double dt = (s_dnLastT > 0.0 && now > s_dnLastT) ? now - s_dnLastT : 0.0;
        s_dnLastT = now;
        if (dt > 0.25) dt = 0.25;    // 与 frameWaterSyncStep 的 wDt clamp 同口径
        if (frozen) dt = 0.0;
        const double dnInterval = dynmode::dayNightIntervalSec();
        s_dnAccum += dt;
        if (dnInterval <= 0.0 || s_dnAccum >= dnInterval) {
            const double adv = s_dnAccum;
            s_dnAccum = 0.0;
            if (p.cycleSpeed > 0.01f)
                g_cycleT += (float)(adv * p.cycleSpeed / 60.0f); // speed分/秒 → /60=小时
            else
                g_cycleT += (float)(adv / 3600.0f);              // 实时: 1秒=1秒
            if (g_cycleT >= 24.0f) g_cycleT -= 24.0f;
            if (g_cycleT < 0.0f) g_cycleT += 24.0f;
            if (dnInterval > 0.0) dynmode::noteDayNightTick();
        }
    } else {
        g_cycleT = -1.0f;                              // 关闭: 钟失效, 生效=手设
    }
}

void frameUpdate(float dt) {
    // #9750: "动态天空"勾选框已移除 — 天空特效开关语义 =「天空」线框存在
    // (与布料/水面特效一致, 线框即开关); 派生状态每帧同步, 持久化字段保留
    const bool skyOn = hasSkySurfaceCurves();
    if (params().skyEnabled != skyOn)   // 值不变零发布(每帧热路径免拷贝)
        mutateParams([skyOn](Params& p) { p.skyEnabled = skyOn; });
    const Params& p = params();   // 帧内一致快照(thread_local 持有)

    // 自动昼夜循环钟(独立步进): (#3450) 昼夜块已提取 dayNightStep, 统一在
    // 主循环迭代开头推进(先于休眠门/渲染门) — 本函数(渲染帧内)调用会造成
    // "同迭代 endFrame 清标志"吞掉 tick 触发帧(标志寿命<1迭代, 静态门消费
    // 不到)。派生(State::timeOfDay→太阳方位)在本函数, 渲染帧消费顺序=
    // frameWaterSyncStep→frameSkyStep 之前 ✓。

    float t = g_state.timeOfDay = p.autoCycle ? g_cycleT : p.timeOfDay;

    // 太阳: 6h 升 (-90°) → 12h 正午 (0°) → 18h 落 (+90°); 夜间继续绕行。
    // sunAzimuth = 视线中心方位角 (180=默认正南): 整条轨迹方位偏移 (#8)
    float azOffset = p.sunAzimuth - 180.0f;
    float sunYaw = ((t - 12.0f) / 12.0f) * 180.0f + azOffset;
    float elevNorm = sinf(2.0f * 3.14159265f * (t - 6.0f) / 24.0f);
    // #9656 夜间加深: 夜侧下沉幅值平滑切换到 ≥45° (午夜 -45° 深夜)
    float ampD = p.sunMaxElev
               + (((p.sunMaxElev > 45.0f) ? p.sunMaxElev : 45.0f) - p.sunMaxElev)
                 * smoothstepf(0.0f, -0.25f, elevNorm);
    float sunElev = elevNorm * ampD;
    yawElevToDir(sunYaw, sunElev, g_state.sunDir);

    // 月亮: 与太阳同型轨迹反相 (+12h) — 太阳昼弧/月亮夜弧以昼夜区分;
    // 高度略低 (0.85×), 夜深同步加深 (≥40°)。#3472: 不再叠加天球旋转
    // (旧 #2793 M=Rᵀ·R0 共轭随 tod 时变 → starYaw/starPitch≠0 时月亮弧线
    // 被扭曲: 晨昏残留/正午骤降/轨迹混乱; 移除后恒为太阳反相干净弧线)。
    float tm = fmodf(t + 12.0f, 24.0f);
    float moonYaw = ((tm - 12.0f) / 12.0f) * 180.0f + azOffset;
    float elevNormM = sinf(2.0f * 3.14159265f * (tm - 6.0f) / 24.0f);
    float ampDayM = p.sunMaxElev * 0.85f;
    float ampM = ampDayM
               + (((ampDayM > 40.0f) ? ampDayM : 40.0f) - ampDayM)
                 * smoothstepf(0.0f, -0.25f, elevNormM);
    float moonElev = elevNormM * ampM;
    yawElevToDir(moonYaw, moonElev, g_state.moonDir);

    // 昼夜因子 (与 shader skSkyRadiance 同曲线)
    g_state.dayF = smoothstepf(-0.10f, 0.14f, g_state.sunDir[1]);

    // 太阳色: 原始强度 (各 shader 按需自行乘 skSunTransmit)
    float sunUp = smoothstepf(-0.12f, 0.02f, g_state.sunDir[1]);
    float sunI = 2.6f * sunUp;
    g_state.sunColor[0] = sunI;
    g_state.sunColor[1] = sunI;
    g_state.sunColor[2] = sunI;

    // 月光: 月相照度 (sin²(π·phase)) — 满月=1
    float ph = p.moonPhase - floorf(p.moonPhase);
    float illum = sinf(3.14159265f * ph);
    illum *= illum;
    g_state.moonI = illum * smoothstepf(-0.08f, 0.06f, g_state.moonDir[1]);
    // #12675 风主令: 月光受气溶胶消光 — 浊度拉满=浓雾月轮/月光全灭
    // (云层月光照明/海洋月耀斑/天空月色抬升同源消费 g_state.moonI 自动熄灭)
    g_state.moonI *= astroVisibility(p.turbidity, g_state.moonDir[1]);
    g_state.moonColor[0] = 0.62f * 0.25f;
    g_state.moonColor[1] = 0.72f * 0.25f;
    g_state.moonColor[2] = 1.00f * 0.25f;

    // 云风向量 (0°=+Z北, 90°=+X东)
    float wd = p.cloudWindDir * 3.14159265f / 180.0f;
    g_state.cloudWindX = sinf(wd) * p.cloudWind;
    g_state.cloudWindZ = cosf(wd) * p.cloudWind;

    // 动画钟 (#3443): 动态逐帧推进; 节能/静态冻结, 仅在触发帧(参数变化/缩放
    // 静定)按累计真实时间推进 — 海洋/云/星空平时呈静帧, 触发时更新相位。
    // 昼夜钟(g_cycleT)独立于此钟, 按1s/5s间隔步进(光照更新)。
    if (dynmode::timeSecAnimates()) {
        g_state.timeSec += dt;
    } else {
        static double s_timeAccum = 0.0;
        s_timeAccum += dt;
        if (dynmode::consumeTrigger()) {
            g_state.timeSec += (float)s_timeAccum;
            s_timeAccum = 0.0;
        }
    }

    // 闪电闪灭衰减 (#9632 / 二轮放慢: 云内闪要肉眼可辨云层明暗节奏)
    if (g_state.flash > 0.0f) {
        g_state.flash *= expf(-dt * 8.0f);
        if (g_state.flash < 0.003f) g_state.flash = 0.0f;
    }
    if (g_state.flashScene > 0.0f) {   // 全图打光衰减略慢 (bolt余晖, #9656)
        g_state.flashScene *= expf(-dt * 7.0f);
        if (g_state.flashScene < 0.003f) g_state.flashScene = 0.0f;
    }

    // 天际线 v: 手动 > 自动 (水面mask顶 / 天空mask底), 平滑过渡防跳变
    // (面板"天际线"参数=1-v: 0=图底全天空, 1=图顶全地面; 旧档负值=自动兼容)
    // #10112 水面/海洋优先级高于天空: 两者共存时取水面线框顶边 — 天空线框
    // 底边可能深入水面之下, 旧优先序会把地平线拉进水内, ps_ocean 地平线
    // 保护(rd.y>=-0.0015)将拒绘重叠带的海洋 = 天空遮挡水面
    float hv = p.horizonV;
    g_state.autoHorizon = hv < 0.0f;
    if (g_state.autoHorizon) {
        hv = 0.6f;
        float uMin, vMin, uMax, vMax;
        if (fxcurvemask::active(fxcurvemask::Slot::Ripple) &&
            fxcurvemask::getBoundsUV(fxcurvemask::Slot::Ripple, uMin, vMin,
                                     uMax, vMax)) {
            hv = vMin;        // 水面线框顶边 = 地平线 (水面优先 #10112)
        } else if (fxcurvemask::active(fxcurvemask::Slot::Sky) &&
                   fxcurvemask::getBoundsUV(fxcurvemask::Slot::Sky, uMin, vMin,
                                            uMax, vMax)) {
            hv = vMax;        // 天空线框底边 = 地平线
        }
        hv = clampf(hv, 0.15f, 0.97f);
    } else {
        hv = clampf(hv, 0.0f, 1.0f);   // #2131 天际线全义 0=图底(全天空)~1=图顶(全地面)
    }
    // 一阶平滑 (τ=0.15s): 线框编辑拖动时地平线连续移动
    static float s_hvSmooth = -1.0f;
    if (s_hvSmooth < 0.0f) s_hvSmooth = hv;
    float alpha = 1.0f - expf(-dt / 0.15f);
    s_hvSmooth += (hv - s_hvSmooth) * alpha;
    if (fabsf(s_hvSmooth - hv) < 0.0005f) s_hvSmooth = hv;
    g_state.horizonV = s_hvSmooth;

    // ── 昼夜/天气光照色 (#10077): 供粒子系统等受光物体光照相乘 ──
    // 与 ps_sky.hlsl sceneLight (#9631) 同源: 昼夜强度/暮暖/夜蓝/风暴压暗/
    // 闪电瞬时打光, lightInfluence 门控; 不含图片亮度自适应与饱和/对比度
    // (那是照片调光专用, 粒子是3D受光物体只取光照本身)。
    // 天空线框不存在 → 恒等 (1,1,1), 粒子零回归。
    if (!p.skyEnabled) {
        g_state.partLight[0] = g_state.partLight[1] = g_state.partLight[2] = 1.0f;
    } else {
        float nightF = 1.0f - g_state.dayF;
        float duskF = expf(-fabsf(g_state.sunDir[1]) * 5.5f);
        float stormF = smoothstepf(0.55f, 1.0f, p.cloudCoverage);
        // HDR 强度: 昼 1.0 → 夜 0.14 (月光抬升); 闪电瞬时打光夜间最显著
        float inten = 1.0f - nightF * (1.0f - (0.14f + 0.06f * g_state.moonI));
        inten += g_state.flashScene * (2.6f + 1.6f * nightF);
        // 风暴压暗 (与天空同族, 略浅保持画面可读)
        float storm = 1.0f - stormF * 0.48f;
        // #12675 风主令: 浑浊整体降低天空光照 (雾霾吸光压暗环境光)
        float haze = hazeAmbientMul(p.turbidity);
        // 色相: 晨昏暖橙 × 夜间月光蓝, 闪光冷白 (两层lerp相乘再向闪白lerp,
        // 与 sceneLight 的 warmTint*nightTint→flash lerp 严格同式)
        float flashTint = g_state.flashScene * 0.35f;
        const float kWarm[3]  = {1.08f, 0.78f, 0.55f};
        const float kNight[3] = {0.62f, 0.74f, 1.12f};
        const float kFlash[3] = {0.85f, 0.92f, 1.12f};
        for (int c = 0; c < 3; c++) {
            float warm = 1.0f + (kWarm[c] - 1.0f) * duskF * 0.6f;
            float night = 1.0f + (kNight[c] - 1.0f) * nightF * 0.85f;
            float tint = warm * night;
            tint += (kFlash[c] - tint) * flashTint;
            // 曝光跟随: 天空/海洋线性域乘 exposure, 天空投到场景的光强
            // 同乘 — 粒子/图片光照与天空亮度同步变化
            float w = inten * storm * haze * tint * p.exposure;
            g_state.partLight[c] = clampf(1.0f + (w - 1.0f) * p.lightInfluence, 0.0f, 4.0f);
        }
    }
}

// ---------------------------------------------------------------------------
// per-image 加载 / 自动保存
// ---------------------------------------------------------------------------
void loadForImage(const std::string& imagePath) {
    if (!weatherLoadFromOverlay(imagePath)) {
        mutateParams([](Params& p) { p = Params(); });   // 无记录 → 默认 (开关=false)
    }
    clampWaveCoupling();   // #10189 波陡约束
    g_cycleT = -1.0f;      // 运行钟失效: autoCycle 从本图手设时刻重新播种
                           // (跨图相位不延续, 与动画钟复位同语义)
    g_lastSavedJson = paramsToJsonString(params());
}

void resetAnimClock() {
    g_state.timeSec = 0.0f;
}

// ---------------------------------------------------------------------------
// 天气→粒子联动 (#9632/#9642): 面板降水类型/闪电强度 → 雨/雪/冰雹/闪电
// 发射器。 参数与面板/物理三源权威默认严格同源 (particle_ui applyTypeDefaults
// + createCustomEmitter 几何 + getDefaultParams/Vfx/Mass):
//   - 雨: alpha=0.3 / 顶部发射带(图外 sh*0.15 落入画面) / 寿命2s / 500px/s
//   - 雪: 雪flake变体(textureIndex 0-3 域, 锁定0) / 顶部带 / 慢速飘落
//   - 冰雹: 实心雹变体4 / 顶部带 / 1600px/s 快坠
//   - 闪电: 全图模式 / 寿命0.48s / vfxB=100 抖动 / vfxD=7 递归 / 风=0
//   - 风: 雨/雪/雹跟随全局风(微风/声浪)直接通道 — 雪雹=类型权威系数,
//     雨=全屏雨帘倾斜(globalWind); extWind云风注入废除 (#2441)
// 雨与冰雹由 main_dx11 既有注入路径驱动水波高度场 (海洋与经典水波同源);
// 雪flake不注水波 (物理正确)。 仅管理本模块自建发射器, 不碰用户发射器。
// ---------------------------------------------------------------------------
void syncWeatherParticles(float dt) {
    if (aq::fastRenderBypass()) return;   // (#2361) 授权档天气粒子真跑(慢=代价)
    // #10189 风主令: 特效级别=无 — 天气粒子/闪电全旁路 (粒子渲染/update
    // 已被 main_dx11 effectsDisabled 门控短路+killAll 清场, 此处 return
    // 同时停掉闪电 flash 产生源; 切回特效档自动恢复发射器同步)
    if (aq::effectsDisabled()) return;
    particles::ParticleSystem* ps = particles::g_particleSystem;
    if (!ps) return;

    const Params& p = params();

    // ── 闪电 (#9656-D / #2919 / #14904): 双泊松分频 — 云内闪 (I=1 平均1次/秒,
    //    云层内部照亮+轻微全图提亮) 与 云外bolt; bolt频率与**风暴强度耦合**
    //    (max(雨强,云覆盖率)): 旧固定1次/6秒 → 雨开启时风主实测"发生频率太低
    //    和原先设计不符"(暴雨应有密集雷击); 现 rate = lightning*(0.25+0.75*storm)
    //    → 暴雨+闪电满档≈1次/秒, 无雨弱云≈1次/4秒。
    //    bolt事件闪点单独缓存(s_boltFX/FY): 旧每帧用 g_state.flashX/Y 同步发射器
    //    → 随后的云内闪把 bolt 对拖到别处 = "位置不在天空闪光处"(#14904)。
    static float s_boltWin = 0.0f;      // bolt发射窗口余量(秒)
    static float s_boltFX = 0.5f;       // bolt事件专属闪点(图片UV)
    static float s_boltFY = 0.18f;
    static bool s_boltReloc = false;    // bolt事件换了闪点(下方电极段据此清旧对)
    static float s_boltTilt = 0.0f;     // (#14948)本事件通道倾角rad(0=垂直向下,正=右偏)
    static float s_boltLenK = 1.0f;     // (#14948)本事件通道长度系数0.45~1.25
    if (p.lightning > 1e-4f) {
        static std::mt19937 s_rng(0x21005eed);
        std::uniform_real_distribution<float> u01(0.0f, 1.0f);
        // 云内闪: 1次/秒 × I (回闪连击 1~3 发, 间隔极短 → 肉眼读作一次频闪)
        if (u01(s_rng) < 1.0f - expf(-p.lightning * 1.0f * dt)) {
            g_state.flash = 1.35f;                 // 云内亮核
            g_state.flashScene = 0.10f;            // 全图轻微同步 (#9656三轮: ×0.3 降过亮)
            // (#14904) bolt发射窗内云内闪沿用bolt闪点: 否则随机闪点把天空照亮挪到别处,
            // 与已锁定的闪电通道错位(风主"天气闪电位置不在天空闪光处")
            if (s_boltWin > 0.0f) { g_state.flashX = s_boltFX; g_state.flashY = s_boltFY; }
            else {
                g_state.flashX = 0.12f + u01(s_rng) * 0.76f;
                float hTop = clampf(g_state.horizonV - 0.06f, 0.08f, 0.9f);
                g_state.flashY = 0.06f + u01(s_rng) * (hTop - 0.06f);
            }
            if (u01(s_rng) < 0.45f) {            // 部分事件带1~2次回击
                g_state.flash = 1.0f;            // (衰减14/s, 70ms后仍>0.35,
            }                                    //  视觉合并为一次强闪)
        }
        const float precipK = clampf(p.precipIntensity, 0.0f, 1.0f);
        const float covK = clampf(p.cloudCoverage, 0.0f, 1.0f);
        const float storm = precipK > covK ? precipK : covK;   // (maxf不存在于本文件)
        if (u01(s_rng) < 1.0f - expf(-p.lightning * (0.25f + 0.75f * storm) * dt)) {
            g_state.flash = 1.0f;
            g_state.flashScene = 0.30f;           // 全量打光 (三轮: ×0.3)
            g_state.flashX = 0.2f + u01(s_rng) * 0.6f;
            float hTop = clampf(g_state.horizonV - 0.04f, 0.06f, 0.9f);
            g_state.flashY = 0.10f + u01(s_rng) * (hTop - 0.10f) * 0.55f;
            s_boltFX = g_state.flashX;            // 本事件闪点锁定(云内闪不得挪动bolt)
            s_boltFY = g_state.flashY;
            s_boltWin = 0.05f;                   // (#14956)单次发射脉冲窗(每侧恰1粒, maxParticles=1); 无回击补发
            s_boltReloc = true;                  // 新闪点: 下方电极段据此清旧对(见该段注释)
            // (#14948风主令)通道方向/长度逐事件随机 — 旧固定"闪点正下方0.52屏高"⇒
            // 每次都是同一根竖直通道。常规±34°摆动, 22%概率叠加0.6~1.1rad大斜角
            // (斜击/近水平云间通道), 长度0.45~1.25×基准。
            float tilt = (u01(s_rng) - 0.5f) * 1.19f;
            if (u01(s_rng) < 0.22f)
                tilt += (u01(s_rng) < 0.5f ? -1.0f : 1.0f) * (0.6f + 0.5f * u01(s_rng));
            s_boltTilt = tilt;
            s_boltLenK = 0.45f + 0.8f * u01(s_rng);
        }
    }

    const float sw = (float)g_viewer.screenW;
    const float sh = (float)g_viewer.screenH;
    if (sw < 8.0f || sh < 8.0f) return;

    // 全局风(微风/声浪) → 降水风 (#2441风主令: 雨/雪/冰雹方向不再跟随
    // 云风向, 改为跟随全局风力风向(微风/声浪主导); 云风仅驱动云体平流)。
    // 雪(雹)/雨: 标准微风/声浪直接通道消费者 — breezeScale/airwaveScale=类型
    //   权威默认(#2720风主令: 雪1000/雨500, 与面板发射器同源同响应);
    // extWind外部注入(旧云风通道)废除 — 粒子受风仅剩微风/声浪通道。
    // 发射带几何用有效横向风力(各力×各自系数, 与GPU b3_forces同式;
    // 域≈旧windStr: 默认微风1e-4×20000≈2, 强风饱和更大);
    // 一阶平滑(τ=0.25s): 声浪瞬态不闪发射速率/带宽, 保留包络
    const int wTypeI = (p.precipKind == 1) ? (int)particles::ParticleType::Rain
                                           : (int)particles::ParticleType::SnowHail;
    const float wBz = particles::getDefaultBreeze((particles::ParticleType)wTypeI);
    const float wAz = particles::getDefaultAirwave((particles::ParticleType)wTypeI);
    const float rawBx = getBreezeForceX();   // 物理空间X=粒子世界X=右(Y翻转不涉X)
    const float rawAx = getDirectWindForceX() + getClothWindForceX();
    static float s_wx = 0.0f;                // 平滑有效横向风(含per-type系数)
    {
        const float effX = rawBx * wBz + rawAx * wAz;
        const float wa = 1.0f - expf(-dt / 0.25f);
        s_wx += (effX - s_wx) * wa;
    }
    // 风漂移余量: 物理推导 d_max=½·accel·L² (accel=effX×100px/s², 雪/雹
    // 寿命GPU钳5.5s → d_max≈0.4·effX·屏宽); 顶部发射带向上风侧外扩该行程,
    // 出生粒子全寿命内漂入画面 (旧1.5系数为云风力域标定, 新力域下过宽13×
    // — 粒子死在屏外带内+发射率虚高); rate×bandMul维持画面内密度不变
    const float driftW = fabsf(s_wx) * sw * 0.4f;              // 漂移行程(图宽比)
    const float bandMul = 1.0f + driftW / (sw > 1.0f ? sw : 1.0f);
    // 发射带上风侧偏移 ±driftW/2: 带=[-driftW,+sw/2](右风) — 上风边缘粒子
    // 全寿命恰漂抵画面, 下风边缘=画面右缘 (旧式 -windXN×driftW/2 在风力>1时
    // 二次爆炸 — cloudWind=250默认档band偏移达110屏外, 同域缺陷顺带修复)
    const float bandOffX = (s_wx < 0.0f ? 1.0f : -1.0f) * driftW * 0.5f;

    static int s_precipId = -1;
    static int s_precipKind = -1;
    static int s_lightPosId = -1;   // (#2919)闪电bolt=正电场(流光sv7)发射器
    static int s_lightNegId = -1;   // (#2919)闪电bolt=负电场(流光sv7)发射器

    // 面板/物理权威默认 (rpcMakeEmitter 同源) + 顶部发射带几何
    auto mkBase = [&](particles::ParticleType t, particles::EmitterConfig& c,
                      bool topBand) {
        c.type = (int)t;
        particles::TypeParams tp = particles::getDefaultParams(t);
        float a = 0.f, b = 0.f, cc = 0.f;
        particles::getDefaultVfx(t, a, b, cc);
        c.vfxA = a; c.vfxB = b; c.vfxC = cc;
        c.vfxD = particles::getDefaultVfxD(t);
        c.vfxE = particles::getDefaultVfxE(t);
        c.vfxF = particles::getDefaultVfxF(t);
        c.massOverride = particles::getDefaultMass(t);
        c.sizeOverride = tp.sizeBase;
        c.lifeOverride = tp.lifeBase;
        c.speedOverride = tp.speedBase;
        c.gravityOverride = tp.gravity;
        c.windFactorOverride = tp.windFactor;
        // 全局风(微风/声浪)直接通道系数 (#2441): 降水=类型权威默认
        // (雪雹20000/15000标准消费者; 雨0/0 — 全屏雨帘自带倾斜);
        // 闪电=0 (瞬时闪道不受风)
        if (topBand) {
            c.breezeScale = particles::getDefaultBreeze(t);
            c.airwaveScale = particles::getDefaultAirwave(t);
        } else {
            c.breezeScale = 0.0f;
            c.airwaveScale = 0.0f;
        }
        c.viewAngle = particles::getDefaultViewAngle(t);
        c.shape = particles::EmitterShape::Box;
        c.dirX = 0.0f; c.dirY = -1.0f; c.dirZ = 0.0f;
        c.coneAngle = 30.0f;
        c.textureIndex = -1;
        if (topBand) {
            // createCustomEmitter mode1 (雨/雪/雹): 图外顶带出生落入画面
            // #9656五轮: 带向上风侧偏移+外扩 (雪雹被风横扫出画面根治)
            c.posX = bandOffX;                     // 上风侧偏移 (风把粒子吹进画面)
            c.posY = sh * 0.5f + sh * 0.15f;
            c.posZ = 0.0f;
            c.sizeX = sw + driftW;
            c.sizeY = sh * 0.15f;
            c.sizeZ = 200.0f;
        } else {
            // mode0 全图 (闪电)
            c.posX = 0.0f; c.posY = 0.0f; c.posZ = 0.0f;
            c.sizeX = sw * 0.8f;
            c.sizeY = sh * 0.8f;
            c.sizeZ = 200.0f;
        }
    };

    // 降水 kind → (type, rate, max, tex, alpha, vfxA) — 参数随强度滑条联动
    // (#9656-C / 二轮×4增强 / #9985风主雨曲线重标定)
    // #10251风主令: 场景尺度 = 图片(显示域)高度对应近场10米 —
    // 真实速度m/s × sh/kSceneMeters = 本屏px/s, 任意分辨率穿越时长恒定
    // (根治旧绝对px/s雪112/雹600在高分屏穿越19s/8.8s超慢)
    const float kSceneMeters = 10.0f;
    const float I = clampf(p.precipIntensity, 0.05f, 1.0f);
    int pType = -1, tex = -1;
    float rate = 0, vfxA = 0.85f, vfxB = 0.70f, vfxC = 0.65f;
    float alpha = 1.0f, size = 0.0f, snowLife = 0.0f;
    float fallVpx = 0.0f, fallLife = 0.0f;   // 雪雹真实坠速px(s)/寿命(米制)
    int maxp = 64;
    switch (p.precipKind) {
        case 1:  // 雨 #9985(风主): I=0.05→密度0.05/粗细0.15/不透明0.5/水花0.2,
                 // I=1→密度0.5/粗细0.45/不透明0.8/水花1.5, 中间线性平滑过渡;
                 // 速率/容量随密度同比例(轻雨少滴少涟漪, 全屏雨层
                 // uIntensity=rate/40 与密度观感一致)
            {
                const float t = (I - 0.05f) / 0.95f;      // 平滑过渡因子 0~1
                pType = (int)particles::ParticleType::Rain;
                rate = 16.0f + 144.0f * t;                // 密度同比例 16~160
                maxp = 32 + (int)(288.0f * t + 0.5f);     // 32~320
                alpha = 0.50f + 0.30f * t;                // 不透明度 0.5~0.8 (#2525风主令)
                vfxA = 0.05f + 0.45f * t;                 // 密度 0.05~0.5
                vfxB = 0.5f + 0.30f * t;                 // 雨丝粗细
                vfxC = 0.2f + 1.3f * t;                   // 水花 0.2~1.5
                // 雨粒终端速度 4~8 m/s; 海洋模式按图片高=10m 换成 px/s,
                // 与粒子物理尺度 particlePxPerM 同源, 触水时刻与落速一致
                float imgH = sh;
                if (particles::g_particleSystem) {
                    const float* icr = particles::g_particleSystem->imgContentRect();
                    if (icr && icr[3] > 1.0f) imgH = icr[3];
                }
                const float rainMs = 4.0f + 4.0f * I;
                const float rainFall = p.oceanEnabled
                    ? (rainMs * imgH / kSceneMeters)
                    : (500.0f * (imgH / 1000.0f));
                fallVpx = p.oceanEnabled ? rainFall : 0.0f;
                fallLife = (sh * 1.225f) / (std::max)(rainFall, 40.0f) + 0.8f;
            }
            break;
        case 3:  // 雪 (flake变体0; #9656五轮: 大小域2~10随强度, 湍流0.3~0.6)
            // #10150风主令: 密度×3 (强度1过稀)
            // #10251风主令: 真实雪花坠速 — 气象终端速度0.5~2m/s,
            // 0.8(弱)~2.0(急雪) m/s 随强度; 换算基准=图高10米
            fallVpx = (0.8f + 1.2f * I) * sh / kSceneMeters;
            pType = (int)particles::ParticleType::SnowHail;
            // 密度补偿: 稳态屏内数N=rate×穿越时长, 速度提升×(v/旧112px/s)补
            // #10265风主令: 发射率×0.3 (过密)
            // #2441风主令: 发射率×5 (0.3→1.5), maxp×5 (3000→15000)
            rate = (24.0f + 336.0f * I) * (fallVpx / 112.0f) * bandMul * 1.5f;
            // 寿命几何推导: 出生(≈1.5×水矩形半高)→图底全程,
            // ×0.85覆盖风扰/摇摆路径变长
            snowLife = (sh * 1.225f) / (fallVpx * 0.85f) + 1.0f;
            maxp = (int)(15000.0f * bandMul + 0.5f);
            tex = 0; size = (2.0f + 8.0f * I) * 0.4f;  // ×0.4(#2441风主令: ×1.33)
            break;
        case 4:  // 冰雹 (实心雹变体4; #9656五轮: 大小域3~12)
            // #10251风主令: 真实冰雹坠速 — 雹径1~3cm终端速度9~18m/s,
            // 8(小雹弱降)~15(大雹砸落) m/s 随强度; 换算基准=图高10米
            // #2441风主令: 下落速度减半 → 4~7.5m/s (寿命/密度补偿经
            // fallVpx 单源自动适配; 4K端1620px/s<2000钳, 失真顺带消除)
            // #10251风主令: 过密 → maxp/发射率基数减半(1800→900, 24+336I→12+168I)
            // #2441风主令: 发射率×3 (0.3→0.9), maxp×3 (900→2700)
            // #2441风主令(再×3): 发射率×3 (0.9→2.7), maxp×3 (2700→8100)
            fallVpx = (4.0f + 3.5f * I) * sh / kSceneMeters;
            pType = (int)particles::ParticleType::SnowHail;
            rate = (12.0f + 168.0f * I) * (fallVpx / 600.0f) * bandMul * 2.7f;  // ×(v/旧600)补密度
            fallLife = (sh * 1.225f) / fallVpx + 0.6f;   // 出生带→图底+余量
            maxp = (int)(8100.0f * bandMul + 0.5f);
            tex = 4; size = (3.0f + 9.0f * I) * 0.4f;  // ×0.4(#2441风主令: ×1.33)
            break;
        default: break;   // 0关; 2=旧暴雨已删(#9656)→按关处理
    }

    // #9656五轮: 发射器槽位归属校验 — clearEmitters(切图sidecar应用/面板
    // 重建/applySettingsList)清空全部发射器后, s_precipId失效且槽位可能被
    // sidecar发射器复用; 旧逻辑按id盲写=污染用户slot + 天气发射器永久消失
    // (雪雹只显示sidecar旧雹槽/参数全错乱的根因)。签名=type+textureIndex。
    auto ownEmitterValid = [&](int id, int wantType, int wantTex) {
        if (id < 0 || id >= ps->getEmitterCount()) return false;
        const particles::EmitterConfig& c = ps->getEmitter(id);
        return c.type == wantType && c.textureIndex == wantTex;
    };
    if (pType < 0) {
        // 关降水: 只移除确实归属我们的槽 (防误杀sidecar复用槽)
        // 七轮: 同款规避 — 置rate=0+定向清场+销毁, 不依赖remove→复用链
        if (s_precipId >= 0 && s_precipId < ps->getEmitterCount()) {
            particles::EmitterConfig& c = ps->getEmitter(s_precipId);
            const int t = c.type;
            if (t == (int)particles::ParticleType::Rain ||
                t == (int)particles::ParticleType::SnowHail) {
                c.emitRate = 0.0f;
                ps->killEmitterParticles({s_precipId});
                ps->removeEmitter(s_precipId);
            }
        }
        s_precipId = -1; s_precipKind = -1;
    } else {
        const bool kindChanged = (s_precipKind != p.precipKind);
        const bool stale = kindChanged || !ownEmitterValid(s_precipId, pType, tex);
        if (stale) {
            // 槽位被他人复用时不remove (归属他人), 直接新建自愈
            particles::EmitterConfig c;
            mkBase((particles::ParticleType)pType, c, true);   // 顶部出生带 (#9656三轮)
            c.emitRate = rate;
            c.maxParticles = maxp;
            c.textureIndex = tex;
            // #2441风主令: 冰雹质量减半 — 基准=面板冰雹权威质量3(particle_ui
            // switchVariant变体切换语义) → 天气雹1.5 (massInv 0.67/drag 0.02:
            // 比面板雹更随风摆, 仍保留雹的坠砸层次)。旧mkBase族默认0.1=
            // flake轻档, type8气动钳制下无雹感。GPU uTypeMass[8] per-type,
            // 雪(0.1)/雹(1.5)不同时发射无互串
            if (p.precipKind == 4) c.massOverride = 1.5f;
            c.colorAlpha = alpha;
            c.vfxA = vfxA;
            // #9985: 雨丝粗细(vfxB)/水花(vfxC)随强度联动 (仅雨; 雪雹保持
            // mkBase 的类型默认, 勿用 Rain 值覆盖)
            if (p.precipKind == 1) { c.vfxB = vfxB; c.vfxC = vfxC; }
            if (size > 0.0f) c.sizeOverride = size;   // 雪雹大小随强度 (#9656)
            // #10251: 雪雹真实坠速(米制换算px/s)走 emitShift.w 绝对通道
            // (b2 fallTargetPx/cs_emit初速直读); speedOverride=-1 不写
            // per-type滑条槽(否则污染同场面板雪雹的famK路径)
            if (fallVpx > 0.0f) {
                c.fallSpeedPx = fallVpx;
                c.speedOverride = -1.0f;
            }
            // 寿命按屏高几何推导: 雪=snowLife(全程+方差余量), 雹=fallLife
            // (#10150旧10s硬编码高分屏行程不足; GPU侧hv4-5钳5.5s内)
            if (snowLife > 0.0f) c.lifeOverride = snowLife;
            if (fallLife > 0.0f) c.lifeOverride = fallLife;
            // #9656旧0.35(仅调制湍流噪声幅度); #2902风主令: 风感度全通道
            // 线性0~2默认1.0 — wf=1=当前观感(旧版微风/声浪不乘windFactor=恒×1)
            c.windFactorOverride = 1.0f;
            if (s_precipId >= 0 && s_precipId < ps->getEmitterCount()) {
                // 七轮: 旧槽归属我方(type8/rain同族) → 就地改写+定向清场
                // (面板参数变更同语义), 不走 remove→add 复用路径 —
                // #9733实测该路径GPU配额计数(2+slot)中毒, 槽内零发射
                // (clear重建新槽立即恢复, 同config排除参数因素);
                // 归属他人(如sidecar槽)不动其槽, 走新建。
                particles::EmitterConfig& old = ps->getEmitter(s_precipId);
                if (old.type == (int)particles::ParticleType::SnowHail ||
                    old.type == (int)particles::ParticleType::Rain) {
                    old = c;                          // 就地改写(槽位/几何不变)
                    ps->killEmitterParticles({s_precipId});  // 旧参数粒子清场(面板语义)
                } else {
                    s_precipId = ps->addEmitter(c);   // 他人槽: 新建
                }
            } else {
                s_precipId = ps->addEmitter(c);
            }
            s_precipKind = p.precipKind;
        } else {
            // 已存在: 实时同步速率/容量/密度/透明度/大小/风 (强度滑条即时生效)
            particles::EmitterConfig& c = ps->getEmitter(s_precipId);
            c.emitRate = rate;
            c.maxParticles = maxp;
            c.vfxA = vfxA;
            c.colorAlpha = alpha;
            // #9985: 雨丝粗细/水花实时联动 (仅雨)
            if (p.precipKind == 1) { c.vfxB = vfxB; c.vfxC = vfxC; }
            if (size > 0.0f) c.sizeOverride = size;
            if (snowLife > 0.0f) c.lifeOverride = snowLife;  // 窗口尺寸变化即时适配
            // #10251: 坠速随分辨率即时重算; 寿命防0覆盖(雪fallLife=0勿冲掉snowLife,
            // 实测该bug曾把雪lifeOverride清0→粒子0.1s即死屏外带内不可见)
            if (fallVpx > 0.0f) {
                c.fallSpeedPx = fallVpx;
                c.speedOverride = -1.0f;
                if (fallLife > 0.0f) c.lifeOverride = fallLife;
            } else if (p.precipKind == 1) {
                c.fallSpeedPx = -1.0f;
            }
            if (p.precipKind == 1 && fallLife > 0.0f) c.lifeOverride = fallLife;
            // 发射带几何实时跟踪 (#2441: 全局风方向/风力动态变化 — 创建时
            // 冻结的偏移/带宽不再适用; posY/sizeY 顺带随窗口尺寸即时适配)
            c.posX = bandOffX;
            c.posY = sh * 0.5f + sh * 0.15f;
            c.sizeX = sw + driftW;
            c.sizeY = sh * 0.15f;
        }
    }

    // 闪电bolt (#9656-D / #2919改造 / #14956风主令): 原「闪电」粒子类别已删除 → 用一对
    // 正/负电场(流光sv7)在闪点邻域贯通放电复现bolt。**跟随bolt闪光事件立刻放电**:
    // 事件触发极短发射脉冲(每侧恰1粒) → fieldRangePx覆盖电极间距使贯通判据当场命中
    // (不等"可达域") → 一条放电线显示0.2s后随粒子一起销毁。无回击补发(风主令: 从来没
    // 要求回击); 只有bolt事件有通道, 云内闪仅照亮云层(原始设计逻辑)。常态零速率;
    // 全图打光(flashScene)不变。
    const int kFL = (int)particles::ParticleType::Spark;
    const bool lightValid =
        ownEmitterValid(s_lightPosId, kFL, particles::kSparkFieldVariant) &&
        ownEmitterValid(s_lightNegId, kFL, particles::kSparkFieldVariant);
    if (p.lightning <= 1e-4f) {
        // 七轮: 关闭路径同降水 — 就地置rate=0+清场, 不走removeEmitter
        // (复用链槽位中毒同款规避; remove被吞/复用后残留id幽灵写)
        if (lightValid) {
            ps->getEmitter(s_lightPosId).emitRate = 0.0f;
            ps->getEmitter(s_lightNegId).emitRate = 0.0f;
            ps->killEmitterParticles({s_lightPosId, s_lightNegId});
        }
        s_lightPosId = -1; s_lightNegId = -1;
        s_boltWin = 0.0f;
    } else {
        if (s_boltWin > 0.0f) s_boltWin -= dt;
        // (#14904)bolt事件换了闪点 → 先清旧电极对: 旧粒子仍存活时会被弹性归位拉向新
        // 锚点(实测相对发射点偏移~1200px), 通道出现在与天空闪光无关的位置上。
        if (lightValid && s_boltReloc) ps->killEmitterParticles({s_lightPosId, s_lightNegId});
        s_boltReloc = false;
        const float lRate = s_boltWin > 0.0f ? 90.0f : 0.0f;
        // 闪点 = **本bolt事件**锁定的闪光位置(#14904: 通道必须出现在天空闪光处)。
        // (#14956/#14904根因)贯通主线由**负极**粒子绘制 ⇒ 两端电极必须在画面内:
        // 负极=闪点(云底), 正极在其下方 boltLen 处(云地闪, 通道自闪点向下展开),
        // 整体钳制不触边。
        // **坐标系单源**: 粒子pos域=ParticleSystem::screenW_/H_(渲染RT=图片内容矩形),
        // 而 g_viewer.screenW/H 是交换链尺寸(高DPI下≈2.4×RT) — 旧直用后者放置电极 ⇒
        // boltLen/闪点整体超界, VS画布又被 viewHalf*1.1 钳制 → 整条通道被裁掉, 只在画面
        // 顶边露一小块(风主实测"天气闪电完全没有显示")。
        int psW = 0, psH = 0;
        ps->getScreenSize(psW, psH);
        const float bsw = (psW > 16) ? (float)psW : sw;   // pos域宽(回退窗口尺寸)
        const float bsh = (psH > 16) ? (float)psH : sh;   // pos域高
        const float bx = (s_boltFX - 0.5f) * bsw;
        const float by = (0.5f - s_boltFY) * bsh;
        // (#14948风主令)通道按本事件随机倾角/长度展开的斜段(旧固定竖直 ⇒ 单一形态):
        // pos域y向下为负, 倾角正值向右偏。两端整体平移保持间距不变(钳制不得缩短通道,
        // 否则 fieldRangePx/画布扩幅与贯通判据失配)。
        const float boltLen = 0.52f * bsh * s_boltLenK;
        float xNeg = bx, yNeg = by;                     // 负极=闪点(FS在负极侧画贯通主线)
        float xPos = bx + sinf(s_boltTilt) * boltLen;   // 正极(通道另一端)
        float yPos = by - cosf(s_boltTilt) * boltLen;
        const float mL = -0.46f * bsw, mR = 0.46f * bsw, mB = -0.46f * bsh, mT = 0.46f * bsh;
        float minx = xNeg < xPos ? xNeg : xPos, maxx = xNeg > xPos ? xNeg : xPos;
        float miny = yNeg < yPos ? yNeg : yPos, maxy = yNeg > yPos ? yNeg : yPos;
        if (minx < mL) { float d = mL - minx; xNeg += d; xPos += d; }
        else if (maxx > mR) { float d = maxx - mR; xNeg -= d; xPos -= d; }
        if (miny < mB) { float d = mB - miny; yNeg += d; yPos += d; }
        else if (maxy > mT) { float d = maxy - mT; yNeg -= d; yPos -= d; }
        // 强度保持过电压比 k≈1.3~2.3(击穿300): 双方强度和=800~1400 <8000 ⇒
        // FS贯通主线数=1条(#14904"只有一条主线"), 且画布按物理过电压比取尺度
        // (与面板量程±5000无关) → 长度与原设计一致。
        const float strength = 400.0f + 300.0f * p.lightning;  // 万伏/米
        auto mkField = [&](float fx, float fy, float signKV) {
            particles::EmitterConfig c;
            mkBase(particles::ParticleType::Spark, c, false);
            c.textureIndex = particles::kSparkFieldVariant;  // 锁定sv7(禁随机变体)
            c.emitPositionMode = 4;                          // 固定位置语义
            c.shape = particles::EmitterShape::Box;          // 零尺寸盒=精确点
            c.sizeX = c.sizeY = c.sizeZ = 0.0f;
            c.posX = fx; c.posY = fy; c.posZ = 0.0f;
            c.fieldRangePx = boltLen * 1.2f;   // (#14956)影响半径覆盖电极间距 ⇒ 贯通判据出生帧即命中(不等"可达域")
            c.massOverride = 0.0f;   // 电场粒子质量0(同轻飘物漂浮)
            c.sizeOverride = particles::kFieldBodySizePx;    // 本体默认不显示
            c.speedOverride = 2.0f;  // 近静止出生(Spark族默认150不适用电场)
            c.lifeOverride = 0.3f;   // (#14956)放电0.2s后销毁(CS贯通时截到弧长); 未贯通也速死不残留
            c.vfxA = 0.0f;           // (#14948风主令)天气闪电**只用一条异性放电线**: 闪烁频率0 ⇒
                                     // 两侧电极不产生单电场电晕丝(CS/FS事件率λ=0), 只显示贯通主线
            c.vfxB = signKV;         // 电场强度(万伏/米, 带号)
            c.vfxC = 1.0f;           // 充能时间(s) — 回击间隔
            c.maxParticles = 1;    // 每侧1粒 — 多粒重叠画布会把贯通电弧区糊成死白团
            c.colorAlpha = particles::kFieldBodyAlpha;   // (#14862)本体全透明(只放电辉光可见)
            c.glowR = particles::kFieldGlowR; c.glowG = particles::kFieldGlowG;
            c.glowB = particles::kFieldGlowB;            // (#14861)紫罗兰电离基调
            c.emitRate = lRate;
            return c;
        };
        if (!lightValid) {
            s_lightPosId = ps->addEmitter(mkField(xPos, yPos, strength));
            s_lightNegId = ps->addEmitter(mkField(xNeg, yNeg, -strength));
        } else {
            particles::EmitterConfig& cp = ps->getEmitter(s_lightPosId);
            particles::EmitterConfig& cn = ps->getEmitter(s_lightNegId);
            cp.emitRate = lRate; cn.emitRate = lRate;
            cp.vfxB = strength; cn.vfxB = -strength;   // 强度随闪电强度滑条实时
            cp.posX = xPos; cp.posY = yPos;            // (#14948)随机斜段两端
            cn.posX = xNeg; cn.posY = yNeg;
        }
    }
}

// 主循环节流调用: 参数变化 → 写回 imageWeather + 触发 .fcc.json 落盘
void autoSaveIfChanged(double now) {
    // #2133: 实时天气接管期间不落盘 — 实时模拟值是运行期覆盖,
    // per-image 磁盘保持用户手设(关闭时 weather.lua 恢复快照后解除)
    if (g_liveApply) return;
    if (g_lastSaveCheck > 0.0 && now - g_lastSaveCheck < 0.5) return;
    g_lastSaveCheck = now;
    // 全字段比较: timeOfDay 恒为用户手设(autoCycle 运行钟不回写 params),
    // 拨动时刻滑条=用户配置变化正常落盘; 循环漂移不再触发持续重写
    // (旧排除口径的副作用: 手拨时刻永不落盘, 落盘的都是循环漂移快照)
    std::string curCmp = paramsToJsonString(params());
    if (curCmp == g_lastSavedJson) return;
    // #13708-3 (风主令: 拖动期间不应该更新系统缩略图): 拖动天球期间参数
    // 持续变化, 若照常落盘 → saveToJson 每次强制缩略图重生成 = 卡死风暴。
    // 静默期(最后拖动1.5s内)跳过, 静止后下一次节流检查统一落盘一次。
    if (now - g_lastSkyDragT < 1.5) return;
    g_lastSavedJson = curCmp;
    std::string img = weatherCurrentImage();
    if (!img.empty())
        weatherSaveToOverlay(img, curCmp);
}

// ---------------------------------------------------------------------------
// Env 注册 (weather.*)
// ---------------------------------------------------------------------------
void registerEnv() {
    auto& env = Env::instance();
    env.registerBool("weather.skyEnabled",
                     [] { return params().skyEnabled; },
                     [](bool v) { mutateParams([v](Params& p) { p.skyEnabled = v; }); },
                     "动态天空总开关(需天空线框)");
    env.registerBool("weather.oceanEnabled",
                     [] { return params().oceanEnabled; },
                     [](bool v) { mutateParams([v](Params& p) { p.oceanEnabled = v; }); },
                     "3D海洋水面总开关(需水面线框)");
    env.registerBool("weather.oceanWireframe",
                     [] { return params().oceanWireframe; },
                     [](bool v) { mutateParams([v](Params& p) { p.oceanWireframe = v; }); },
                     "海洋mesh线框叠加显示(#2180 网格几何调试)");
    env.registerBool("weather.oceanFlowAnim",
                     [] { return params().oceanFlowAnim; },
                     [](bool v) { mutateParams([v](Params& p) { p.oceanFlowAnim = v; }); },
                     "海洋水流UV动画开关(#3499): 关=平流冻结; 开=节能档泡沫/细节波链抽帧平流重渲染");
    env.registerFloat("weather.timeOfDay",
                      [] { return params().timeOfDay; },
                      [](double v) { setTimeOfDay((float)v); },
                      "时刻 0~24 (6日出/12正午/18日落); 用户手设基线(autoCycle不改动), "
                      "运行中生效时刻见 weather.timeOfDayNow");
    env.registerFloat("weather.timeOfDayNow",
                      [] { return state().timeOfDay; }, nullptr,
                      "生效时刻(只读): autoCycle=运行钟当前值, 否则=手设基线");
    env.registerBool("weather.autoCycle",
                     [] { return params().autoCycle; },
                     [](bool v) { mutateParams([v](Params& p) { p.autoCycle = v; }); },
                     "自动昼夜循环(推进运行钟, 不改动手设时刻/不落盘)");
    env.registerFloat("weather.cycleSpeed",
                      [] { return params().cycleSpeed; },
                      [](double v) { mutateParams([v](Params& p) { p.cycleSpeed = (float)v; }); },
                      "循环速度: 每现实秒=特效分钟数(分/秒, 0=实时)");
    env.registerFloat("weather.sunAzimuth",
                      [] { return params().sunAzimuth; },
                      [](double v) { mutateParams([v](Params& p) { p.sunAzimuth = (float)v; }); },
                      "视线中心方位角(度)");
    env.registerFloat("weather.sunMaxElev",
                      [] { return params().sunMaxElev; },
                      [](double v) { mutateParams([v](Params& p) { p.sunMaxElev = (float)v; }); },
                      "正午太阳高度角(度)");
    env.registerFloat("weather.moonPhase",
                      [] { return params().moonPhase; },
                      [](double v) { mutateParams([v](Params& p) { p.moonPhase = (float)v; }); },
                      "月相 0新月~0.5满月~1");
    env.registerFloat("weather.starYaw",
                      [] { return params().starYaw; },
                      [](double v) { mutateParams([v](Params& p) { p.starYaw = (float)v; }); },
                      "#2762 星空方位偏转(度, 夜晚右键拖动写入; 天球矩阵叠加)");
    env.registerFloat("weather.starPitch",
                      [] { return params().starPitch; },
                      [](double v) { mutateParams([v](Params& p) { p.starPitch = (float)v; }); },
                      "#2762 星空俯仰偏转(度, 夜晚右键拖动写入)");
    env.registerFloat("weather.sunDiskSize",
                      [] { return params().sunDiskSize; },
                      [](double v) { mutateParams([v](Params& p) { p.sunDiskSize = (float)v; }); },
                      "#2762 太阳盘直径(度, 滚轮悬停缩放)");
    env.registerFloat("weather.moonDiskSize",
                      [] { return params().moonDiskSize; },
                      [](double v) { mutateParams([v](Params& p) { p.moonDiskSize = (float)v; }); },
                      "#2762 月亮盘直径(度, 滚轮悬停缩放)");
    env.registerFloat("weather.turbidity",
                      [] { return params().turbidity; },
                      [](double v) { mutateParams([v](Params& p) { p.turbidity =
                           (float)(v < 0.0 ? 0.0 : (v > 10.0 ? 10.0 : v)); }); },
                      "大气浑浊度 0~10 (#9677: 0=纯瑞利湛蓝)");
    env.registerFloat("weather.fogDensity",
                      [] { return params().fogDensity; },
                      [](double v) { mutateParams([v](Params& p) { p.fogDensity = (float)v; }); },
                      "地平线雾 0~1");
    env.registerFloat("weather.cloudCoverageRatio",
                      [] { return params().cloudCoverageRatio; },
                      [](double v) { setCloudCoverageRatio((float)v); },
                      "真实云层/天空面积比 0~1 默认0.36 (#15896; 标定映射写 cloudCoverage)");
    env.registerFloat("weather.cloudCoverage",
                      [] { return params().cloudCoverage; },
                      [](double v) { setCloudCoverage((float)v); },
                      "云覆盖率参数 0~1 (shader 消费; 写入同步 coverageRatio #15896)");
    env.registerFloat("weather.cloudDensity",
                      [] { return params().cloudDensity; },
                      [](double v) { mutateParams([v](Params& p) { p.cloudDensity = (float)v; }); },
                       "云密度 0~1");
    env.registerFloat("weather.cloudWind",
                      [] { return params().cloudWind; },
                      [](double v) { mutateParams([v](Params& p) { p.cloudWind =
                           (float)(v < 0.0 ? 0.0 : (v > 1000.0 ? 1000.0 : v)); }); },
                      "云风速 0~1000 m/s");
    env.registerFloat("weather.cloudWindDir",
                      [] { return params().cloudWindDir; },
                      [](double v) { mutateParams([v](Params& p) { p.cloudWindDir = (float)v; }); },
                      "云风向 0~360度");
    env.registerFloat("weather.cloudAltitude",
                      [] { return params().cloudAltitude; },
                      [](double v) { mutateParams([v](Params& p) { p.cloudAltitude = (float)v; }); },
                      "云底高度 0~4000 m");
    env.registerFloat("weather.cloudThickness",
                      [] { return params().cloudThickness; },
                      [](double v) { mutateParams([v](Params& p) { p.cloudThickness = (float)v; }); },
                      "云层厚度 m");
    env.registerFloat("weather.cloudDetail",
                      [] { return params().cloudDetail; },
                      [](double v) { mutateParams([v](Params& p) { p.cloudDetail = (float)v; }); },
                      "云细节侵蚀量");
    env.registerFloat("weather.cloudEvolve",
                      [] { return params().cloudEvolve; },
                      [](double v) { mutateParams([v](Params& p) { p.cloudEvolve =
                           (float)(v < 0.0 ? 0.0 : (v > 1.0 ? 1.0 : v)); }); },
                       "云内部演化速度 0~1");
    env.registerFloat("weather.cloudMouseBrush",
                      [] { return params().cloudMouseBrush; },
                      [](double v) { mutateParams([v](Params& p) { p.cloudMouseBrush =
                           (float)(v < -1.0 ? -1.0 : (v > 1.0 ? 1.0 : v)); }); },
                      "云层轨迹交互 -1驱散~+1生成 (|v|=航迹带宽比例, "
                      "0=关; 鼠标轨迹 #2663)");
    env.registerFloat("weather.starIntensity",
                      [] { return params().starIntensity; },
                      [](double v) { mutateParams([v](Params& p) { p.starIntensity = (float)v; }); },
                      "星空强度 0~2");
    env.registerFloat("weather.exposure",
                      [] { return params().exposure; },
                      [](double v) { mutateParams([v](Params& p) { p.exposure = (float)v; }); },
                      "天空/海洋曝光");
    env.registerFloat("weather.lightInfluence",
                      [] { return params().lightInfluence; },
                      [](double v) { mutateParams([v](Params& p) { p.lightInfluence = (float)v; }); },
                      "场景光照影响强度 0~2 (#9631)");
    env.registerInt("weather.precipKind",
                    [] { return params().precipKind; },
                    [](long long v) { setPrecipKind((int)v); },
                    "降水 0关/1雨/3雪/4冰雹 (#9632/#9656; "
                    "开启雨/雪/冰雹自动抬云层覆盖率/密度下限 #2525)");
    env.registerFloat("weather.precipIntensity",
                      [] { return params().precipIntensity; },
                      [](double v) { mutateParams([v](Params& p) { p.precipIntensity = (float)v; }); },
                      "降水强度 0~1 (#9656 粒子参数联动)");
    env.registerFloat("weather.lightning",
                      [] { return params().lightning; },
                      [](double v) { mutateParams([v](Params& p) { p.lightning = (float)v; }); },
                      "闪电强度 0~1 (#9632)");
    env.registerFloat("weather.flash",
                      [] { return state().flash; }, nullptr,
                      "闪电瞬时亮度(只读)");
    env.registerFloat("weather.horizonV",
                      [] { return params().horizonV; },
                      [](double v) { mutateParams([v](Params& p) { p.horizonV = (float)v; }); },
                      "天际线(图片v): 0=图顶全地面/1=图底全天空, 面板天际线参数=1-v, "
                      "默认0.5; 旧档负值=自动(天空mask底/水面mask顶)");
    env.registerInt("weather.preset", nullptr,
                    [](long long v) { applySkyPreset((int)v); },
                    "写入: 应用自定义天空预设 (索引越界忽略)");
    env.registerFloat("weather.dayFactor", [] { return state().dayF; }, nullptr,
                      "昼夜因子(只读)");
    env.registerFloat("weather.sunElevDeg",
                      [] { return asinf(state().sunDir[1]) * 57.2957795f; },
                      nullptr, "太阳高度角(只读,度)");
    env.registerFloat("weather.waveHeight",
                      [] { return params().waveHeight; },
                      [](double v) {
                          mutateParams([v](Params& p) { p.waveHeight = (float)v; });
                          clampWaveCoupling();   // #10189: 抬波高推波长下限
                      },
                      "海洋有效波高 m");
    env.registerFloat("weather.waveLength",
                      [] { return params().waveLength; },
                      [](double v) {
                          mutateParams([v](Params& p) { p.waveLength = (float)v; });
                          clampWaveCoupling();   // #10189: 压波长受波高下限
                      },
                      "海洋主波长 m");
    env.registerFloat("weather.waveChoppy",
                      [] { return params().waveChoppy; },
                      [](double v) { mutateParams([v](Params& p) { p.waveChoppy = (float)v; }); },
                      "波峰陡度 0~2");
    env.registerFloat("weather.waveDetail",
                      [] { return params().waveDetail; },
                      [](double v) { mutateParams([v](Params& p) { p.waveDetail = (float)v; }); },
                      "细节毛细波 0~2 (#2100: 漏注册env补)");
    env.registerFloat("weather.waveSpeed",
                      [] { return params().waveSpeed; },
                      [](double v) { mutateParams([v](Params& p) { p.waveSpeed = (float)v; }); },
                      "波速倍率");
    env.registerFloat("weather.foamAmount",
                      [] { return params().foamAmount; },
                      [](double v) { mutateParams([v](Params& p) { p.foamAmount = (float)v; }); },
                      "泡沫量 0~2");
    env.registerFloat("weather.shoreSlope",
                      [] { return params().shoreSlope; },
                      [](double v) { mutateParams([v](Params& p) { p.shoreSlope = (float)v; }); },
                      "岸边坡度 tan 0.02~1.0 (#10150: 岸沿高=波高的坡面截断,"
                      "破碎带宽=波高/坡度自动算泡沫)");
    env.registerFloat("weather.reflectionStr",
                      [] { return params().reflectionStr; },
                      [](double v) { mutateParams([v](Params& p) { p.reflectionStr = (float)v; }); },
                      "反射强度 0~2");
    env.registerFloat("weather.refractionStr",
                      [] { return params().refractionStr; },
                      [](double v) { mutateParams([v](Params& p) { p.refractionStr = (float)v; }); },
                      "折射强度 0~2");
    env.registerFloat("weather.sunGlitter",
                      [] { return params().sunGlitter; },
                      [](double v) { mutateParams([v](Params& p) { p.sunGlitter = (float)v; }); },
                      "太阳耀斑 0~2");
    env.registerFloat("weather.cloudShadow",
                      [] { return params().cloudShadow; },
                      [](double v) { mutateParams([v](Params& p) { p.cloudShadow = (float)v; }); },
                      "云影强度 0~1 (0=全局覆盖遮挡; 1=沿光路径云密度光斑) #2100");
    env.registerFloat("weather.camHeight",
                      [] { return params().camHeight; },
                      [](double v) { mutateParams([v](Params& p) { p.camHeight = (float)v; }); },
                       "相机视高 m (域2~60, 默认10)");
    env.registerFloat("weather.camFov",
                      [] { return params().camFov; },
                      [](double v) { mutateParams([v](Params& p) { p.camFov = (float)(v < 30.0 ? 30.0
                                                    : (v > 100.0 ? 100.0 : v)); }); },
                       "相机垂直视角(FOV)度 域30~100, 默认62 (#2412)");
    env.registerFloat("weather.clarity",
                      [] { return params().clarity; },
                      [](double v) { mutateParams([v](Params& p) { p.clarity = (float)v; }); },
                      "水清澈度 0~1");
    env.registerFloat("weather.rippleStr",
                      [] { return params().rippleStr; },
                      [](double v) { mutateParams([v](Params& p) { p.rippleStr = (float)v; }); },
                      "交互波强度 0~20, 默认10");
    env.registerFloat("weather.flowSpeed",
                      [] { return params().flowSpeed; },
                      [](double v) { mutateParams([v](Params& p) { p.flowSpeed =
                           (float)(v < 0.0 ? 0.0 : (v > 10.0 ? 10.0 : v)); }); },
                      "水流速度 0~10 m/s (#2209 波场平流流水, 0=关)");
    env.registerFloat("weather.flowDir",
                      [] { return params().flowDir; },
                      [](double v) { mutateParams([v](Params& p) { p.flowDir = (float)v; }); },
                      "水流方向 0~360度 (0=画面深处, 90=右; #2209)");
    env.registerFloat("weather.edgeFade",
                      [] { return params().edgeFade; },
                      [](double v) { mutateParams([v](Params& p) { p.edgeFade = (float)v; }); },
                      "线框边缘融合 0~1 (legacy: 兼容通道, 写入同步两新字段)");
    env.registerFloat("weather.edgeFadeSky",
                      [] { return params().edgeFadeSky; },
                      [](double v) { mutateParams([v](Params& p) { p.edgeFadeSky = (float)v; }); },
                      "天空线框边缘融合 0~1 (#10112 每种线框mask独立配置)");
    env.registerFloat("weather.edgeFadeWater",
                      [] { return params().edgeFadeWater; },
                      [](double v) { mutateParams([v](Params& p) { p.edgeFadeWater = (float)v; }); },
                      "水面线框边缘融合 0~1 (海洋blend+天空侧水面遮蔽软边)");

    // ── 实时天气 (#2133): UI ↔ lua/weather.lua 共享通道 ──
    env.registerBool("weather.live.enabled",
                     [] { return g_config.weatherLiveEnabled; },
                     [](bool v) { g_config.weatherLiveEnabled = v; settingsSave(); },
                     "实时天气开关 (weather.lua 获取真实天气驱动模拟)");
    env.registerFloat("weather.live.periodMin",
                      [] { return g_config.weatherLivePeriodMin; },
                      [](double v) {
                          g_config.weatherLivePeriodMin =
                              clampf((float)v, 1.0f, 720.0f);
                          settingsSave();
                      },
                      "更新周期(分钟, 默认30)");
    env.registerString("weather.live.location",
                       [] { return liveLocation(); },
                       [](const std::string& v) { setLiveLocation(v); },
                       "地址/城市 (空=IP自动检测并填入)");
    env.registerString("weather.live.status",
                       [] { return liveStatus(); },
                       [](const std::string& v) { setLiveStatus(v); },
                       "实时天气状态行 (weather.lua 发布, 面板显示)");
    env.registerBool("weather.live.apply",
                     [] { return g_liveApply; },
                     [](bool v) { g_liveApply = v; },
                     "实时天气接管标志(true=参数应用不落盘per-image; "
                     "weather.lua 开启时置位/关闭恢复后复位)");
}

// ---------------------------------------------------------------------------
// 实时天气通道 (#2133): location 双线程写(UI/Lua worker), status Lua发布
// ---------------------------------------------------------------------------
static std::mutex g_liveMx;
static std::string g_liveStatus;

std::string liveLocation() {
    std::lock_guard<std::mutex> lk(g_liveMx);
    return g_config.weatherLiveLocation;
}
void setLiveLocation(const std::string& loc) {
    {
        std::lock_guard<std::mutex> lk(g_liveMx);
        g_config.weatherLiveLocation = loc;
    }
    settingsSave();
}
std::string liveStatus() {
    std::lock_guard<std::mutex> lk(g_liveMx);
    return g_liveStatus;
}
void setLiveStatus(const std::string& s) {
    std::lock_guard<std::mutex> lk(g_liveMx);
    g_liveStatus = s;
}

} // namespace weather