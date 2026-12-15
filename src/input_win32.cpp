// ============================================================================
// input_win32.cpp — Win32 消息 → input_core 原子事件接线层 (#3049)
//
// 接线点:
//   WndProc(main_dx11.cpp)      → onWinMessage()  (先于ImGui后端handler)
//   WM_INPUT原始滚轮(processRawInput) → onRawMouseWheel()
//   WM_SETFOCUS/KILLFOCUS       → onFocusChanged()
//   pointer_input(WM_POINTER手势状态机) → reportPointer()/kPtrSynthExtraInfo
//
// 去重原则: pointer_input 用 SendInput 合成鼠标输入喂 ImGui/现有鼠标路径, 其
// dwExtraInfo=kPtrSynthExtraInfo; 本层跳过这些合成消息(否则同一手势被计两次),
// 手势真值来自 reportPointer(带压感/倾斜)。滚轮真值取 WM_INPUT 原始流(与现
// processRawInput同源), WM_MOUSEWHEEL 仅供 ImGui, 不进核心累加(防双计)。
// ============================================================================
#include "input_core.h"

#include <windows.h>

#include <cmath>

#include "log.h"
#include "platform_time.h"  // platformGetTime(事件时刻基准)
#include "pointer_input.h"  // ptrinput::gestureDevice() 合成消息设备归因

