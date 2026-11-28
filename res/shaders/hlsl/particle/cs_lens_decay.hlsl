// cs_lens_decay.hlsl — (#2904) 镜头水滴 wetMask 衰减/恢复
// wetMask=半分辨率R32G32F: R=微滴清除量(滑落滴擦过路径, 微滴层
// 乘(1-R)=3A标志性"干净水道"), G=尾迹水量(湿痕折射/高光强度)。
// 本CS每像素1线程: R恢复(雨继续淋→清除路径重新凝结微滴, 速率∝
// 湿度), G蒸发(薄膜尾迹秒级消失, 指数+线性双保险归零)。
// b0=LensDropSimParams(消费uDt/uWetSize/uHumidity); u0=wetMask UAV。
// 尾迹写入由fs_lens_trail光栅化(add blend, 顺序无关)在本CS之后。
// ====================================================================
#include "lens_drop_shared.hlsli"

cbuffer LensSimParams : register(b0) {
    float2 uScreenSize; float uDt; float uTime;
    float uIntensity; float2 uWind; float uLensStrength;
    float uEvapScale; float2 uWetSize; float uHumidity;
};

RWTexture2D<float2> wetMask : register(u0);

[numthreads(8, 8, 1)]
void CSMain(uint3 tid : SV_DispatchThreadID) {
    if (tid.x >= (uint)uWetSize.x || tid.y >= (uint)uWetSize.y) return;
    float2 w = wetMask[tid.xy];
    // R清除量恢复: 时间常数≈(0.04+0.28×湿度)/s — 大雨几秒回填,
    // 小雨十几秒(滑过水道长期可见=真实玻璃观感)
    float recover = 0.04 + 0.28 * uHumidity;
    w.x *= exp(-uDt * recover);
    // G尾迹蒸发: 薄膜秒级收缩(指数快通道+线性地板, 防HDR残留)
    w.y = max(w.y * exp(-uDt * 1.5) - uDt * 0.35, 0.0);
    wetMask[tid.xy] = float2(min(w.x, 1.0), min(w.y, 1.2));
}
