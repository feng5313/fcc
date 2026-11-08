// ============================================================================
// 悬浮提示(hover tooltip)自动隐藏门控 #2621
//
// 所有 ImGui 悬浮 tooltip 连续显示超过 g_config.toastDuration 秒后自动
// 消失（鼠标移开或换 hover 目标后重新计时出现），与「弹出提示时长」
// 设置联动。实现为 ImGuiContextHookType_EndFramePre context hook：
//   - 每帧 UI 构建完毕、EndFrame/Render 之前回调，全局拦截本帧 tooltip
//     窗口（g.TooltipPreviousWindow），零侵入所有 SetTooltip/BeginTooltip
//     调用点（含主程序与截图工具独立 context）。
//   - 超时用 imgui 内部同款 SetWindowHiddenAndSkipItemsForCurrentFrame()
//     隐藏（BeginTooltipEx 覆盖旧 tooltip 即用此机制），只影响当帧渲染，
//     下一帧窗口 Begin 时自动恢复，不破坏任何窗口状态。
// ============================================================================
#pragma once

// 在 ImGui::CreateContext() 之后调用一次，注册 tooltip 自动隐藏 hook。
// 每个 ImGui context（主程序、截图工具等）各调用一次。
void tooltipGateInstall();
