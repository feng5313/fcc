// ============================================================================
// fs_smoke_up.hlsl — #2669 烟雾3D体积云 S3b: 半分volRT→粒子RT上采样over
//
// volRT.rgb=acc(T加权辐射累积=视线最终色, 自带alpha语义) — 直接作预乘色
// over: acc + bg×T_final ✓ (物理正确合成; ×alpha变体=背景穿透项丢失)
// ============================================================================
Texture2D volT : register(t0);
SamplerState sampF : register(s0);   // linear + clamp

struct PS_IN {
    float4 pos : SV_POSITION;
    float2 uv : TEXCOORD0;
};

float4 PSMain(PS_IN i) : SV_Target {   // 粒子管线入口=PSMain
    // (#12902七⑧风主终裁定: 上下镜像)S3(march)与S3b(上采样)间存在一次y翻转:
    // S3在屏幕像素y写volRT[y_pixel行](uv.y值系与像素行系反向 — vs全屏三角
    // uv.y=1在clip y+1=屏幕顶, 而纹理第0行=像素y=0=屏幕顶), S3b按uv值采样
    // =读反行. 采样uv.y翻转补偿=发射位置/交互位置/形态上下镜像总根修
    float4 v = volT.Sample(sampF, float2(i.uv.x, 1.0 - i.uv.y));
    if (v.a <= 0.002) discard;
    return float4(v.rgb, v.a);   // bsOverPremult: src + dst·(1-a) = acc + bg·T
}
