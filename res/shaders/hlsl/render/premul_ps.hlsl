// (#2735任务4) 快照预乘化pass: 直乘纹理→预乘纹理(会话起始一次性)。
// 预乘域bilinear重采样颜色纯净: 半透明边缘的AA只衰减alpha, 透明邻域的
// (0,0,0)颜色不会被滤入边缘成杂边(直乘域过滤的经典缺陷)。
// 复用brush_vs做NDC变换: cbuffer前3个float4与BrushCB布局对齐(VS只读dim.zw)。
cbuffer PremulCB : register(b0) {
    float4 pmPad0;
    float4 pmPad1;
    float4 pmDim;   // texW, texH, invTexW, invTexH
};
Texture2D srcTex : register(t0);
SamplerState pmSamp : register(s0);
struct PS_IN { float4 pos : SV_POSITION; float2 corner : TEXCOORD0; float dabSeed : TEXCOORD1; };

float4 main(PS_IN i) : SV_Target {
    float2 uv = i.pos.xy * float2(pmDim.z, pmDim.w);
    float4 c = srcTex.SampleLevel(pmSamp, uv, 0);
    return float4(c.rgb * c.a, c.a);   // 预乘输出, 无blend直写
}
