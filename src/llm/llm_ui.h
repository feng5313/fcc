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

// AI助手对话输入框是否持有键盘焦点(含running只读态):
// input_handler据此拦截文本编辑类按键不透传全局keybind
bool isInputFocused();

// 面板是否消费该按键(GLFW键码+BIND_MOD位mods, 同getCurrentMods格式
// CTRL=1 SHIFT=2 ALT=4): 仅面板自身处理的按键返回true(Esc关窗/打字
// 字符/编辑导航/历史键控/输入框快捷键); 其余按键(如Ctrl+I切换面板/
// F5/F11等面板不处理的热键)返回false → input_handler透传给全局
// keybind主流程处理
bool consumesKey(int glfwKey, int mods);

} // namespace llm
