// ============================================================================
// softbody_render.cpp — 柔体物理集成层 (CPU Verlet+PBD方案)
//
// 每帧:
//   1. 检查曲线变化 → 重建3D物理状态
//   2. CPU 3D Verlet积分+PBD约束 → 计算渲染XY(透视位移)
//   3. 上传vertexBuffer到GPU mesh VBO
//   4. GPU着色器仅做MVP变换(顶点XY已是透视位移后的值)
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

// 柔体相关ini参数快照 — 用于检测任意参数变化
struct SBConfigSnapshot {
    float sbScale;
    float sbMass;
    int   sbMeshDivisions;
    int   sbIterations;
    float sbDamping;
    float sbGravity;
    float sbDragInfluence;
    float sbStiffness;
    float sbSpringK;
    float sbInitialImpulse;
    float sbPokeStrength;
    float sbDomeHeight;
    float shadowBlur;
    float shadowSpread;
    int   sbCollisionIterations;
    int   sbClothMeshDivisions;
    float sbClothMass;
    float sbClothDamping;
    float sbClothSpringK;
    float sbClothStiffness;
    float sbClothDragInfluence;
    float sbClothInitialImpulse;

    bool operator==(const SBConfigSnapshot& o) const {
        return sbScale == o.sbScale &&
               sbMass == o.sbMass &&
               sbMeshDivisions == o.sbMeshDivisions &&
               sbIterations == o.sbIterations &&
               sbDamping == o.sbDamping &&
               sbGravity == o.sbGravity &&
               sbDragInfluence == o.sbDragInfluence &&
               sbStiffness == o.sbStiffness &&
               sbSpringK == o.sbSpringK &&
               sbInitialImpulse == o.sbInitialImpulse &&
               sbPokeStrength == o.sbPokeStrength &&
               sbDomeHeight == o.sbDomeHeight &&
               shadowBlur == o.shadowBlur &&
               shadowSpread == o.shadowSpread &&
               sbCollisionIterations == o.sbCollisionIterations &&
               sbClothMeshDivisions == o.sbClothMeshDivisions &&
               sbClothMass == o.sbClothMass &&
               sbClothDamping == o.sbClothDamping &&
               sbClothSpringK == o.sbClothSpringK &&
               sbClothStiffness == o.sbClothStiffness &&
               sbClothDragInfluence == o.sbClothDragInfluence &&
               sbClothInitialImpulse == o.sbClothInitialImpulse;
    }
};

static SBConfigSnapshot snapshotConfig() {
    return {
        g_config.sbScale, g_config.sbMass, g_config.sbMeshDivisions,
        g_config.sbIterations, g_config.sbDamping, g_config.sbGravity,
        g_config.sbDragInfluence, g_config.sbStiffness, g_config.sbSpringK,
        g_config.sbInitialImpulse, g_config.sbPokeStrength, g_config.sbDomeHeight,
        g_config.shadowBlur, g_config.shadowSpread, g_config.sbCollisionIterations,
        g_config.sbClothMeshDivisions, g_config.sbClothMass, g_config.sbClothDamping,
        g_config.sbClothSpringK, g_config.sbClothStiffness,
        g_config.sbClothDragInfluence, g_config.sbClothInitialImpulse
    };
}

