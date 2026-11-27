// (#14072-7/#2878) 边线与填充的**premul加法合成**(挖除+合成一步):
// (#2878九轮·黑缝根修) 旧链=erase_tex(挖a)→compositeTexPass(over)两级
// alpha衰减(挖除(1-M)再over(1-s.a)) → AA过渡带总alpha谷(0.975级, 黑底
// 图透黑=风主实测"边线和填充区的AA区露出黑色底色"); 新链=premul加法:
// out.a = d.a×(1-M) + s.a (挖除让位量=边线补回量, 加法非二次衰减) —
// 填充不透明时AA过渡带总alpha恒满(零谷=零黑缝), 颜色=边线渐入填充。
// M=saturate(s.a/opacity)=挖除mask: 边线主体(s.a≥op)填充全让位=纯边线色
// (#14489, 半透明边线按用户opacity透底); AA软边按覆盖度让位; 颗粒间隙
// (s.a=0, 喷枪/粉笔)填充原样保留露出填充色(#14490)。
// doErase=0(非闭合无填充): M=0=纯加法(边线独立叠加, d.a=0开放曲线时
// 输出=边线straight原样)。
// dst取快照纹理(C++侧copyTexture, 读写同纹理禁止, srv=t0), src=边线承载RT
// (srv=t1)。Replace直写(无blend状态)。
cbuffer EraseTexCB : register(b0) {
    float4 eP0;      // x=invOpacity=1/max(opacity,1e-3), y=doErase(1=闭合填充挖除)
};
Texture2D dstTex : register(t0);   // dst快照(straight RGBA8, 填充)
Texture2D srcTex : register(t1);   // src(straight, a=边线覆盖)
SamplerState etSamp : register(s0);
struct PS_IN { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };

float4 main(PS_IN i) : SV_Target {
    float4 d = dstTex.Sample(etSamp, i.uv);
    float4 s = srcTex.Sample(etSamp, i.uv);
    float M = (eP0.y > 0.5f) ? saturate(s.a * eP0.x) : 0.0;
    // premul加法: 让位残量+边线覆盖(无over的(1-s.a)二次衰减=零谷)
    float da = d.a * (1.0 - M);
    float outA = da + s.a;
    float3 outRGB = (d.rgb * da + s.rgb * s.a) / max(outA, 1e-4);
    if (outA < 1e-4) outRGB = 0.0;   // 双空像素
    return float4(outRGB, outA);
}
