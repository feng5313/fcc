// ============================================================================
// composite_exit_ps.hlsl — 全链统一出口合成 (#2564 HDR收尾)
// t0 = 主 sceneTex (#2564 起 R16G16B16A16_FLOAT):
//      LDR 模式 = 显示空间值 (0-1, sRGB编码, 语义与旧 8bit RT 完全一致)
//      HDR 模式 = 线性光 (exposure 已由各写入 pass 施加, 可 >1.0)
// t1 = ImGui 离屏 UI 层 (仅 HDR 模式消费: B8G8R8A8 预乘, 显示域;
//      LDR 模式 ImGui 直绘后备缓冲, 本 pass 恒等直出)
// b0 = x0: x=hdrOut(1=HDR 10bit PQ) y=paperWhiteNits(默认203) zw=保留
//
// LDR (hdrOut=0): 恒等直出 — 16F 显示值写 B8G8R8A8 后备缓冲(硬件
//   round-to-nearest 量化, 与旧 8bit RT 逐 pass 写入同式; 中间精度升
//   16F = 色带消除, 对旧图差异仅 dither 级, 静态图片不透明区逐字节一致)
// HDR (hdrOut=1): ACES(Narkowicz, 与 skTonemap 同源常数) → pow(1/2.2)
//   感知编码(=LDR各pass skTonemap逐项一致) → UI over → pow(2.2) 回线性
//   显示光 → Rec.709→Rec.2020(BT.2087 全正矩阵) → ×paperWhite/10000 →
//   PQ(ST 2084) → R10G10B10;
//   UI 在 ACES 后以显示域预乘 over 合成(文本恒参考白, 不随场景再分级);
//   alpha = Porter-Duff over(uiA + sc.a·(1-uiA)), 仅 2bit(A2) →
//   有序 dither 恢复边缘渐变感
// ============================================================================
#include "hlsl/common/sky_common.hlsl"

Texture2D sceneTex : register(t0);
Texture2D uiTex    : register(t1);
SamplerState samp  : register(s0);

cbuffer CBExit : register(b0) {
    float4 x0;   // x=hdrOut y=paperWhiteNits zw=保留
};

float4 main(float4 pos : SV_POSITION, float2 uv : TEXCOORD0) : SV_Target {
    float4 sc = sceneTex.Sample(samp, uv);
    if (x0.x < 0.5)
        return sc;                       // LDR: 恒等直出 (RT 写入量化)

    // ── HDR: 统一出口 tone map (skTonemap 的 ACES 收口于此) ──
    // disp = pow(ACES(lin),1/2.2) — 与各 pass LDR 路径 skTonemap 逐项一致
    // (曝光已在写入时施加, 此处 exp=1), 保证 HDR/LDR 出图感知一致
    float3 lin = max(sc.rgb, 0.0);
    float3 disp = pow(saturate(skAces(lin)), 1.0 / 2.2); // 曝光已由 sky/ocean 写入时施加

    // UI over (显示域预乘): a=0 区域场景原样; 文本白=paperWhite
    // uiTex=B8G8R8A8 预乘显示域 (ui.rgb=rgb_disp*a) — over 合成直接
    // 加预乘值: disp*(1-a)+rgb_disp*a, 禁再作 gamma 变换 (预乘值
    // pow2.2 会让半透明边缘整体偏暗, 文本 AA 渐变失效)
    float4 ui = uiTex.Sample(samp, uv);
    float uiA = saturate(ui.a);
    if (uiA > 0.003)
        disp = disp * (1.0 - uiA) + max(ui.rgb, 0.0);
    disp = saturate(disp);

    // 显示域 → 线性显示光: disp 是 sRGB 编码感知值 (skTonemap 出口的
    // pow(1/2.2) 编码), 色域矩阵只对线性值成立 (BT.2087) — 直接矩阵
    // 感知值 = 全图偏紫偏暗 (gamma 曲率被矩阵线性混合)
    float3 linDisp = pow(disp, 2.2);
    // Rec.709 → Rec.2020 (BT.2020 基准色域映射, 线性域)
    float3 c2020 = sk709to2020(linDisp);
    // PQ 编码: 1.0(参考白) = paperWhiteNits nit
    float paper = max(x0.y, 1.0) / 10000.0;
    float3 pq = float3(skPq(c2020.r * paper), skPq(c2020.g * paper),
                       skPq(c2020.b * paper));

    // 合成 alpha (Porter-Duff over): uiA + sc.a·(1-uiA) — UI 画在透明
    // 场景上时文本区域 alpha 必须抬升 (DComp premultiplied: rgb>a 即违法)
    float outA = uiA + saturate(sc.a) * (1.0 - uiA);
    // alpha 2bit 有序抖动 (4 级渐变 → 视觉连续)
    float dth = skDither(pos.xy) * 0.25;
    return float4(pq, saturate(outA + dth));
}
