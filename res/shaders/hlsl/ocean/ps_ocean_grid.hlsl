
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
    noperspective float2 xz0 : TEXCOORD3;    // #2201 未位移平面域坐标
};

float4 main(PS_IN i) : SV_Target {
    if (any(i.iuv < 0.0) || any(i.iuv > 1.0)) discard;

    // #2191 布料变形场校正: VS 投影链给出的 iuv 是刚性反查 → 校正为
    // 布料上真实 UV (mask/岸场/BSDF 采样跟随晃动; 顶点波浪几何不动)
    float2 iuv = i.iuv;
    if (deformOn > 0.5)
        iuv = deformWarpUV(deformBuf, iuv, (int)deformDiv);

    float m = maskTex.Sample(sampMask, iuv).r;
    if (m < 0.015) discard;   // 线框外: 底图直接透出 (深度不写)

    // #10178 GPU取证 (r21.y=ohPad保留位): 波浪高度 P.y 上色 — 红=波峰 蓝=波谷
    // ⚠️ 勿用 r22.w(gridRadius)/r20.w(morphPhase) — 运行期>0.5 劫持正常渲染
    if (r21.y > 0.5) {
        float h = clamp(i.wp.y, -2.0, 2.0);
        return float4(max(h, 0.0) * 0.5, 0.15, max(-h, 0.0) * 0.5, 1.0);
    }

    // #2180 线框 pass (CPU 端以 r18.w=1 重复提交): 青色网格线 + 近场淡出
    // (wireframe 光栅化只画三角边; 深度测试读实体pass写入, 波谷线被波峰遮挡)
    // fade (30~90m)×kW (#10178/#10150): 中远场掠射角下 x 格线被透视压缩成
    // 断续横线堆 (物理正确但视觉杂乱) — 线框只保留近场大三角区; kW=camH/4.5
    // 视觉域随 200m 取景标定等比放大 (camH=45 → 300~900m)
    if (r18.w > 0.5) {
        float t = length(i.wp - float3(0.0, camH, 0.0));
        float kW = camH / 4.5;
        float fade = 1.0 - smoothstep(30.0 * kW, 90.0 * kW, t);
        if (fade <= 0.004) discard;
        return float4(0.10, 1.00, 0.90, 0.42 * fade);
    }

    // 物理坐标 (网格世界点, 基准=虚拟眼正下方 camXZ)
    // #2201 波场采样域: FFT 法线/泡沫/Jacobian 场定义在未位移 Euler 平面
    // 网格上 — 旧版用位移后 wp.xz 采样 = 错位 D (chop 后 1~3m) >> 白帽
    // 窄带宽 → 泡沫脱离浪尖漂成独立贴片, 法线/SSS 同错位。波场改用 VS
    // 原生平面域 xz0 (顶点处精确=VS 位移采样坐标, 仿射插值精确, H=0 时
    // 与 wp.xz 恒等); t/rd/云影/岸坡仍用位移后真实点。
    float2 xz = i.wp.xz - camXZ;
    float2 xzF = i.xz0;
    float3 rd = normalize(i.wp - float3(0.0, camH, 0.0));   // 视线 (自虚拟眼)
    float t = length(i.wp - float3(0.0, camH, 0.0));

    // 网格入口物理直出: Core gridMode=1 → slopeGain=1 / hGain=cGain=禁用
    return OceanBSDFCore(iuv, i.scrUV, i.pos.xy, xzF, xz, t, rd, m, 1.0, 1);
}
