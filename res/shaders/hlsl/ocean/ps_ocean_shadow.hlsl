// (#2727帧率) 水面云影预烘焙 pass — XZ 域 1024² (±40.96km, 80m/texel):
// 每 texel 求 lightCloudShadow (oceanCloudDensity 8×fbm + trail 注入链)
// → BSDFCore 每水面像素 1 次采样替代 8 次fbm (cov>0 相位 ocps 瓶颈主体)。
// 云影半影尺度公里级 (云底高×太阳角), 80m/texel + BSDFCore 双线性 = 视觉
// 等价; 每帧重算 → 云影随 t8 活场/太阳实时 (与原逐像素路径同刷新率)。
#include "ocean_shared.inc.hlsl"

float main(PS_IN i) : SV_Target {
    // RT uv → 世界 XZ (t8 域 ±40960 同 trailT 映射)
    float2 xz = i.uv * 81920.0 - 40960.0;
    float sunUpSh = smoothstep(-0.14, 0.04, sunDir.y);
    float3 Lsh = (sunUpSh > 0.5) ? sunDir : moonDir;
    return lightCloudShadow(xz, Lsh);
}
