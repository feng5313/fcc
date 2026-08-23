
// #7819: 轨迹落点支持线段 — 点到线段 SDF 距离的负高斯 (连续线状波源)。
// segEnd == dropUV 时退化为单点: click/雨滴/声场/微风等所有点注入路径行为不变。
cbuffer CB : register(b0) {
    float2 dropUV;   // 线段起点 (高度场 UV); 单点模式即圆心
    float radiusX;
    float radiusY;
    float strength;
    float2 segEnd;   // #7819 线段终点 (高度场 UV); == dropUV 时为单点
    float _pad;
};
Texture2D tex : register(t0);
SamplerState samp : register(s0);
struct PS_IN { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };
float4 main(PS_IN i) : SV_Target {
    float4 info = tex.Sample(samp, i.uv);
    float2 r = max(float2(radiusX, radiusY), float2(1e-5, 1e-5));
    // 点到线段最短距离 (SDF): h=clamp(t,0,1); 线段退化为点时 h=0 → d=|i.uv-dropUV|
    // (跨轴缩放在 nd 计算中按 r 分量除, 保持各向异性椭圆半径能力)
    float2 pa = i.uv - dropUV;
    float2 ba = segEnd - dropUV;
    float h = clamp(dot(pa, ba) / max(dot(ba, ba), 1e-12), 0.0, 1.0);
    // 负高斯凹陷: 模拟水滴冲击产生的瞬时凹陷 (而非驻波圆顶)
    // 消除驻波振荡: cos_dome振荡36次→多环; gauss(sigma=1.0)振荡=1→单环
    // 消除模糊: sigma=0.5在nd=3处仍有1.1%残留→全图微折射→模糊; sigma=1.0在nd=3处仅0.01%→自然衰减→不模糊
    // sigma必须=1.0: sigma≥2在R_texel=2时avg/h<0.56→过冲→驻波振荡回归; sigma<1远处残留→模糊
    // 数值仿真: avg/h>0.72时不产生过冲振荡 (sigma=1.0→avg/h=0.744)
    float nd = length((pa - ba * h) / r);       // 归一化距离 (0=线上/圆心, 1=名义半径)
    float drop = -exp(-1.0 * nd * nd);          // 负高斯(sigma=1.0): 中心=-1, nd=3处≈0
    info.r += drop * strength;
    return info;
}
