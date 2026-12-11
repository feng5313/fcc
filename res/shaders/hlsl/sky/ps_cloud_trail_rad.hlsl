
// ============================================================================
// ps_cloud_trail_rad.hlsl — (#2870 风主令#14435) 半径记录场更新 pass
// (78aed96 原式恢复, 单输出, 与生成场 pass 同 CB cbG)
//
// RGBA16F 1024² (#3322: 写-only 无采样点, 降分辨率 — 见 dx11_sky.cpp
// kTrailAuxRes), 域 ±40.96km:
//   R = 该处笔迹半径 (米) — 风主令「按住 shift 时已生成云带会变厚」的根源是
//       march/云影用**当前生效滑条**算半径 (Shift 把值 ×-2 → 翻倍); 半径属于
//       沉积时的材质记录 → 本 pass 平流回采 + **生成 stamp** max 写入。
//   G/B = 78aed96 驱散带体空洞幅/年龄 (混合架构驱散走 9dc0 驱散场 → 本场
//       G/B 空转, 驱散 stamp 不写 splatsRad; 保留 78aed96 逻辑防布局漂移)。
// ============================================================================
Texture2D srcRadT : register(t0);
SamplerState sampTrail : register(s0);   // drawQuadSub s0=LINEAR CLAMP

cbuffer CB : register(b0) {
    float4 r0;           // (与 ps_cloud_trail_gen 同布局; 本 pass 用 y=decayG)
    float4 r1;           // x=生成场stamp数, y=半径场stamp数
    float4 r2;           // xy=风平流uv偏移(本帧), z=湍流时间, w=帧dt
    float4 splatsGen[32];   // 生成场种子线 (本 pass 不读)
    float4 splatsRad[32];// 本 pass 种子线: xy=worldXZ, z=radius_m,
                         // w=+1生成(写R)/-1驱散(写G)
};

struct PS_IN { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };

float4 main(PS_IN i) : SV_Target {
    static const float kLifeS = 10.0;   // G 硬归零时限 (与生成场同值)
    float2 xz = i.uv * 81920.0 - 40960.0;     // 本 texel 世界坐标
    float3 s0 = srcRadT.Sample(sampTrail, i.uv - r2.xy).rgb;  // 随云介质平流 (粘滞)
    float rad = s0.r;
    float hole = s0.g;
    float holeAge = s0.b + r2.w;         // 空洞年龄逐帧步进
    // G 愈合: τdiss 指数 (r0.y 与生成场同值) + 10s hard-zero (差分比帧率无关)
    hole *= r0.y;
    float gzA = 1.0 - smoothstep(kLifeS * 0.92, kLifeS, holeAge);
    float gzP = 1.0 - smoothstep(kLifeS * 0.92, kLifeS, holeAge - r2.w);
    hole *= gzA / max(gzP, 1e-4);
    if (hole < 0.004) hole = 0.0;        // 残尾清零 (与生成场同式)
    [loop] for (int m = 0; m < 32; m++) {
        if ((float)m >= r1.y) break;
        float4 s = splatsRad[m];
        if (s.z <= 0.0) continue;
        float dist = length(xz - s.xy);
        if (dist >= s.z) continue;             // 核内才写 (与场核同域)
        float rr = max(s.z, 100.0);
        float f = 1.0 - smoothstep(0.0, rr, dist);   // 径向剖面 (中心1/壁0)
        if (s.w > 0.0) rad = max(rad, s.z);          // 生成: 半径材质记录
        else { hole = max(hole, f); holeAge = 0.0; } // 驱散: 带体空洞幅
    }
    hole = min(hole, 1.0);
    holeAge = min(holeAge, 800.0);   // 16F 精度防漂 (与生成场年龄同钳)
    return float4(rad, hole, holeAge, 0.0);
}
