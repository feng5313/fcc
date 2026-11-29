// ============================================================================
// ps_ref_skylut.hlsl — 参考天空辐射 LUT 的 GPU 烘焙 (#2865 Phase9④父令)
//
// 逐式照抄 D:\work\ref\godot-volumetric-cloud-demo-v2\cloud_sky\sky-lut.glsl
// (Guimera/Hillaire 谱系): 常数、30 步能量守恒解析积分、多重散射拟合、光谱→linear
// sRGB 的 M 矩阵全部未改。尺寸 = sky_lut.gd texture_size (200×100, RGBA16F)。
//
// uv↔方向 (参考 main L284-309): azimuth = 2π·u; l = v·2-1; elev = l²·sign(l)·π/2;
//   ray = (cos e·cos a, cos e·sin a, sin e)  — **烘焙空间 z 朝上**。
// 消费端取样必须与 clouds.glsl getValFromSkyLUT (L49-57: φ=atan(d.z,d.x), θ=asin(d.y),
//   u=φ/2π+0.5) 互逆 ⇒ 世界方向 d (y 朝上) 对应烘焙空间 ray = **(-d.x, -d.z, d.y)** —
//   两个负号正是 u 里 +0.5 (=方位 +π) 的补偿; 参考 sky-lut.glsl L221-223
//   `sun_dir = params.sun_direction.xzy; x=-x; y=-y` 同此，省掉即亮环落在反日方位。
// CPU 传入的 sunDir = (-worldSun.x, -worldSun.z, worldSun.y) 同映射。
//
// 只供体积云 march 三色 (atmoSun/ambUp/ambGnd) —— **不除 50** (参考 clouds.gdshader
// get_atmo 的背景才除 50 ⇒ 云的辐射空间比背景亮 ~50×, 标度差由 CPU kMatch 按帧反解)。
// ============================================================================
#include "hlsl/common/sky_common.hlsl"

Texture2D transLut : register(t0);      // ps_ref_transmittance 烘出 (256×64)
SamplerState sampL : register(s0);      // drawQuadSub s0 = LINEAR CLAMP

// fxc: 全局 const 带非字面初始化报 X3011 ⇒ 派生量用宏 (编译期折叠, 数值与参考一致)
static const float PI = 3.14159265358979323846;
static const float INV_PI = 0.31830988618379067154;
#define INV_4PI (0.25 * INV_PI)
#define PHASE_ISOTROPIC INV_4PI
#define RAYLEIGH_PHASE_SCALE ((3.0 / 16.0) * INV_PI)
static const float kHG_g = 0.8;                  // 参考气溶胶 HG g (L49)
static const float kHG_gg = 0.64;
static const int IN_SCATTERING_STEPS = 30;       // 参考 L53

static const float EARTH_RADIUS = 6371.0;        // km
static const float ATMOSPHERE_THICKNESS = 100.0; // km
#define ATMOSPHERE_RADIUS (EARTH_RADIUS + ATMOSPHERE_THICKNESS)
static const float EYE_ALTITUDE = 0.5;           // 参考 L61
#define EYE_DIST (EARTH_RADIUS + EYE_ALTITUDE)
static const float GROUND_ALBEDO = 0.3;          // 参考 L63

// 波长相关量按 630/560/490/430 nm (参考 L65-91 原值, 未改)
static const float4 SUN_SPEC = float4(1.679, 1.828, 1.986, 1.307);
static const float4 MOL_BASE = float4(6.605e-3, 1.067e-2, 1.842e-2, 3.156e-2);
#define OZONE_X (float4(3.472e-21, 3.914e-21, 1.349e-21, 11.03e-23) * 1e-4)
static const float OZONE_DOBSON = 350.0;
static const float4 AERO_ABS = float4(2.8722e-24, 4.6168e-24, 7.9706e-24, 1.3578e-23);
static const float4 AERO_SCT = float4(1.5908e-22, 1.7711e-22, 2.0942e-22, 2.4033e-22);
static const float AERO_BASE_DENSITY = 1.3681e20;
#define AERO_BG_OVER_BASE (2.0e6 / AERO_BASE_DENSITY)
static const float AERO_HEIGHT_SCALE = 0.73;

// 光谱 → linear sRGB (参考 sky-lut.glsl L207-212 mat4x3 M; 按 **输出通道** 成列,
// 每列四个波长权: x=R / y=G / z=B)
static const float4 McolR = float4(137.672389239975, 32.549094028629234, -38.91428392614275, 8.572844237945445);
static const float4 McolG = float4(-8.632904716299537, 91.29801417199785, 34.31665471469816, -11.103384660054624);
static const float4 McolB = float4(-1.7181567391931372, -12.005406444382531, 29.89044807197628, 117.47585277566478);

cbuffer CB : register(b0) {
    float4 r0;   // xy = 目标纹理尺寸 (200, 100)
    float4 r1;   // xyz = 光源方向 (烘焙空间 z 朝上 = (-world.x, -world.z, world.y), CPU 已映射)
};

struct PS_IN { float4 pos : SV_POSITION; };

float raySphereIntersection(float3 ro, float3 rd, float radius) {   // 参考 L100-109
    float b = dot(ro, rd);
    float c = dot(ro, ro) - radius * radius;
    if (c > 0.0 && b > 0.0) return -1.0;
    float d = b * b - c;
    if (d < 0.0) return -1.0;
    if (d > b * b) return (-b + sqrt(d));
    return (-b - sqrt(d));
}

