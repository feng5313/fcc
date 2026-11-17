// (#2737) 擦除裁剪pass: dst.rgb *= (1-clip) 且 dst.a *= (1-clip)。
// PS只输出clip强度到alpha, blend由C++设置(Src=ZERO/Dest=INV_SRC_ALPHA, rgb+alpha同)。
// mvp非空: dst像素NDC(y向上)经矩阵映射clip采样uv(已变换图层对齐画布蒙版);
// mvp空: clip直接按dst的uv采样(画布空间一致)。
cbuffer EraseClipCB : register(b0) {
    float4 ecCtrl;      // hasMvp(0/1), clipChannel(0=r 1=a), pad, pad
    float4x4 ecMvp;     // 列主序(与render::Mat4内存布局一致)
};
Texture2D clipTex : register(t0);
SamplerState clipSamp : register(s0);
struct PS_IN { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };

float4 main(PS_IN i) : SV_Target {
    float2 cuv = i.uv;
    if (ecCtrl.x > 0.5) {
        float4 ndc = float4(i.uv.x * 2.0 - 1.0, 1.0 - i.uv.y * 2.0, 0.0, 1.0);
        float4 p = mul(ecMvp, ndc);
        cuv = (p.xy / p.w) * 0.5 + 0.5;
    }
    float4 c = clipTex.Sample(clipSamp, cuv);
    float clip = ecCtrl.y > 0.5 ? c.a : c.r;
    return float4(0.0, 0.0, 0.0, clip);   // rgb被blend(ZERO)丢弃
}
