#pragma once
// ============================================================================
// llm_ui.h — AI助手交互窗口(L键开关)
//
// 开窗时自动确保 debug-server 运行(截图工具/远程调试可用)+统一日志开启。
// renderer.cpp renderFrame 在 ImGui 阶段调用 renderChatWindow()。
// ============================================================================
namespace llm {

// L键/UI动作入口: 切换窗口(开→确保debug-server+日志)
void toggleChatWindow();
void setChatWindowOpen(bool open);
bool isChatWindowOpen();

// renderer.cpp 每帧调用(内部自行判断开关)
void renderChatWindow();

// 选择文本模式下multiline是否持有键盘焦点(input_handler据此拦截
// Ctrl+C/Ctrl+A 不透传全局keybind, 同热重载报错窗口语义)
bool isTextSelectFocused();

} // namespace llm
