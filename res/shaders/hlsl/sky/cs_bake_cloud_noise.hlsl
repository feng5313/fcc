// ============================================================================
// cs_bake_cloud_noise.hlsl — 云噪声 3D 纹理烘焙 (#2100 参考架构对齐)
//
// 一次性烘焙 128³ RGBA16F 3D 纹理 (参考 clayjohn v2 的 large_scale_noise /
// small_scale_noise 两张 3D 资产的程序化等价, 全 GPU 无外部贴图):
//   R = Perlin-Worley (基础形状: perlin 被 worley 蚀出细胞云团轮廓)
//   G = worley fbm oct0 (4 freq)
//   B = worley fbm oct1 (8 freq)
//   A = worley fbm oct2 (16 freq)
// GBA 组合 = 小尺度侵蚀 fbm (参考 hfbm = g·0.625 + b·0.25 + a·0.125)
//
// 域约定: 128³ 纹素 = 世界 12.5km (基础特征, 参考量级); detail 域由
// 采样端缩放提供 (G/B/A 在单位立方体内 4/8/16 周期 = 3.1km/1.6km/0.8km)
// ============================================================================
Texture3D<float4> srcNone : register(t0);   // 未用 (占位)

RWTexture3D<float4> dst : register(u0);

cbuffer CB : register(b0) {
    float4 res;   // xyz=分辨率, w=随机种子
};

// ---- hash / worley / perlin (与 sky_common 同族, 烘焙精度优先) ----
float3 hash33(float3 p) {
    p = frac(p * float3(0.1031, 0.1030, 0.0973));
    p += dot(p, p.yzx + 33.33);
    return frac((p.xxy + p.yxx) * p.zyx);
}

// 反转 worley: 细胞中心=1 亮, 边缘=0 (经典云细胞)
float worley(float3 p, float freq) {
    p *= freq;
    float3 i = floor(p), f = frac(p);
    float minD2 = 8.0;
    [unroll] for (int z = -1; z <= 1; z++)
    [unroll] for (int y = -1; y <= 1; y++)
    [unroll] for (int x = -1; x <= 1; x++) {
        float3 o = float3(x, y, z);
        float3 h = hash33(i + o + res.w);
        float3 d = o + h - f;
        minD2 = min(minD2, dot(d, d));
    }
    return 1.0 - saturate(minD2);
}

float worleyFbm(float3 p, float freq) {
    return worley(p, freq) * 0.625
         + worley(p, freq * 2.0) * 0.25
         + worley(p, freq * 4.0) * 0.125;
}

// 梯度 perlin (C² quintic), 输出 0..1
float perlin(float3 p) {
    float3 i = floor(p), f = frac(p);
    float3 u = f * f * f * (f * (f * 6.0 - 15.0) + 10.0);
    float n = 0.0;
    [unroll] for (int c = 0; c < 8; c++) {
        float3 o = float3(c & 1, (c >> 1) & 1, (c >> 2) & 1);
        float3 g = normalize(hash33(i + o + res.w) * 2.0 - 1.0);
        n += dot(g, f - o)
           * ((c & 1) ? u.x : 1.0 - u.x)
           * (((c >> 1) & 1) ? u.y : 1.0 - u.y)
           * (((c >> 2) & 1) ? u.z : 1.0 - u.z);
    }
    return saturate(n * 0.7071 + 0.5);
}

float remap(float v, float lo, float hi) {
    return saturate((v - lo) / max(hi - lo, 1e-5));
}

[numthreads(4, 4, 4)]
void main(uint3 id : SV_DispatchThreadID) {
    if (any(id >= uint3(res.xyz))) return;
    // 单位立方体坐标 (Repeat 采样; 128³ = 12.5km 基础域)
    float3 uvw = (id + 0.5) / res.xyz;
    // perlin 3 阶 fbm (基础形状连续分量); worley 频率 12/17/24 = 参考 tga
    // 气泡实测比 1:1.4:2 (#2100, 与 dx11_sky CPU 烘焙同式)
    float pf = perlin(uvw * 4.0) * 0.625
             + perlin(uvw * 8.0 + 17.3) * 0.25
             + perlin(uvw * 16.0 + 31.7) * 0.125;
    // Perlin-Worley (Horizon 式): R = remap(pf,0,1,w,1) = w+pf·(1-w) —
    // worley 高地板托底 + perlin 调制 (μ≈0.855 永不穿零 = 软边大团块)
    float w = worleyFbm(uvw, 12.0);
    float pw = saturate(w + pf * (1.0 - w));
    float4 outC;
    outC.r = pw;
    outC.g = worley(uvw, 12.0);
    outC.b = worley(uvw, 17.0);
    outC.a = worley(uvw, 24.0);
    dst[id] = outC;
}
