// fs_lens_layer.hlsl — (#2904) 镜头静态微滴层+尾迹湿痕渲染(全屏,
// VS=vs_fullscreen_rain大三角; 3A wet-lens底层质感)
// 微滴=预烘焙折射图(512²RGBA8: R=高度/GB=折射偏移, C++生成)×3层
// 像素域平铺(频率4.5/9/18, 随机相位防平铺感), ×(1-清除量)×湿度
// 密度(雨大→满屏细密水珠, 雨小→稀疏); 滑落路径=wetMask.R清除→
// 3A标志性"干净水道"; 尾迹=wetMask.G湿痕(梯度折射+高光+微暗化)。
// 折射背景=t33场景(fs_ripple_render同源); premul over出主RT。
// b1=LensDropRenderParams; t33=场景背景/t51=微滴折射图(s2=wrap)
// /t52=wetMask(s0=clamp)。
// ====================================================================
#include "lens_drop_shared.hlsli"

cbuffer LensRenderParams : register(b1) {
    float2 uScreenSize; float uTime; float uIntensity;
    float2 uWind; float uLensStrength; float uOpacity;
    float uWeatherLight[3]; float uHasScene;
    float uMicroDens; float uTrailRefr; float uDt; float _padLR;
};

Texture2D samplerBackground : register(t33);
Texture2D microTex : register(t51);
Texture2D wetMask : register(t52);
SamplerState s0 : register(s0);   // linear + clamp
SamplerState s2 : register(s2);   // linear + wrap(平铺)

float4 PSMain(float4 frag : SV_Position) : SV_Target {
    float2 uv = frag.xy / uScreenSize;
    float2 px = frag.xy;
    float3 wLight = float3(uWeatherLight[0], uWeatherLight[1], uWeatherLight[2]);

    // ---- wetMask: R=清除量(路径擦除微滴) G=尾迹水量 ----
    float2 wet = wetMask.Sample(s0, uv).rg;
    float clearK = saturate(wet.x);

    // ---- 静态微滴层: 3层像素域平铺(各向同性, 随机相位) ----
    // 周期=128px/freq; 高度+预烘焙折射偏移(GB×2-1)
    const float freqs[3] = {4.5, 9.0, 18.0};
    const float2 ph[3] = {
        float2(0.371, 0.117), float2(0.719, 0.537), float2(0.153, 0.891)};
    const float ws[3] = {0.55, 0.30, 0.15};
    float mh = 0;              // 微滴高度和(遮蔽/高光)
    float2 mOff = 0;           // 折射偏移和(像素域)
    [unroll]
    for (int k = 0; k < 3; k++) {
        float2 tuv = px / 128.0 * freqs[k] + ph[k];
        float4 t = microTex.Sample(s2, tuv);
        float w = ws[k] * (1.0 - clearK) * uMicroDens;
        mh += t.r * w;
        mOff += (t.gb * 2.0 - 1.0) * w;
    }

    // ---- 尾迹湿痕: 梯度折射+高光+微暗化(半分辨率场平滑差分) ----
    float2 wTexel = 1.0 / (uScreenSize * 0.5);
    float wR = wetMask.Sample(s0, uv + float2(wTexel.x, 0)).g;
    float wU = wetMask.Sample(s0, uv + float2(0, wTexel.y)).g;
    float2 trailGrad = float2(wR - wet.y, wU - wet.y);
    float2 trailOff = trailGrad * uTrailRefr * 0.045;
    float trailWet = saturate(wet.y);

    // ---- 合成: 场景背景折射采样(微滴小偏移+尾迹梯度偏移) ----
    float2 refrOff = (mOff * 0.004 + trailOff) * saturate(uLensStrength * 1.4);
    float3 col;
    if (uHasScene > 0.5) {
        col = samplerBackground.Sample(s0, uv + refrOff).rgb;
    } else {
        col = 0.02;   // 无背景: 微弱底色(高光承担观感)
    }
    // 湿膜暗化(水吸光): 尾迹+微滴密集处轻微压暗
    col *= 1.0 - 0.13 * trailWet - 0.05 * saturate(mh - 0.3);

    // ---- 高光: 微滴顶点(高度) + 湿痕(水量平方) ×天气光 ----
    float microSpec = pow(saturate(mh), 2.6) * 1.1;
    float trailSpec = pow(trailWet, 2.0) * 0.30;
    col += (microSpec + trailSpec) * wLight;

    // ---- 覆盖alpha: 微滴处较强遮蔽, 湿痕半透 ----
    float alpha = saturate(max(mh * 1.15, trailWet * 0.55)) * uOpacity
                  * saturate(uLensStrength * 1.4);
    return float4(col * alpha, alpha);
}
