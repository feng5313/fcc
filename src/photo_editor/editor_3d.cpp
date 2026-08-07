// ============================================================================
// fcc Photo Editor — 3D Layer Support Implementation
// ============================================================================
#include "editor_3d.h"
#include "editor_core.h"
#include "editor_history.h"
#include "../render_backend.h"
#include "../log.h"
#include "../i18n.h"

#define IMGUI_DEFINE_MATH_OPERATORS
#include "imgui.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <unordered_map>

namespace editor {

// 每个图层的3D变换数据（通过指针关联）
static std::unordered_map<Layer*, Transform3D> s_transforms3D;

Transform3D& getLayerTransform3D(Layer* layer) {
    return s_transforms3D[layer];
}

void setLayerTransform3D(Layer* layer, const Transform3D& t) {
    s_transforms3D[layer] = t;
}

// 3D旋转矩阵 × 3D点
static void rotate3D(float& x, float& y, float& z, float rx, float ry, float rz) {
    // Z旋转
    float cz = cosf(rz), sz = sinf(rz);
    float nx = x * cz - y * sz;
    float ny = x * sz + y * cz;
    x = nx; y = ny;
    // X旋转
    float cx = cosf(rx), sx = sinf(rx);
    float ny2 = y * cx - z * sx;
    float nz = y * sx + z * cx;
    y = ny2; z = nz;
    // Y旋转
    float cy = cosf(ry), sy = sinf(ry);
    float nx2 = x * cy + z * sy;
    float nz2 = -x * sy + z * cy;
    x = nx2; z = nz2;
}

void bakeLayer3D(const Layer* layer, const Transform3D& t3d,
                 int canvasW, int canvasH, uint8_t* outRGBA) {
    if (!layer || !t3d.enabled) {
        // 无3D变换：直接合成
        return;
    }

    float rx = t3d.rotX * 3.14159265f / 180.0f;
    float ry = t3d.rotY * 3.14159265f / 180.0f;
    float rz = t3d.rotZ * 3.14159265f / 180.0f;

    // 对目标画布的每个像素，反向投影到图层坐标
    float persp = t3d.perspective;
    float cx = layer->w * 0.5f;
    float cy = layer->h * 0.5f;

    for (int py = 0; py < canvasH; py++) {
        for (int px = 0; px < canvasW; px++) {
            // 画布坐标 → 归一化（以图层中心为原点）
            float fx = px - canvasW * 0.5f + layer->offsetX;
            float fy = py - canvasH * 0.5f + layer->offsetY;
            float fz = 0.0f;

            // 逆向透视投影：从屏幕坐标恢复3D坐标
            // 正向：screen = world * persp / (persp + z)
            // 逆向：world_z = z + t3d.z, 然后 world_x = fx * (persp + z) / persp
            float scale = (persp + t3d.z) / persp;
            fx /= scale;
            fy /= scale;

            // 逆向3D旋转
            float wx = fx, wy = fy, wz = t3d.z;
            rotate3D(wx, wy, wz, -rx, -ry, -rz);

            // 变换回图层坐标
            float u = (wx + cx) / layer->w;
            float v = (wy + cy) / layer->h;

            // 边界检查
            if (u < 0 || u >= 1.0f || v < 0 || v >= 1.0f) continue;

            // 双线性采样
            int sx0 = (int)(u * layer->w);
            int sy0 = (int)(v * layer->h);
            int sx1 = std::min(sx0 + 1, layer->w - 1);
            int sy1 = std::min(sy0 + 1, layer->h - 1);
            float du = u * layer->w - sx0;
            float dv = v * layer->h - sy0;

            const uint8_t* p00 = layer->rowPtr(sy0) + sx0 * 4;
            const uint8_t* p01 = layer->rowPtr(sy0) + sx1 * 4;
            const uint8_t* p10 = layer->rowPtr(sy1) + sx0 * 4;
            const uint8_t* p11 = layer->rowPtr(sy1) + sx1 * 4;

            uint8_t* out = outRGBA + ((size_t)py * canvasW + px) * 4;
            for (int c = 0; c < 4; c++) {
                float val = p00[c] * (1-du)*(1-dv) + p01[c] * du*(1-dv) +
                           p10[c] * (1-du)*dv + p11[c] * du*dv;
                // Alpha混合到输出
                if (c < 3) {
                    float a = val / 255.0f;
                    out[c] = (uint8_t)std::clamp(val * a + out[c] * (1-a), 0.0f, 255.0f);
                } else {
                    out[c] = (uint8_t)std::clamp(val + out[c] * (1-val/255.0f), 0.0f, 255.0f);
                }
            }
        }
    }
}

// ============================================================================
// 3D变换面板
// ============================================================================
static bool s_show3DPanel = false;

bool isTransform3DPanelOpen() { return s_show3DPanel; }
void toggleTransform3DPanel() { s_show3DPanel = !s_show3DPanel; }

void renderTransform3DPanel() {
    if (!s_show3DPanel) return;
    auto& ctx = editorCtx();

    ImGui::SetNextWindowSize(ImVec2(300, 260), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowPos(ImVec2(250, 100), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin("3D图层变换", &s_show3DPanel)) {
        ImGui::End();
        return;
    }

    Layer* layer = ctx.activeLayer();
    if (!layer) {
        ImGui::Text("%s", _("无活跃图层"));
        ImGui::End();
        return;
    }

    Transform3D& t3d = getLayerTransform3D(layer);

    ImGui::Checkbox(_("启用3D变换"), &t3d.enabled);
    ImGui::Separator();

    ImGui::SliderFloat("Z深度", &t3d.z, -500.0f, 500.0f, "%.0f");
    ImGui::SliderFloat("X旋转", &t3d.rotX, -180.0f, 180.0f, "%.1f°");
    ImGui::SliderFloat("Y旋转", &t3d.rotY, -180.0f, 180.0f, "%.1f°");
    ImGui::SliderFloat("Z旋转", &t3d.rotZ, -180.0f, 180.0f, "%.1f°");
    ImGui::SliderFloat("透视距离", &t3d.perspective, 100.0f, 3000.0f, "%.0f");

    ImGui::Separator();
    if (ImGui::Button(_("烘焙到图层"), ImVec2(-1, 30))) {
        // 将3D变换烘焙为永久像素变更
        std::vector<uint8_t> baked((size_t)ctx.canvasW * ctx.canvasH * 4, 0);
        bakeLayer3D(layer, t3d, ctx.canvasW, ctx.canvasH, baked.data());
        // 用烘焙结果替换图层像素
        if (ctx.canvasW == layer->w && ctx.canvasH == layer->h) {
            std::memcpy(layer->pixels.data(), baked.data(), baked.size());
            layer->texDirty = true;
        }
        // 重置变换
        t3d = Transform3D{};
        pushHistorySnapshot();
        s_show3DPanel = false;
    }

    ImGui::End();
}

} // namespace editor
