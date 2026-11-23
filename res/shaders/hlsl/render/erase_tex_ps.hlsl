// (#14072-7) 边线区域挖除填充alpha: dst.a *= (1-src.a), RGB保持(straight
// 存储乘(1-s)会黑边, #2734) — 半透明边线与渐变填充重叠部分只渲染边线
// (填充在边线覆盖区不贡献, straight合成时RGB贡献随A自然衰减)。
// dst取快照纹理(C++侧copyTexture, 读写同纹理禁止, srv=t0), src=边线承载RT
// (srv=t1)。Replace直写(无blend状态)。
Texture2D dstTex : register(t0);   // dst快照(straight RGBA8)
Texture2D srcTex : register(t1);   // src(straight, a=边线覆盖)
SamplerState etSamp : register(s0);
struct PS_IN { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };

float4 main(PS_IN i) : SV_Target {
    float4 d = dstTex.Sample(etSamp, i.uv);
    float4 s = srcTex.Sample(etSamp, i.uv);
    return float4(d.rgb, d.a * (1.0 - s.a));
}
