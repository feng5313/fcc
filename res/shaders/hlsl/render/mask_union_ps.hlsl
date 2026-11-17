// (#2737) 蒙版并集pass: dst = max(dst, invert ? 1-src : src)。
// blend由C++设置(ONE/ONE + BLEND_OP_MAX, rgb+alpha同) → 幂等, 可重复调用累积并集。
// dst为单通道蒙版RT(R8_UNORM, 写R)或RGBA(选区约定, 仅写A掩码)。
// srcMask通道由C++按纹理格式选择(单通道=r, RGBA=a)经muCtrl传入。
// (#2740) mvp非空: dst像素NDC(y向上)经矩阵映射src采样uv(变换感知蒙版图层
// 对齐画布空间, 列主序同renderMesh/applyEraseClipPass: p=mul(mvp,ndc),
// uv=p.xy/w*0.5+0.5, ndc=(uv.x*2-1, 1-uv.y*2))。映射出src范围[0,1]的
// 像素返回0 — max(0,dst)=dst不变, 层外区域不贡献并集(CLAMP取边缘值是
// 语义错误: 蒙版层通常小于画布)。
cbuffer MaskUnionCB : register(b0) {
    float4 muCtrl;      // hasMvp(0/1), invert(0/1), srcChannel(0=r 1=a), pad
    // (注: #2737旧布局 invert,x=muCtrl.x; #2740后 invert=muCtrl.y, C++同步)
    float4x4 muMvp;     // 列主序(与render::Mat4内存布局一致)
};
Texture2D srcMaskTex : register(t0);
SamplerState muSamp : register(s0);
struct PS_IN { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };

float4 main(PS_IN i) : SV_Target {
    float2 suv = i.uv;
    if (muCtrl.x > 0.5) {
        float4 ndc = float4(i.uv.x * 2.0 - 1.0, 1.0 - i.uv.y * 2.0, 0.0, 1.0);
        float4 p = mul(muMvp, ndc);
        suv = (p.xy / p.w) * 0.5 + 0.5;
        if (suv.x < 0.0 || suv.x > 1.0 || suv.y < 0.0 || suv.y > 1.0)
            return float4(0.0, 0.0, 0.0, 0.0);   // 层外: 0不贡献MAX并集
    }
    float4 s = srcMaskTex.Sample(muSamp, suv);
    float v = muCtrl.z > 0.5 ? s.a : s.r;
    if (muCtrl.y > 0.5) v = 1.0 - v;
    return float4(v, v, v, v);
}
