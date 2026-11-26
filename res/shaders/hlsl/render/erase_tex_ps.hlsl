// (#14072-7/#2878) 边线区域挖除填充alpha: dst.a *= (1-M), RGB保持(straight
// 存储乘(1-s)会黑边, #2734)。
// (#2878) M=saturate(s.a*invOpacity)覆盖mask(invOpacity=1/边线画笔透明度,
// CB传入): 边线主体(a≥opacity)填充全挖 — 边线不论是否半透明都完全遮盖渐变
// 填充, 后续compositeTexPass(straight over含除法)输出(O,E), 消除内外alpha
// 混合分层(#14489风主令; 旧(1-s.a)软挖填充残留(1-E)²与边线混合=分层根因)。
// dab抗锯齿软边(a<opacity, 圆形/斜条smoothFade渐变)按a/opacity比例保留填充
// → AA区与填充色融合(#14497风主令)。
// 未覆盖处(a=0, 喷枪/粉笔颗粒间隙及丢弃像素)M=0填充原样保留露出填充色
// (#14490风主令)。
// dst取快照纹理(C++侧copyTexture, 读写同纹理禁止, srv=t0), src=边线承载RT
// (srv=t1)。Replace直写(无blend状态)。
cbuffer EraseTexCB : register(b0) {
    float4 eP0;      // x=invOpacity=1/max(opacity,1e-3)
};
Texture2D dstTex : register(t0);   // dst快照(straight RGBA8)
Texture2D srcTex : register(t1);   // src(straight, a=边线覆盖)
SamplerState etSamp : register(s0);
struct PS_IN { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };

float4 main(PS_IN i) : SV_Target {
    float4 d = dstTex.Sample(etSamp, i.uv);
    float4 s = srcTex.Sample(etSamp, i.uv);
    float M = saturate(s.a * eP0.x);   // 覆盖mask = a/opacity
    return float4(d.rgb, d.a * (1.0 - M));
}
