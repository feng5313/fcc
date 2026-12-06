// ============================================================================
// watchdog_ui.cpp — 看门狗 UI (#9707/#9711; #2719 P1 引擎化迁移试点)
//   * WatchdogBadgeNode : engine::UiCustomWidget — "后台线程卡死"提示 badge,
//     前景绘制层(ForegroundDrawList, 不被面板遮挡), 挂 "/world/ui/watchdog"
//     经 engine::uiDrawAll 每帧绘制; 原 renderWatchdogOverlay() 退役。
//   * busy::draw 同款外观(PushFont 尺寸感知 16px + 黑底圆角 + 图片内容矩形
//     左下角锚定/视频回退屏幕左下角), hover 变色, 点击 →
//     crashrep::openStallReport() 重载 pending.flag 并打开崩溃报告窗
//     (MAP 符号化 callstack + 提交 GitHub, #9711)。
//   * 引擎化收益: badge 即节点 — lua/env 可读写 visible、订阅 changed、
//     树寻址 "/world/ui/watchdog" 零新代码(debug-server /env 直查)。
// ============================================================================
#include "watchdog.h"
#include "crash_report.h"
#include "viewer.h"
#include "platform_win32.h"
#include "log.h"
#include "self_installer.h"  // g_installerMode: 安装程序版不弹卡死窗(#10892)

#include <imgui.h>
#include <string>

#include "engine/ui_node.h"
#include "engine/world_tree.h"

namespace {

bool s_badgeShown = false;   // badge 当前占用图片左下角(同位徽标让位判定)

class WatchdogBadgeNode : public engine::UiCustomWidget {
public:
    const char* className() const override { return "WatchdogBadge"; }

    void onDraw(engine::UiContext&) override {
        // #10892 安装程序版: 不显示卡死提示badge(其点击会弹报告窗, 一并禁用)
        if (selfinst::g_installerMode) { s_badgeShown = false; return; }
        if (watchdog::consumeStallEvent()) {
            summary_ = watchdog::consumeStallHint();
            if (!summary_.empty())
                LOGI("[watchdog] 卡死提示: %s\n", summary_.c_str());
        }
        s_badgeShown = !summary_.empty();   // 占用图片左下角(同位徽标让位)
        if (summary_.empty()) return;

        const auto& v = g_viewer;
        ImGuiIO& io = ImGui::GetIO();
        ImFont* font = ImGui::GetFont();
        if (!font) return;
        ImDrawList* dl = ImGui::GetForegroundDrawList();

        // 字号: DisplaySize 逻辑空间单位(3840 宽逻辑 → 实际 RT 等比缩放;
        // PushFont(nullptr,16) 动态字号在本 atlas 异常不渲染 — 用 raw AddText)
        const float fontPx = 30.0f;
        const float pad = fontPx * 0.35f;
        std::string full = summary_ + " — 点击查看";  // 当前字体无⚠字形
        const char* text = full.c_str();
        ImVec2 ts = font->CalcTextSizeA(fontPx, FLT_MAX, 0.0f, text);
        float boxW = ts.x + pad * 2.0f;
        float boxH = ts.y + pad * 2.0f;

        // 锚点: 图片内容矩形左下角(busy/pay badge 同款); 视频模式 dims 未载
        // 时回退屏幕左下角
        float ax, ay;
        if (v.dimsLoaded && v.baseW > 0 && v.baseH > 0) {
            float cx = v.screenW * 0.5f + v.offsetX;
            float cy = v.screenH * 0.5f + v.offsetY;
            float hw = v.baseW * v.scale * 0.5f;
            float hh = v.baseH * v.scale * 0.5f;
            if (v.isRotated90()) {
                float tmp = hw;
                hw = hh;
                hh = tmp;
            }
            ax = cx - hw;
            ay = cy + hh;
        } else {
            ax = 0.0f;
            ay = v.screenH;
        }
        float x = ax + 8.0f;
        float y = ay - boxH - 8.0f;
        // 钳制到屏幕可见区域
        if (x < 4.0f) x = 4.0f;
        if (y < 4.0f) y = 4.0f;
        if (x + boxW > v.screenW - 4.0f) x = v.screenW - 4.0f - boxW;
        if (y + boxH > v.screenH - 4.0f) y = v.screenH - 4.0f - boxH;

        bool hov = io.MousePos.x >= x && io.MousePos.x < x + boxW &&
                   io.MousePos.y >= y && io.MousePos.y < y + boxH;
        // 黑底圆角 + 橙红字(hover 变黄)
        dl->AddRectFilled(ImVec2(x, y), ImVec2(x + boxW, y + boxH),
                          IM_COL32(0, 0, 0, 200), 4.0f);
        dl->AddText(font, fontPx, ImVec2(x + pad, y + pad),
                    hov ? IM_COL32(255, 220, 0, 255) : IM_COL32(255, 120, 80, 255),
                    text);

        // 点击: 打开崩溃报告窗(重载 pending.flag 报告)并消除提示
        if (hov && io.MouseClicked[0]) {
            crashrep::openStallReport();
            summary_.clear();
            s_badgeShown = false;   // 立即释放角落(同帧让 busy/关于徽标可占用)
        }
    }

private:
    std::string summary_;   // 提示短句("线程名 卡死 N.Ns"); 空=无提示
};

}  // namespace

engine::Node* ensureWatchdogBadgeNode() {
    engine::Node* uiRoot = engine::WorldTree::get().find("/world/ui");
    if (!uiRoot) return nullptr;
    if (engine::Node* ex = uiRoot->findChild("watchdog")) return ex;
    auto* n = new WatchdogBadgeNode();
    n->name = "watchdog";
    uiRoot->addChild(n);
    return n;
}

namespace watchdog {
bool stallBadgeVisible() { return s_badgeShown; }
}  // namespace watchdog