namespace inputcore {

const ULONG_PTR kPtrSynthExtraInfo = 0xFCC0DEADULL;

namespace {

// 客户区坐标 → 屏幕坐标(与GetCursorPos同系; fcc主窗为全屏无边框, 仍显式换算)
void clientToScreen(HWND hWnd, int cx, int cy, POINT *out) {
  POINT p{cx, cy};
  ::ClientToScreen(hWnd, &p);
  *out = p;
}

bool isSynthPointerMsg() { return GetMessageExtraInfo() == kPtrSynthExtraInfo; }

}  // namespace

bool onWinMessage(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
  double now = platformGetTime();
  // (#3452) editor RPC注入消息在lParam bit32打kInjectTag(1<<32)标记。
  // noteMouseButton的injected标志须承接该标记: reconcileMouseLevels对
  // injected按压跳过物理电平对账(否则合成按压被GetAsyncKeyState=up立即清除,
  // 按住态不持久→右键菜单down沿/长按/拖拽等跨帧交互失效)。物理消息bit32=0。
  const bool injected = (lParam & (1ll << 32)) != 0;
  switch (msg) {
    case WM_LBUTTONDOWN:
    case WM_RBUTTONDOWN:
    case WM_MBUTTONDOWN:
    case WM_XBUTTONDOWN:
    case WM_LBUTTONDBLCLK:
    case WM_RBUTTONDBLCLK:
    case WM_MBUTTONDBLCLK:
    case WM_XBUTTONDBLCLK: {
      // pointer_input 合成消息(触摸/笔手势)归因到真实手势设备, 不当鼠标事件;
      // ImGui 仍照旧收到该消息。
      Device dev = isSynthPointerMsg() ? ptrinput::gestureDevice() : Device::Mouse;
      int vk = VK_LBUTTON;
      if (msg == WM_RBUTTONDOWN || msg == WM_RBUTTONDBLCLK) vk = VK_RBUTTON;
      else if (msg == WM_MBUTTONDOWN || msg == WM_MBUTTONDBLCLK) vk = VK_MBUTTON;
      else if (msg == WM_XBUTTONDOWN || msg == WM_XBUTTONDBLCLK)
        vk = (LOWORD(wParam) == XBUTTON1) ? VK_XBUTTON1 : VK_XBUTTON2;
      POINT sp;
      clientToScreen(hWnd, (int)(short)LOWORD(lParam), (int)(short)HIWORD(lParam), &sp);
      internal::noteMouseButton(vk, true, (float)sp.x, (float)sp.y, now, injected, dev);
      return false;  // 不消费: ImGui/现有链路仍需该消息
    }
    case WM_LBUTTONUP:
    case WM_RBUTTONUP:
    case WM_MBUTTONUP:
    case WM_XBUTTONUP: {
      Device dev = isSynthPointerMsg() ? ptrinput::gestureDevice() : Device::Mouse;
      int vk = VK_LBUTTON;
      if (msg == WM_RBUTTONUP) vk = VK_RBUTTON;
      else if (msg == WM_MBUTTONUP) vk = VK_MBUTTON;
      else if (msg == WM_XBUTTONUP) vk = (LOWORD(wParam) == XBUTTON1) ? VK_XBUTTON1 : VK_XBUTTON2;
      POINT sp;
      clientToScreen(hWnd, (int)(short)LOWORD(lParam), (int)(short)HIWORD(lParam), &sp);
      internal::noteMouseButton(vk, false, (float)sp.x, (float)sp.y, now, injected, dev);
      return false;
    }
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN: {
      internal::noteKeyPress((int)wParam, true, (lParam & (1 << 30)) != 0, now, false);
      return false;
    }
    case WM_KEYUP:
    case WM_SYSKEYUP: {
      internal::noteKeyPress((int)wParam, false, false, now, false);
      return false;
    }
    default:
      return false;
  }
}

void onRawMouseWheel(float stepsV, float stepsH, double now) {
  internal::noteWheel(stepsV, stepsH, now);
}

void onFocusChanged(bool focused) {
  double now = platformGetTime();
  internal::noteFocus(focused, now);
  if (!focused) {
    // 失焦: 全部电平归零(不造边沿语义事件以外的残留), 防跨窗口幽灵按住态
    for (int vk : {VK_LBUTTON, VK_RBUTTON, VK_MBUTTON, VK_XBUTTON1, VK_XBUTTON2})
      if (mouseDown(vk)) internal::noteMouseButton(vk, false, cursorX(), cursorY(), now, false);
    internal::clearKeyLevels();  // 键盘同样归零(WM_KEYUP失焦后可能不到达)
    return;
  }
  internal::syncKeyboardLevels(now);  // 获焦: 同步系统电平(不造边沿)
}

void reportPointer(Device dev, bool down, uint32_t id, float x, float y,
                   float pressure, float tiltX, float tiltY, float distance, double now) {
  // 触点/笔槽位与压感真值记录(查询层)。按钮语义手势由 pointer_input 合成的
  // 鼠标消息提供(带 kPtrSynthExtraInfo tag → 按 ptrinput::gestureDevice() 归因),
  // 此处不驱动按钮状态机, 防同一手势计两次。
  internal::notePointerSlot(dev, id, down, x, y, pressure, tiltX, tiltY, distance, now);
  Event ev;
  ev.type = down ? EvType::PointerDown : EvType::PointerUp;
  ev.device = dev;
  ev.pointerId = id;
  ev.x = x; ev.y = y; ev.pressure = pressure;
  ev.tiltX = tiltX; ev.tiltY = tiltY; ev.distance = distance;
  ev.time = now;
  internal::dispatchEvent(ev);
}

// ---- 电平对账: 消息丢失兜底(捕获丢失/焦点切换/系统弹窗抢占) --------------
// 只补「物理已松而核心仍按下」的鼠标键(单向): 补发抬起沿, 避免拖拽永不结束。
void reconcileMouseLevels(double now) {
  for (int vk : {VK_LBUTTON, VK_RBUTTON, VK_MBUTTON, VK_XBUTTON1, VK_XBUTTON2}) {
    if (!mouseDown(vk)) continue;
    // 注入按压(RPC/自动化驱动)不受物理电平影响: 对账会立刻把它当成已松开
    if (internal::isButtonInjected(vk)) continue;
    if ((GetAsyncKeyState(vk) & 0x8000) == 0) {
      POINT p;
      GetCursorPos(&p);
      internal::noteMouseButton(vk, false, (float)p.x, (float)p.y, now, false);
      LOGD("[input] 电平对账补发抬起沿 vk=%d\n", vk);
    }
  }
}

}  // namespace inputcore
