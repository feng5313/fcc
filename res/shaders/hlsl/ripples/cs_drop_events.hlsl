// ============================================================================
// [cs_drop_events.hlsl] #3016 粒子触水事件 → 高度场落点展开 (纯GPU)
//
// t0 = waterEvents; u0 = 批落点槽; u1 = 计数
// 海洋3D: 可见触点 UV → 粒子波层
// ============================================================================
#include "hlsl/common/ripple_projection.hlsl"

StructuredBuffer<uint> events : register(t0);
static const uint kWaterEvtCap = 256u;

cbuffer CB : register(b0) {
    float2 adv;            // 2D: HF 平流; 世界盒: 不用 (worldAdv 另槽)
    float imgAspect;       // 图片 dw/dh
    float imgLenPx;        // max(dw,dh) — 半径 px→HF UV 归一
    float imgDh;           // 图片显示高 px (海洋世界半径→像素换算分母)
    float hfRes;           // 高度场分辨率 (最小半径 2 texel)
    float dropRadiusPx;    // rp.dropRadiusPx (叶族/器物兜底半径)
    float strengthScale;   // rp.strengthScale (水面线框 vfxC)
    float persp;           // 水波透视衰减 (hCoef = 1 - persp·高度)
    float fovV;            // 海洋相机俯仰 FOV rad
    float horizonV;        // 海洋几何地平线 (图片v)
    float camH;            // 相机离水面高 m
    float oceanOn;         // 1=海洋模式 (地平线以上拒绝注入)
    float oceanWorld;      // 1=海洋3D真渲染消费
    float worldOn;         // 1=高度场为世界 XZ 盒
    float boxSize;         // 世界盒边长 m
    float2 boxCenter;      // 世界盒中心 xz m
    float2 worldAdv;       // 世界盒平流累计偏移 m
    float4 padW;           // 96B
};

RWBuffer<float4> drops : register(u0);
RWBuffer<uint> cnt : register(u1);

float2 imgToHf(float2 iuv, float asp) {
    return (asp < 1.0) ? float2(iuv.x * asp, iuv.y) : float2(iuv.x, iuv.y / asp);
}

[numthreads(32, 1, 1)]
void main(uint3 tid : SV_DispatchThreadID) {
    uint e = tid.x;
    uint n = min(events[0], kWaterEvtCap);
    if (e >= n) return;

    uint b = 4u + e * 4u;
    float4 ev = float4(asfloat(events[b]), asfloat(events[b + 1u]),
                       asfloat(events[b + 2u]), asfloat(events[b + 3u]));
    float2 iuv = ev.xy;
    float Rm = ev.z;
    float energyPerWeight = ev.w;
    if (!all(isfinite(ev)) || any(iuv < 0.0) || any(iuv > 1.0)) return;
    if (Rm <= 0.0 || energyPerWeight <= 0.0) return;
    const float pi = 3.14159265;
    const float rhoG = 1000.0 * 9.81;
    float waveJ = energyPerWeight * (rhoG * pi * Rm * Rm);

    float amplitude, invWidthUV;
    float2 hf;
    if (worldOn > 0.5 && boxSize >= 1.0) {
        hf = impactFieldUV(iuv, horizonV, fovV, imgAspect, camH, boxSize, worldAdv);
        if (any(hf < 0.0) || any(hf > 1.0)) return;
        // 零净排水波包 h=A(q-1)exp(-q)，q=r²/w²，主波长 λ=πw。
        // 接触半径与两格采样宽度按方差合成。
        float texelM = boxSize / max(hfRes, 1.0);
        float widthSq = Rm * Rm + 4.0 * texelM * texelM;
        // 由重力势能 E=ρgπw²A²/8 求波幅（米），展宽不增加能量。
        amplitude = min(sqrt(8.0 * waveJ / (rhoG * pi * widthSq)), 0.48);
        invWidthUV = boxSize * rsqrt(widthSq);
    } else {
        // 2D 高度场沿用无量纲高斯落点。
        if (oceanOn > 0.5 && (iuv.y - horizonV) * 2.0 * tan(fovV * 0.5) < 0.02) return;
        amplitude = min(1.15 * sqrt(waveJ), 0.48);
        float radiusPx;
        if (oceanOn > 0.5 && oceanWorld > 0.5) {
            float tY = tan(fovV * 0.5);
            float pitch = atan((horizonV - iuv.y) * 2.0 * tY);
            float sinP = sin(pitch);
            if (sinP >= -0.02) return;
            float t = camH / (-sinP);
            float vSpanM = 2.0 * t * tan(fovV * 0.5);
            radiusPx = Rm / vSpanM * imgDh;
        } else {
            radiusPx = Rm * imgDh / 10.0;
        }
        hf = imgToHf(iuv, imgAspect);
        if (oceanWorld > 0.5) hf -= adv;
        hf -= floor(hf);
        invWidthUV = rcp(max(radiusPx / max(imgLenPx, 1.0), 2.0 / max(hfRes, 1.0)));
    }

    uint slot;
    InterlockedAdd(cnt[0], 1u, slot);
    if (slot >= kWaterEvtCap) return;
    drops[slot] = float4(hf, amplitude, invWidthUV);
}
