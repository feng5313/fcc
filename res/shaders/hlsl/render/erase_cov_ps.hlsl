// (#2852/#2878) 矢量反相线框挖孔: dst.a *= (1-src.r), RGB保持 — src=polygon
// CoveragePass产物(R通道=解析AA覆盖率, A恒1, 见poly_coverage_ps)。与
// erase_tex_ps(src.a=边线承载RT的dab覆盖alpha)通道语义不同。(#2878)矢量RT
// 约定=straight(消费端ps.hlsl premulSample逐texel rgb*a): RGB保持只挖A,
// 挖孔区域完全透明贡献=rgb·a·(1-s)正确衰减(旧premul整体缩放被straight
// 采样二次乘=挖孔边缘(1-s)²偏暗)。与位图模式maskCombine差集同语义。
Texture2D dstTex : register(t0);   // dst快照(straight RGBA8)
Texture2D srcTex : register(t1);   // cov(R=覆盖率, 解析AA)
SamplerState ecSamp : register(s0);
struct PS_IN { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };

float4 main(PS_IN i) : SV_Target {
    float4 d = dstTex.Sample(ecSamp, i.uv);
    float s = srcTex.Sample(ecSamp, i.uv).r;
    return float4(d.rgb, d.a * (1.0 - s));
}
