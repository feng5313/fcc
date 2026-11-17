// (#2737) 纹素对齐纹理合成pass: src(straight-alpha)以over合成绘制到dstRT的
// (ox,oy)偏移处。像素中心精确映射: srcPx = dstPx - offset, srcUV=(srcPx+0.5)/
// srcSize; 落在[0,srcW)x[0,srcH)外discard。clip非空时clip调制src的alpha
// (clip按dstRT的uv采样, 画布空间)。over混合+通道写掩码由C++ blend状态完成。
cbuffer CompositeCB : register(b0) {
    float4 coSrcDim;    // srcW, srcH, invSrcW, invSrcH
    float4 coDstOff;    // dstW, dstH, ox, oy (dst像素坐标偏移)
    float4 coClip;      // hasClip(0/1), clipChannel(0=r 1=a), pad, pad
};
Texture2D srcTex : register(t0);
Texture2D clipTex : register(t1);
SamplerState coSamp : register(s0);
struct PS_IN { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };

float4 main(PS_IN i) : SV_Target {
    float2 srcPx = i.uv * coDstOff.xy - coDstOff.zw;
    if (srcPx.x < 0.0 || srcPx.x >= coSrcDim.x ||
        srcPx.y < 0.0 || srcPx.y >= coSrcDim.y)
        discard;
    float4 col = srcTex.Sample(coSamp, (srcPx + 0.5) * coSrcDim.zw);
    float a = col.a;
    if (coClip.x > 0.5) {
        float4 c = clipTex.Sample(coSamp, i.uv);
        a *= coClip.y > 0.5 ? c.a : c.r;
    }
    return float4(col.rgb, a);   // straight-alpha; over由blend完成
}
