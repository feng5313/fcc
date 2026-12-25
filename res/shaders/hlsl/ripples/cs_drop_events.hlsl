// ============================================================================
// [cs_drop_events.hlsl] #3016 粒子触水事件 → 高度场落点展开 (纯GPU)
//
// t0 = waterEvents; u0 = 批落点槽; u1 = 计数
// 海洋3D: 图片UV → 针孔逆投影世界XZ → 交互波盒 UV (HPWater 流体盒)
// ============================================================================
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
    uint n = min(events[0], kWaterEvtCap);
    if (e >= n) return;

    uint b = 4u + e * 4u;
    float4 ev = float4(asfloat(events[b]), asfloat(events[b + 1u]),
                       asfloat(events[b + 2u]), asfloat(events[b + 3u]));
    float2 iuv = ev.xy;
    float Rm = ev.z;
    float ampM = ev.w;
    if (iuv.x < 0.0 || iuv.x > 1.0 || iuv.y < 0.0 || iuv.y > 1.0) return;
    if (Rm <= 0.0 || ampM <= 0.0) return;
    // 物理坑深(米) → HF 无量纲振幅。波能∝振幅², 故振幅∝sqrt(动能);
    // 动能由 a=½mv²/(ρgπσ²) 反解。线性米制会让雨/叶比鼠标弱多个数量级。
    float ke = ampM * (1000.0 * 9.81 * 3.14159265 * Rm * Rm);
    float strength = min(1.15 * sqrt(max(ke, 0.0)), 0.48);

    float radiusUV;
    float2 hf;
    float radiusPx = Rm;
    if (oceanOn > 0.5) {
        float tY = tan(fovV * 0.5);
        float pitch = atan((horizonV - iuv.y) * 2.0 * tY);
        if (pitch >= -0.02) return;
    }

    if (worldOn > 0.5 && boxSize >= 1.0) {
        float2 xz;
        if (!imageUVToWorldXZ(iuv, xz)) return;
        hf = (xz - worldAdv - boxCenter) / boxSize + 0.5;
        if (any(hf < 0.0) || any(hf > 1.0)) return;
        radiusUV = max(Rm / boxSize, 2.0 / max(hfRes, 1.0));
    } else {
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
        radiusUV = max(radiusPx / max(imgLenPx, 1.0), 2.0 / max(hfRes, 1.0));
    }

    uint slot;
    InterlockedAdd(cnt[0], 1u, slot);
    if (slot >= kWaterEvtCap) return;
    drops[slot * 2]     = float4(hf.x, hf.y, radiusUV, radiusUV);
    drops[slot * 2 + 1] = float4(hf.x, hf.y, strength, 0.0);
}
