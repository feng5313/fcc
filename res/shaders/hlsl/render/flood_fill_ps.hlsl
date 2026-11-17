// (#2741①) 洪水填充应用pass — vis/match像素与fill色按blendOver完整公式
// 直写层RT(无硬件blend: straight over带除法, dst旧值取自srcCopy采样,
// 同源与CPU版editor.h blendOver逐位一致, 含channelMask特殊语义)。
// contig模式: visBuf(GPU传播结果)索引判定; 非contig: 直接match源色。
cbuffer FloodApplyCB : register(b0) {
    float4 aFill;    // fill RGBA (0-1)
    float4 aCtrl;    // x=contig(1)/match(0), y=hasClip, z=channelMask, w=clipChannel(0=r 1=a)
    float4 aDim;     // x=w, y=h, z=tol2, w=pad
    float4 aSeed;    // 种子RGBA(0-255), 非contig匹配基准
};
Texture2D<float4> srcTex : register(t0);   // 层旧值副本(straight, dst读源)
StructuredBuffer<uint> visBuf : register(t1);  // w*h传播结果
Texture2D clipTex : register(t2);          // clip强度(可选, A或R通道)
SamplerState faSamp : register(s0);
struct PS_IN { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };

float4 main(PS_IN i) : SV_Target {
    int2 px = (int2)i.pos.xy;
    int w = (int)aDim.x, h = (int)aDim.y;
    if (px.x < 0 || px.x >= w || px.y < 0 || px.y >= h) discard;
    bool on;
    if (aCtrl.x > 0.5f) {
        on = visBuf[px.y * w + px.x] > 0u;
    } else {
        float4 p = srcTex.Load(int3(px, 0)) * 255.0;
        float3 d = p.rgb - aSeed.rgb;
        float da = p.a - aSeed.a;
        on = (d.x*d.x + d.y*d.y + d.z*d.z + da*da) <= aDim.z;
    }
    if (!on) discard;
    float clip = 1.0;
    if (aCtrl.y > 0.5f) {
        float4 c = clipTex.Sample(faSamp, i.uv);
        clip = aCtrl.w > 0.5f ? c.a : c.r;
    }
    if (clip < 0.01f) discard;   // 与CPU版st<0.01f跳过一致
    float a = aFill.a * clip;
    if (a <= 0.0) discard;
    int cm = (int)aCtrl.z;
    bool forceOpaque = (cm & 8) == 0;   // A不勾: 强制不透明
    if (forceOpaque) a = 1.0;
    else if (cm == 8) a *= dot(aFill.rgb, float3(0.299, 0.587, 0.114));
    float4 dst = srcTex.Load(int3(px, 0));
    float dstA = dst.a;
    float outA = a + dstA * (1.0 - a);
    float3 rgb = 0.0;
    if (outA >= 1e-6)
        rgb = (aFill.rgb * a + dst.rgb * dstA * (1.0 - a)) / outA;
    // restoreChannels: 未勾RGB通道保持dst原值(A不勾→outA已=1)
    float3 o = rgb;
    if (!(cm & 1)) o.r = dst.r;
    if (!(cm & 2)) o.g = dst.g;
    if (!(cm & 4)) o.b = dst.b;
    return float4(o, outA);
}
