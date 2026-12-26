
// ============================================================================
// vs_full_lit.hlsl — 全屏 quad VS + 每像素常量 texel 前移 (#3959)
//
// 基座与 vs_full.hlsl 同构 (UV(0,0)=左上, triangle-strip 4 顶点)。
// 像素级"每帧常量"的纹理读取 (固定 UV, 全 draw 同值) 从 PS 每像素重复
// 采样前移到 VS: 全屏 quad 仅 4 顶点 → 采样次数 7.47M(4K)/次 → 4/次,
// noperspective 插值恒等于原常量值 (4 顶点同值, 零透视校正), 数学精确
// 等价 (逐位)。按 LIT_* 宏按 pass 编译专属变体, 不改共享 vs_full.hlsl
// (sky/ocean/ripples 组共用, 内容寻址缓存命中)。
//   LIT_CLOUD_LIGHT=1 → t19 cloudLightTex 2×2 四 texel → cLit0..cLit3 (ps_sky)
//   LIT_CLOUD_OCC=1   → t14 cloudTex ×2 + t15 cloudPrevTex ×2 (.a) → cLit0/1 (ps_light)
//   LIT_SKY_RAD=1     → t17 skyRadLutTex (0.5,1.0) 1 tap → cLit0 (ocean)
// ============================================================================
struct VS_OUT {
    float4 pos : SV_POSITION;
    float2 uv : TEXCOORD0;
#if defined(LIT_CLOUD_LIGHT)
    noperspective float4 cLit0 : TEXCOORD1;
    noperspective float4 cLit1 : TEXCOORD2;
    noperspective float4 cLit2 : TEXCOORD3;
    noperspective float4 cLit3 : TEXCOORD4;
#elif defined(LIT_CLOUD_OCC)
    noperspective float4 cLit0 : TEXCOORD1;   // xy=(occlSun, occlUp) show 域
    noperspective float4 cLit1 : TEXCOORD2;   // xy=(occlSun, occlUp) prev 域
#elif defined(LIT_SKY_RAD)
    noperspective float4 cLit0 : TEXCOORD1;
#endif
};

#if defined(LIT_CLOUD_LIGHT)
Texture2D cloudLightTex : register(t19);
SamplerState samp : register(s0);
#elif defined(LIT_CLOUD_OCC)
Texture2D<float4> cloudTex : register(t14);
Texture2D<float4> cloudPrevTex : register(t15);
SamplerState samp : register(s0);
#elif defined(LIT_SKY_RAD)
Texture2D skyRadLutTex : register(t17);
SamplerState samp : register(s0);
#endif

// 固定 UV (与 ps_light.hlsl cloudShadowMul / ps_sky.hlsl lp0..lp3 同值):
// 云遮挡查询方向由 CPU 预算填入 CB(r18/r21 槽), VS 侧读同一 CB。
cbuffer CB : register(b0) {
    float4 r0;   float4 r1;   float4 r2;   float4 r3;
    float4 r4;   float4 r5;   float4 r6;   float4 r7;
    float4 r8;   float4 r9;   float4 r10;  float4 r11;
    float4 r12;  float4 r13;  float4 r14;  float4 r15;
    float4 r16;  float4 r17;  float4 r18;  float4 r19;
    float4 r20;  float4 r21;  float4 r22;  float4 r23;
};

VS_OUT main(uint vid : SV_VertexID) {
    VS_OUT o;
    float2 p[4] = { float2(-1,-1), float2(+1,-1), float2(-1,+1), float2(+1,+1) };
    float2 u[4] = { float2(0,1), float2(1,1), float2(0,0), float2(1,0) };
    o.pos = float4(p[vid], 0, 1);
    o.uv = u[vid];
#if defined(LIT_CLOUD_LIGHT)
    // 云重光照常量 2×2 (ps_clouds lightPack pass 产出, 每 draw 同值)
    // ⚠️ 写行=y/列=x (ps_sky 同注释): pos(1,0)→uv(0.75,0.25) 等
    o.cLit0 = cloudLightTex.SampleLevel(samp, float2(0.25, 0.25), 0);
    o.cLit1 = cloudLightTex.SampleLevel(samp, float2(0.75, 0.25), 0);
    o.cLit2 = cloudLightTex.SampleLevel(samp, float2(0.25, 0.75), 0);
    o.cLit3 = cloudLightTex.SampleLevel(samp, float2(0.75, 0.75), 0);
#elif defined(LIT_CLOUD_OCC)
    // 太阳/天顶方向 dome 遮挡 (.a), show+prev 双域 crossfade 对 (CPU 预算 UV)
    o.cLit0 = float4(cloudTex.SampleLevel(samp, r18.xy, 0).a,
                     cloudTex.SampleLevel(samp, r18.zw, 0).a, 0.0, 0.0);
    o.cLit1 = float4(cloudPrevTex.SampleLevel(samp, r21.xy, 0).a,
                     cloudPrevTex.SampleLevel(samp, r21.zw, 0).a, 0.0, 0.0);
#elif defined(LIT_SKY_RAD)
    // 天空环境常量 (LUT 末行 v=1 CLAMP, 与 ocean_shared 同 UV 同采样器)
    o.cLit0 = skyRadLutTex.SampleLevel(samp, float2(0.5, 1.0), 0);
#endif
    return o;
}
