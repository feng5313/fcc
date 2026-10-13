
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

    // #2191 布料变形场校正: mask/rd/BSDF 全部用校正后 UV → 海面随全图
    // 布料晃动扭动 (与天空 pass 同款; deformOn=0 布料未激活帧跳过)
    if (deformOn > 0.5)
        iuv = deformWarpUV(deformBuf, iuv, (int)deformDiv);

    float m = maskTex.Sample(sampMask, iuv).r;
    if (m < 0.015) return sceneTex.Sample(samp, i.uv);

    // ── #10112: 海洋几何地平线 = 水面线框 bbox 顶缘 (r21, CPU亚像素) ──
    float3 rd = skImageUVToRay(iuv, oceanHorizon, fovV, aspect);
    rd.y = min(rd.y, -0.0015);
    rd = normalize(rd);

    // ── 水面平面求交 (t 钳 ≤1600m — #10150 200m取景标定后网格/远场域扩大) ──
    float t = min(camH / (-rd.y), 1600.0);
    float2 xz = rd.xz * t;
    // #10150: 采样域物理直出 (删 #9734 的 4.5m 基准补偿) — 200m 取景标定
    // (camH auto) 下世界域=物理域, 波长/波高观感与网格版统一;
    // #9734 旧补偿把波场锁死在 4.5m 近景观感(波长26m>图宽), 已由
    // camHeight auto 标定取代。
    float2 xzW = xz;

    // #2180 分区: gridOn 且像素在网格方形覆盖内 → 网格 pass 绘制, 本入口早退
    // (网格=clipmap 方形 [-r,r]², 用 Chebyshev 距离精确匹配; 圆形判据会在
    // 四角双算 — 全屏平面+网格几何同帧叠加)。
    // 边界缩进 ×kW (camH/4.5 视觉域缩放): 网格 PS 远场 gFade 在 [r-50·kW, r]
    // 淡出 (alpha→0), 早退若用满半径 r, 该环带全屏早退+网格淡出 = 双空窗
    // 露出原图水面 (地平线处横带)。缩进后 [r-60·kW, r] 带由本入口完整 BSDF
    // 打底, 网格叠加渐隐平滑。
    float kW = camH / 4.5;
    if (r22.z > 0.5 && max(abs(xz.x), abs(xz.y)) <= r22.w - 60.0 * kW)
        return sceneTex.Sample(samp, i.uv);

    return OceanBSDFCore(iuv, i.uv, i.pos.xy, xzW, xz, t, rd, m,
                         sceneTex.Sample(samp, i.uv).a, 0);
}
