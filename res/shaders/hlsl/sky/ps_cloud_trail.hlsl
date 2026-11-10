
// ============================================================================
// ps_cloud_trail.hlsl — #2663 云层轨迹交互场更新 pass (ping-pong 全屏)
//
// 输入 t0 = src 场 (R16G16F: R=生成累积(航迹云带) [0,1] / G=驱散累积(条带
// 空洞) [0,1]) → 输出 RT = dst 场
// 域: 世界 XZ ±40.96km (farKm=40 上限) → uv = (xz+40960)/81920
//
// 每帧 (#2663二轮, 风主令#12560 对齐喷气飞机航迹):
//   ① 风平流: 采样域随云风偏移 → 航迹粘滞于云介质随风漂移 (真实 contrail)
//   ② 各向扩散: 邻域均值向外交融 (时间基) → 航迹随时间加宽 (核亮度保持)
//   ③ 双通道独立衰减: R τgen (云带持久) / G τdiss (空洞愈合)
//   ④ 鼠标 stamps (CPU 段稠密化 → CB 数组, ≤16 点/帧): 生成=+, 驱散=−
// ============================================================================
Texture2D srcT : register(t0);
SamplerState sampTrail : register(s0);   // drawQuadSub s0=LINEAR CLAMP

cbuffer CB : register(b0) {
    float4 r0;           // x=decayR(生成τ), y=decayG(驱散τ), z=扩散率(时间基), w=pad
    float4 r1;           // x=鼠标stamp数, yzw=pad
    float4 r2;           // xy=风平流uv偏移(本帧), zw=pad
    float4 splats[16];   // 鼠标 stamps: xy=worldXZ, z=radius_m, w=strength(带符号)
};

struct PS_IN { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };

float4 main(PS_IN i) : SV_Target {
    // ① 风平流: 上帧场按云风向回采 (场内容随风漂移; 与 ps_clouds 噪声域
    //    windVec·0.6 同源 → 航迹与云团同速漂移粘滞)
    float2 base = i.uv - r2.xy;
    float2 c = srcT.Sample(sampTrail, base).rg;
    // ② 各向扩散 (时间基): 边缘向邻域均值外扩 = 航迹/空洞随时间加宽;
    //    max(c,avg) 核区不糊 (核亮度保持, 只有前沿外扩)
    float2 avg = 0.0;
    avg += srcT.Sample(sampTrail, base + float2(1.0 / 1024.0, 0.0)).rg;
    avg += srcT.Sample(sampTrail, base - float2(1.0 / 1024.0, 0.0)).rg;
    avg += srcT.Sample(sampTrail, base + float2(0.0, 1.0 / 1024.0)).rg;
    avg += srcT.Sample(sampTrail, base - float2(0.0, 1.0 / 1024.0)).rg;
    avg *= 0.25;
    float2 v = lerp(c, max(c, avg), saturate(r0.z));
    // ③ 双通道衰减
    v *= float2(r0.x, r0.y);
    // ④ stamps (软核: 线性衰减平方, 边界 C¹)
    float2 xz = i.uv * 81920.0 - 40960.0;   // 本 texel 世界坐标
    [loop] for (int m = 0; m < 16; m++) {
        if ((float)m >= r1.x) break;
        float4 s = splats[m];
        if (s.z <= 0.0) continue;
        float f = saturate(1.0 - length(xz - s.xy) / s.z);
        f = f * f;
        if (s.w > 0.0) v.x += f * s.w;
        else           v.y += f * (-s.w);
    }
    return float4(saturate(v), 0.0, 1.0);
}
