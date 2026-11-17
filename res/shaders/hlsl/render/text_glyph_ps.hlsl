// (#2741②) 文字字形GPU pass — 字形图集采样×颜色tint×clip调制, 按
// blendOver完整公式直写层RT(无硬件blend; dst旧值取自srcTex采样, 公式与
// CPU版editor.h blendOver逐位一致, 含channelMask特殊语义)。
// 几何: brush族VS(pos=层像素坐标, corner=图集uv), 每字形4顶点triangle
// strip, 1:1纹素对齐(图集point采样无重采样)。字形光栅化生成图集=首次
// 使用时的一次性资产准备(编辑期合成严格GPU, 边界见editor_paint.cpp注释)。
cbuffer TextCB : register(b0) {
    float4 tColor;   // 文字颜色RGBA(0-1)
    float4 tCtrl;    // x=aMode(0=正常 1=仅A亮度 2=forceOpaque), y=hasClip, z=clipChannel(0=r 1=a), w=pad
    float4 tDim;     // x=层w, y=层h, z=channelMask, w=pad
};
Texture2D atlasTex : register(t0);   // 字形图集(A=字形alpha, point采样)
Texture2D clipTex  : register(t1);   // clip强度(可选)
Texture2D srcTex   : register(t2);   // 层旧值副本(straight, dst读源)
SamplerState tPointSamp : register(s0);   // 图集: 1:1精确texel
SamplerState tLinSamp   : register(s1);   // clip: 与选区管线一致的线性
struct PS_IN {
    float4 pos : SV_POSITION;
    float2 atlasUV : TEXCOORD0;
};

float4 main(PS_IN i) : SV_Target {
    float g = atlasTex.SampleLevel(tPointSamp, i.atlasUV, 0).a;
    if (g < 2.0 / 255.0) discard;   // 与CPU版mask<2跳过一致
    float a = g * tColor.a;
    float clip = 1.0;
    if (tCtrl.y > 0.5f) {
        float2 cuv = i.pos.xy / tDim.xy;
        float4 c = clipTex.SampleLevel(tLinSamp, cuv, 0);
        clip = tCtrl.z > 0.5f ? c.a : c.r;
        a *= clip;
    }
    if (a < 0.004f) discard;        // 与CPU版a<0.004f跳过一致
    if (tCtrl.x > 1.5f) a = 1.0;                     // A不勾: 强制不透明
    else if (tCtrl.x > 0.5f)
        a *= dot(tColor.rgb, float3(0.299, 0.587, 0.114));   // 仅A: 亮度转A
    float4 dst = srcTex.Load(int3((int2)i.pos.xy, 0));
    float dstA = dst.a;
    float outA = a + dstA * (1.0 - a);
    float3 rgb = 0.0;
    if (outA >= 1e-6)
        rgb = (tColor.rgb * a + dst.rgb * dstA * (1.0 - a)) / outA;
    // restoreChannels: 未勾RGB通道保持dst原值(A不勾→outA已=1)
    int cm = (int)tDim.z;
    float3 o = rgb;
    if (!(cm & 1)) o.r = dst.r;
    if (!(cm & 2)) o.g = dst.g;
    if (!(cm & 4)) o.b = dst.b;
    return float4(o, outA);
}
