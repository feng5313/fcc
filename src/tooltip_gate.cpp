// ============================================================================
// 悬浮提示(hover tooltip)自动隐藏门控 #2621 — 实现见 tooltip_gate.h
// ============================================================================
#include "tooltip_gate.h"

#include "config.h"
#include "imgui.h"
#include "imgui_internal.h"  // ImGuiContext/Hook/SetWindowHiddenAndSkipItemsForCurrentFrame

namespace {

// 无 item id 的 tooltip（自绘区域 IsWindowHovered 触发）会话切换阈值：
// 鼠标位移超过 8px 视为重新 hover（有 id 的 item 直接按 HoveredId 切换）
constexpr float kMouseMoveSqThreshold = 64.0f;  // 8px^2

double   s_showStart   = -1.0;                  // 当前 tooltip 连续显示起始时刻(-1=未显示)
ImGuiID  s_hoverKey    = 0;                     // 会话 key：hover 的 item id
ImVec2   s_mouseAnchor(-1.0f, -1.0f);           // 会话起始鼠标位置(key==0 时位移重置用)

void TooltipGateHook(ImGuiContext*, ImGuiContextHook*) {
    ImGuiContext& g = *GImGui;
    ImGuiWindow* tip = g.TooltipPreviousWindow;
    // 拖拽 tooltip 是拖拽操作的跟随反馈（非悬浮提示），不参与超时隐藏
    if (!tip || g.DragDropWithinSource || g.DragDropWithinTarget) {
        s_showStart = -1.0;
        s_hoverKey = 0;
        return;
    }

    const ImGuiID key = g.HoveredId;  // 帧末已是本帧最终 hover item
    // 会话切换：首次显示 / hover 目标变化 / 无 id 时鼠标明显移动
    bool newSession = (s_showStart < 0.0) || (key != s_hoverKey);
    if (!newSession && key == 0) {
        const float dx = g.IO.MousePos.x - s_mouseAnchor.x;
        const float dy = g.IO.MousePos.y - s_mouseAnchor.y;
        if (dx * dx + dy * dy > kMouseMoveSqThreshold)
            newSession = true;
    }
    if (newSession) {
        s_hoverKey = key;
        s_mouseAnchor = g.IO.MousePos;
        s_showStart = g.Time;
        return;  // 会话首帧不隐藏
    }
    if (g.Time - s_showStart >= (double)g_config.toastDuration)
        ImGui::SetWindowHiddenAndSkipItemsForCurrentFrame(tip);
}

}  // namespace

void tooltipGateInstall() {
    ImGuiContextHook hook{};
    hook.Type = ImGuiContextHookType_EndFramePre;
    hook.Callback = &TooltipGateHook;
    ImGui::AddContextHook(ImGui::GetCurrentContext(), &hook);
}
