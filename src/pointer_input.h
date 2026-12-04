#pragma once
// ============================================================================
// fcc — WM_POINTER 统一触摸/压感笔输入 (Win8+, DX11主窗口)
//
// 触摸(PT_TOUCH): 手势状态机 — 单指拖动/tap点击/长按右键/双指pinch缩放平移;
//                 通过 SetCursorPos+SendInput 合成真实鼠标输入, 看图/预览条/
//                 线框编辑/图片编辑全部现有鼠标路径零改动生效
// 压感笔(PT_PEN): hover移动光标 / 接触=左键 / barrel+倒置=右键 / 压感全局暴露;
//                 笔在感应范围时忽略触摸(防掌压)
// 精密触摸板(PT_TOUCHPAD): WM_POINTERWHEEL/HWHEEL → 注入滚轮走现有raw-input路径
// ============================================================================
#ifdef _WIN32

#include <windows.h>

#include "input_core.h"  // (#3049) Device枚举 + reportPointer + 合成消息tag

namespace ptrinput {

/// (#3049) 当前合成鼠标输入的归属设备(笔接触=Pen; 有触点=Touch; 否则Mouse)。
/// input_core 据 dwExtraInfo tag 把合成消息归因到真实手势设备。
inputcore::Device gestureDevice();

/// WndProc 过滤器: 处理 WM_POINTER 族消息。返回 true=已消费(勿传 DefWindowProc,
/// 否则系统做 legacy 鼠标提升与我们注入的合成输入重复)。仅主线程。
bool wndProcFilter(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

/// 主循环每帧调用(消息泵之后): 延迟按钮释放注入 / 长按计时。仅主线程。
void frameTick(double curTime);

/// 压感笔笔尖接触中
bool penInContact();
/// 平滑后压感 0..1 (非笔接触返回 1.0 — 触摸/鼠标=满压)
float penPressure();
/// 压感笔倒置(橡皮端)且接触中
bool penInverted();
/// 压感笔在感应范围内(hover或接触)
bool penInRange();
/// 当前活动触摸点数(诊断)
int activeTouchCount();

} // namespace ptrinput

#endif // _WIN32
