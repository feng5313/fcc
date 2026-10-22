// 截屏录屏 GPU 合成像素着色器 (#10886 GPU直通):
// 主帧(图片/全屏FB)+FS全屏粒子层 → NV12 (Y=R8 或 UV=R8G8, BT.709 limited)
// 两次draw(pass 0=Y全幅, 1=UV半幅viewport); 信箱黑边由清屏+viewport实现。
// blend语义与CPU版blendFsOver一致: fs a>=255直拷本色; 32<=a<255
// un-premultiply本色; a<32跳过(保留主帧)。
Texture2D uMain : register(t0);   // 主帧 B8G8R8A8 (逻辑R=蓝)
Texture2D uFs   : register(t1);   // FS层 R8G8B8A8 预乘
SamplerState uSamp : register(s0);
cbuffer CB : register(b0) {
    float4 srcRect;  // 主帧采样矩形 (u0,v0,u1,v1)
    float4 opts;     // x=hasFs, y=pass(0=Y,1=UV)
};
struct PS_IN { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };
float4 main(PS_IN i) : SV_Target {
    float2 suv = lerp(srcRect.xy, srcRect.zw, i.uv);
    // (#2311修复) SRV按格式语义给shader (r,g,b,a) — B8G8R8A8纹理的.r=红色
    // 分量(非内存字节序; 旧.bgr swizzle交换R/B, 白色对称图曾掩盖)
    float3 rgb = uMain.Sample(uSamp, suv).rgb;
    if (opts.x > 0.5) {
        float4 fs = uFs.Sample(uSamp, suv);      // 预乘RGBA(fs.rgb=R,G,B)
        float a = fs.a;
        if (a >= 0.999f) {
            rgb = fs.rgb;
        } else if (a >= 0.1255f) {               // a>=32/255
            rgb = fs.rgb / a;                    // un-premultiply 本色
        }
        // a<0.1255: 极淡跳过 — 保留主帧
    }
    // BT.709 limited 16-235/16-240 (与CPU版bgraToNv12同式)
    float y = saturate(dot(rgb, float3(0.2126, 0.7152, 0.0722)) * 219.0 / 255.0
                       + 16.0 / 255.0);
    float u = saturate(dot(rgb, float3(-0.11457, -0.38543, 0.5)) * 224.0 / 255.0
                       + 0.5);
    float v = saturate(dot(rgb, float3(0.5, -0.45415, -0.04585)) * 224.0 / 255.0
                       + 0.5);
    if (opts.y < 0.5) return y;
    return float2(u, v).xyxy;   // UV pass: R8G8 target
}
