#pragma once
// ============================================================================
// input_events.h — 事件驱动键盘状态（WndProc 入队，主线程轻量分发）
//
// Win32 消息泵与主循环同线程：用 WM_KEY* 驱动状态，避免每帧
// GetAsyncKeyState 扫描全键盘 + 空闲 findActions。
// ============================================================================
#ifdef _WIN32

/// 注册 VK→GLFW 映射（启动时从 g_vkToGlfw 表填入）。
void inputRegisterVkGlfw(int vk, int glfwKey);

/// WndProc: 按键按下/抬起。isRepeat=true 表示 OS 自动重复（忽略）。
void inputOnKeyMessage(int vk, bool down, bool isRepeat);

/// WndProc: 焦点变化。失焦清空；获焦从 OS 同步电平（不造边缘）。
void inputOnFocusChanged(bool focused);

/// 当前虚拟键是否按下。
bool inputKeyDown(int vk);

/// 本帧是否出现按下边缘（不自动清除；帧末 inputClearEdges）。
bool inputKeyPressed(int vk);

/// 清除本帧 pressed/released 边缘标记。
void inputClearEdges();

/// VK→GLFW，未映射返回 -1。
int inputVkToGlfw(int vk);

/// GLFW→VK 反查，未映射返回 -1（程序化按键注入用）。
int inputGlfwToVk(int glfwKey);

/// 每帧轻量补采媒体键等可能不走 WM_KEY* 的 VK。
/// (#2925) 调用方须先验证窗口真实持有键盘焦点(GetFocus()==g_hwnd):
/// 失焦期轮询全局电平会把用户在其它应用按的媒体键误引入本程序。
void inputPollSpecialKeys();

/// (#2493) 从 GetAsyncKeyState 异步电平补造丢失的键边缘。
/// 场景: WM_KEYDOWN 被环境层截获转译(典型: TSF/IME 把字母键转成
/// VK_PROCESSKEY(0xE5), 宿主 WndProc 收不到字母 VK 本体) — 音乐/视频
/// 模式下字母快捷键全部失灵的根因。仅同步已注册映射的 VK；电平一致时
/// 零副作用。调用方必须保证窗口真实持有键盘焦点 — 消息层未置失焦标志
/// (WM_KILLFOCUS 未到)不等于有焦点: 后台启动的窗口从未获焦也永远收
/// 不到 KILLFOCUS, 须用 GetFocus()==g_hwnd 电平验证, 否则会把用户在
/// 其它应用的击键误引入本程序。
void inputResyncAsyncEdges();

#endif
