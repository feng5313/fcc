// ============================================================================
// ps_cloud_trail_rad.hlsl — #2730 笔迹半径记录场更新 pass (单输出, 与场 pass 同 CB)
//
// RGBA16F 2048², 域 ±40.96km:
//   R = 该处笔迹半径 (米) — 风主令「按住 shift 时已生成云带会变厚」的根源是
//       march/云影用**当前生效滑条**算半径 (Shift 把值 ×-2 → 翻倍); 半径属于
//       沉积时的材质记录 → 本 pass 平流回采 + **生成 stamp** max 写入。
//   #2762 G = 带体空洞幅 / B = 带体空洞年龄 — 驱散 stamp 的**层中交点**盘
//       (与生成带体同心: 带体削减精确对齐鼠标; 主场 G 在层底只削普通云
//       = 空洞下缘贴鼠标 #13370)。演化与主场 G 同步: 风平流回采 + τdiss
//       指数愈合 + 10s hard-zero + stamp 处年龄清零。
// ============================================================================
Texture2D srcRadT : register(t0);
SamplerState sampTrail : register(s0);   // drawQuadSub s0=LINEAR CLAMP

cbuffer CB : register(b0) {
    float4 r0;           // (与 ps_cloud_trail 同布局; 本 pass 用 y=decayG)
    float4 r1;           // x=主场stamp数, y=#2762 半径场stamp数
    float4 r2;           // xy=风平流uv偏移(本帧), z=湍流时间, w=帧dt
    float4 splats[32];   // 主场种子线 (本 pass 不读)
    float4 splatsRad[32];// #2762 本 pass 种子线: xy=worldXZ, z=radius_m,
                         // w=+1生成(写R)/-1驱散(写G)
};

struct PS_IN { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };

float4 main(PS_IN i) : SV_Target {
    static const float kLifeS = 10.0;   // G 硬归零时限 (与主场同值)
    float2 xz = i.uv * 81920.0 - 40960.0;     // 本 texel 世界坐标
    float3 s0 = srcRadT.Sample(sampTrail, i.uv - r2.xy).rgb;  // 随云介质平流 (粘滞)
    float rad = s0.r;
    float hole = s0.g;
    float holeAge = s0.b + r2.w;         // 空洞年龄逐帧步进
    // G 愈合: τdiss 指数 (r0.y 与主场同值) + 10s hard-zero (差分比帧率无关)
    hole *= r0.y;
    float gzA = 1.0 - smoothstep(kLifeS * 0.92, kLifeS, holeAge);
    float gzP = 1.0 - smoothstep(kLifeS * 0.92, kLifeS, holeAge - r2.w);
    hole *= gzA / max(gzP, 1e-4);
    if (hole < 0.004) hole = 0.0;        // 残尾清零 (与主场同式)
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
    holeAge = min(holeAge, 800.0);   // 16F 精度防漂 (与主场年龄同钳)
    return float4(rad, hole, holeAge, 0.0);
}
