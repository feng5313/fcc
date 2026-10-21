// ============================================================================
// cursor_cross.cpp — 十字定位光标实现(#2299)
// 状态 + RPC(cursor.show/hide/set/move/get) + 每帧绘制(ImGui foreground层)。
// 坐标: 图片像素(左上原点); 屏幕变换 = 平移(窗口中心+offset) ∘ 旋转 ∘ 缩放,
// 与渲染管线 buildImageMVP(T*R*S) 及 displayQuadAABB 同源公式。
// ============================================================================
#include "cursor_cross.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>

#include "imgui.h"
#include "viewer.h"

namespace cursor_cross {

namespace {

struct St {
    std::mutex mtx;
    bool visible = false;
    float x = 0.f, y = 0.f;             // 图片像素坐标(左上原点)
    float color[4] = {1.f, 1.f, 0.f, 1.f};  // 十字颜色(默认黄)
    bool invert = false;                // true=黑边白线(亮暗背景均可见)
    float lineW = 1.5f;                 // 线宽(屏幕px)
    float halfLen = 0.f;                // 臂长(屏幕px); 0=贯穿图片显示区
};
St g;

// 图片像素 → 屏幕坐标(缩放→旋转→平移; 与显示管线同源)
void imgToScreen(float xp, float yp, float& sx, float& sy) {
    float cx = g_viewer.screenW * 0.5f + g_viewer.offsetX;
    float cy = g_viewer.screenH * 0.5f + g_viewer.offsetY;
    float u = (g_viewer.baseW > 0) ? xp / g_viewer.baseW - 0.5f : 0.f;
    float v = (g_viewer.baseH > 0) ? yp / g_viewer.baseH - 0.5f : 0.f;
    float rad = (float)g_viewer.normRotation() * 3.14159265358979f / 180.0f;
    float c = std::cos(rad), s = std::sin(rad);
    float ru = u * c - v * s;
    float rv = u * s + v * c;
    sx = cx + ru * g_viewer.baseW * g_viewer.scale;
    sy = cy + rv * g_viewer.baseH * g_viewer.scale;
}

} // namespace

bool rpcImpl(const char* op, const nlohmann::json& args, nlohmann::json& out) {
    std::lock_guard<std::mutex> lk(g.mtx);
    if (!strcmp(op, "show")) {
        if (args.contains("color") && args["color"].is_array() &&
            args["color"].size() >= 3) {
            for (int i = 0; i < 3; i++)
                g.color[i] = args["color"][i].get<float>();
            g.color[3] = args["color"].size() >= 4
                             ? args["color"][3].get<float>()
                             : 1.f;
        }
        if (args.contains("invert") && args["invert"].is_boolean())
            g.invert = args["invert"].get<bool>();
        if (args.contains("line_w") && args["line_w"].is_number()) {
            g.lineW = args["line_w"].get<float>();
            if (g.lineW < 0.5f) g.lineW = 0.5f;
            if (g.lineW > 20.f) g.lineW = 20.f;
        }
        if (args.contains("half_len") && args["half_len"].is_number()) {
            g.halfLen = args["half_len"].get<float>();
            if (g.halfLen < 0) g.halfLen = 0;
            if (g.halfLen > 4000.f) g.halfLen = 4000.f;
        }
        g.visible = true;
        out["ok"] = true;
        out["visible"] = true;
        return true;
    }
    if (!strcmp(op, "hide")) {
        g.visible = false;
        out["ok"] = true;
        return true;
    }
    if (!strcmp(op, "set") || !strcmp(op, "move")) {
        if (!args.contains("x") && !args.contains("y") &&
            !args.contains("dx") && !args.contains("dy")) {
            out["error"] = "cursor.set/move: need x,y (set) 或 dx,dy (move)";
            return true;
        }
        if (!strcmp(op, "set")) {
            g.x = args.value("x", g.x);
            g.y = args.value("y", g.y);
        } else {
            g.x += args.value("dx", 0.f);
            g.y += args.value("dy", 0.f);
        }
        out["ok"] = true;
        out["x"] = g.x;
        out["y"] = g.y;
        return true;
    }
    if (!strcmp(op, "get")) {
        out["visible"] = g.visible;
        out["x"] = g.x;
        out["y"] = g.y;
        out["color"] = {g.color[0], g.color[1], g.color[2], g.color[3]};
        out["invert"] = g.invert;
        out["line_w"] = g.lineW;
        out["half_len"] = g.halfLen;
        out["img_w"] = g_viewer.baseW;
        out["img_h"] = g_viewer.baseH;
        out["scale"] = g_viewer.scale;
        out["note"] = "坐标=图片像素(左上原点), 与overlay/editor.draw一致";
        return true;
    }
    out["error"] = std::string("cursor: unknown op '") + op + "'";
    return true;
}

void render() {
    std::lock_guard<std::mutex> lk(g.mtx);  // 整函数持锁(rpcImpl短临界区, 无死锁环)
    if (!g.visible) return;
    if (g_viewer.baseW <= 0 || g_viewer.baseH <= 0) return;
    float sx = 0, sy = 0;
    imgToScreen(g.x, g.y, sx, sy);
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    float arm = g.halfLen;
    if (arm <= 0)
        arm = std::max((float)g_viewer.screenW, (float)g_viewer.screenH);
    ImU32 main = ImGui::GetColorU32(
        ImVec4(g.color[0], g.color[1], g.color[2], g.color[3]));
    auto line = [&](float x0, float y0, float x1, float y1, ImU32 col,
                    float w) {
        dl->AddLine(ImVec2(x0, y0), ImVec2(x1, y1), col, w);
    };
    if (g.invert) {
        // 黑描边+白线: 亮/暗背景均清晰可见(近似反色, DrawList无反色混合)
        ImU32 black = IM_COL32(0, 0, 0, 255);
        ImU32 white = IM_COL32(255, 255, 255, 255);
        float ow = g.lineW + 2.f;
        line(sx - arm, sy, sx + arm, sy, black, ow);
        line(sx, sy - arm, sx, sy + arm, black, ow);
        line(sx - arm, sy, sx + arm, sy, white, g.lineW);
        line(sx, sy - arm, sx, sy + arm, white, g.lineW);
    } else {
        line(sx - arm, sy, sx + arm, sy, main, g.lineW);
        line(sx, sy - arm, sx, sy + arm, main, g.lineW);
    }
    // 中心点标记(小空心圆)
    float r = std::max(3.f, g.lineW * 1.5f);
    dl->AddCircle(ImVec2(sx, sy), r,
                  g.invert ? IM_COL32(255, 255, 255, 255) : main, 0, 1.5f);
}

} // namespace cursor_cross

namespace fccrpc {

bool rpcCursor(const char* op, const nlohmann::json& args, nlohmann::json& out) {
    return cursor_cross::rpcImpl(op, args, out);
}

} // namespace fccrpc
