// ============================================================================
// fcc Settings UI — Right-click menu + Settings window
// Based on ImGui. Config changes are immediate. Persisted to fcc.json.
// ============================================================================
#pragma once
#include "config.h"
#include <string>

// Initialize settings system (loads fcc.json if exists)
void settingsInit(const std::string& exeDir);

// FPS 模式: 0=垂直同步(绿), 1=帧率上限180(蓝), 2=无限制(橙)
// 根据 fpsMode 设置 g_config.vsync 和 g_config.maxFps
void applyFpsMode(int mode);

// Save settings to fcc.json — #1631 P4: 轻量置脏，实际写盘由 settingsTick()
// 500ms 节流合并驱动（每帧调用一次）。需要立即落盘用 settingsSaveNow()。
void settingsSave();

// 真正的全量写盘（原 settingsSave 语义：粒子 preset + keybindings + pretty-print）
void settingsSaveNow();

// 每帧 tick：脏且距上次落盘 ≥500ms 才写盘（主循环/设置窗口帧末调用）。
// 返回 true 表示本帧执行了写盘。
bool settingsTick();

// Flush dirty config to disk (for instant exit before ExitProcess)
void settingsFlushPending();

/// 刷盘（最多 waitMs）后立刻结束进程，退出码 exitCode。不返回。
/// 必须用此函数退出：TerminateProcess 避免 DLL_PROCESS_DETACH 卡死。
[[noreturn]] void fccForceExitNow(int exitCode = 0, int waitMs = 400);

// Render right-click context menu (call inside ImGui frame)
// Returns true if a menu item was clicked (consumes the right-click)
void renderContextMenu();

// Render settings window (call inside ImGui frame, after main window End)
void renderSettingsWindow();

// Check if settings window is open
bool isSettingsOpen();

// Check if a point (screen coordinates) is inside the settings window
bool isPointInSettingsWindow(float x, float y);

// Check if settings window rect is valid (has been rendered at least once)
bool isSettingsWinValid();

// Get settings window screen rect (left, top, right, bottom)
// Returns true if valid, false otherwise
bool getSettingsWindowRect(float& left, float& top, float& right, float& bottom);

// Open/close settings window
void openSettings();
void closeSettings();

// Toggle settings window
void toggleSettings();

// Open settings window to a specific tab (0=General, 1=Physics, 2=Input, 3=Plugins)
void openSettingsToTab(int tab);

// Toggle keybind (Input) settings tab: close if already on that tab, else open/switch to it
void toggleKeybindSettings();
bool isKeybindSettingsOpen();

// Returns true if mouse/keyboard should be consumed by settings UI
bool settingsConsumesInput();

// Get the path to fcc.json (for cleanup in tests)
std::string settingsJsonPath();

// Returns true if the right-click context menu popup is currently open
bool isContextMenuOpen();

// Save current image curves/physics/rotation into file metadata (or .fcc.json for embedded)
// Returns true on success. Caller should show toast.
bool saveCurrentToFileMetadata();

// ---- 物理参数窗口 (per-image) ----
void openPhysicsParams();
void closePhysicsParams();
void togglePhysicsParams();
bool isPhysicsParamsOpen();
bool isPointInPhysicsParamsWindow(float x, float y);
bool getPhysicsParamsWindowRect(float &left, float &top, float &right, float &bottom);
bool isPhysicsParamsWinValid();
void renderPhysicsParamsWindow();

// ---- 线框独立物理参数窗口 (per-curve) ----
void openCurvePhysicsParams(int curveIdx);
void closeCurvePhysicsParams();
// Toggle: same curve → close; different/closed → open for curveIdx
void toggleCurvePhysicsParams(int curveIdx);
bool isCurvePhysicsOpen();
int curvePhysicsCurveIdx();
bool isPointInCurvePhysicsWindow(float x, float y);
bool getCurvePhysicsWindowRect(float &left, float &top, float &right, float &bottom);
void renderCurvePhysicsWindow();

// External flag: set by input handler when right-click is detected
// (used to trigger context menu)
extern bool g_contextMenuTriggered;
extern float g_contextMenuX, g_contextMenuY;
extern bool g_contextMenuOnCtrlPt; // 右键在控制点上触发 → 精简菜单
extern int g_contextMenuCtrlPtCurve; // 右键菜单触发时控制点所属曲线索引(-1=不在控制点上)
extern int g_contextMenuCtrlPtAnchor; // 右键菜单触发时控制点的锚点索引(-1=不在控制点上)

// ---- 首次启动文件关联提示窗口 ----
// 参照设置窗口的独立 ImGui 窗口（非 modal popup）
void renderAssocPrompt();
void checkAssocPromptOnStartup();
bool isAssocPromptOpen();
void closeAssocPrompt();
bool isPointInAssocPrompt(float x, float y);
bool getAssocPromptRect(float& left, float& top, float& right, float& bottom);

// ---- 渐进式提示 (toast hint) ----
// 受频率限制的toast提示：每5分钟最多1次，总共最多maxCount次。
// 提示次数持久化到 fcc.json。返回 true 表示本次弹出了toast。
bool tryShowHintToast(const std::string& hintKey, const std::string& text,
                      int maxCount = 5, double cooldownSec = 300.0);
