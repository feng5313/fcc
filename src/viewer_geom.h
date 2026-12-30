#pragma once
// ============================================================================
// viewer_geom.h — 帧几何快照与图片像素→屏幕映射(纯计算, 零外部依赖)
//
// 口径与渲染管线 buildImageMVP(T∘R∘S) / ViewerState::displayQuadAABB 同源:
//   中心 = 屏幕中心 + offset; 图片像素(左上原点) → 归一化 u,v → 旋转 →
//   按 base*scale 展开 → 平移。rotation 已归一化 [0,360)。
// backing 由 viewer_access.h 从 g_viewer(或后续 WorldTree 几何节点)填充。
// ============================================================================
#include <cmath>
#include "math_const.h"   // refine4 P1-4: PI 常量单源

struct ViewerFrameGeom {
    float screenW = 0, screenH = 0;
    float baseW = 0, baseH = 0;      // 基准显示尺寸(scale=1)
    float scale = 1.0f;
    float offsetX = 0, offsetY = 0;
    int rotation = 0;                // 已归一化 [0,360)
    bool flipH = false;
    bool dimsLoaded = false;

    float centerX() const { return screenW * 0.5f + offsetX; }
    float centerY() const { return screenH * 0.5f + offsetY; }
    bool rotated90() const { return (rotation % 180) == 90; }
};

// 图片像素坐标(左上原点) → 屏幕坐标; base<=0 时该轴归一化取 0(落画布中心)
inline void viewerGeomImageToScreen(const ViewerFrameGeom& g,
                                    float xp, float yp, float& sx, float& sy) {
    const float u = (g.baseW > 0) ? xp / g.baseW - 0.5f : 0.f;
    const float v = (g.baseH > 0) ? yp / g.baseH - 0.5f : 0.f;
    const float rad = (float)g.rotation * kPi / 180.0f;
    const float c = std::cos(rad), s = std::sin(rad);
    const float ru = u * c - v * s;
    const float rv = u * s + v * c;
    sx = g.centerX() + ru * g.baseW * g.scale;
    sy = g.centerY() + rv * g.baseH * g.scale;
}
