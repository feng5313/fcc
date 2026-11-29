// ============================================================================
// sky_atmo.h — 解析大气 CPU 实现 (sky_common.hlsl 逐式同源, header-only)
//
// 单一实现, 消费者:
//   · model_ibl.cpp — IBL 环境立方图 CPU 烘焙 (#2566)
//   · dx11_sky.cpp  — 体积云 march 光照常量 (#2865 Phase2-lite: ambS/gndS/
//                     atmoSun/hazeCol 从每像素解析评估改为 CPU 预置 CB)
// ⚠️ 与 sky_common.hlsl skSkyRadiance / skSunTransmit 必须逐项同系数 —
//    双份实现漂移 = IBL / 云光照 / 天空背景三域分裂。
// ============================================================================
#pragma once
#include <cmath>

namespace skyatmo {

constexpr float kDegPerRad = 57.2957795f;

inline float clamp01(float x) { return x < 0.0f ? 0.0f : (x > 1.0f ? 1.0f : x); }
inline float clamp11(float x) {
    return x < -1.0f ? -1.0f : (x > 1.0f ? 1.0f : x);
}
inline float sstep(float a, float b, float x) {
    float t = clamp01((x - a) / (b - a));
    return t * t * (3.0f - 2.0f * t);
}
inline float lerp1(float a, float b, float t) { return a + (b - a) * t; }

struct V3 { float x, y, z; };
inline V3 v3(float x, float y, float z) { return {x, y, z}; }
inline V3 add(V3 a, V3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
inline V3 sub(V3 a, V3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
inline V3 mul(V3 a, float s) { return {a.x * s, a.y * s, a.z * s}; }
inline V3 mulv(V3 a, V3 b) { return {a.x * b.x, a.y * b.y, a.z * b.z}; }
inline V3 expv(V3 a) { return {expf(a.x), expf(a.y), expf(a.z)}; }
inline float dot3(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
inline float len3(V3 a) { return sqrtf(dot3(a, a)); }
inline V3 norm3(V3 a) {
    float l = len3(a);
    return l > 1e-8f ? mul(a, 1.0f / l) : v3(0, 0, 0);
}
inline V3 lerp3(V3 a, V3 b, float t) {
    return {lerp1(a.x, b.x, t), lerp1(a.y, b.y, t), lerp1(a.z, b.z, t)};
}

// ---- sky_common.hlsl skAirMass 同源 (Kasten-Young) ----
inline float airMass(float cosZenith) {
    float zDeg = acosf(clamp11(cosZenith)) * kDegPerRad;
    float denom = cosZenith + 0.50572f * powf(fmaxf(96.07995f - zDeg, 1.5f),
                                              -1.6364f);
    return 1.0f / fmaxf(denom, 0.02f);
}

// ---- sky_common.hlsl 大气常量 同源 (#2675/#12657 能量守恒单散射) ----
constexpr V3 kTauRayleigh = {0.034f, 0.104f, 0.222f};   // 瑞利光学厚度/气团 λ⁻⁴
constexpr float kTauAerosolK = 0.030f;                  // 浑浊度→气溶胶OD 幂律系数
constexpr float kTauAerosolPow = 1.3f;
constexpr float kOmegaMin = 0.45f;                      // 单次散射反照率下限
constexpr float kOmegaMax = 0.75f;
constexpr V3 kRayleighTint = {0.041f, 0.163f, 1.0f};    // 分子散射天光色度
constexpr V3 kAerosolTint = {1.0f, 0.98f, 0.94f};       // 气溶胶雾霭色度
constexpr float kRayleighGain = 0.877f;
constexpr float kAerosolGain = 0.30f;
constexpr float kAerosolMulti = 2.5f;                   // 多散射填充上限 (有界)
constexpr float kPathCap = 6.5f;
constexpr float kSkyGain = 0.60f;

inline float tauAerosol(float turbidity) {
    return kTauAerosolK * powf(fmaxf(turbidity, 0.0f), kTauAerosolPow);
}
inline V3 tauVec(float tm, float dist) {
    return v3(-(kTauRayleigh.x + tm) * dist, -(kTauRayleigh.y + tm) * dist,
              -(kTauRayleigh.z + tm) * dist);
}

// ---- sky_common.hlsl skSunTransmit 同源 ----
inline V3 sunTransmit(float sunDirY, float turbidity) {
    float tm = tauAerosol(turbidity);
    V3 trans = expv(tauVec(tm, airMass(sunDirY)));
    float duskAmt = 1.0f - sstep(0.06f, 0.50f, sunDirY);
    float lum = dot3(trans, v3(0.299f, 0.587f, 0.114f));
    float boost = 1.0f + 0.7f * duskAmt;
    trans.x = fmaxf(lum + (trans.x - lum) * boost, 0.0f);
    trans.y = fmaxf(lum + (trans.y - lum) * boost, 0.0f);
    trans.z = fmaxf(lum + (trans.z - lum) * boost, 0.0f);
    return mul(trans, sstep(-0.12f, 0.02f, sunDirY));   // 太阳落下→归零
}

// ---- sky_common.hlsl skSkyRadiance 同源 ----
inline V3 radiance(V3 rd, V3 sunDir, float turbidity, float moonI, V3 moonCol) {
    float up = rd.y;
    float sunElev = sunDir.y;
    float dayF = sstep(-0.10f, 0.14f, sunElev);
    float duskF = expf(-fabsf(sunElev) * 5.5f);
    float twiF = sstep(-0.28f, -0.02f, sunElev) * (1.0f - dayF);
    float cosSun = dot3(rd, sunDir);
    float tm = tauAerosol(turbidity);
    float beta = (kTauRayleigh.x + kTauRayleigh.y + kTauRayleigh.z) / 3.0f + tm;
    float omega = lerp1(kOmegaMin, kOmegaMax, clamp01(turbidity / 10.0f));

    // 白天单散射场 (#12657 能量守恒): 总消光入射 + 饱和列深积分 + 同约定米氏相位
    float mv = fminf(airMass(up), kPathCap);
    float amS = airMass(fmaxf(sunElev, 0.02f));
    V3 inc = expv(tauVec(tm, amS));                       // 直射光束 (总消光)
    V3 midR = expv(tauVec(tm, (amS + mv) * 0.5f));        // 散射点→眼 (总消光)
    float colM = (1.0f - expf(-beta * mv)) / fmaxf(beta, 1e-4f);  // 列深积分(饱和)
    float phaseR = 0.75f * (1.0f + cosSun * cosSun);
    float gM = 0.76f;
    float phaseM = (1.0f - gM * gM)
                 / (4.0f * powf(fmaxf(1.0f + gM * gM - 2.0f * gM * cosSun,
                                      1e-3f), 1.5f));
    float fill = 1.0f + kAerosolMulti * (1.0f - expf(-beta * mv));
    float sigM = omega * tm;                              // 散射系数 (吸收1-ω)
    // #12672 多散射各向同性化: τM>0.12 雾幕完全各向同性 (不绑定太阳方位)
    float isoT = clamp01(tm / 0.12f);
    float phaseV = lerp1(phaseM, 1.0f, isoT);
    V3 field = add(mul(mulv(mulv(kRayleighTint, inc), midR),
                       kRayleighGain * mv * phaseR),
                   mul(mulv(kAerosolTint, inc),
                       kAerosolGain * sigM * colM * phaseV * fill));

    V3 zenNight = v3(0.0022f, 0.0045f, 0.011f);
    V3 horNight = v3(0.010f, 0.017f, 0.036f);
    V3 zenDusk = v3(0.10f, 0.10f, 0.26f);
    V3 horDusk = v3(1.00f, 0.32f, 0.07f);
    float gd = expf(-fmaxf(up, 0.0f) * 4.5f);
    V3 col = lerp3(lerp3(horNight, zenNight, clamp01(up * 3.0f)), field, dayF);
    col = lerp3(col, lerp3(zenDusk, horDusk, gd), duskF * 0.85f);
    col = lerp3(col, add(mul(col, 0.55f), v3(0.10f, 0.07f, 0.12f)), twiF * 0.5f);

    float ang = acosf(clamp11(cosSun));
    float mieAmt = lerp1(0.25f, 1.0f, duskF) *
                   lerp1(1.0f, 1.25f, clamp01(turbidity / 10.0f));
    V3 sunT = sunTransmit(sunElev, turbidity);
    float sunDisk = powf(clamp01(cosSun), 5120.0f) * 1.6f;
    float glow = expf(-ang * 60.0f) * 0.10f +
                 1.0f / (0.02f + ang * 55.0f) * 0.0006f;
    col = add(col, mul(sunT, (sunDisk + glow) * mieAmt * dayF *
                             (0.35f + 0.65f * gd)));

    col = add(col, mul(moonCol, moonI * powf(clamp01(cosSun * 0.5f + 0.5f),
                                             5.0f) * 0.06f * (1.0f - dayF)));

    float below = sstep(0.0f, -0.18f, up);
    if (below > 0.0f) {
        float mvH = fminf(airMass(0.02f), kPathCap);
        V3 hR = expv(tauVec(tm, (amS + mvH) * 0.5f));
        float colH = (1.0f - expf(-beta * mvH)) / fmaxf(beta, 1e-4f);
        float fillH = 1.0f + kAerosolMulti * (1.0f - expf(-beta * mvH));
        V3 horF = add(mul(mulv(mulv(kRayleighTint, inc), hR),
                          kRayleighGain * mvH * phaseR),
                      mul(mulv(kAerosolTint, inc),
                          kAerosolGain * sigM * colH * phaseV * fillH));
        col = lerp3(col, mul(horF, lerp1(0.65f, 0.30f, clamp01(tm / 0.5f))),
                    below * 0.85f);
    }
    return mul(col, kSkyGain);
}

// ---- sky_common.hlsl skHorizonColor 同源 (方向 (0,0.02,1) 不归一, 逐式同) ----
inline V3 horizonColor(V3 sunDir, float turbidity, float moonI, V3 moonCol) {
    return radiance(v3(0.0f, 0.02f, 1.0f), sunDir, turbidity, moonI, moonCol);
}

} // namespace skyatmo