float molecularPhase(float cosTheta) {          // 参考 L114-117
    return RAYLEIGH_PHASE_SCALE * (1.0 + cosTheta * cosTheta);
}
float aerosolPhase(float cosTheta) {            // 参考 L122-126 (HG g=0.8)
    float den = 1.0 + kHG_gg + 2.0 * kHG_g * cosTheta;
    return INV_4PI * (1.0 - kHG_gg) / (den * sqrt(den));
}
float4 molecularScattering(float h) {           // 参考 L132-135
    return MOL_BASE * exp(-0.07771971 * pow(h, 1.16364243));
}
float4 transmittanceFromLut(float cosTheta, float normAlt) {   // 参考 L137-142
    float u = saturate(cosTheta * 0.5 + 0.5);
    float v = saturate(normAlt);
    return transLut.SampleLevel(sampL, float2(u, v), 0);
}
float4 multipleScattering(float cosTheta, float normH, float dCenter) {  // 参考 L144-164
    float omega = 2.0 * PI * (1.0 - sqrt(dCenter * dCenter - EARTH_RADIUS * EARTH_RADIUS) / dCenter);
    float4 T_to_ground = transmittanceFromLut(cosTheta, 0.0);
    float4 T_ground_to_sample = transmittanceFromLut(1.0, 0.0) / transmittanceFromLut(1.0, normH);
    float4 L_ground = PHASE_ISOTROPIC * omega * (GROUND_ALBEDO / PI) *
                      T_to_ground * T_ground_to_sample * cosTheta;
    float4 L_ms = 0.02 * float4(0.217, 0.347, 0.594, 1.0) *
                  (1.0 / (1.0 + 5.0 * exp(-17.92 * cosTheta)));
    return L_ms + L_ground;
}
float4 molecularAbsorption(float h) {           // 参考 L170-176
    h += 1e-4;
    float t = log(h) - 3.22261;
    float density = 3.78547397e20 * (1.0 / h) * exp(-t * t * 5.55555555);
    return OZONE_X * OZONE_DOBSON * density;
}
float aerosolDensity(float h) {                 // 参考 L178-182
    return AERO_BASE_DENSITY * (exp(-h / AERO_HEIGHT_SCALE) + AERO_BG_OVER_BASE);
}
void collisionCoeffs(float h, out float4 aeroAbs, out float4 aeroSct,
                     out float4 molAbs, out float4 molSct, out float4 ext) {  // 参考 L188-202
    h = max(h, 0.0);
    float ad = aerosolDensity(h);
    aeroAbs = AERO_ABS * ad;
    aeroSct = AERO_SCT * ad;
    molAbs = molecularAbsorption(h);
    molSct = molecularScattering(h);
    ext = aeroAbs + aeroSct + molAbs + molSct;
}

float4 main(PS_IN i) : SV_Target {
    float2 uv = i.pos.xy / max(r0.xy, float2(1.0, 1.0));
    float azimuth = 2.0 * PI * uv.x;                        // 参考 L286
    float l = uv.y * 2.0 - 1.0;                             // 参考 L290
    float elev = l * l * sign(l) * PI * 0.5;                // 参考 L291 (非线性: 地平多 texel)
    float ce = cos(elev);
    float3 rayDir = float3(ce * cos(azimuth), ce * sin(azimuth), sin(elev));
    float3 ro = float3(0.0, 0.0, EYE_DIST);                 // 参考 L297
    float atmosDist = raySphereIntersection(ro, rayDir, ATMOSPHERE_RADIUS);
    float groundDist = raySphereIntersection(ro, rayDir, EARTH_RADIUS);
    float tD = (groundDist < 0.0) ? atmosDist : groundDist; // 参考 L303-309
    if (tD <= 0.0) return float4(0.0, 0.0, 0.0, 1.0);

    float3 sunDir = r1.xyz;                                 // (烘焙空间 z 朝上, CPU 已映射)
    float cosTheta = dot(-rayDir, sunDir);                  // 参考 L224
    float molPh = molecularPhase(cosTheta);
    float aeroPh = aerosolPhase(cosTheta);
    float dt = tD / (float)IN_SCATTERING_STEPS;

    float4 Linsc = float4(0.0, 0.0, 0.0, 0.0);
    float4 T = float4(1.0, 1.0, 1.0, 1.0);
    [loop] for (int n = 0; n < IN_SCATTERING_STEPS; n++) {
        float t = ((float)n + 0.5) * dt;
        float3 xt = ro + rayDir * t;                        // 参考 L236-241
        float dCenter = length(xt);
        float3 zenithDir = xt / dCenter;
        float altitude = dCenter - EARTH_RADIUS;
        float normAlt = altitude / ATMOSPHERE_THICKNESS;
        float sCos = dot(zenithDir, sunDir);
        float4 aAbs, aSct, mAbs, mSct, ext;
        collisionCoeffs(altitude, aAbs, aSct, mAbs, mSct, ext);
        float4 T_to_sun = transmittanceFromLut(sCos, normAlt);
        float4 ms = multipleScattering(sCos, normAlt, dCenter);
        // 参考 L261-263 (S 只用散射系数)
        float4 S = SUN_SPEC * (mSct * (molPh * T_to_sun + ms) + aSct * (aeroPh * T_to_sun + ms));
        float4 stepT = exp(-dt * ext);
        // 参考 L270 (Hillaire 能量守恒解析积分)
        float4 S_int = (S - S * stepT) / max(ext, 1e-7);
        Linsc += T * S_int;
        T *= stepT;
    }
    // 参考 L214-217: linear_srgb = M · L (4 波长 → RGB)
    float3 rgb = float3(dot(Linsc, McolR), dot(Linsc, McolG), dot(Linsc, McolB));
    return float4(rgb, 1.0);
}
