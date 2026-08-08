#pragma once
// ============================================================================
// fcc — 截屏工具 (Screenshot Tool)
// 命令行参数 --screen-shot 启动独立截屏模式。
// 主程序通过全局热键 (RegisterHotKey) 触发，启动 fcc.exe --screen-shot 子进程。
// 不驻留后台进程 — 热键由系统管理，按下时启动子进程，截屏完毕后退出。
//
// 功能：
//   - GDI BitBlt 截取全屏（支持多显示器虚拟桌面）
//   - 全屏置顶覆盖窗口显示截图
//   - 鼠标拖拽矩形选择区域
//   - 区域外暗化遮罩
//   - 工具栏：箭头、直线、矩形框、文字标注
//   - 保存为 PNG/JPEG / 复制到剪贴板
//   - 打开系统默认图片编辑器编辑
//   - ESC 取消
// ============================================================================
#ifdef _WIN32

#include <windows.h>
#include <string>
#include <vector>
#include <cstdint>

/// 运行截屏模式（阻塞直到用户完成/取消截屏）
/// 返回 0=成功/正常退出，非 0=错误
int runScreenshotMode();

/// 注册全局热键（在 fcc 主程序中调用）
/// hotkeyId: 热键ID（用于 WM_HOTKEY 处理）
/// vk: 虚拟键码
/// mods: 修饰键 (MOD_CONTROL|MOD_ALT|MOD_SHIFT|MOD_WIN)
/// 返回 true=注册成功
bool registerScreenshotHotkey(int hotkeyId, int vk, int mods);

/// 取消注册全局热键
void unregisterScreenshotHotkey(int hotkeyId);

/// 启动截屏子进程（fcc.exe --screen-shot）
void launchScreenshotTool();

/// 在注册表中注册全局热键字符串（安装程序调用）
/// 将热键信息写入 HKCU\Software\fcc\ScreenshotHotkey
/// 返回 true=写入成功
bool registerScreenshotHotkeyInRegistry();

/// 从注册表读取热键信息并注册（主程序启动时调用）
/// 返回 true=成功读取并注册
bool registerScreenshotHotkeyFromConfig();

/// 检查 WM_HOTKEY 消息是否是截屏热键，若是则启动截屏子进程
/// 在主窗口 WndProc 中调用
bool handleScreenshotHotkey(WPARAM wParam, LPARAM lParam);

#endif // _WIN32