namespace {
    bool s_initialized = false;
    float s_prevOffX = 0, s_prevOffY = 0;
    size_t s_lastCurveCount = (size_t)-1;
    std::string s_lastImage;
    int s_meshDiv = 0;
    float s_smoothVelX = 0, s_smoothVelY = 0;  // 平滑后的拖拽速度
    bool s_needsGpuUpload = false;  // 曲线变更时需要上传到GPU（即使物理不活跃）
    float s_lastScale = -1.0f;      // 上次的缩放比例（检测变化触发rebuild）
    ImTextureID s_lastTextureId = 0; // 跟踪纹理变化（图片加载触发全图柔体）
    SBConfigSnapshot s_lastConfig = {};  // 上次的ini参数快照
    bool s_configInitialized = false;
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
// checkSoftBodyRebuild — 检测曲线/ini/缩放变化，触发柔体重建
//
// 触发条件:
//   1. 曲线数量变化 (新增/删除线框)
//   2. 曲线锚点拖拽中 (实时跟踪)
//   3. 图片切换 (不同图片的曲线集)
//   4. ini参数变化 (任意柔体/阴影参数热重载)
//   5. 缩放变化 (影响mesh UV↔图片坐标转换)
// ============================================================================
void checkSoftBodyRebuild() {
    if (!s_initialized) initSoftBodyRender();

    const auto& curves = g_overlay.currentCurves();
    size_t curCount = curves.size();
    bool imgChanged = g_overlay.currentImage != s_lastImage;

    // 检测ini参数变化（快照比较）
    SBConfigSnapshot curConfig = snapshotConfig();
    if (!s_configInitialized) {
        s_lastConfig = curConfig;
        s_configInitialized = true;
    }
    bool configChanged = !(curConfig == s_lastConfig);
    if (configChanged) {
        s_lastConfig = curConfig;
        dbgPrint("[柔体] ini参数变化，触发重建\n");
    }

    // 计算当前 mesh UV ↔ 图片坐标 转换参数
    auto computeImgBounds = [&]() {
        auto& v = g_viewer;
        float shadowPx = g_config.shadowBlur + g_config.shadowSpread;
        float dispW = v.baseW * v.scale;
        float dispH = v.baseH * v.scale;
        float totalW = dispW + shadowPx * 2.0f;
        float totalH = dispH + shadowPx * 2.0f;
        float padX = (totalW > 1.0f) ? shadowPx / totalW : 0.0f;
        float padY = (totalH > 1.0f) ? shadowPx / totalH : 0.0f;
        g_softbody.setImageBounds(padX, 1.0f - padX, padY, 1.0f - padY);
    };

    // 检测缩放变化（影响mesh UV↔图片坐标转换）
    bool scaleChanged = false;
    if (g_viewer.dimsLoaded && g_viewer.scale > 0) {
        if (std::abs(g_viewer.scale - s_lastScale) > 0.001f) {
            scaleChanged = true;
            s_lastScale = g_viewer.scale;
        }
    }

    // 拖拽锚点/曲线时实时重建
    bool dragging = g_overlay.isDraggingPoint || g_overlay.isDraggingCurve;

    // ================================================================
    // 统一重建判定：任一触发条件满足 → 全量重建
    // ================================================================
    bool needRebuild = false;

    // 1. 曲线数量变化或图片切换
    if (curCount != s_lastCurveCount || imgChanged) {
        s_lastCurveCount = curCount;
        s_lastImage = g_overlay.currentImage;
        needRebuild = true;
    }

    // 2. ini参数变化
    if (configChanged) needRebuild = true;

    // 3. 缩放变化
    if (scaleChanged) needRebuild = true;

    // 4. 拖拽中延迟重建（300ms无变化才更新mesh）
    static double s_lastCurveChangeTime = 0;
    static bool s_curveWasDragging = false;
    bool curveDragging = g_overlay.isDraggingPoint || g_overlay.isDraggingCurve;
    if (curveDragging) {
        s_lastCurveChangeTime = g_viewer.currentTime;
        s_curveWasDragging = true;
    } else if (s_curveWasDragging) {
        // 拖拽刚结束，等300ms后触发重建
        if (g_viewer.currentTime - s_lastCurveChangeTime >= 0.3) {
            needRebuild = true;
            s_curveWasDragging = false;
        }
    }

    // 5. 纹理变化（图片加载完成触发全图柔体）
    if (g_viewer.textureId != s_lastTextureId) {
        s_lastTextureId = g_viewer.textureId;
        needRebuild = true;
    }

    // 执行重建
    if (needRebuild) {
        // 获取网格细分数
        if (render::g_backend && g_mesh != render::INVALID_MESH) {
            s_meshDiv = render::g_backend->getMeshDivisions(g_mesh);
        }
        if (s_meshDiv < 16) s_meshDiv = g_config.sbMeshDivisions;

        if (curCount > 0) {
            g_softbody.fullMeshMode = false;
            g_softbody.setCurves(curves);
            computeImgBounds();
            g_softbody.rebuild(s_meshDiv);
            s_needsGpuUpload = true;
        } else if (g_viewer.textureId && g_config.clothEnabled) {
            // 无曲线但有图片且布料开关开启: 全图布料柔体模式
            g_softbody.fullMeshMode = true;
            g_softbody.setCurves({});
            computeImgBounds();
            g_softbody.rebuild(s_meshDiv);
            s_needsGpuUpload = true;
        } else {
            g_softbody.clear();
            s_needsGpuUpload = true;
        }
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

    // 全图布料模式: 左键拖动直接抓取质点(grabNearest/dragGrabbed)
    // 比速度力更直观: 鼠标处的质点跟随鼠标, PBD传播, 弹簧恢复
    if (g_softbody.fullMeshMode) {
        if (v.isDragging && v.mouseOnImage) {
            float dispW = v.baseW * v.scale;
            float dispH = v.baseH * v.scale;
            float cx, cy;
            v.imageCenter(cx, cy);
            float nx = (v.lastMouseX - cx) / dispW + 0.5f;
            float ny = (v.lastMouseY - cy) / dispH + 0.5f;
            if (nx >= 0.0f && nx <= 1.0f && ny >= 0.0f && ny <= 1.0f) {
                if (g_softbody.draggedIdx < 0)
                    g_softbody.grabNearest(nx, ny, 0.25f);
                if (g_softbody.draggedIdx >= 0)
                    g_softbody.dragGrabbed(nx, ny);
            }
        } else if (g_softbody.draggedIdx >= 0) {
            g_softbody.releaseGrabbed();
        }
    }

    if (hasCurves || g_softbody.active) {
        // 全图模式不再传速度力(mouseU=-1), 拖拽由grab机制处理
        g_softbody.update(dt, s_smoothVelX, s_smoothVelY,
                          hasCurves ? -1.0f : -1.0f, -1.0f);
        s_needsGpuUpload = true;  // 物理步进后总是上传
    }

    // 上传顶点到GPU（物理活跃 或 曲线变更时）
    if (s_needsGpuUpload && render::g_backend && g_mesh != render::INVALID_MESH && g_softbody.vertexCount > 0) {
        render::g_backend->updateMeshVertices(g_mesh,
            g_softbody.vertexBuffer.data(), g_softbody.vertexCount);
        s_needsGpuUpload = false;
    }
}
