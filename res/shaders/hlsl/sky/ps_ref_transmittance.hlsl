// ============================================================================
// ps_ref_transmittance.hlsl — 参考 transmittance LUT 的 GPU 烘焙 (#2865 Phase9④父令)
//
// 逐式照抄 D:\work\ref\godot-volumetric-cloud-demo-v2\cloud_sky\transmittance-lut.glsl
// (Fernando García Liñán, shadertoy msXXDS/slSXRW 谱系): 常数、步数、球交、系数函数、
// 积分与 exp(-Σ) 全部未改。尺寸 = transmittance_lut.gd texture_size (256×64)。
//
// 与天空无关 (不含太阳方向) ⇒ 启动时烘一次即可。消费端: ps_ref_skylut.hlsl。
// ============================================================================

// fxc: 全局 const 带非字面初始化报 X3011 ⇒ 派生量用宏 (编译期折叠, 数值与参考一致)
static const int TRANSMITTANCE_STEPS = 40;              // 参考 L45

static const float EARTH_RADIUS = 6371.0;               // km (参考 L50)
static const float ATMOSPHERE_THICKNESS = 100.0;        // km (参考 L51)
#define ATMOSPHERE_RADIUS (EARTH_RADIUS + ATMOSPHERE_THICKNESS)

// 波长相关量按 630/560/490/430 nm 采样 (参考 L54-78 原值)
static const float4 MOL_BASE = float4(6.605e-3, 1.067e-2, 1.842e-2, 3.156e-2);
#define OZONE_X (float4(3.472e-21, 3.914e-21, 1.349e-21, 11.03e-23) * 1e-4)
static const float OZONE_DOBSON = 350.0;
static const float4 AERO_ABS = float4(2.8722e-24, 4.6168e-24, 7.9706e-24, 1.3578e-23);
static const float4 AERO_SCT = float4(1.5908e-22, 1.7711e-22, 2.0942e-22, 2.4033e-22);
static const float AERO_BASE_DENSITY = 1.3681e20;
#define AERO_BG_OVER_BASE (2.0e6 / AERO_BASE_DENSITY)
static const float AERO_HEIGHT_SCALE = 0.73;

cbuffer CB : register(b0) {
    float4 r0;   // xy = 目标纹理尺寸 (256, 64)
};

struct PS_IN { float4 pos : SV_POSITION; };

float raySphereIntersection(float3 ro, float3 rd, float radius) {   // 参考 L89-98
    float b = dot(ro, rd);
    float c = dot(ro, ro) - radius * radius;
    if (c > 0.0 && b > 0.0) return -1.0;
    float d = b * b - c;
    if (d < 0.0) return -1.0;
    if (d > b * b) return (-b + sqrt(d));
    return (-b - sqrt(d));
}

float4 molecularAbsorption(float h) {            // 参考 L169-176 (ozone)
    h += 1e-4;
    float t = log(h) - 3.22261;
    float density = 3.78547397e20 * (1.0 / h) * exp(-t * t * 5.55555555);
    return OZONE_X * OZONE_DOBSON * density;
}

float4 extinctionAt(float h) {                   // 参考 get_atmosphere_collision_coefficients
    h = max(h, 0.0);
    float ad = AERO_BASE_DENSITY * (exp(-h / AERO_HEIGHT_SCALE) + AERO_BG_OVER_BASE);
    float4 mol = MOL_BASE * exp(-0.07771971 * pow(h, 1.16364243));
    return AERO_ABS * ad + AERO_SCT * ad + molecularAbsorption(h) + mol;
}

float4 main(PS_IN i) : SV_Target {
    float2 uv = i.pos.xy / max(r0.xy, float2(1.0, 1.0));
    float sunCosTheta = uv.x * 2.0 - 1.0;                     // 参考 L164
    float3 sunDir = float3(-sqrt(1.0 - sunCosTheta * sunCosTheta), 0.0, sunCosTheta);
    float dist = lerp(EARTH_RADIUS, ATMOSPHERE_RADIUS, uv.y); // 参考 L167
    float3 ro = float3(0.0, 0.0, dist);
    float tD = raySphereIntersection(ro, sunDir, ATMOSPHERE_RADIUS);
    float dt = tD / (float)TRANSMITTANCE_STEPS;
    float4 acc = float4(0.0, 0.0, 0.0, 0.0);
    [loop] for (int n = 0; n < TRANSMITTANCE_STEPS; n++) {
        float t = ((float)n + 0.5) * dt;
        float3 xt = ro + sunDir * t;
        float h = length(xt) - EARTH_RADIUS;
        acc += extinctionAt(h) * dt;
    }
    return exp(-acc);                                          // 参考 L193
}
