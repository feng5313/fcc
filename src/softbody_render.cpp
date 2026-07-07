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
    size_t s_lastCurveCount = (size_t)-1;
    std::string s_lastImage;
    float s_curveUniforms[8 * 4];  // MAX_CURVES=8, each=vec4(cx,cy,r,domeH)
    int s_numActiveCurves = 0;
    bool s_wasDragging = false;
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

        float bbW = maxX - minX;
        float bbH = maxY - minY;
        // 用包围盒最小边估算半径（近似圆形）
        float radius = std::min(bbW, bbH) * 0.5f;
        float domeH = std::min(bbW, bbH) * 0.3f;  // 半球高度=区域短边的30%

        int idx = s_numActiveCurves * 4;
        s_curveUniforms[idx + 0] = cx;
        s_curveUniforms[idx + 1] = cy;
        s_curveUniforms[idx + 2] = radius;
        s_curveUniforms[idx + 3] = domeH;
        s_numActiveCurves++;
    }
}

// ============================================================================
// checkSoftBodyRebuild — 曲线变化时重新提取uniform
// ============================================================================
void checkSoftBodyRebuild() {
    if (!s_initialized) { initSoftBodyRender(); }

    size_t curCount = g_overlay.currentCurves().size();
    bool imgChanged = g_overlay.currentImage != s_lastImage;
    bool dragging = g_overlay.isDraggingPoint || g_overlay.isDraggingCurve;

    // 曲线数量或图片变化 → 重新提取uniform
    if (curCount != s_lastCurveCount || imgChanged) {
        updateCurveUniforms();
        s_lastCurveCount = curCount;
        s_lastImage = g_overlay.currentImage;
        return;
    }

    // 拖拽锚点结束时更新
    if (dragging && !s_wasDragging) s_wasDragging = true;
    if (s_wasDragging && !dragging) {
        updateCurveUniforms();
        s_wasDragging = false;
    }
}

// ============================================================================
// updateSoftBody — 每帧调用：更新曲线uniform + 时间
// ============================================================================
void updateSoftBody(float dt) {
    if (!s_initialized) { initSoftBodyRender(); }
    checkSoftBodyRebuild();

    // 传递曲线数据和时间给GPU
    if (render::g_backend && s_numActiveCurves > 0) {
        // 用相对于曲线加载的时间（让果冻从0开始振荡）
        static float s_curveLoadTime = -1;
        if (s_lastCurveCount == 0 && s_numActiveCurves > 0) {
            s_curveLoadTime = (float)g_viewer.currentTime;  // 曲线刚加载，记录起始时间
        }
        float baseTime = (float)g_viewer.currentTime;
        float relTime = s_curveLoadTime > 0 ? baseTime - s_curveLoadTime : 0;
        render::g_backend->setSoftBodyCurves(s_curveUniforms, s_numActiveCurves, relTime);
    }
    // 调试：前5帧输出状态
    static int s_dbg = 0;
    if (s_dbg++ < 5) {
        dbgPrint("[柔体DBG] updateSoftBody: curves=%d active=%d overlayCurves=%d\n",
                 s_numActiveCurves, g_softbody.active, (int)g_overlay.currentCurves().size());
    }
}
