
// ============================================================================
// ps_ocean.hlsl — 3A 海洋/湖泊水体 (全分辨率后处理通道 · 全屏 ray-plane 入口)
//
// 水面线框 mask 内以物理化海洋渲染替代原图水面:
//   Gerstner 多向倍频波 + 程序化细节法线 + 交互波 (水波高度场: 鼠标/雨/声浪)
//   + 屏幕空间平面反射 (绕地平线镜像采样: 反射动态天空+岸物)
//   + 折射 (采原图 + 水深吸收/散射) + Schlick Fresnel
//   + GGX 太阳耀斑/月光 + 浪尖/岸边/雨滴泡沫 + 大气透视
// 几何: 海洋自带地平线 = 本列水面线框mask顶缘 (#10112三轮); 相机高 camH,
// 水面平面 y=0。
// #2180: BSDF 整链抽入 ocean_shared.inc.hlsl (与网格几何入口 ps_ocean_grid
// 共用); 本入口 = 平面 ray-march (无顶点位移, FFT 法线带视觉坡度增益保既观 —
// byte-identical), gridOn 区域内像素由网格 pass 绘制 (本入口早退防双算)。
// ============================================================================
#include "hlsl/ocean/ocean_shared.inc.hlsl"

struct PS_IN { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };

float4 main(PS_IN i) : SV_Target {
    float2 iuv = pixelToImageUV(i.pos.xy);
    if (any(iuv < 0.0) || any(iuv > 1.0)) return sceneTex.Sample(samp, i.uv);

    float m = maskTex.Sample(sampMask, iuv).r;
    if (m < 0.015) return sceneTex.Sample(samp, i.uv);

    // ── #10112: 海洋几何地平线 = 水面线框 bbox 顶缘 (r21, CPU亚像素) ──
    float3 rd = skImageUVToRay(iuv, oceanHorizon, fovV, aspect);
    rd.y = min(rd.y, -0.0015);
    rd = normalize(rd);

    // ── 水面平面求交 (t 钳 ≤600m) ──
    float t = min(camH / (-rd.y), 600.0);
    float2 xz = rd.xz * t;
    // #9734(八轮): 波场采样域按 camH 补偿 — 基准 4.5m: camH=4.5 不变(字节
    // 等效); dist(LOD/雾化)保持物理距离。
    float2 xzW = xz * (4.5 / max(camH, 0.5));

    // #2180 分区: gridOn 且像素在网格方形覆盖内 → 网格 pass 绘制, 本入口早退
    // (网格=clipmap 方形 [-r,r]², 用 Chebyshev 距离精确匹配; 圆形判据会在
    // 四角双算 — 全屏平面+网格几何同帧叠加)。
    // 边界缩进 60m: 网格 PS 远场 gFade 在 [r-50, r] 淡出 (alpha→0), 早退若
    // 用满半径 r, 该环带全屏早退+网格淡出 = 双空窗露出原图水面 (地平线处
    // 横带)。缩进后 [r-60, r] 带由本入口完整 BSDF 打底, 网格叠加渐隐平滑。
    if (r22.z > 0.5 && max(abs(xz.x), abs(xz.y)) <= r22.w - 60.0)
        return sceneTex.Sample(samp, i.uv);

    return OceanBSDFCore(iuv, i.uv, i.pos.xy, xzW, xz, t, rd, m,
                         sceneTex.Sample(samp, i.uv).a, 0);
}
