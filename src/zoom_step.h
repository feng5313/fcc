#ifndef FCC_ZOOM_STEP_H
#define FCC_ZOOM_STEP_H

#include <algorithm>
#include <cmath>

// 滚轮缩放的"像素步进"语义: 参考边长 = 当前**屏幕显示像素**跨度,
// 步进 stepPx 个显示像素 → 返回精确倍率(长边改变正好 ±stepPx 像素).
// refDispPx <= 2 (分辨不出1px) / stepPx >= refDispPx(退化) / 非有限
// → 退回 fallback(普通倍率步进). dir: +1=放大, -1=缩小, 0=不变.
inline float wheelPixelStepFactor(float refDispPx, int dir, float stepPx,
                                  float fallback) {
    if (dir == 0) return 1.0f;
    if (stepPx <= 0.0f || !std::isfinite(refDispPx)) return fallback;
    if (refDispPx > 2.0f && refDispPx > stepPx) {
        float s = refDispPx + (dir > 0 ? stepPx : -stepPx);
        return s / refDispPx;
    }
    return fallback;
}

// Shift按下时的1像素步进(常用简写)
inline float wheelPixelZoomFactor(float refDispPx, int dir, float fallback) {
    return wheelPixelStepFactor(refDispPx, dir, 1.0f, fallback);
}

// 归一化(0..1)包围盒 → 屏幕显示像素长边跨度
// dispWpx/dispHpx = 显示区屏幕像素尺寸(baseW*scale / baseH*scale)
inline float normalizedBboxSpanPx(float minX, float maxX, float minY,
                                  float maxY, float dispWpx, float dispHpx) {
    return std::max((maxX - minX) * dispWpx, (maxY - minY) * dispHpx);
}

#endif // FCC_ZOOM_STEP_H
