// ============================================================================
// softbody_render.cpp — 柔体物理集成层 (CPU Verlet+PBD方案)
//
// 每帧:
//   1. 检查曲线变化 → 重建物理状态
//   2. CPU Verlet积分+PBD约束 → 修改vertexBuffer
//   3. 上传vertexBuffer到GPU mesh VBO
//   4. GPU着色器仅做透视凸起(z→XY位移)，不做物理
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
    bool s_wasDragging = false;
    int s_meshDiv = 0;
    float s_smoothVelX = 0, s_smoothVelY = 0;  // 平滑后的拖拽速度
    bool s_needsGpuUpload = false;  // 曲线变更时需要上传到GPU（即使物理不活跃）
}

// ============================================================================
// initSoftBodyRender
// ============================================================================
void initSoftBodyRender() {
    if (s_initialized) return;
    s_initialized = true;
    dbgPrint("[柔体渲染] CPU Verlet+PBD模式初始化\n");
}

// ============================================================================
// checkSoftBodyRebuild — 曲线变化时重建物理
// ============================================================================
void checkSoftBodyRebuild() {
    if (!s_initialized) initSoftBodyRender();

    const auto& curves = g_overlay.currentCurves();
    size_t curCount = curves.size();
    bool imgChanged = g_overlay.currentImage != s_lastImage;

    if (curCount != s_lastCurveCount || imgChanged) {
        s_lastCurveCount = curCount;
        s_lastImage = g_overlay.currentImage;

        if (curCount > 0) {
            // 从Bezier曲线设置柔体区域
            g_softbody.setCurves(curves);

            // 获取网格细分数
            if (render::g_backend && g_mesh != render::INVALID_MESH) {
                s_meshDiv = render::g_backend->getMeshDivisions(g_mesh);
            }
            if (s_meshDiv < 16) s_meshDiv = g_config.sbMeshDivisions;

            // 重建物理状态
            g_softbody.rebuild(s_meshDiv);
            s_needsGpuUpload = true;  // 标记需要上传到GPU
            dbgPrint("[柔体] 重建: 曲线=%zu, meshDiv=%d\n", curCount, s_meshDiv);
        } else {
            g_softbody.clear();
            s_needsGpuUpload = true;  // 曲线删除后需要上传flat mesh到GPU
        }
    }

    // 拖拽锚点/曲线时实时重建
    bool dragging = g_overlay.isDraggingPoint || g_overlay.isDraggingCurve;
    if (dragging) {
        g_softbody.setCurves(curves);
        if (s_meshDiv > 0) g_softbody.rebuild(s_meshDiv);
        s_needsGpuUpload = true;
    }
}

// ============================================================================
// updateSoftBody — 每帧: CPU物理 + 上传GPU
// ============================================================================
void updateSoftBody(float dt) {
    if (!s_initialized) initSoftBodyRender();
    checkSoftBodyRebuild();

    auto& v = g_viewer;

    // 计算拖拽速度（平滑滤波）
    float dragVelX = 0, dragVelY = 0;
    float clampedDt = std::min(std::max(dt, 0.001f), 0.05f);
    if (v.baseW > 0 && v.baseH > 0 && v.scale > 0) {
        float dxScreen = v.offsetX - s_prevOffX;
        float dyScreen = v.offsetY - s_prevOffY;
        // 转换到UV空间速度
        dragVelX = dxScreen / (v.baseW * v.scale * 0.5f) / clampedDt;
        dragVelY = dyScreen / (v.baseH * v.scale * 0.5f) / clampedDt;
        dragVelX = std::clamp(dragVelX, -3.0f, 3.0f);
        dragVelY = std::clamp(dragVelY, -3.0f, 3.0f);
        if (!std::isfinite(dragVelX)) dragVelX = 0;
        if (!std::isfinite(dragVelY)) dragVelY = 0;
    }
    s_prevOffX = v.offsetX;
    s_prevOffY = v.offsetY;

    // 平滑拖拽速度（低通滤波，避免抖动）
    float smoothFactor = 0.3f;
    s_smoothVelX = s_smoothVelX * (1.0f - smoothFactor) + dragVelX * smoothFactor;
    s_smoothVelY = s_smoothVelY * (1.0f - smoothFactor) + dragVelY * smoothFactor;

    // CPU物理步进
    bool hasCurves = !g_overlay.currentCurves().empty();
    if (hasCurves || g_softbody.active) {
        g_softbody.update(dt, s_smoothVelX, s_smoothVelY);
        s_needsGpuUpload = true;  // 物理步进后总是上传
    }

    // 上传顶点到GPU（物理活跃 或 曲线变更时）
    if (s_needsGpuUpload && render::g_backend && g_mesh != render::INVALID_MESH && g_softbody.vertexCount > 0) {
        render::g_backend->updateMeshVertices(g_mesh,
            g_softbody.vertexBuffer.data(), g_softbody.vertexCount);
        s_needsGpuUpload = false;
    }

    // 设置GPU着色器参数（仅透视凸起，不做物理动画）
    if (render::g_backend && g_softbody.active) {
        // 曲线数据传给着色器（用于透视凸起方向）
        float curveUniforms[8 * 4];
        int numActive = 0;
        for (const auto& c : g_softbody.curves) {
            if (numActive >= 8) break;
            int idx = numActive * 4;
            curveUniforms[idx + 0] = c.centroid.x;
            curveUniforms[idx + 1] = c.centroid.y;
            curveUniforms[idx + 2] = c.radiusX;
            curveUniforms[idx + 3] = c.radiusY;
            numActive++;
        }
        render::g_backend->setSoftBodyCurves(curveUniforms, numActive, 0, 0, 0);
        render::g_backend->setSoftBodyParams(
            g_config.sbDomeRatio, g_config.sbBulge,
            0, 0, 0, 0);
    }
}
