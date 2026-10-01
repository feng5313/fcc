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
void inputPollSpecialKeys();

#endif
