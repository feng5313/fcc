
// ============================================================================
// ps_ocean_up.hlsl — 中档 1/4 分辨率海洋上采样 (#2281 I4, 风主#10737)
//
// 中档海洋 pass 渲染到 1/2×1/2 低分辨率 RT (ps_ocean + 网格几何), 本 PS
// 将低 RT 输出双线性上采样回主 RT: 水面 mask 内替换 (m≥0.015, 与 ps_ocean
// 的 mask 判定同阈), mask 外 discard 保留主 RT 原图 (= ps_ocean mask 外
// 直通 scene 的等效语义)。CB/t0~t11 寄存器布局与 ocean_shared 完全同源
// (CB=主 RT 像素单位, i.pos.xy=主 RT 像素坐标)。
// ============================================================================
#include "hlsl/ocean/ocean_shared.inc.hlsl"

Texture2D lowTex : register(t12);   // 低分辨率海洋输出 (低 RT 全幅)

struct PS_IN { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };

float4 main(PS_IN i) : SV_Target {
    float2 iuv = pixelToImageUV(i.pos.xy);
    if (any(iuv < 0.0) || any(iuv > 1.0)) discard;

    // #2191 布料变形场校正 — 与 ps_ocean 同款 (mask 随布料扭动)
    if (deformOn > 0.5)
        iuv = deformWarpUV(deformBuf, iuv, (int)deformDiv);

    float m = maskTex.Sample(sampMask, iuv).r;
    if (m < 0.015) discard;   // mask 外: 保留主 RT 原图

    return lowTex.Sample(samp, i.uv);
}
