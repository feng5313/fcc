// (#2737) 蒙版并集pass: dst = max(dst, invert ? 1-src : src)。
// blend由C++设置(ONE/ONE + BLEND_OP_MAX, rgb+alpha同) → 幂等, 可重复调用累积并集。
// dst为单通道蒙版RT(R8_UNORM, 写R)或RGBA(选区约定, 仅写A掩码)。
// srcMask通道由C++按纹理格式选择(单通道=r, RGBA=a)经muCtrl传入。
cbuffer MaskUnionCB : register(b0) {
    float4 muCtrl;      // invert(0/1), srcChannel(0=r 1=a), pad, pad
};
Texture2D srcMaskTex : register(t0);
SamplerState muSamp : register(s0);
struct PS_IN { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };

float4 main(PS_IN i) : SV_Target {
    float4 s = srcMaskTex.Sample(muSamp, i.uv);
    float v = muCtrl.y > 0.5 ? s.a : s.r;
    if (muCtrl.x > 0.5) v = 1.0 - v;
    return float4(v, v, v, v);
}
