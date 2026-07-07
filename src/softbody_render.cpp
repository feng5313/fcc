// ============================================================================
// softbody_render.cpp — 柔体区域 GPU 渲染层实现
// ============================================================================
#define IMGUI_DEFINE_MATH_OPERATORS
#include "softbody_render.h"
#include "softbody.h"
#include "curve.h"
#include "viewer.h"
#include "config.h"
#include "render_backend.h"
#include "log.h"

#include "imgui.h"

#include <cmath>
#include <algorithm>

// ============================================================================
// 内部状态
// ============================================================================
namespace {
    float s_prevOffX = 0, s_prevOffY = 0;
    bool  s_meshesBuilt = false;
    size_t s_lastCurveCount = (size_t)-1;
    std::string s_lastImage;
}

// ============================================================================
// 私有：为 [0,1]² 坐标系构建柔体 MVP 矩阵
// MVP = ortho * T(中心+偏移) * R(旋转) * S(缩放×半尺寸) * M(平移-0.5)
// ============================================================================

static void buildSoftBodyMVP(render::Mat4& mvp, float baseW, float baseH,
                              float scale, float rotDeg, float offX, float offY,
                              float fboW, float fboH) {
    float dispW = baseW * scale;
    float dispH = baseH * scale;

    // 正交投影：FBO 像素 → NDC
    render::Mat4 ortho;
    for (int i = 0; i < 16; ++i) ortho[i] = 0.0f;
    ortho[0]  = 2.0f / fboW;
    ortho[5]  = -2.0f / fboH;
    ortho[10] = 1.0f;
    ortho[12] = -1.0f;
    ortho[13] =  1.0f;
    ortho[15] =  1.0f;

    // 平移到屏幕中心 + 用户偏移
    render::Mat4 T;
    render::mat4Identity(T);
    T[12] = fboW * 0.5f + offX;
    T[13] = fboH * 0.5f + offY;

    // 旋转
    float rad = rotDeg * 3.14159265358979f / 180.0f;
    float rc = cosf(rad), rs = sinf(rad);
    render::Mat4 R;
    for (int i = 0; i < 16; ++i) R[i] = 0.0f;
    R[0]  = rc;  R[1]  = rs;
    R[4]  = -rs; R[5]  = rc;
    R[10] = 1.0f; R[15] = 1.0f;

    // 缩放（归一化半尺寸 → 像素）
    render::Mat4 S;
    for (int i = 0; i < 16; ++i) S[i] = 0.0f;
    S[0]  = dispW * 0.5f;
    S[5]  = dispH * 0.5f;
    S[10] = 1.0f; S[15] = 1.0f;

    // M：将 [0,1]² 平移到 [-0.5, 0.5]²
    render::Mat4 M;
    render::mat4Identity(M);
    M[12] = -0.5f;
    M[13] = -0.5f;

    render::Mat4 tmp, tmp2, tmp3;
    render::mat4Mul(tmp,  S, M);
    render::mat4Mul(tmp2, R, tmp);
    render::mat4Mul(tmp3, T, tmp2);
    render::mat4Mul(mvp,  ortho, tmp3);
}

// ============================================================================
// 公开 API
// ============================================================================

void destroySoftBodyMeshes() {
    if (!render::g_backend) return;
    for (auto& region : g_softbody.regions) {
        if (region.meshHandle != 0 && region.meshHandle != render::INVALID_MESH) {
            render::g_backend->destroyMesh(region.meshHandle);
            region.meshHandle = 0;
        }
    }
    s_meshesBuilt = false;
}

void rebuildSoftBodyMeshes() {
    if (!render::g_backend) return;

    // 销毁旧网格
    destroySoftBodyMeshes();

    // 从曲线重建物理区域
    const auto& curves = g_overlay.currentCurves();
    g_softbody.rebuild(curves, g_config.sbMeshDivisions);

    // 创建 GPU 网格
    for (auto& region : g_softbody.regions) {
        if (!region.valid || region.indices.empty()) continue;
        region.meshHandle = render::g_backend->createDynamicMesh(
            region.vertexData.data(), (int)region.particles.size(),
            region.indices.data(), (int)region.indices.size());
    }

    s_meshesBuilt = true;
    s_lastCurveCount = curves.size();
    s_lastImage = g_overlay.currentImage;
    dbgPrint("[柔体渲染] 网格已重建: %zu 个区域\n", g_softbody.regions.size());
}

void updateSoftBody(float dt) {
    if (!g_softbody.active && !s_meshesBuilt) {
        // 检测曲线/图片变更 → 首次构建
        size_t curCount = g_overlay.currentCurves().size();
        if (curCount > 0 && g_overlay.visible) {
            rebuildSoftBodyMeshes();
        }
    }

    if (!g_softbody.active) return;

    auto& v = g_viewer;

    // 检测曲线/图片变更 → 重建
    size_t curCount = g_overlay.currentCurves().size();
    if (curCount != s_lastCurveCount || g_overlay.currentImage != s_lastImage) {
        rebuildSoftBodyMeshes();
    }

    // 计算图像速度（归一化坐标空间）→ 拖拽惯性
    ImVec2 imageVel(0, 0);
    if (dt > 1e-6f && v.baseW > 0 && v.baseH > 0 && v.scale > 0) {
        float dxScreen = v.offsetX - s_prevOffX;
        float dyScreen = v.offsetY - s_prevOffY;
        imageVel.x = dxScreen / (v.baseW * v.scale) / dt;
        imageVel.y = dyScreen / (v.baseH * v.scale) / dt;
    }
    s_prevOffX = v.offsetX;
    s_prevOffY = v.offsetY;

    // 物理步进
    g_softbody.update(dt, imageVel);

    // 上传更新的顶点数据到 GPU
    for (auto& region : g_softbody.regions) {
        if (!region.valid || region.meshHandle == 0) continue;
        render::g_backend->updateDynamicMesh(region.meshHandle,
            region.vertexData.data(), (int)region.particles.size());
    }
}

void renderSoftBodyRegions(int fboW, int fboH) {
    if (!render::g_backend || !g_softbody.active || !s_meshesBuilt) return;
    auto& v = g_viewer;
    if (!v.dimsLoaded || v.baseW <= 0 || v.baseH <= 0 || !v.textureId) return;

    render::TexHandle tex = (render::TexHandle)(intptr_t)v.textureId;

    render::Mat4 mvp;
    buildSoftBodyMVP(mvp, v.baseW, v.baseH, v.scale, (float)v.rotation,
                     v.offsetX, v.offsetY, (float)fboW, (float)fboH);

    for (auto& region : g_softbody.regions) {
        if (!region.valid || region.meshHandle == 0) continue;
        render::g_backend->renderMesh(region.meshHandle, tex, mvp, 1.0f, 0.0f, 0.0f, 0.0f);
    }
}
