// ============================================================================
// [cs_drop_events.hlsl] #3016 粒子触水事件 → 高度场落点展开 (纯GPU)
//
// t0 = waterEvents; u0 = 批落点槽; u1 = 计数
// 海洋3D: 图片UV → 针孔逆投影世界XZ → 交互波盒 UV (HPWater 流体盒)
// ============================================================================
struct WaterEvtBuf { uint count; uint pad0[3]; float4 ev[64]; float kind[64]; };
StructuredBuffer<WaterEvtBuf> events : register(t0);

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

// 图片UV → 世界水面 xz (网格 VS 针孔投影 worldToImageUV 的逆)
bool imageUVToWorldXZ(float2 iuv, out float2 xz) {
    float tY = tan(fovV * 0.5);
    float fovH = 2.0 * atan(tY * max(imgAspect, 1e-4));
    float tX = tan(fovH * 0.5);
    float yaw = atan((iuv.x - 0.5) * 2.0 * tX);
    float pitch = atan((horizonV - iuv.y) * 2.0 * tY);
    if (pitch >= -0.001) return false;
    float cp = cos(pitch);
    float3 rd = float3(sin(yaw) * cp, sin(pitch), cos(yaw) * cp);
    float t = min(camH / (-rd.y), 1600.0);
    xz = rd.xz * t;
    return true;
}

[numthreads(32, 1, 1)]
void main(uint3 tid : SV_DispatchThreadID) {
    uint e = tid.x;
    uint n = min(events[0].count, 64u);
    if (e >= n) return;

    float4 ev = events[0].ev[e];
    int kind = (int)events[0].kind[e];
    int k = clamp(kind, 1, 3);

    uint cap = (k == 1) ? 2u : (k == 2) ? 4u : 64u;
    uint rank;
    InterlockedAdd(cnt[k], 1u, rank);
    if (rank >= cap) return;

    float2 iuv = ev.xy;
    float radiusPx = max(ev.z, 0.05);
    float strength = ev.w;
    if (iuv.x < 0.0 || iuv.x > 1.0 || iuv.y < 0.0 || iuv.y > 1.0) return;
    if (strength <= 0.0) strength = 1e-4;

    if (kind == 1) {
        radiusPx = dropRadiusPx * 0.3 * 0.4;
        strength = 0.14 * strengthScale * 0.405;
    } else if (kind == 2) {
        radiusPx = (radiusPx > 0.05) ? radiusPx : dropRadiusPx * 2.0;
        strength = 0.14 * strengthScale * (strength > 0.0 ? strength : 1.0);
        if (!(radiusPx > 1.0 && strength > 1e-5)) return;
    }

    if (kind == 1) {
        float hCoef = max(0.1, 1.0 - persp * (1.0 - iuv.y));
        strength *= hCoef;
    }

    float radiusUV;
    float2 hf;
    if (oceanOn > 0.5) {
        float sinP = sin((horizonV - iuv.y) * fovV);
        if (sinP >= -0.02) return;
        if (oceanWorld > 0.5) strength *= 3.0;
    }

    if (worldOn > 0.5 && boxSize >= 1.0) {
        float2 xz;
        if (!imageUVToWorldXZ(iuv, xz)) return;
        hf = (xz - worldAdv - boxCenter) / boxSize + 0.5;
        if (any(hf < 0.0) || any(hf > 1.0)) return;
        float Rm = radiusPx * (0.65 / 20.0);
        radiusUV = max(Rm / boxSize, 2.0 / max(hfRes, 1.0));
    } else {
        if (oceanOn > 0.5 && oceanWorld > 0.5) {
            float sinP = sin((horizonV - iuv.y) * fovV);
            float Rm = radiusPx * (0.65 / 20.0);
            float t = camH / (-sinP);
            float vSpanM = 2.0 * t * tan(fovV * 0.5);
            radiusPx = Rm / vSpanM * imgDh;
        }
        hf = imgToHf(iuv, imgAspect);
        if (oceanWorld > 0.5) hf -= adv;
        hf -= floor(hf);
        radiusUV = max(radiusPx / max(imgLenPx, 1.0), 2.0 / max(hfRes, 1.0));
    }

    uint slot;
    InterlockedAdd(cnt[0], 1u, slot);
    if (slot >= 64u) return;
    drops[slot * 2]     = float4(hf.x, hf.y, radiusUV, radiusUV);
    drops[slot * 2 + 1] = float4(hf.x, hf.y, strength, 0.0);
}
