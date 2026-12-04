// ============================================================================
// fcc — WM_POINTER 统一触摸/压感笔输入实现
// 详见 pointer_input.h。所有函数仅主线程调用(WndProc与主循环同线程)。
// ============================================================================
#include "pointer_input.h"

#ifdef _WIN32

#include "image_ops.h" // breakDisplayMode
#include "log.h"       // dbgPrint
#include "photo_editor/editor.h" // editor::isEditorActive
#include "platform_time.h"       // platformGetTime
#include "platform_win32.h"      // g_hwnd / dpi
#include "desktop_wallpaper.h"   // desktopWallpaperIsActive
#include "viewer.h"              // g_viewer

#include <algorithm>
#include <cmath>

// Win8+ pointer 消息常量(主工程SDK默认目标>=Win10, 防御性兜底)
#ifndef WM_POINTERUPDATE
#define WM_POINTERUPDATE 0x0245
#define WM_POINTERDOWN 0x0246
#define WM_POINTERUP 0x0247
#define WM_POINTERENTER 0x0249
#define WM_POINTERLEAVE 0x024A
#define WM_POINTERCAPTURECHANGED 0x024C
#define WM_POINTERWHEEL 0x024E
#define WM_POINTERHWHEEL 0x024F
#endif

namespace ptrinput {

// ── 手势参数 ──
static constexpr float kTouchSlopDp = 12.f;     // 单指拖动判定位移(逻辑px)
static constexpr double kLongPressSec = 0.55;   // 长按→右键(秒)
static constexpr double kPenRejectSec = 2.0;    // 笔可见后触摸忽略窗口(防掌压)
static constexpr float kMinPinchDist = 20.f;    // 双指最小初始间距(px)
static constexpr float kMinScale = 0.05f;       // 与旧编辑器触摸缩放一致
static constexpr float kMaxScale = 32.f;

// ── 触摸手势状态机 ──
// Pending: 单指按下等待判定(tap/长按/拖动) DragL: 已注入左键拖动
// RDrag:   长按后注入右键拖动(画线框/拖质点/长按菜单语义)
// Pinch:   双指缩放平移(直接操纵视图变换, 不注入鼠标)
enum class TPhase { None, Pending, DragL, RDrag, Pinch };

struct TouchPt {
  DWORD pid;
  float x, y;
};
static TouchPt s_touch[8];
static int s_touchN = 0;
static TPhase s_phase = TPhase::None;
static float s_anchorX = 0, s_anchorY = 0; // 按下锚点(tap/长按/拖动起点)
static double s_tDown = 0;

// pinch 起始快照
static float s_pDist0 = 1, s_pScale0 = 1;
static float s_pMidX0 = 0, s_pMidY0 = 0, s_pOffX0 = 0, s_pOffY0 = 0;

// ── 延迟按钮释放: tap的UP延后一帧注入 ──
// processMouse按帧轮询GetAsyncKeyState, 同帧内DOWN+UP会丢失down边沿;
// delay计2 → 本帧不减到0, 下一帧flush, 轮询帧序: down边沿帧N, up边沿帧N+1。
static int s_pendUp = 0;     // 0=无 1=左 2=右
static int s_pendUpDelay = 0;

// ── 笔状态 ──
static bool s_penRange = false;    // 在感应范围内(hover或接触)
static bool s_penContact = false;  // 笔尖接触
static bool s_penInverted = false; // 倒置(橡皮端)
static bool s_penBtnRight = false; // 本次接触注入的按钮(barrel/倒置→右键)
static float s_pressure = 1.f;     // 平滑后0..1
static double s_lastPenT = -1e9;

// ── 注入辅助 ──
static float s_lastInjX = -1e9f, s_lastInjY = -1e9f;

static bool fgIsUs() { return GetForegroundWindow() == g_hwnd; }

static void injectMove(float x, float y) {
  if (!fgIsUs()) {
    s_lastInjX = -1e9f; // 前台切换后位置缓存失效
    return;
  }
  if (std::fabs(x - s_lastInjX) < 0.5f && std::fabs(y - s_lastInjY) < 0.5f)
    return;
  SetCursorPos((int)x, (int)y);
  s_lastInjX = x;
  s_lastInjY = y;
}

static void sendButton(bool right, bool down) {
  if (!fgIsUs())
    return;
  INPUT in = {};
  in.type = INPUT_MOUSE;
  in.mi.dwFlags = right ? (down ? MOUSEEVENTF_RIGHTDOWN : MOUSEEVENTF_RIGHTUP)
                        : (down ? MOUSEEVENTF_LEFTDOWN : MOUSEEVENTF_LEFTUP);
  // (#3049) tag: input_core据此把合成消息归因到手势设备(Pen/Touch)而非鼠标
  in.mi.dwExtraInfo = inputcore::kPtrSynthExtraInfo;
  SendInput(1, &in, sizeof(INPUT));
}

static void flushPendUp() {
  s_pendUpDelay = 0;
  if (!s_pendUp)
    return;
  int b = s_pendUp;
  s_pendUp = 0;
  sendButton(b == 2, false);
}

/// 注入按下(锚点定位): 先冲刷残留UP保证事件顺序, 再置位光标+按钮
static void injectDown(bool right, float x, float y) {
  flushPendUp();
  if (!fgIsUs())
    return;
  SetCursorPos((int)x, (int)y);
  s_lastInjX = x;
  s_lastInjY = y;
  sendButton(right, true);
}

/// 排队延迟释放(下一帧flush; 同帧重复排队保持原时序)
static void queueUp(bool right) {
  int b = right ? 2 : 1;
  if (s_pendUp && s_pendUp != b)
    flushPendUp(); // 理论不发生的按钮切换, 保序
  s_pendUp = b;
  s_pendUpDelay = 2;
}

// ── 触摸点表 ──
static int findTouch(DWORD pid) {
  for (int i = 0; i < s_touchN; i++)
    if (s_touch[i].pid == pid)
      return i;
  return -1;
}

static void addTouch(DWORD pid, float x, float y) {
  if (s_touchN >= 8 || findTouch(pid) >= 0)
    return;
  s_touch[s_touchN++] = {pid, x, y};
}

static void removeTouchAt(int i) {
  for (int j = i; j < s_touchN - 1; j++)
    s_touch[j] = s_touch[j + 1];
  s_touchN--;
}

static void cancelTouchGesture() {
  if (s_phase == TPhase::DragL)
    queueUp(false);
  else if (s_phase == TPhase::RDrag)
    queueUp(true);
  s_touchN = 0;
  s_phase = TPhase::None;
}

// ── pinch: 中点锚定缩放平移(与旧编辑器触摸缩放/滚轮的50%整数倍snap一致) ──
static void beginPinch() {
  if (s_touchN < 2)
    return;
  float x0 = s_touch[0].x, y0 = s_touch[0].y;
  float x1 = s_touch[1].x, y1 = s_touch[1].y;
  float dx = x1 - x0, dy = y1 - y0;
  s_pDist0 = std::max(std::sqrt(dx * dx + dy * dy), kMinPinchDist);
  s_pScale0 = g_viewer.scale;
  s_pMidX0 = (x0 + x1) * 0.5f;
  s_pMidY0 = (y0 + y1) * 0.5f;
  s_pOffX0 = g_viewer.offsetX;
  s_pOffY0 = g_viewer.offsetY;
  s_phase = TPhase::Pinch;
  breakDisplayMode();
  dbgPrint("[pointer] pinch begin (scale=%.3f)\n", s_pScale0);
}

static void applyPinch() {
  if (s_phase != TPhase::Pinch || s_touchN < 2)
    return;
  if (desktopWallpaperIsActive())
    return; // 桌面壁纸模式: 禁止缩放平移
  auto &v = g_viewer;
  float x0 = s_touch[0].x, y0 = s_touch[0].y;
  float x1 = s_touch[1].x, y1 = s_touch[1].y;
  float dx = x1 - x0, dy = y1 - y0;
  float dist = std::max(std::sqrt(dx * dx + dy * dy), 1.f);
  float midX = (x0 + x1) * 0.5f, midY = (y0 + y1) * 0.5f;
  float newScale =
      std::clamp(s_pScale0 * (dist / s_pDist0), kMinScale, kMaxScale);
  // 编辑器模式: 严禁跳过50%整数倍(actualZoom空间) — 与滚轮/旧触摸缩放一致
  if (editor::isEditorActive()) {
    float ratio = (v.currentNaturalW > 0 && v.baseW > 0)
                      ? (float)v.currentNaturalW / v.baseW
                      : 1.f;
    float oldZ = s_pScale0 / ratio, newZ = newScale / ratio;
    float lo = std::min(oldZ, newZ), hi = std::max(oldZ, newZ);
    float snapZ = std::ceil(lo * 2.f) * 0.5f;
    if (snapZ > lo + 0.001f && snapZ <= hi) {
      if ((newZ < oldZ && snapZ < oldZ) || (newZ > oldZ && snapZ > oldZ))
        newScale = snapZ * ratio;
    }
  }
  // 起始中点处的图像内容跟随当前中点: 缩放+平移一体, 无跳变
  float cx = v.screenW * 0.5f, cy = v.screenH * 0.5f;
  float k = newScale / s_pScale0;
  float offX = (midX - cx) - ((s_pMidX0 - cx) - s_pOffX0) * k;
  float offY = (midY - cy) - ((s_pMidY0 - cy) - s_pOffY0) * k;
  v.scale = newScale;
  v.targetScale = newScale;
  v.offsetX = offX;
  v.offsetY = offY;
  v.targetOffsetX = offX;
  v.targetOffsetY = offY;
  v.needsUpdate = true;
}

// ── 触摸指针事件 ──
static bool palmRejected() {
  double now = platformGetTime();
  return s_penRange || s_penContact || (now - s_lastPenT) < kPenRejectSec;
}

static void onTouchDown(DWORD pid, float x, float y) {
  if (palmRejected())
    return; // 笔在用: 忽略触摸(防掌压) — 仍消费消息
  addTouch(pid, x, y);
  if (s_touchN == 1) {
    s_phase = TPhase::Pending;
    s_anchorX = x;
    s_anchorY = y;
    s_tDown = platformGetTime();
  } else if (s_touchN == 2) {
    // 第二指落下: 取消已注入的单指拖动/长按等待, 进入pinch
    if (s_phase == TPhase::DragL)
      queueUp(false);
    else if (s_phase == TPhase::RDrag)
      queueUp(true);
    beginPinch();
  }
  // 3+指: 已在表中跟踪, 不改变手势(仍用前两指pinch)
}

static void onTouchUpdate(DWORD pid, float x, float y) {
  int i = findTouch(pid);
  if (i < 0)
    return;
  s_touch[i].x = x;
  s_touch[i].y = y;
  switch (s_phase) {
  case TPhase::Pending:
    if (std::sqrt((x - s_anchorX) * (x - s_anchorX) +
                  (y - s_anchorY) * (y - s_anchorY)) > dpi(kTouchSlopDp)) {
      // 越过slop→左键拖动: 按下点为锚(ImGui控件抓取/绘画起点正确),
      // 随后立即跟随当前位置(拖动起点=当前位置, 图片pan无跳变)
      injectDown(false, s_anchorX, s_anchorY);
      s_phase = TPhase::DragL;
      injectMove(x, y);
    }
    break;
  case TPhase::DragL:
  case TPhase::RDrag:
    injectMove(x, y);
    break;
  case TPhase::Pinch:
    applyPinch();
    break;
  default:
    break;
  }
}

/// up=true 正常抬起; up=false 取消(捕获丢失/指针离开, 不触发tap)
static void onTouchUp(DWORD pid, float x, float y, bool up) {
  (void)x;
  (void)y;
  int i = findTouch(pid);
  if (i < 0)
    return;
  removeTouchAt(i);
  switch (s_phase) {
  case TPhase::Pending:
    if (s_touchN == 0) {
      if (up) {
        // tap: 点击注入(UP延迟一帧保证processMouse轮询看到down边沿)
        injectDown(false, s_anchorX, s_anchorY);
        queueUp(false);
      }
      s_phase = TPhase::None;
    }
    break;
  case TPhase::DragL:
    if (s_touchN == 0) {
      queueUp(false);
      s_phase = TPhase::None;
    } else if (s_touchN >= 2) {
      beginPinch();
    } else {
      s_phase = TPhase::Pending;
      s_anchorX = s_touch[0].x;
      s_anchorY = s_touch[0].y;
      s_tDown = platformGetTime();
    }
    break;
  case TPhase::RDrag:
    if (s_touchN == 0) {
      queueUp(true);
      s_phase = TPhase::None;
    } else if (s_touchN >= 2) {
      beginPinch();
    } else {
      s_phase = TPhase::Pending;
      s_anchorX = s_touch[0].x;
      s_anchorY = s_touch[0].y;
      s_tDown = platformGetTime();
    }
    break;
  case TPhase::Pinch:
    if (s_touchN == 0) {
      s_phase = TPhase::None;
    } else if (s_touchN == 1) {
      // 剩余单指重置等待判定(重新过slop/长按, 不立即接管)
      s_phase = TPhase::Pending;
      s_anchorX = s_touch[0].x;
      s_anchorY = s_touch[0].y;
      s_tDown = platformGetTime();
    } else {
      beginPinch(); // 剩余≥2指: 重新锚定继续pinch
    }
    break;
  default:
    break;
  }
}

// ── 笔事件 ──
static float rawPressure(const POINTER_PEN_INFO &pen) {
  // pressure: 0..1024 → 0..1
  float p = pen.pressure / 1024.f;
  return std::clamp(p, 0.f, 1.f);
}

static void onPenDown(const POINTER_PEN_INFO &pen, float x, float y) {
  s_lastPenT = platformGetTime();
  s_penRange = true;
  s_penContact = true;
  s_penInverted = (pen.penFlags & PEN_FLAG_INVERTED) != 0;
  s_pressure = rawPressure(pen);
  s_penBtnRight = s_penInverted || (pen.penFlags & PEN_FLAG_BARREL) != 0;
  cancelTouchGesture(); // 笔落下优先, 取消触摸手势(防误触)
  injectDown(s_penBtnRight, x, y);
}

static void onPenUpdate(const POINTER_PEN_INFO &pen, float x, float y) {
  s_lastPenT = platformGetTime();
  s_penRange = true;
  if (pen.pointerInfo.pointerFlags & POINTER_FLAG_INCONTACT) {
    s_pressure = s_pressure * 0.4f + rawPressure(pen) * 0.6f; // 平滑防抖
    if (!s_penContact) {
      // 缺DOWN的接触(罕见): 补按下
      s_penContact = true;
      s_penBtnRight = s_penInverted || (pen.penFlags & PEN_FLAG_BARREL) != 0;
      injectDown(s_penBtnRight, x, y);
      return;
    }
    injectMove(x, y);
  } else {
    // hover: 仅移动光标
    if (s_penContact) {
      s_penContact = false;
      queueUp(s_penBtnRight); // 缺UP兜底
    }
    s_pressure = 1.f;
    injectMove(x, y);
  }
}

static void onPenUp() {
  s_penContact = false;
  s_pressure = 1.f;
  queueUp(s_penBtnRight);
}

static void onPenEnter(float x, float y) {
  s_lastPenT = platformGetTime();
  s_penRange = true;
  if (!s_penContact)
    injectMove(x, y);
}

static void onPenLeave() {
  s_penRange = false;
  if (s_penContact) {
    s_penContact = false;
    s_pressure = 1.f;
    queueUp(s_penBtnRight); // 感应范围外丢失UP的兜底
  }
}

// ============================================================================
// 公共接口
// ============================================================================

bool wndProcFilter(HWND, UINT msg, WPARAM wParam, LPARAM) {
  switch (msg) {
  case WM_POINTERDOWN:
  case WM_POINTERUP:
  case WM_POINTERUPDATE:
  case WM_POINTERENTER:
  case WM_POINTERLEAVE: {
    DWORD pid = GET_POINTERID_WPARAM(wParam);
    POINTER_INFO info;
    if (!GetPointerInfo(pid, &info)) {
      // 指针已失效(极罕见): UP消息兜底释放, 防笔/触摸状态残留
      if (msg == WM_POINTERUP) {
        if (s_penContact)
          onPenUp();
        else if (findTouch(pid) >= 0)
          onTouchUp(pid, 0.f, 0.f, false);
      }
      return true; // 无效指针: 消费, 防DefWindowProc走legacy提升
    }
    float x = (float)info.ptPixelLocation.x;
    float y = (float)info.ptPixelLocation.y;
    if (info.pointerType == PT_PEN) {
      POINTER_PEN_INFO pen;
      if (GetPointerPenInfo(pid, &pen)) {
        switch (msg) {
        case WM_POINTERDOWN:
          onPenDown(pen, x, y);
          break;
        case WM_POINTERUP:
          onPenUp();
          break;
        case WM_POINTERUPDATE:
          onPenUpdate(pen, x, y);
          break;
        case WM_POINTERENTER:
          onPenEnter(x, y);
          break;
        case WM_POINTERLEAVE:
          onPenLeave();
          break;
        }
        // (#3049) 原生笔事件上报核心: 位置+压感+倾斜(POINTER_PEN_INFO无悬停高度,
        // 距感应面距离需GetPointerInfo→Promximity域, 此处置0)
        inputcore::reportPointer(inputcore::Device::Pen, s_penContact, pid, x, y,
                                 s_penContact ? s_pressure : 0.f,
                                 (float)pen.tiltX, (float)pen.tiltY, 0.f,
                                 platformGetTime());
        inputcore::internal::notePenFlags(s_penContact, s_penRange, s_penInverted,
                                          s_pressure, platformGetTime());
      } else if (msg == WM_POINTERLEAVE || msg == WM_POINTERUP) {
        inputcore::reportPointer(inputcore::Device::Pen, false, pid, x, y, 0.f,
                                 0.f, 0.f, 0.f, platformGetTime());
      }
      return true; // 笔: 全消费, 自行合成鼠标
    }
    if (info.pointerType == PT_TOUCH) {
      switch (msg) {
      case WM_POINTERDOWN:
        onTouchDown(pid, x, y);
        break;
      case WM_POINTERUP:
        onTouchUp(pid, x, y, true);
        break;
      case WM_POINTERUPDATE:
        onTouchUpdate(pid, x, y);
        break;
      case WM_POINTERENTER:
        break; // 触摸无hover语义
      case WM_POINTERLEAVE:
        onTouchUp(pid, x, y, false);
        break;
      }
      // (#3049) 原生触点上报核心(多点位置; 触摸无压感→接触=1, 抬起=0)
      {
        bool active = (msg == WM_POINTERDOWN || msg == WM_POINTERUPDATE);
        inputcore::reportPointer(inputcore::Device::Touch, active, pid, x, y,
                                 active ? 1.f : 0.f, 0.f, 0.f, 0.f,
                                 platformGetTime());
      }
      return true; // 触摸: 全消费, 手势状态机合成鼠标
    }
    return false; // PT_MOUSE等: 不消费(未EnableMouseInPointer时不会出现)
  }
  case WM_POINTERCAPTURECHANGED: {
    DWORD pid = GET_POINTERID_WPARAM(wParam);
    POINTER_INFO info;
    if (GetPointerInfo(pid, &info)) {
      float x = (float)info.ptPixelLocation.x;
      float y = (float)info.ptPixelLocation.y;
      if (info.pointerType == PT_TOUCH)
        onTouchUp(pid, x, y, false); // 捕获丢失: 按取消处理(不触发tap)
      else if (info.pointerType == PT_PEN)
        onPenLeave();
    }
    return false; // 不消费capture changed本身
  }
  case WM_POINTERWHEEL:
  case WM_POINTERHWHEEL: {
    // 精密触摸板(PT_TOUCHPAD)滚轮: 注入真实滚轮事件,
    // 复用现有raw-input路径(插件广播/滚轮模式/缩放/切图)与ImGui滚动
    if (fgIsUs()) {
      short delta = (short)HIWORD(wParam);
      INPUT in = {};
      in.type = INPUT_MOUSE;
      in.mi.dwFlags =
          (msg == WM_POINTERWHEEL) ? MOUSEEVENTF_WHEEL : MOUSEEVENTF_HWHEEL;
      in.mi.mouseData = (DWORD)(short)delta;
      // (#3049) tag + 直接入核心: 合成滚轮不经过 raw-input, 必须显式上报,
      // 否则 input_core 的滚轮流与帧内 wheelV 查询对触摸板手势失明。
      in.mi.dwExtraInfo = inputcore::kPtrSynthExtraInfo;
      SendInput(1, &in, sizeof(INPUT));
      inputcore::onRawMouseWheel(
          (msg == WM_POINTERWHEEL) ? (float)delta / (float)WHEEL_DELTA : 0.0f,
          (msg == WM_POINTERHWHEEL) ? (float)delta / (float)WHEEL_DELTA : 0.0f,
          platformGetTime());
      return true;
    }
    return false;
  }
  default:
    return false;
  }
}

void frameTick(double curTime) {
  // 1) 延迟释放: delay计2(排队帧-1, 冲刷帧-1→0), 保证down/up分落两帧
  if (s_pendUpDelay > 0) {
    s_pendUpDelay--;
    if (s_pendUpDelay == 0)
      flushPendUp();
  }
  // 2) 长按: 单指静止超过阈值→右键按下(按住拖动=右键拖: 画线框/拖质点)
  if (s_phase == TPhase::Pending && s_touchN == 1) {
    if (curTime - s_tDown >= kLongPressSec) {
      injectDown(true, s_anchorX, s_anchorY);
      s_phase = TPhase::RDrag;
      // 锚点按下, 下一帧起跟随当前位置(与拖动起点语义一致)
    }
  }
}

bool penInContact() { return s_penContact; }

float penPressure() { return s_penContact ? s_pressure : 1.f; }

bool penInverted() { return s_penContact && s_penInverted; }

bool penInRange() { return s_penRange; }

int activeTouchCount() { return s_touchN; }

inputcore::Device gestureDevice() {
  if (s_penContact)
    return inputcore::Device::Pen;
  if (s_touchN > 0)
    return inputcore::Device::Touch;
  return inputcore::Device::Mouse;
}

} // namespace ptrinput

#endif // _WIN32
