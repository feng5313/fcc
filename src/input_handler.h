#pragma once
// ============================================================================
// fcc — 输入处理：GLFW 回调 + Win32 原始输入轮询
// ============================================================================

// 注册 GLFW 输入回调
void registerInputCallbacks();

/// 处理 Win32 原始鼠标滚轮输入。
/// 必须在 glfwPollEvents() 之前调用——GLFW 会吞掉 WM_INPUT 消息。
void processRawInput();

/// 处理 Win32 键盘/鼠标。可选填充分项耗时（秒）。
struct Win32InputBreakdown {
  double cursorSec = 0;  // GetCursorPos / hit / WindowFromPoint / cursor hide
  double kbMouseSec = 0; // keyboard dispatch + mouse buttons / drag
};
void processWin32Input(double curTime, Win32InputBreakdown *out = nullptr);

/// 测试标志（从命令行设置，主循环读取）
extern bool g_testAll;
extern bool g_testAllMode;
extern bool g_autoTest;
extern bool g_testDragMode;
extern bool g_logPositions;
extern bool g_noExit;

/// 设置从解析的命令行标志
void setTestFlags(bool testAll, bool testDragMode, bool logPositions, bool noExit);

/// 视频截帧 — 保存当前视频帧到用户图片目录（或自定义目录）
void saveVideoFrame();

// ============================================================================
// 速退模式公共接口（统一入口，消除分散在各文件中的重复代码）
// residentMode=true → 速退关闭（驻留）；residentMode=false → 速退开启
// ============================================================================
/// 设置速退模式（同步 viewer 状态 + 平台窗口属性）
void applyResidentMode(bool enabled);

/// 切换线框编辑模式（含速退模式 save/restore + toast 提示）
void toggleOverlayWithResident();

/// 切换速退模式（含音乐模式保护：音乐模式下不允许关闭）
void toggleResidentMode();
