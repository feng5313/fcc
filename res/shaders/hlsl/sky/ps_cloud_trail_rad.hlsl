// ============================================================================
// ps_cloud_trail_rad.hlsl — #2730 笔迹半径记录场更新 pass (单输出, 与场 pass 同 CB)
//
// R16G16F 2048², 域 ±40.96km: r = 该处笔迹半径 (米)。风主令「按住 shift 时已生成
// 云带会变厚」的根源是 march/云影用**当前生效滑条**算半径 (Shift 把值 ×-2 → 翻倍);
// 半径属于沉积时的材质记录 → 本 pass 平流回采 + **生成 stamp** max 写入, 驱散不改。
// ============================================================================
Texture2D srcRadT : register(t0);
SamplerState sampTrail : register(s0);   // drawQuadSub s0=LINEAR CLAMP

cbuffer CB : register(b0) {
    float4 r0;           // (与 ps_cloud_trail 同布局; 本 pass 只用 r2.xy/r1.x/splats)
    float4 r1;           // x=stamp数
    float4 r2;           // xy=风平流uv偏移(本帧), z=湍流时间, w=帧dt
    float4 splats[32];   // 种子线: xy=worldXZ, z=radius_m, w=strength(带符号)
};

struct PS_IN { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };

float4 main(PS_IN i) : SV_Target {
    float2 xz = i.uv * 81920.0 - 40960.0;     // 本 texel 世界坐标
    float rad = srcRadT.Sample(sampTrail, i.uv - r2.xy).r;   // 随云介质平流 (粘滞)
    [loop] for (int m = 0; m < 32; m++) {
        if ((float)m >= r1.x) break;
        float4 s = splats[m];
        if (s.z <= 0.0 || s.w <= 0.0) continue;   // 只由**生成** stamp 记录半径
        if (length(xz - s.xy) >= s.z) continue;   // 核内才写 (与场核同域)
        rad = max(rad, s.z);
    }
    return float4(rad, 0.0, 0.0, 0.0);
}
