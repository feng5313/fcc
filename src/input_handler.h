#pragma once
// ============================================================================
// fcc — 输入处理：GLFW 回调 + Win32 原始输入轮询
// ============================================================================
#include <string>
#include <utility>
#include <vector>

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

/// 调试标志（从命令行设置，主循环读取）
extern bool g_noExit;  // --no-exit: 不自动退出
extern int g_debugExitSec; // --exit-sec N>0: 调试/自动测试模式(旁路驻留门, 允许后台键盘注入)

/// 确保VK→GLFW键码映射表已注册(幂等, 首次调用注册)。WARP先行期键盘
/// 查键位表(inputVkToGlfw)前必须调用 — 否则表空恒-1(#2345按键无反应根因)。
void inputEnsureVkMap();

/// 视频截帧 — 保存当前视频帧到用户图片目录（或自定义目录）
void saveVideoFrame();

/// (#2920) 自动化测试: 模拟右键画线框完整链路(屏幕坐标点列, 主线程执行) —
/// editorCurveDrawnWithRmb=true → startDrawing → 逐点sampleDrawPoint →
/// finalizeOverlayDrawing(与真实右键input_handler 4509链同一组函数, RPC驱动)
void inputSimRmbDraw(const std::vector<std::pair<float, float>>& screenPts);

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

/// 设置"允许多开"(config.allowMultiInstance)并立即生效：
/// 开=本实例即刻转驻留(速退关)，与新实例驻留启动互不击杀（并存）；
/// 关=严格单实例，立即终止其他同路径实例（壁纸/截屏/插件忙碌受保护）。
/// 与 main_dx11 启动单实例检查语义一致。调用方负责写 config+保存。
void applyMultiInstanceMode(bool on);

// ============================================================================
// 编程式UI动作通道 — 所有模式所有UI功能的远程调用入口
// 键盘路径与编程路径(debug-server /lua /rpc ui域、fcc.action)共用同一分发链
// dispatchUIAction, 保证远程调用与真实按键行为完全一致。
// ============================================================================
/// 动作名是否已注册（内置keybind action + 插件注册action）。任意线程安全。
bool isKnownUIAction(const std::string& action);
/// 投递动作到主线程队列（下一帧pump执行，异步）。任意线程安全。
void queueUIAction(const std::string& action);
/// 主线程每帧消费队列（processKeyboard顶部调用，位于全部键盘门卫之前）。
void pumpUIActions();
/// 主线程立即执行一个动作并等待完成（同步）。未知动作返回false。仅主线程。
bool executeUIActionNow(const std::string& action);

// ============================================================================
// #2220 Esc统一关闭链 — 替代旧ESC名单if-else链(风主钦定语义:
// Esc明确先关闭ImGui界面; 没有弹出ImGui时才退出程序)
// ============================================================================
/// 关闭当前打开的ImGui UI: ①ImGui弹窗族(右键菜单/下拉框/确认框,含嵌套,
/// 帧内统一关闭) ②owner面板(设置/物理参数/曲线物理/关联提示/崩溃报告/
/// 粒子/天气/性能,各自专属关闭) ③其余独立面板无统一关闭入口(不退出兜底)。
/// 返回true=本轮关闭/存在打开的UI(该次Esc不应退出)。仅主线程。
bool escCloseImGuiUI();
/// 请求下一ImGui帧关闭全部弹窗(输入线程安全置标志)。
void requestCloseImGuiPopups();
/// 每帧ImGui::NewFrame()后立即调用: 消费弹窗关闭请求(必须处于ImGui帧内,
/// 所有BeginPopup之前 → 当帧即关)。
void consumeCloseImGuiPopupsRequest();

/// (#2220) ImGui 独立面板/弹窗(右键菜单/下拉框/模态框)是否打开 — 主循环
/// 休眠判定用: 弹窗是活动 UI, 其 hover/点击依赖渲染帧消费 ImGui 事件队列
/// (消息泵只入队不消费); 休眠 = renderFrame 停 = NewFrame 停 = 事件停滞
/// → 菜单点击无反应/迟一拍执行("第二次点击才执行第一次的操作")/hover 死
/// ("鼠标卡死"感; 键盘走 keybind 系统不受影响)。仅主线程。
bool anyPanelOrPopupOpen();

// ============================================================================
// (#2880) 线框控制点鼠标归位 — 看图/编辑模式统一(锚点屏幕坐标与
// SetCursorPos同系, 转换同#2735滚轮缩放吸附)
// ============================================================================
/// 鼠标归位到线框指定控制点的当前屏幕位置(索引无效/图未加载则不动)。
void warpCursorToCurveAnchor(int curveIdx, int anchorIdx);
/// 删除控制点并鼠标吸附: 删除成功且线框未整条删除时, 移到该线框剩余
/// 控制点中离被删点最近的一个(≤2锚点路径整条删除线框时不移动)。
/// 返回值=deleteControlPoint结果。
bool deleteCtrlPointWarpCursor(int curveIdx, int anchorIdx);
