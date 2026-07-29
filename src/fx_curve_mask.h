#pragma once
// ============================================================================
// 闭合曲线并集 → R8 mask (图片 UV [0,1]²)
// Slot::Ripple  — 全部 ObjectKind::Water 线框并集 (不限条数; 有则限制水波, 无则全图)
// Slot::Particle — 保留槽位 (已停用; 粒子 overlay 全图)
// ============================================================================
#ifdef FCC_USE_DX11

#include <cstdint>
#include <d3d11.h>

namespace fxcurvemask {

enum class Slot : int {
    Ripple = 0,
    Particle = 1,
    Count = 2
};

struct ImageMap {
    float centerX = 0, centerY = 0; // DX 像素
    float dispW = 1, dispH = 1;     // 显示宽高 (DX 像素)
    float cosR = 1, sinR = 0;       // rotation
    float useMask = 0;              // 0/1
    float _pad = 0;
};

/// enabled=false → 该槽停用 (全图通过)
/// Ripple: enabled 时按全部 Water 线框栅格化; Particle 槽已停用
bool sync(Slot slot, bool enabled, int resolution = 256);

bool active(Slot slot);
ID3D11ShaderResourceView* srv(Slot slot);
ImageMap currentImageMap(Slot slot);
bool containsUV(Slot slot, float u, float v);
/// DX backbuffer 像素 → 图片 UV → mask 命中 (水面/粒子限制区)
bool containsScreenPixel(Slot slot, float screenX, float screenY);

void shutdown();

} // namespace fxcurvemask

#endif
