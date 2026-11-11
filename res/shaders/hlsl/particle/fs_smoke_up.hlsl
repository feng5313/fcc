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
    float4 v = volT.Sample(sampF, i.uv);
    if (v.a <= 0.002) discard;
    return float4(v.rgb, v.a);   // bsOverPremult: src + dst·(1-a) = acc + bg·T
}
