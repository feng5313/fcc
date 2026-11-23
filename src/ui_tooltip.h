// ============================================================================
// 悬浮提示(hover tooltip)自动换行 #2829
//
// ImGui::SetTooltip 文本不换行，长提示会超出屏幕。uiTip 为统一替换入口：
// 文本超过 g_config.toastWidth（设置→常规→显示→「弹出提示宽度」，默认360px、
// 滑条80~800）自动换行，短文本行为与 SetTooltip 完全一致。超时自动隐藏仍由
// tooltip_gate 的全局 context hook 门控，不受本封装影响。
// ============================================================================
#pragma once

#include "config.h"
#include "imgui.h"
#include <cstdarg>

// 悬浮提示（自动换行版 ImGui::SetTooltip，#2829）
inline void uiTip(const char* fmt, ...) IM_FMTLIST(1);   // #2833：IM_FMTLIST 仅接受 1 参，多传触发 C4002
inline void uiTip(const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    if (ImGui::BeginTooltip()) {
        ImGui::PushTextWrapPos((float)g_config.toastWidth);
        ImGui::TextV(fmt, args);
        ImGui::PopTextWrapPos();
        ImGui::EndTooltip();
    }
    va_end(args);
}
