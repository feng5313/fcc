#pragma once
// ============================================================================
// 闭合曲线并集 → R8 mask (图片 UV [0,1]²)
// Slot::Ripple  — 全部 ObjectKind::Water 线框并集 (有则限制水面水波, 无则全图)
// Slot::Ground  — 全部 ObjectKind::Ground 线框并集 (有则限制雨落地水花/水波与冲击落点)
// ============================================================================
#ifdef FCC_USE_DX11

#include <cstdint>
#include <d3d11.h>

namespace fxcurvemask {

enum class Slot : int {
    Ripple = 0,
    Ground = 1,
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
/// Ripple: enabled 时按全部 Water 线框栅格化
/// Ground: enabled 时按全部 Ground 线框栅格化
bool sync(Slot slot, bool enabled, int resolution = 256);

bool active(Slot slot);
ID3D11ShaderResourceView* srv(Slot slot);
ImageMap currentImageMap(Slot slot);
bool containsUV(Slot slot, float u, float v);
/// DX backbuffer 像素 → 图片 UV → mask 命中
bool containsScreenPixel(Slot slot, float screenX, float screenY);

/// CPU R8 像素 (供 GL 雨帘等上传); 非 active 时返回 nullptr
const uint8_t* cpuData(Slot slot);
int resolution(Slot slot);

void shutdown();

} // namespace fxcurvemask

#endif
