
// ============================================================================
// deform_warp.hlsl — 布料变形场 UV 校正 (天空/海洋后处理 pass 跟随全图布料晃动)
//
// 背景 (#2191): 天空/海洋是替换型后处理 (mask 内程序化内容整块替换),
// 与 sceneTex 中已晃动的图片内容脱钩 → 不跟随布料。sway/ripples 是扰动型
// (sceneTex 重采样) 天然跟随。本模块把主图 mesh 的 deform 顶点场 (与主图
// VS 共享同一 SRV, 见 softbody/cs_render.hlsl 与 render/vs.hlsl) 提供给
// 后处理 PS, 对刚性反查的图片 UV 做位移校正 → mask 边界与天空/海洋内容
// 图案随布料晃动扭动 (等效于"贴在布料上")。
//
// deform 布局 (与 flatVBO/cs_render 一致): StructuredBuffer<float4>,
// idx = j*div + i, xy = 变形后局部 NDC 位置, rest = (i/(div-1)*2-1,
// j/(div-1)*2-1), zw = domeZ/1 (本模块不用)。
//
// 映射推导: 主图渲染像素 p 显示纹理 UV u 满足 p = M(rest(u)+dNDC(u))
// (M=主图 MVP 线性部分); 后处理刚性反查 pixelToImageUV 与 M∘rest 互逆
// (dx11_sky makeImageXform ↔ renderer buildImageMVP_FBO, 旋转项同构),
// 故 iuvR = u + dNDC(u)/2 → u = iuvR - dUV(u), 不动点迭代 (位移为
// 小量, 2 次收敛残差 < 0.01% UV)。
// ============================================================================

// 单点 UV 位移场 (网格 4 顶点双线性): 返回 (def.xy - rest)/2 (图片 UV 空间)
float2 deformUVOffset(StructuredBuffer<float4> buf, float2 uv, int div) {
    float g = (float)(div - 1);
    float2 f = saturate(uv) * g;
    float2 fl = floor(f);
    float2 fr = f - fl;
    int2 i0 = (int2)clamp(fl, float2(0, 0), float2(g - 1.0, g - 1.0));
    int2 i1 = min(i0 + int2(1, 1), (int2)(g - 1.0));
    float2 r0 = (float2(i0) / g) * 2.0 - 1.0;   // rest NDC (左上顶点)
    float2 r1 = (float2(i1) / g) * 2.0 - 1.0;   // rest NDC (右下顶点)
    float2 d00 = (buf[i0.y * div + i0.x].xy - r0) * 0.5;
    float2 d10 = (buf[i0.y * div + i1.x].xy - float2(r1.x, r0.y)) * 0.5;
    float2 d01 = (buf[i1.y * div + i0.x].xy - float2(r0.x, r1.y)) * 0.5;
    float2 d11 = (buf[i1.y * div + i1.x].xy - r1) * 0.5;
    return lerp(lerp(d00, d10, fr.x), lerp(d01, d11, fr.x), fr.y);
}

// 刚性反查 UV → 布料上真实 UV (2 次不动点迭代; div<2 直接原样返回)
float2 deformWarpUV(StructuredBuffer<float4> buf, float2 iuvRigid, int div) {
    if (div < 2) return iuvRigid;
    float2 u = iuvRigid;
    [unroll] for (int it = 0; it < 2; it++)
        u = iuvRigid - deformUVOffset(buf, u, div);
    return u;
}
