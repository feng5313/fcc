
// ============================================================================
// ps_sky_rad_lut.hlsl — 天空辐射 LUT 预计算 pass (#2795 性能优化)
//
// 海面反射链 OceanBSDFCore 原每像素调用 skSkyRadiance(解析单散射: 瑞利+
// 米氏HG+多散射填充+月夜, ~300 ALU) ×2 + skHorizonColor (视线无关的每帧
// 常量, 纯浪费) — 4K 水域 2M+ 像素 × 每像素整链 = 海面 pass 显著成本。
// 本 pass 以 257×129 半球 LUT (yaw域[-π,π] 256列+重复首列防 CLAMP 缝 ×
// pitch域[-1,π/2] 128行 + 末行=地平线色复制) 预计算, 消费端 1 次查表。
// A 通道恒 1 = 有效标志 (null/未建=全 0, 消费端回退解析链, 首帧安全)。
// CB=调用方 CBOcean (b0, 同帧同参数: sunDir/turbidity/moonI/moonColor);
// 纯解析 pass 不采样任何纹理。重建成本 ~0.001ms/帧 — 每帧重建零陈旧。
// ============================================================================
#include "hlsl/ocean/ocean_shared.inc.hlsl"

struct PS_IN { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };

float4 main(PS_IN i) : SV_Target {
    // 行索引: 末行 (j>=128) = 地平线色 (消费端 v=1 CLAMP 采样;
    // skHorizonColor 视线无关 → 全行同值)
    float j = i.uv.y * 129.0 - 0.5;
    if (j >= 128.0)
        return float4(skHorizonColor(sunDir, turbidity, moonI, moonColor), 1.0);
    // 列索引: 0..255 = yaw 域 [-π,π] texel 中心; 256 = 重复 0 列
    // (消费端 uT=frac(yaw/2π+0.5)*256/257, CLAMP 采样跨缝连续)
    float col = i.uv.x * 257.0 - 0.5;
    col = (col >= 256.0) ? col - 256.0 : col;
    float yaw = -3.14159265 + 6.28318531 * (col + 0.5) / 256.0;
    // 行 0..127: pitch 域 [-1.0, π/2] texel 中心
    float pitch = -1.0 + 2.57079637 * (j + 0.5) / 128.0;
    float3 rd = float3(sin(yaw) * cos(pitch), sin(pitch), cos(yaw) * cos(pitch));
    return float4(skSkyRadiance(rd, sunDir, turbidity, moonI, moonColor), 1.0);
}
