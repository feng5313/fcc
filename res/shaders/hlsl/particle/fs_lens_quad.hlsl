// fs_lens_quad.hlsl — (#2904) 镜头大滴FS: 3A级透镜折射渲染
// 每滴凸透镜: 采样偏移=中心收缩(放大像,mag∝h)+边缘环带反向偏折,
// RGB三次采样色散; 球冠法线高光(weatherLight着色)+边缘菲涅尔;
// 形状: REST近圆+接触线钉扎噪声(seed), SLIDE沿速度泪滴拉长
// (前圆后尖), SPLAT出生扩散环。折射背景=t33场景(fs_ripple_render
// 同源)。premul over出主RT。
// b1=LensDropRenderParams; t33=场景背景(s0=linear+clamp)。
// ====================================================================
#include "lens_drop_shared.hlsli"

cbuffer LensRenderParams : register(b1) {
    float2 uScreenSize; float uTime; float uIntensity;
    float2 uWind; float uLensStrength; float uOpacity;
    float uWeatherLight[3]; float uHasScene;
    float uMicroDens; float uTrailRefr; float uDt; float _padLR;
};

Texture2D samplerBackground : register(t33);
SamplerState s0 : register(s0);   // linear + clamp

struct VSOut {
    float4 pos : SV_Position;
    float2 duv : TEXCOORD0;
    float4 d0   : TEXCOORD1;
    float4 d1   : TEXCOORD2;
};

// 接触线钉扎噪声: seed变异的不规则滴缘(静止滴观感核心)
float edgeNoise(float ang, float seed) {
    float n = sin(ang * 3.0 + seed * 37.0) * 0.55
            + sin(ang * 7.0 + seed * 91.0) * 0.30
            + sin(ang * 13.0 + seed * 53.0) * 0.15;
    return n * 0.13;
}

float4 PSMain(VSOut i) : SV_Target {
    float r = i.d0.x, state = i.d0.y, seed = i.d0.z, age = i.d0.w;
    float2 vel = i.d1.xy;
    float dd = length(i.duv);
    float ang = atan2(i.duv.y, i.duv.x);

    // ---- 形状域 ----
    float shapeA = 1;   // 形状alpha(0=外)
    if (state == LENS_ST_SPLAT) {
        // 出生撞击环: 半径0.3r→2.3r扩张, 环随进度透明
        float t = saturate(age / LENS_SPLAT_T);
        float ring = abs(dd - (0.3 + 2.0 * t)) / 0.34;
        shapeA = saturate(1 - ring) * (1 - t * 0.55);
        dd = min(dd, 0.9);   // 环内中心微弱透镜
    } else if (state == LENS_ST_SLIDE) {
        // 泪滴: 前缘圆(x>0运动向), 后尾随速度拉长(视觉尾, 湿痕另计)
        float speedK = saturate(length(vel) * 22.0);
        float2 q = i.duv;
        q.x = (q.x > 0) ? q.x / 0.95 : q.x / (0.95 + speedK * 1.9);
        dd = length(q) + edgeNoise(ang, seed) * 0.8;
    } else {
        // REST: 近圆+钉扎噪声
        dd += edgeNoise(ang, seed);
    }
    shapeA *= (state == LENS_ST_SPLAT) ? 1.0 : smoothstep(1.03, 0.97, dd);
    if (shapeA <= 0.002) discard;

    // ---- 球冠高度场 ----
    float h = sqrt(saturate(1 - dd * dd));
    float alpha = shapeA * saturate(uOpacity * uLensStrength * 1.6);

    // ---- 滴中心像素(uv)反推: duv线性插值精确affine ----
    float rPx = max(r * uScreenSize.y, 1.5);
    float2 axisU = (state == LENS_ST_SLIDE)
                       ? normalize(vel + float2(0, 1e-5)) : float2(0, 1);
    float2 axisV = float2(-axisU.y, axisU.x);
    float2 fragPx = i.pos.xy;
    float2 centerUV = (fragPx - axisU * (i.duv.x * rPx)
                              - axisV * (i.duv.y * rPx)) / uScreenSize;
    float2 toC = (fragPx / uScreenSize) - centerUV;   // uv域向心向量

    // ---- 3A透镜折射: 中心放大像+边缘环带反向偏折+色散 ----
    float3 col;
    if (uHasScene > 0.5) {
        float mag = h * (0.42 + 0.22 * saturate(r / 0.014));
        // 边缘偏折: 像素域径向(∝滴半径px), 再转uv域(x/y等比正确)
        float2 dirN = normalize(i.duv + 1e-6);
        float2 edgePx = -dirN * (1 - h) * (1 - h) * 1.15 * rPx
                        * saturate(r / 0.008);
        float2 edgeUV = edgePx / uScreenSize;
        // 色散: RGB各自放大率微差(凸透镜色差)
        float2 uvR = centerUV + toC * (1 - (mag + 0.016)) + edgeUV;
        float2 uvG = centerUV + toC * (1 - mag) + edgeUV;
        float2 uvB = centerUV + toC * (1 - (mag - 0.016)) + edgeUV;
        float3 bg = float3(samplerBackground.Sample(s0, uvR).r,
                           samplerBackground.Sample(s0, uvG).g,
                           samplerBackground.Sample(s0, uvB).b);
        // 滴体微暗(水吸收)+透亮感
        col = bg * (1.0 - 0.10 * (1 - h));
    } else {
        // 无场景背景: 弱假色(夜视观感, 高光为主)
        col = float3(0.02, 0.025, 0.03) * (0.4 + 0.6 * h);
    }

    // ---- 高光: 球面法线2D投影×屏幕主光方向(上方微偏), weatherLight着色 ----
    float2 n2D = normalize(i.duv + 1e-6) * (1 - h) * 2.2;
    float2 lDir = normalize(float2(0.30, -0.88));
    float spec = pow(saturate(dot(n2D, lDir)), 44.0) * (0.25 + 0.75 * h);
    float3 wLight = float3(uWeatherLight[0], uWeatherLight[1], uWeatherLight[2]);
    col += spec * wLight * 1.35;
    // 边缘菲涅尔增亮(滴轮廓清晰度)
    float rim = pow(1 - h, 3.0) * 0.14;
    col += rim * wLight;

    return float4(col * alpha, alpha);
}
