// (#2737) 擦除裁剪pass: PS只输出clip强度到alpha, blend由C++按dst格式设置:
//   straightAlpha=true(默认, straight层纹理): dst.a *= (1-clip), RGB保持
//     (Src/Dest=ZERO/ONE, A=ZERO/INV_SRC_ALPHA; #2734黑边修复: straight存储
//      RGB同乘(1-clip)=预乘思维, 合成时擦除边缘变黑)
//   straightAlpha=false(预乘合成RT): dst.rgb/a同乘(1-clip)
//     (ZERO/INV_SRC_ALPHA全通道; 预乘下同乘=straight rgb语义不变)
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
