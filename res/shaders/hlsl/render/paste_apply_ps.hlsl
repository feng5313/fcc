// (#2743) 粘贴apply pass: 画布空间premul srcRT按mvp重采样(premul域bilinear
// 安全无黑边)→float域精确unpremul→blendOver公式(straight over含除法, 与
// 老CPU粘贴的editor.h blendOver(strength=1)同语义)→Replace直写层RT(straight
// 约定)。读写同一层RT禁止, dst取层快照纹理(C++侧copyTexture, srv=t1)。
// 通道掩码复刻blendOver: 仅A(=8)=RGB保持dst+亮度调制a; A不勾=强制不透明;
// RGB未勾通道=dst原值。
// mvp: 层像素uv(行0=顶)→画布采样uv(列主序, 映射同erase_clip_ps/buildLocalEraseMVP)。
cbuffer PasteApplyCB : register(b0) {
    float4 paCtrl;      // channelMask(R1|G2|B4|A8), alphaPrepared, pad, pad
    float4x4 paMvp;     // 层像素uv→画布uv
};
Texture2D srcTex : register(t0);   // 画布空间premul RT(F16)
Texture2D dstTex : register(t1);   // 层RT快照(straight RGBA8)
SamplerState paSamp : register(s0);
struct PS_IN { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };

float4 main(PS_IN i) : SV_Target {
    float4 ndc = float4(i.uv.x * 2.0 - 1.0, 1.0 - i.uv.y * 2.0, 0.0, 1.0);
    float4 p = mul(paMvp, ndc);
    float2 cuv = (p.xy / p.w) * 0.5 + 0.5;
    if (cuv.x < 0.0 || cuv.x >= 1.0 || cuv.y < 0.0 || cuv.y >= 1.0) discard;
    float4 sp = srcTex.Sample(paSamp, cuv);   // premul(rgb已含a)
    if (sp.a <= 0.0) discard;                 // src透明: 保持dst(RT不动)
    float3 rgbS = sp.rgb / sp.a;              // float域精确unpremul→straight
    float4 d = dstTex.Sample(paSamp, i.uv);   // dst快照(straight)
    uint cm = uint(paCtrl.x + 0.5);
    float a = sp.a;
    float dstA = d.a;
    // 画笔已在光栅化时处理通道模式，保留下采样产生的边界覆盖率。
    bool forceOpaque = paCtrl.y < 0.5 && (cm & 0x8u) == 0u;
    if (forceOpaque) a = 1.0;
    else if (paCtrl.y < 0.5 && cm == 0x8u)
        a *= 0.299 * rgbS.r + 0.587 * rgbS.g + 0.114 * rgbS.b;
    if (a <= 0.0) discard;                    // 亮度0: dst不动(同blendOver)
    float invA = 1.0 - a;
    float outA = a + dstA * invA;
    float invOutA = 1.0 / outA;               // outA>=a>0恒正
    float3 rgbOut = (rgbS * a + d.rgb * dstA * invA) * invOutA;
    // 通道恢复: RGB未勾通道取dst原值(同restoreChannels)
    if (cm != 0x8u) {                          // 仅勾A时rgb整体保持dst
        if ((cm & 1u) == 0u) rgbOut.r = d.r;
        if ((cm & 2u) == 0u) rgbOut.g = d.g;
        if ((cm & 4u) == 0u) rgbOut.b = d.b;
    } else {
        rgbOut = d.rgb;
    }
    float aOut = forceOpaque ? 1.0 : outA;
    return float4(rgbOut, aOut);
}
