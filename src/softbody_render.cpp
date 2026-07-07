// ============================================================================
// softbody_render.cpp — 柔体变形集成层（GPU着色器方案）
//
// 曲线数据传给GPU顶点着色器，GPU自动计算半球凸起+重力下垂。
// 不需要CPU遍历顶点、不需要上传VBO。线框更新时只更新uniform。
// ============================================================================
#define IMGUI_DEFINE_MATH_OPERATORS
#include "softbody_render.h"
#include "softbody.h"
#include "curve.h"
#include "viewer.h"
#include "config.h"
#include "render_backend.h"
#include "renderer.h"
#include "log.h"

#include "imgui.h"
#include <cmath>
#include <algorithm>

// ============================================================================
// 内部状态
// ============================================================================
namespace {
    bool s_initialized = false;
    float s_prevOffX = 0, s_prevOffY = 0;
    size_t s_lastCurveCount = (size_t)-1;
    std::string s_lastImage;
    float s_curveUniforms[8 * 4];
    int s_numActiveCurves = 0;
    bool s_wasDragging = false;
    float s_curveLoadTime = -1;  // 曲线加载/重建时间（果冻从此刻开始振荡）
}

// ============================================================================
// initSoftBodyRender
// ============================================================================
void initSoftBodyRender() {
    if (s_initialized) return;
    s_initialized = true;
    dbgPrint("[柔体渲染] GPU着色器模式初始化\n");
}

// ============================================================================
// updateCurveUniforms — 从Bezier曲线提取参数传给GPU
// 每条曲线 = vec4(cx, cy, radiusX, radiusY)
// radiusX/radiusY 分别是UV空间中X/Y方向的半径（处理图片长宽比）
// ============================================================================
static void updateCurveUniforms() {
    const auto& curves = g_overlay.currentCurves();
    s_numActiveCurves = 0;

    for (const auto& c : curves) {
        if (c.anchors.size() < 3 || s_numActiveCurves >= 8) continue;

        // 计算包围盒和质心
        float minX = 1e9f, maxX = -1e9f, minY = 1e9f, maxY = -1e9f;
        float cx = 0, cy = 0;
        for (const auto& a : c.anchors) {
            minX = std::min(minX, a.x); maxX = std::max(maxX, a.x);
            minY = std::min(minY, a.y); maxY = std::max(maxY, a.y);
            cx += a.x; cy += a.y;
        }
        int n = (int)c.anchors.size();
        cx /= n; cy /= n;

        // 分别计算X/Y方向半径（UV空间）
        // 这样椭圆距离 r²=(du/rx)²+(dv/ry)² 正确匹配曲线边界
        float radiusX = (maxX - minX) * 0.5f;
        float radiusY = (maxY - minY) * 0.5f;

        int idx = s_numActiveCurves * 4;
        s_curveUniforms[idx + 0] = cx;
        s_curveUniforms[idx + 1] = cy;
        s_curveUniforms[idx + 2] = radiusX;
        s_curveUniforms[idx + 3] = radiusY;
        s_numActiveCurves++;
    }
}

// ============================================================================
// checkSoftBodyRebuild — 曲线变化时重新提取uniform + 重置时间
// ============================================================================
void checkSoftBodyRebuild() {
    if (!s_initialized) { initSoftBodyRender(); }

    size_t curCount = g_overlay.currentCurves().size();
    bool imgChanged = g_overlay.currentImage != s_lastImage;
    bool dragging = g_overlay.isDraggingPoint || g_overlay.isDraggingCurve;

    // 曲线数量或图片变化 → 重建（重置时间让果冻重新弹起）
    if (curCount != s_lastCurveCount || imgChanged) {
        updateCurveUniforms();
        s_lastCurveCount = curCount;
        s_lastImage = g_overlay.currentImage;
        // 重置曲线加载时间 → 果冻从压平状态重新振荡弹起
        s_curveLoadTime = (float)g_viewer.currentTime;
        return;
    }

    // 拖拽锚点结束时重建
    if (dragging && !s_wasDragging) s_wasDragging = true;
    if (s_wasDragging && !dragging) {
        updateCurveUniforms();
        s_curveLoadTime = (float)g_viewer.currentTime;  // 拖拽结束→重新弹起
        s_wasDragging = false;
    }
}

// ============================================================================
// updateSoftBody — 每帧调用：更新曲线uniform + 时间
// ============================================================================
void updateSoftBody(float dt) {
    if (!s_initialized) { initSoftBodyRender(); }
    checkSoftBodyRebuild();

    // 计算拖拽惯性（NDC空间速度）
    auto& v = g_viewer;
    float dragVelX = 0, dragVelY = 0;
    float clampedDt = std::min(std::max(dt, 0.001f), 0.05f);
    if (v.baseW > 0 && v.baseH > 0 && v.scale > 0) {
        float dxScreen = v.offsetX - s_prevOffX;
        float dyScreen = v.offsetY - s_prevOffY;
        dragVelX = dxScreen / (v.baseW * v.scale * 0.5f) / clampedDt;
        dragVelY = dyScreen / (v.baseH * v.scale * 0.5f) / clampedDt;
        // 严格限制拖拽速度范围，防止着色器中顶点飞走
        dragVelX = std::clamp(dragVelX, -2.0f, 2.0f);
        dragVelY = std::clamp(dragVelY, -2.0f, 2.0f);
        if (!std::isfinite(dragVelX)) dragVelX = 0;
        if (!std::isfinite(dragVelY)) dragVelY = 0;
    }
    s_prevOffX = v.offsetX;
    s_prevOffY = v.offsetY;

    // 传递曲线数据和时间给GPU
    if (render::g_backend && s_numActiveCurves > 0) {
        float baseTime = (float)g_viewer.currentTime;
        float relTime = s_curveLoadTime > 0 ? baseTime - s_curveLoadTime : 0;
        render::g_backend->setSoftBodyCurves(s_curveUniforms, s_numActiveCurves, relTime, dragVelX, dragVelY);
        // 传递物理参数（从配置文件，支持热重载）
        render::g_backend->setSoftBodyParams(
            g_config.sbDomeRatio, g_config.sbBulge, g_config.sbDampRate,
            g_config.sbOmega, g_config.sbGravity, g_config.sbWobble);
    }
}
