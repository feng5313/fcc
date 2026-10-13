
// ============================================================================
// ps_ocean_grid.hlsl — 3D 海洋网格像素入口 (#2180 风主钦定方案B)
//
// VS 已做真·顶点位移 (参考 water.gdshader vertex() 直译); PS = 共享 BSDF 核心
// (ocean_shared.inc.hlsl) gridMode=1: FFT 法线增益物理直出 (slopeGain=1,
// 假增益 kFftSlopeGain/hGain/cGain 全禁用 — 波高观感由真实几何承担)。
// 输出: RGB=纯海洋, alpha=边缘融合权重 blend → CPU alpha blend state
// (RGB SRC_ALPHA/INV_SRC_ALPHA, A ZERO/ONE 保持底图 alpha) 与全屏入口
// lerp(scene, ocean, blend) 数值等价; mask<0.015 discard (深度不写=不遮挡)。
// ============================================================================
#include "hlsl/ocean/ocean_shared.inc.hlsl"

struct PS_IN {
    float4 pos : SV_POSITION;
    noperspective float2 iuv : TEXCOORD0;    // 图片UV (投影链终点)
    noperspective float2 scrUV : TEXCOORD1;  // 屏幕UV (scene/hist采样)
    noperspective float3 wp : TEXCOORD2;     // 位移后世界点
};

float4 main(PS_IN i) : SV_Target {
    if (any(i.iuv < 0.0) || any(i.iuv > 1.0)) discard;

    float m = maskTex.Sample(sampMask, i.iuv).r;
    if (m < 0.015) discard;   // 线框外: 底图直接透出 (深度不写)

    // #2180 线框 pass (CPU 端以 r18.w=1 重复提交): 青色网格线 + 远距淡出
    // (wireframe 光栅化只画三角边; 深度测试读实体pass写入, 波谷线被波峰遮挡)
    if (r18.w > 0.5) {
        float t = length(i.wp - float3(0.0, camH, 0.0));
        float fade = 1.0 - smoothstep(60.0, 250.0, t);
        if (fade <= 0.004) discard;
        return float4(0.10, 1.00, 0.90, 0.42 * fade);
    }

    // 物理坐标 (网格世界点, 基准=虚拟眼正下方 camXZ); 采样域=物理直出
    float2 xz = i.wp.xz - camXZ;
    float3 rd = normalize(i.wp - float3(0.0, camH, 0.0));   // 视线 (自虚拟眼)
    float t = length(i.wp - float3(0.0, camH, 0.0));

    // 网格入口物理直出: Core gridMode=1 → slopeGain=1 / hGain=cGain=禁用
    return OceanBSDFCore(i.iuv, i.scrUV, i.pos.xy, xz, xz, t, rd, m, 1.0, 1);
}
