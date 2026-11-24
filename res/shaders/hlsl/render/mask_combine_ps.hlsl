// (#2849) 蒙版组合pass — 矢量线框覆盖位图纯GPU化(风主令: 禁止CPU逐像素重复实现)。
// 与mask_union_ps同族(src采样通道由C++按格式选择: 单通道=r, RGBA=a), 但:
//   mode 1=并集: 输出v, C++配硬件BLEND_OP_MAX(dst=max(dst,v)) — 与maskUnionPass
//                同混合, 但经本pass可返回shader就绪状态(调用方下帧重试, 不静默丢曲线);
//   mode 2=挖孔: 输出(1-v), C++配 SrcBlend=DEST_COLOR/DestBlend=ZERO 混合 →
//                dst = (1-v)*dst (反相曲线从已累积蒙版中挖孔, 语义同旧CPU
//                out[i]=out[i]*(255-sub)/255)。
// dst=单通道蒙版RT(R8_UNORM, 写R)或RGBA(选区约定, 仅写A掩码)。
cbuffer MaskCombineCB : register(b0) {
    float4 mcCtrl;      // mode(1=并集 2=挖孔), invert(0/1), srcChannel(0=r 1=a), pad
};
Texture2D srcMaskTex : register(t0);
SamplerState mcSamp : register(s0);
struct PS_IN { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };

float4 main(PS_IN i) : SV_Target {
    float4 s = srcMaskTex.Sample(mcSamp, i.uv);
    float v = mcCtrl.z > 0.5 ? s.a : s.r;
    if (mcCtrl.y > 0.5) v = 1.0 - v;
    if ((int)mcCtrl.x == 2) return float4(1.0 - v, 0.0, 0.0, 1.0);   // 挖孔: blend=×dst
    return float4(v, v, v, v);                                        // 并集: blend=MAX
}
