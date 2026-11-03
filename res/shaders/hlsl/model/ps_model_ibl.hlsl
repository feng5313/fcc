// ============================================================================
// ps_model_ibl.hlsl — 模型IBL环境立方图bake (#2566)
//
// 把天空解析辐射(sky_common.hlsl skSkyRadiance, 与ps_sky.hlsl同源单一
// 事实源)按方向烘焙到RGBA16F cubemap(128²×6面)+手动mip链:
//   - mip0 = 6面全屏draw直渲解析天空
//   - mip1..7 = PSDownsample逐级2×2 box下采样(上一级双线性单点;
//     GenerateMips在本上下文不可靠, 手动链确定性生效)
//   - 粗端mip≈辐照度, 按roughness选mip=环境镜面项
//     消费方 pbr_core.hlsl (t45 uEnvRad)
//   - 线性域取 skSkyRadiance×1.30 (与ps_sky.hlsl可见天空合成同基数;
//     体积云dome属dx11_sky私有资源不可取样 — V1纯解析天空, 云覆盖
//     由turbidity近似)
// 输入: 主设备/worker设备各自实例(modelibl::Env); 每面一次4顶点strip全屏
// draw, 帧常量b0 = 面基向量+天气参数(weather::state同源)。
// ============================================================================
#include "hlsl/common/sky_common.hlsl"

// b0 — bake帧常量 (model_ibl.cpp BakeCb镜像, 布局逐字段一致)
cbuffer ModelIblBakeCB : register(b0) {
    float4 uFaceRight;   // xyz=本面右向量(D3D cubemap面基) w=-
    float4 uFaceUp;      // xyz=本面上向量 w=-
    float4 uFaceFwd;     // xyz=本面前向(面中心方向) w=faceIdx(downsample用)
    float4 uSun;         // xyz=太阳方向(世界+Y上+Z前) w=turbidity
    float4 uMoon;        // xyz=月光色 w=月光强度
};

struct BakeVsOut {
    float4 pos : SV_POSITION;
    float2 uv  : TEXCOORD0;
};

// 全屏quad(triangle-strip 4顶点) — 与sky/vs_full.hlsl同构
BakeVsOut VSMain(uint vid : SV_VertexID) {
    BakeVsOut o;
    float2 p[4] = { float2(-1, -1), float2(+1, -1), float2(-1, +1), float2(+1, +1) };
    float2 u[4] = { float2(0, 1), float2(1, 1), float2(0, 0), float2(1, 0) };
    o.pos = float4(p[vid], 0, 1);
    o.uv = u[vid];
    return o;
}

// 面内uv → 世界方向 (D3D cubemap采样约定: 采样向量的该面投影与此基一致)
float4 PSMain(BakeVsOut i) : SV_Target0 {
    float3 dir = normalize(uFaceFwd.xyz
                           + uFaceRight.xyz * (i.uv.x * 2.0 - 1.0)
                           + uFaceUp.xyz * (1.0 - i.uv.y * 2.0));
    float3 rad = skSkyRadiance(dir, uSun.xyz, uSun.w, uMoon.w, uMoon.xyz) * 1.30;
    return float4(max(rad, 0.0), 1.0);
}

// ---- 手动mip链: 上一级(6面TEXTURE2DARRAY单mip SRV)双线性下采样 ----
Texture2DArray uSrcMip : register(t0);
SamplerState uSmpLin : register(s0);

float4 PSDownsample(BakeVsOut i) : SV_Target0 {
    return uSrcMip.Sample(uSmpLin, float3(i.uv, uFaceFwd.w));
}
