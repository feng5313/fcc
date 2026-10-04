#pragma once
// ============================================================================
// dx11_worley.h — 可平铺 worley 噪声图集 (云演化/海洋泡沫共享, #9656二轮)
//
// 3A 标准做法 (Horizon/Decima): 预生成 worley 纹理 + 双 UV 相位动画交叉淡化
// 等效"128帧动画图集"且零 ALU 噪声成本 — 运行时仅纹理采样。
// 全 CPU 程序化生成 (零外部资源), 256x256 RGBA8 一次性懒生成:
//   R = worley 低频 (4x4 cell)   — 大形态
//   G = worley 中频 (8x8 cell)   — 团块
//   B = worley 高频 (16x16 cell) — 边缘细节/侵蚀 (兼空间随机源)
//   A = worley 相位2 (5x5+seed77) — 演化第二相位 (去相关)
// 各通道直方归一: 值=1-dist, 均值~0.50 (复用 fbm 阈值公式)
// ============================================================================
#ifdef FCC_USE_DX11

#include <d3d11.h>

namespace dx11worley {

// 懒生成 (首次调用创建纹理+WRAP采样器); 设备就绪前返回 nullptr
ID3D11ShaderResourceView* srv();
// WRAP+LINEAR 采样器 (register(s2), drawQuad 只设 s0/s1 不覆盖)
ID3D11SamplerState* wrapSamp();
void shutdown();

} // namespace dx11worley

#endif
