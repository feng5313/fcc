// 世界空间交互波高度场整数 texel 平移 (平流偏移 rebase, CLAMP 出界写 0)
cbuffer CB : register(b0) {
    float2 shiftUV;   // 采样偏移: dst(uv) = src(uv - shiftUV)
    float2 _pad;
};
Texture2D tex : register(t0);
SamplerState samp : register(s0);
struct PS_IN { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };
float4 main(PS_IN i) : SV_Target {
    float2 src = i.uv - shiftUV;
    if (any(src < 0.0) || any(src > 1.0)) return 0.0;
    return tex.SampleLevel(samp, src, 0);
}
