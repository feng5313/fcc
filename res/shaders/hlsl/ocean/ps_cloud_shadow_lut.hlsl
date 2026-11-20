
// ============================================================================
// ps_cloud_shadow_lut.hlsl — 海面云影 LUT 预计算 pass (#2795 性能优化)
//
// lightCloudShadow(xz, L) 是世界 xz 的慢变函数 (云尺度百米~公里级) — 原
// OceanBSDFCore 每像素调用 oceanCloudDensity (7×skFbm2 ALU + 2 次 trail
// 采样) 计算单点透射率, 全水域 1.7M+ 像素 × 每像素整链 = 海面 pass 显著
// 成本。本 pass 以 256² 低频网格预计算 (域=海面采样域 [-r22.w, r22.w]²,
// 双线性插值 = 云影天然软边半影), 消费端 1 次查表替代。
// CB=调用方 CBOcean (b0, 同帧同参数: sun/moon/turbidity/cloudBase/风场);
// r22.w 保留位复用传 LUT 域半宽 (米)。LUT pass 本身不采样 trail 场
// (cloudBrushOn=0 门控, 笔迹云影仍走消费端实时路径)。
// ============================================================================
#include "hlsl/ocean/ocean_shared.inc.hlsl"

struct PS_IN { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };

float4 main(PS_IN i) : SV_Target {
    // LUT uv → 世界 xz (中心 0.5); L 选择与消费端原路径同式
    // (OceanBSDFCore: sunUpSh=smoothstep(-0.14,0.04,sunDir.y)>0.5)
    float2 xz = (i.uv - 0.5) * (2.0 * r22.w);   // r22.w = gridRadius 1600m
    float sunUpSh = smoothstep(-0.14, 0.04, sunDir.y);
    float3 L = (sunUpSh > 0.5) ? sunDir : moonDir;
    float occ = lightCloudShadow(xz, L);
    return float4(occ, occ, occ, 1.0);
}
