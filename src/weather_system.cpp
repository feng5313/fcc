// ============================================================================
// weather_system.cpp — 天气/天空/海洋 共享参数与状态实现
//
// 依赖方向: weather_system (无渲染) ← dx11_sky / dx11_ocean / weather_panel;
//   per-image 持久化经 curve.cpp OverlayState.imageWeather ("weather" JSON节)。
// ============================================================================
#include "weather_system.h"

#include <cmath>
#include <cstring>
#include <cstdio>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "config.h"
#include "env.h"
#include "log.h"
#include "platform_time.h"

#ifdef FCC_USE_DX11
#include "fx_curve_mask.h"   // 地平线自动解析 (天空/水面 mask bounds)
#endif

// g_overlay (curve.cpp 定义) — 仅主线程访问 (面板/frameUpdate/load)
struct OverlayState;
extern OverlayState g_overlay;

// per-image 桥 (curve.cpp 定义; 全局作用域 — 勿置于 namespace weather 内)
bool weatherLoadFromOverlay(const std::string& path);
bool weatherSaveToOverlay(const std::string& path, const std::string& jsonStr);
std::string weatherCurrentImage();

namespace weather {

namespace {

Params g_params;
State g_state;
double g_lastSaveCheck = 0.0;
std::string g_lastSavedJson;   // 与磁盘一致的最后序列化串 (变更检测)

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

} // namespace

Params& params() { return g_params; }
const State& state() { return g_state; }

// ---------------------------------------------------------------------------
// 字段级相等 (bool + float 分列比较, 避开 padding)
// ---------------------------------------------------------------------------
bool Params::operator==(const Params& o) const {
    return skyEnabled == o.skyEnabled && oceanEnabled == o.oceanEnabled &&
           timeOfDay == o.timeOfDay && autoCycle == o.autoCycle &&
           cycleSecPerDay == o.cycleSecPerDay && sunAzimuth == o.sunAzimuth &&
           sunMaxElev == o.sunMaxElev && moonPhase == o.moonPhase &&
           starIntensity == o.starIntensity && exposure == o.exposure &&
           turbidity == o.turbidity && fogDensity == o.fogDensity &&
           cloudCoverage == o.cloudCoverage && cloudDensity == o.cloudDensity &&
           cloudAltitude == o.cloudAltitude && cloudThickness == o.cloudThickness &&
           cloudWind == o.cloudWind && cloudWindDir == o.cloudWindDir &&
           cloudDetail == o.cloudDetail && cloudQuality == o.cloudQuality &&
           waveHeight == o.waveHeight && waveLength == o.waveLength &&
           waveChoppy == o.waveChoppy && waveDetail == o.waveDetail &&
           waveSpeed == o.waveSpeed && camHeight == o.camHeight &&
           waterShallowR == o.waterShallowR && waterShallowG == o.waterShallowG &&
           waterShallowB == o.waterShallowB && waterDeepR == o.waterDeepR &&
           waterDeepG == o.waterDeepG && waterDeepB == o.waterDeepB &&
           foamAmount == o.foamAmount && reflectionStr == o.reflectionStr &&
           refractionStr == o.refractionStr && clarity == o.clarity &&
           sunGlitter == o.sunGlitter && rippleStr == o.rippleStr &&
           shoreFoamWidth == o.shoreFoamWidth && horizonV == o.horizonV &&
           edgeFade == o.edgeFade;
}

// ---------------------------------------------------------------------------
// 序列化 — 平面 JSON 字符串 (全字段写出; 读取端缺省容忍)
// ---------------------------------------------------------------------------
std::string paramsToJsonString(const Params& p) {
    nlohmann::json j;
    j["skyEnabled"] = p.skyEnabled;
    j["oceanEnabled"] = p.oceanEnabled;
    j["timeOfDay"] = p.timeOfDay;
    j["autoCycle"] = p.autoCycle;
    j["cycleSecPerDay"] = p.cycleSecPerDay;
    j["sunAzimuth"] = p.sunAzimuth;
    j["sunMaxElev"] = p.sunMaxElev;
    j["moonPhase"] = p.moonPhase;
    j["starIntensity"] = p.starIntensity;
    j["exposure"] = p.exposure;
    j["turbidity"] = p.turbidity;
    j["fogDensity"] = p.fogDensity;
    j["cloudCoverage"] = p.cloudCoverage;
    j["cloudDensity"] = p.cloudDensity;
    j["cloudAltitude"] = p.cloudAltitude;
    j["cloudThickness"] = p.cloudThickness;
    j["cloudWind"] = p.cloudWind;
    j["cloudWindDir"] = p.cloudWindDir;
    j["cloudDetail"] = p.cloudDetail;
    j["cloudQuality"] = p.cloudQuality;
    j["waveHeight"] = p.waveHeight;
    j["waveLength"] = p.waveLength;
    j["waveChoppy"] = p.waveChoppy;
    j["waveDetail"] = p.waveDetail;
    j["waveSpeed"] = p.waveSpeed;
    j["camHeight"] = p.camHeight;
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
    j["rippleStr"] = p.rippleStr;
    j["shoreFoamWidth"] = p.shoreFoamWidth;
    j["horizonV"] = p.horizonV;
    j["edgeFade"] = p.edgeFade;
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
            return j.contains(k) && j[k].is_number_integer() ? (int)j[k] : d;
        };
        auto getB = [&](const char* k, bool d) {
            return j.contains(k) && j[k].is_boolean() ? (bool)j[k] : d;
        };
        out.skyEnabled = getB("skyEnabled", out.skyEnabled);
        out.oceanEnabled = getB("oceanEnabled", out.oceanEnabled);
        out.timeOfDay = getF("timeOfDay", out.timeOfDay);
        out.autoCycle = getB("autoCycle", out.autoCycle);
        out.cycleSecPerDay = getF("cycleSecPerDay", out.cycleSecPerDay);
        out.sunAzimuth = getF("sunAzimuth", out.sunAzimuth);
        out.sunMaxElev = getF("sunMaxElev", out.sunMaxElev);
        out.moonPhase = getF("moonPhase", out.moonPhase);
        out.starIntensity = getF("starIntensity", out.starIntensity);
        out.exposure = getF("exposure", out.exposure);
        out.turbidity = getF("turbidity", out.turbidity);
        out.fogDensity = getF("fogDensity", out.fogDensity);
        out.cloudCoverage = getF("cloudCoverage", out.cloudCoverage);
        out.cloudDensity = getF("cloudDensity", out.cloudDensity);
        out.cloudAltitude = getF("cloudAltitude", out.cloudAltitude);
        out.cloudThickness = getF("cloudThickness", out.cloudThickness);
        out.cloudWind = getF("cloudWind", out.cloudWind);
        out.cloudWindDir = getF("cloudWindDir", out.cloudWindDir);
        out.cloudDetail = getF("cloudDetail", out.cloudDetail);
        out.cloudQuality = getI("cloudQuality", out.cloudQuality);
        out.waveHeight = getF("waveHeight", out.waveHeight);
        out.waveLength = getF("waveLength", out.waveLength);
        out.waveChoppy = getF("waveChoppy", out.waveChoppy);
        out.waveDetail = getF("waveDetail", out.waveDetail);
        out.waveSpeed = getF("waveSpeed", out.waveSpeed);
        out.camHeight = getF("camHeight", out.camHeight);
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
        out.rippleStr = getF("rippleStr", out.rippleStr);
        out.shoreFoamWidth = getF("shoreFoamWidth", out.shoreFoamWidth);
        out.horizonV = getF("horizonV", out.horizonV);
        out.edgeFade = getF("edgeFade", out.edgeFade);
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
// 内置天气预设
// ---------------------------------------------------------------------------
const Preset* builtinPresets(int* count) {
    static const Preset presets[] = {
        {"晴朗正午", []() {   // 晴朗正午
            Params p;
            p.timeOfDay = 13.5f; p.cloudCoverage = 0.15f; p.cloudDensity = 0.42f;
            p.turbidity = 2.0f; p.fogDensity = 0.05f; p.starIntensity = 0.6f;
            p.waveHeight = 0.35f; p.sunGlitter = 1.2f; p.moonPhase = 0.5f;
            return p; }()},
        {"多云", []() {                            // 多云
            Params p;
            p.timeOfDay = 15.0f; p.cloudCoverage = 0.58f; p.cloudDensity = 0.60f;
            p.turbidity = 2.8f; p.fogDensity = 0.12f; p.cloudWind = 18.0f;
            p.waveHeight = 0.55f;
            return p; }()},
        {"阴天", []() {                            // 阴天
            Params p;
            p.timeOfDay = 12.0f; p.cloudCoverage = 0.95f; p.cloudDensity = 0.85f;
            p.turbidity = 6.0f; p.fogDensity = 0.35f; p.exposure = 0.92f;
            p.sunGlitter = 0.5f; p.waveHeight = 0.7f; p.cloudWind = 24.0f;
            return p; }()},
        {"晨昏金辉", []() {    // 晨昏金辉
            Params p;
            p.timeOfDay = 17.7f; p.cloudCoverage = 0.40f; p.cloudDensity = 0.55f;
            p.turbidity = 3.6f; p.fogDensity = 0.22f; p.starIntensity = 1.2f;
            p.waveHeight = 0.5f; p.sunGlitter = 1.5f; p.moonPhase = 0.35f;
            return p; }()},
        {"暴风雨", []() {                // 暴风雨
            Params p;
            p.timeOfDay = 10.0f; p.cloudCoverage = 1.0f; p.cloudDensity = 0.95f;
            p.turbidity = 8.0f; p.fogDensity = 0.65f; p.exposure = 0.85f;
            p.cloudWind = 45.0f; p.cloudWindDir = 200.0f; p.cloudAltitude = 900.0f;
            p.waveHeight = 1.4f; p.waveChoppy = 1.5f; p.sunGlitter = 0.6f;
            p.foamAmount = 1.6f;
            return p; }()},
        {"星空月夜", []() {    // 星空月夜
            Params p;
            p.timeOfDay = 0.5f; p.moonPhase = 0.5f; p.cloudCoverage = 0.12f;
            p.cloudDensity = 0.35f; p.starIntensity = 1.8f; p.turbidity = 2.0f;
            p.exposure = 1.25f; p.waveHeight = 0.22f; p.sunGlitter = 0.8f;
            return p; }()},
        {"晨雾湖面", []() {    // 晨雾湖面
            Params p;
            p.timeOfDay = 7.2f; p.fogDensity = 0.9f; p.turbidity = 6.5f;
            p.cloudCoverage = 0.65f; p.cloudDensity = 0.6f; p.cloudAltitude = 700.0f;
            p.waveHeight = 0.10f; p.waveChoppy = 0.5f; p.clarity = 0.7f;
            p.reflectionStr = 1.3f; p.sunGlitter = 0.7f; p.exposure = 1.05f;
            return p; }()},
    };
    if (count) *count = (int)(sizeof(presets) / sizeof(presets[0]));
    return presets;
}

void applyBuiltinPreset(int idx) {
    int n = 0;
    const Preset* ps = builtinPresets(&n);
    if (idx < 0 || idx >= n) return;
    bool sky = g_params.skyEnabled, ocean = g_params.oceanEnabled;
    g_params = ps[idx].p;               // 预设重置全部视觉参数
    g_params.skyEnabled = sky;          // 开关状态不随预设改变
    g_params.oceanEnabled = ocean;
    dbgPrint("[weather] preset %d (%s): time=%.1fh cov=%.2f turb=%.1f\n",
             idx, ps[idx].name, g_params.timeOfDay, g_params.cloudCoverage,
             g_params.turbidity);
}

// ---------------------------------------------------------------------------
// 每帧状态派生
// ---------------------------------------------------------------------------
void frameUpdate(float dt) {
    Params& p = g_params;

    // 自动昼夜循环
    if (p.autoCycle && p.cycleSecPerDay > 0.01f) {
        p.timeOfDay += dt * 24.0f / p.cycleSecPerDay;
        if (p.timeOfDay >= 24.0f) p.timeOfDay -= 24.0f;
        if (p.timeOfDay < 0.0f) p.timeOfDay += 24.0f;
    }

    float t = p.timeOfDay;

    // 太阳: 6h 升 (-90°) → 12h 正午 (0°) → 18h 落 (+90°); 夜间继续绕行
    float sunYaw = ((t - 12.0f) / 12.0f) * 180.0f;
    float elevNorm = sinf(2.0f * 3.14159265f * (t - 6.0f) / 24.0f);
    float sunElev = elevNorm * p.sunMaxElev;
    yawElevToDir(sunYaw, sunElev, g_state.sunDir);

    // 月亮: 反相 (+12h), 高度略低
    float tm = fmodf(t + 12.0f, 24.0f);
    float moonYaw = ((tm - 12.0f) / 12.0f) * 180.0f;
    float elevNormM = sinf(2.0f * 3.14159265f * (tm - 6.0f) / 24.0f);
    float moonElev = elevNormM * p.sunMaxElev * 0.85f;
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
    g_state.moonColor[0] = 0.62f * 0.25f;
    g_state.moonColor[1] = 0.72f * 0.25f;
    g_state.moonColor[2] = 1.00f * 0.25f;

    // 云风向量 (0°=+Z北, 90°=+X东)
    float wd = p.cloudWindDir * 3.14159265f / 180.0f;
    g_state.cloudWindX = sinf(wd) * p.cloudWind;
    g_state.cloudWindZ = cosf(wd) * p.cloudWind;

    // 动画钟
    g_state.timeSec += dt;

    // 地平线 v: 手动 > 自动 (天空mask底 / 水面mask顶), 平滑过渡防跳变
    float hv = p.horizonV;
    g_state.autoHorizon = hv < 0.0f;
    if (g_state.autoHorizon) {
        hv = 0.6f;
#ifdef FCC_USE_DX11
        float uMin, vMin, uMax, vMax;
        if (fxcurvemask::active(fxcurvemask::Slot::Sky) &&
            fxcurvemask::getBoundsUV(fxcurvemask::Slot::Sky, uMin, vMin, uMax, vMax)) {
            hv = vMax;        // 天空线框底边 = 地平线
        } else if (fxcurvemask::active(fxcurvemask::Slot::Ripple) &&
                   fxcurvemask::getBoundsUV(fxcurvemask::Slot::Ripple, uMin, vMin,
                                            uMax, vMax)) {
            hv = vMin;        // 水面线框顶边 = 地平线
        }
#endif
        hv = clampf(hv, 0.15f, 0.97f);
    } else {
        hv = clampf(hv, 0.05f, 0.99f);
    }
    // 一阶平滑 (τ=0.15s): 线框编辑拖动时地平线连续移动
    static float s_hvSmooth = -1.0f;
    if (s_hvSmooth < 0.0f) s_hvSmooth = hv;
    float alpha = 1.0f - expf(-dt / 0.15f);
    s_hvSmooth += (hv - s_hvSmooth) * alpha;
    if (fabsf(s_hvSmooth - hv) < 0.0005f) s_hvSmooth = hv;
    g_state.horizonV = s_hvSmooth;
}

// ---------------------------------------------------------------------------
// per-image 加载 / 自动保存
// ---------------------------------------------------------------------------
void loadForImage(const std::string& imagePath) {
    if (!weatherLoadFromOverlay(imagePath)) {
        g_params = Params();   // 无记录 → 默认 (开关=false)
    }
    g_lastSavedJson = paramsToJsonString(g_params);
}

void resetAnimClock() {
    g_state.timeSec = 0.0f;
}

// 主循环节流调用: 参数变化 → 写回 imageWeather + 触发 .fcc.json 落盘
void autoSaveIfChanged(double now) {
    if (g_lastSaveCheck > 0.0 && now - g_lastSaveCheck < 0.5) return;
    g_lastSaveCheck = now;
    std::string cur = paramsToJsonString(g_params);
    if (cur == g_lastSavedJson) return;
    g_lastSavedJson = cur;
    std::string img = weatherCurrentImage();
    if (!img.empty())
        weatherSaveToOverlay(img, cur);
}

// ---------------------------------------------------------------------------
// Env 注册 (weather.*)
// ---------------------------------------------------------------------------
void registerEnv() {
    auto& env = Env::instance();
    env.registerBool("weather.skyEnabled",
                     [] { return params().skyEnabled; },
                     [](bool v) { params().skyEnabled = v; },
                     "动态天空总开关(需天空线框)");
    env.registerBool("weather.oceanEnabled",
                     [] { return params().oceanEnabled; },
                     [](bool v) { params().oceanEnabled = v; },
                     "3D海洋水面总开关(需水面线框)");
    env.registerFloat("weather.timeOfDay",
                      [] { return params().timeOfDay; },
                      [](double v) { params().timeOfDay = (float)v; },
                      "时刻 0~24 (6日出/12正午/18日落)");
    env.registerBool("weather.autoCycle",
                     [] { return params().autoCycle; },
                     [](bool v) { params().autoCycle = v; },
                     "自动昼夜循环");
    env.registerFloat("weather.cycleSecPerDay",
                      [] { return params().cycleSecPerDay; },
                      [](double v) { params().cycleSecPerDay = (float)v; },
                      "循环速度: 现实秒/游戏天");
    env.registerFloat("weather.sunAzimuth",
                      [] { return params().sunAzimuth; },
                      [](double v) { params().sunAzimuth = (float)v; },
                      "视线中心方位角(度)");
    env.registerFloat("weather.sunMaxElev",
                      [] { return params().sunMaxElev; },
                      [](double v) { params().sunMaxElev = (float)v; },
                      "正午太阳高度角(度)");
    env.registerFloat("weather.moonPhase",
                      [] { return params().moonPhase; },
                      [](double v) { params().moonPhase = (float)v; },
                      "月相 0新月~0.5满月~1");
    env.registerFloat("weather.turbidity",
                      [] { return params().turbidity; },
                      [](double v) { params().turbidity = (float)v; },
                      "大气浑浊度 1.5~10");
    env.registerFloat("weather.fogDensity",
                      [] { return params().fogDensity; },
                      [](double v) { params().fogDensity = (float)v; },
                      "地平线雾 0~1");
    env.registerFloat("weather.cloudCoverage",
                      [] { return params().cloudCoverage; },
                      [](double v) { params().cloudCoverage = (float)v; },
                      "云覆盖率 0~1");
    env.registerFloat("weather.cloudDensity",
                      [] { return params().cloudDensity; },
                      [](double v) { params().cloudDensity = (float)v; },
                      "云密度 0.05~1");
    env.registerFloat("weather.cloudWind",
                      [] { return params().cloudWind; },
                      [](double v) { params().cloudWind = (float)v; },
                      "云风速 m/s");
    env.registerFloat("weather.cloudWindDir",
                      [] { return params().cloudWindDir; },
                      [](double v) { params().cloudWindDir = (float)v; },
                      "云风向 0~360度");
    env.registerFloat("weather.cloudAltitude",
                      [] { return params().cloudAltitude; },
                      [](double v) { params().cloudAltitude = (float)v; },
                      "云底高度 m");
    env.registerFloat("weather.cloudThickness",
                      [] { return params().cloudThickness; },
                      [](double v) { params().cloudThickness = (float)v; },
                      "云层厚度 m");
    env.registerFloat("weather.cloudDetail",
                      [] { return params().cloudDetail; },
                      [](double v) { params().cloudDetail = (float)v; },
                      "云细节侵蚀量");
    env.registerInt("weather.cloudQuality",
                    [] { return params().cloudQuality; },
                    [](long long v) { params().cloudQuality = (int)v; },
                    "云质量 0低~3极高");
    env.registerFloat("weather.starIntensity",
                      [] { return params().starIntensity; },
                      [](double v) { params().starIntensity = (float)v; },
                      "星空强度 0~2");
    env.registerFloat("weather.exposure",
                      [] { return params().exposure; },
                      [](double v) { params().exposure = (float)v; },
                      "天空/海洋曝光");
    env.registerFloat("weather.horizonV",
                      [] { return params().horizonV; },
                      [](double v) { params().horizonV = (float)v; },
                      "地平线图片v (负值=自动)");
    env.registerInt("weather.preset", nullptr,
                    [](long long v) { applyBuiltinPreset((int)v); },
                    "写入: 应用内置天气预设 0~6");
    env.registerFloat("weather.dayFactor", [] { return state().dayF; }, nullptr,
                      "昼夜因子(只读)");
    env.registerFloat("weather.sunElevDeg",
                      [] { return asinf(state().sunDir[1]) * 57.2957795f; },
                      nullptr, "太阳高度角(只读,度)");
    env.registerFloat("weather.waveHeight",
                      [] { return params().waveHeight; },
                      [](double v) { params().waveHeight = (float)v; },
                      "海洋有效波高 m");
    env.registerFloat("weather.waveLength",
                      [] { return params().waveLength; },
                      [](double v) { params().waveLength = (float)v; },
                      "海洋主波长 m");
    env.registerFloat("weather.waveChoppy",
                      [] { return params().waveChoppy; },
                      [](double v) { params().waveChoppy = (float)v; },
                      "波峰陡度 0~2");
    env.registerFloat("weather.waveSpeed",
                      [] { return params().waveSpeed; },
                      [](double v) { params().waveSpeed = (float)v; },
                      "波速倍率");
    env.registerFloat("weather.foamAmount",
                      [] { return params().foamAmount; },
                      [](double v) { params().foamAmount = (float)v; },
                      "泡沫量 0~2");
    env.registerFloat("weather.reflectionStr",
                      [] { return params().reflectionStr; },
                      [](double v) { params().reflectionStr = (float)v; },
                      "反射强度 0~2");
    env.registerFloat("weather.refractionStr",
                      [] { return params().refractionStr; },
                      [](double v) { params().refractionStr = (float)v; },
                      "折射强度 0~2");
    env.registerFloat("weather.sunGlitter",
                      [] { return params().sunGlitter; },
                      [](double v) { params().sunGlitter = (float)v; },
                      "太阳耀斑 0~2");
    env.registerFloat("weather.camHeight",
                      [] { return params().camHeight; },
                      [](double v) { params().camHeight = (float)v; },
                      "相机离水高 m 1~30");
    env.registerFloat("weather.clarity",
                      [] { return params().clarity; },
                      [](double v) { params().clarity = (float)v; },
                      "水清澈度 0~1");
    env.registerFloat("weather.rippleStr",
                      [] { return params().rippleStr; },
                      [](double v) { params().rippleStr = (float)v; },
                      "交互波强度 0~2");
    env.registerFloat("weather.edgeFade",
                      [] { return params().edgeFade; },
                      [](double v) { params().edgeFade = (float)v; },
                      "线框边缘融合 0~1");
}

} // namespace weather
