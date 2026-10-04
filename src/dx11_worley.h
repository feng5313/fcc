#pragma once
// ============================================================================
// dx11_worley.h — 可平铺程序化噪声图集 (全 CPU 生成, 零外部资源)
//
// [海洋泡沫用] worley 图集 256x256 RGBA8 (#9656二轮):
//   R = worley 低频 (4x4 cell)   — 大形态
//   G = worley 中频 (8x8 cell)   — 团块
//   B = worley 高频 (16x16 cell) — 边缘细节/侵蚀 (兼空间随机源)
//   A = worley 相位2 (5x5+seed77) — 演化第二相位 (去相关)
//   各通道直方归一: 值=1-dist, 均值~0.50
//
// [云形态用] cloud 图集 256x256 RGBA8 (#9712 洋葱纹/羽毛根治):
//   3A 标准 (Nubis/Horizon): 基形态必须 Perlin 主导 (柔和有机团块),
//   worley 只做减性侵蚀 — 纯 worley 正值基形态 = 距离场径向渐变,
//   等值面呈同心圆弧 (洋葱纹), worley 梯度域扭曲呈径向辐条 (羽毛)。
//   R = Perlin-Worley 质量场 (0.70 perlinFbm4oct + 0.30 worley低频)
//   G = perlinFbm 中频 (8base, 4oct) — 扭曲副通道/区域错相
//   B = worley 高频 (16cell) — 边缘消蚀 (wisp, 减性用法不变)
//   A = perlinFbm (5base, 3oct) — 扭曲主通道 (平滑无辐条)
//   各通道线性校正均值 0.50 (perlin 对称分布无削顶)
// ============================================================================
#ifdef FCC_USE_DX11

#include <d3d11.h>

namespace dx11worley {

// 懒生成 (首次调用创建纹理+WRAP采样器); 设备就绪前返回 nullptr
ID3D11ShaderResourceView* srv();
// 云形态图集 (#9712): R=P-W质量场 G/A=perlin扭曲 B=worley侵蚀
ID3D11ShaderResourceView* srvCloud();
// WRAP+LINEAR 采样器 (register(s2), drawQuad 只设 s0/s1 不覆盖)
ID3D11SamplerState* wrapSamp();
void shutdown();

} // namespace dx11worley

#endif
