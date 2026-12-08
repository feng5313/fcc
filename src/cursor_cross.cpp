// ============================================================================
// cursor_cross.cpp — 十字定位光标实现(#2299; 优化15 试点: WorldTree 节点化)
//   状态 + RPC(cursor.show/hide/set/move/get) + 每帧绘制(ImGui foreground层)。
//   坐标: 图片像素(左上原点); 屏幕变换 = 平移(窗口中心+offset) ∘ 旋转 ∘ 缩放,
//   与渲染管线 buildImageMVP(T*R*S) 及 displayQuadAABB 同源公式(viewer_geom.h)。
//   节点化: CrossNode 挂 "/world/ui/cross"(renderer 每帧 ensure, 主线程),
//   属性反射 visible/x/y/color/invert/line_w/half_len → debug-server /node、
//   lua fcc.node.get/set 直查直改; 绘制仍走 legacy render() 调用点(保 z-order
//   与壁纸/图片隐藏门控不变)。状态数据单源 St(mtx: RPC任意线程↔主线程)。
// ============================================================================
#include "cursor_cross.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>

#include "imgui.h"
#include "viewer_access.h"   // 规矩: 经访问器读帧几何(禁 g_viewer 直接引用)
#include "viewer_geom.h"

#include "engine/world_tree.h"   // Node + WorldTree(world_tree.h 含 node.h)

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

// "/world/ui/cross" 宿主节点: 绑定 St(单源), 暴露属性反射。基类用 engine::Node
// (非 UiNode) — UiNode 基已占用 x/y/w/h/visible 属性名(UiNode::UiNode 先注册,
// Object::defProperty 同名不覆盖), 十字状态须以自然属性名直连 St。绘制不参与
// uiDrawAll(legacy render() 调用点负责, 保 z-order/门控)。
class CrossNode : public engine::Node {
public:
    const char* className() const override { return "CursorCross"; }

    CrossNode() {
        using Json = engine::Json;
        defProperty("visible", engine::PropMeta{"visible", "cross visible", 0, 0, false, false, false},
                    [this](Json& o) { std::lock_guard<std::mutex> lk(g.mtx); o = g.visible; return true; },
                    [this](const Json& v) { std::lock_guard<std::mutex> lk(g.mtx); g.visible = v.get<bool>(); return true; });
        defProperty("x", engine::PropMeta{"x", "img px X (top-left origin)", 0, 0, false, false, false},
                    [this](Json& o) { std::lock_guard<std::mutex> lk(g.mtx); o = g.x; return true; },
                    [this](const Json& v) { std::lock_guard<std::mutex> lk(g.mtx); g.x = v.get<float>(); return true; });
        defProperty("y", engine::PropMeta{"y", "img px Y (top-left origin)", 0, 0, false, false, false},
                    [this](Json& o) { std::lock_guard<std::mutex> lk(g.mtx); o = g.y; return true; },
                    [this](const Json& v) { std::lock_guard<std::mutex> lk(g.mtx); g.y = v.get<float>(); return true; });
        defProperty("color", engine::PropMeta{"color", "RGBA 0..1", 0, 0, false, false, false},
                    [this](Json& o) { std::lock_guard<std::mutex> lk(g.mtx); o = {g.color[0], g.color[1], g.color[2], g.color[3]}; return true; },
                    [this](const Json& v) {
                        if (!v.is_array() || v.size() < 3) return false;
                        std::lock_guard<std::mutex> lk(g.mtx);
                        for (int i = 0; i < 3; i++) g.color[i] = v[i].get<float>();
                        g.color[3] = v.size() >= 4 ? v[3].get<float>() : 1.f;
                        return true;
                    });
        defProperty("invert", engine::PropMeta{"invert", "black outline + white line", 0, 0, false, false, false},
                    [this](Json& o) { std::lock_guard<std::mutex> lk(g.mtx); o = g.invert; return true; },
                    [this](const Json& v) { std::lock_guard<std::mutex> lk(g.mtx); g.invert = v.get<bool>(); return true; });
        defProperty("line_w", engine::PropMeta{"line_w", "line width px", 0.5f, 20.f, false, false, false},
                    [this](Json& o) { std::lock_guard<std::mutex> lk(g.mtx); o = g.lineW; return true; },
                    [this](const Json& v) { std::lock_guard<std::mutex> lk(g.mtx); g.lineW = v.get<float>(); return true; });
        defProperty("half_len", engine::PropMeta{"half_len", "arm length px (0=full)", 0.f, 4000.f, false, false, false},
                    [this](Json& o) { std::lock_guard<std::mutex> lk(g.mtx); o = g.halfLen; return true; },
                    [this](const Json& v) { std::lock_guard<std::mutex> lk(g.mtx); g.halfLen = v.get<float>(); return true; });
    }
};

} // namespace

// 主线程每帧调用(renderer 渲染段, 与 ensureWatchdogBadgeNode 同区):
// 惰性挂入 "/world/ui/cross"; 已存在则原样返回。
engine::Node* ensureWorldNode() {
    engine::Node* uiRoot = engine::WorldTree::get().find("/world/ui");
    if (!uiRoot) return nullptr;
    engine::Node* ex = uiRoot->findChild("cross");
    if (ex && ex->className() == std::string("CursorCross")) return ex;
    auto* n = new CrossNode();
    n->name = "cross";
    uiRoot->addChild(n);
    return n;
}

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
        const ViewerFrameGeom fg = vacc::geom();
        out["img_w"] = fg.baseW;
        out["img_h"] = fg.baseH;
        out["scale"] = fg.scale;
        out["note"] = "坐标=图片像素(左上原点), 与overlay/editor.draw一致";
        return true;
    }
    out["error"] = std::string("cursor: unknown op '") + op + "'";
    return true;
}

void render() {
    std::lock_guard<std::mutex> lk(g.mtx);  // 整函数持锁(rpcImpl短临界区, 无死锁环)
    if (!g.visible) return;
    const ViewerFrameGeom fg = vacc::geom();
    if (fg.baseW <= 0 || fg.baseH <= 0) return;
    float sx = 0, sy = 0;
    viewerGeomImageToScreen(fg, g.x, g.y, sx, sy);
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    float arm = g.halfLen;
    if (arm <= 0)
        arm = std::max(fg.screenW, fg.screenH);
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
