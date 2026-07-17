#pragma once
// ============================================================================
// fcc — 输入处理：GLFW 回调 + Win32 原始输入轮询
// ============================================================================

// 注册 GLFW 输入回调
void registerInputCallbacks();

/// 处理 Win32 原始鼠标滚轮输入。
/// 必须在 glfwPollEvents() 之前调用——GLFW 会吞掉 WM_INPUT 消息。
void processRawInput();

/// 处理 Win32 键盘/鼠标轮询。
/// 在 Windows 主循环中 glfwPollEvents() 之后调用。
void processWin32Input(double curTime);

/// 测试标志（从命令行设置，主循环读取）
extern bool g_testAll;
extern bool g_testAllMode;
extern bool g_testDragMode;
extern bool g_logPositions;
extern bool g_noExit;

/// 设置从解析的命令行标志
void setTestFlags(bool testAll, bool testDragMode, bool logPositions, bool noExit);

/// 视频截帧 — 保存当前视频帧到用户图片目录（或自定义目录）
void saveVideoFrame();
