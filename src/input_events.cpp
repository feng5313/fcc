// ============================================================================
// input_events.cpp — WndProc 驱动的键盘状态（主线程轻量分发）
// ============================================================================
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include "input_events.h"
#include <cstdint>
#include <cstring>
#include <windows.h>

namespace {

bool s_vkDown[256] = {};
uint8_t s_vkPressed[256] = {};
uint8_t s_vkReleased[256] = {};

// glfw key for each VK (-1 = unmapped). Filled lazily from caller table.
int s_vkToGlfw[256];
bool s_mapInit = false;

void ensureMapInit() {
  if (s_mapInit)
    return;
  for (int i = 0; i < 256; i++)
    s_vkToGlfw[i] = -1;
  s_mapInit = true;
}

void setDown(int vk, bool down) {
  if (vk < 0 || vk > 255)
    return;
  if (down) {
    if (!s_vkDown[vk])
      s_vkPressed[vk] = 1;
    s_vkDown[vk] = true;
  } else {
    if (s_vkDown[vk])
      s_vkReleased[vk] = 1;
    s_vkDown[vk] = false;
  }
}

void mapLeftRight(int vk, bool down) {
  setDown(vk, down);
  // Collapse left/right variants into the generic modifier VKs used by getCurrentMods.
  if (vk == VK_CONTROL || vk == VK_LCONTROL || vk == VK_RCONTROL) {
    bool any = s_vkDown[VK_CONTROL] || s_vkDown[VK_LCONTROL] ||
               s_vkDown[VK_RCONTROL];
    bool was = s_vkDown[VK_CONTROL];
    s_vkDown[VK_CONTROL] = any;
    if (any && !was)
      s_vkPressed[VK_CONTROL] = 1;
    if (!any && was)
      s_vkReleased[VK_CONTROL] = 1;
  }
  if (vk == VK_SHIFT || vk == VK_LSHIFT || vk == VK_RSHIFT) {
    bool any =
        s_vkDown[VK_SHIFT] || s_vkDown[VK_LSHIFT] || s_vkDown[VK_RSHIFT];
    bool was = s_vkDown[VK_SHIFT];
    s_vkDown[VK_SHIFT] = any;
    if (any && !was)
      s_vkPressed[VK_SHIFT] = 1;
    if (!any && was)
      s_vkReleased[VK_SHIFT] = 1;
  }
  if (vk == VK_MENU || vk == VK_LMENU || vk == VK_RMENU) {
    bool any = s_vkDown[VK_MENU] || s_vkDown[VK_LMENU] || s_vkDown[VK_RMENU];
    bool was = s_vkDown[VK_MENU];
    s_vkDown[VK_MENU] = any;
    if (any && !was)
      s_vkPressed[VK_MENU] = 1;
    if (!any && was)
      s_vkReleased[VK_MENU] = 1;
  }
}

} // namespace

void inputRegisterVkGlfw(int vk, int glfwKey) {
  ensureMapInit();
  if (vk >= 0 && vk < 256)
    s_vkToGlfw[vk] = glfwKey;
}

void inputOnKeyMessage(int vk, bool down, bool isRepeat) {
  if (vk < 0 || vk > 255)
    return;
  if (down && isRepeat)
    return; // OS autorepeat ignored; app owns key-repeat timing
  mapLeftRight(vk, down);
}

void inputOnFocusChanged(bool focused) {
  if (!focused) {
    std::memset(s_vkDown, 0, sizeof(s_vkDown));
    std::memset(s_vkPressed, 0, sizeof(s_vkPressed));
    std::memset(s_vkReleased, 0, sizeof(s_vkReleased));
    return;
  }
  // Resync from OS so keys held while unfocused don't stick / miss.
  BYTE state[256];
  if (!GetKeyboardState(state))
    return;
  for (int vk = 0; vk < 256; vk++) {
    bool down = (state[vk] & 0x80) != 0;
    // Don't synthesize pressed edges on focus gain — only sync level.
    s_vkDown[vk] = down;
    s_vkPressed[vk] = 0;
    s_vkReleased[vk] = 0;
  }
}

bool inputKeyDown(int vk) {
  if (vk < 0 || vk > 255)
    return false;
  return s_vkDown[vk];
}

bool inputKeyPressed(int vk) {
  if (vk < 0 || vk > 255)
    return false;
  return s_vkPressed[vk] != 0;
}

void inputClearEdges() {
  std::memset(s_vkPressed, 0, sizeof(s_vkPressed));
  std::memset(s_vkReleased, 0, sizeof(s_vkReleased));
}

int inputVkToGlfw(int vk) {
  ensureMapInit();
  if (vk < 0 || vk > 255)
    return -1;
  return s_vkToGlfw[vk];
}

int inputGlfwToVk(int glfwKey) {
  ensureMapInit();
  for (int vk = 0; vk < 256; vk++)
    if (s_vkToGlfw[vk] == glfwKey)
      return vk;
  return -1;
}

void inputPollSpecialKeys() {
  // Media keys often arrive as WM_APPCOMMAND, not WM_KEY*.
  static const int kSpecial[] = {
      VK_MEDIA_PLAY_PAUSE, VK_MEDIA_PREV_TRACK, VK_MEDIA_NEXT_TRACK,
      VK_VOLUME_UP,        VK_VOLUME_DOWN,      VK_VOLUME_MUTE};
  for (int vk : kSpecial) {
    bool down = (GetAsyncKeyState(vk) & 0x8000) != 0;
    if (down == s_vkDown[vk])
      continue;
    mapLeftRight(vk, down);
  }
}

void inputResyncAsyncEdges() {
  // 仅扫描已注册映射的 VK（修饰键/字母/数字/功能键等），GetAsyncKeyState
  // 读取物理键盘电平（不受 IME 合成转译影响）。电平与消息层状态一致时
  // 零副作用；分歧 = 消息层丢了事件 → 补造边缘恢复 keybind 分发/捕获。
  for (int vk = 0; vk < 256; vk++) {
    if (s_vkToGlfw[vk] < 0)
      continue;   // 未映射键不属于 keybind 域
    bool asyncDown = (GetAsyncKeyState(vk) & 0x8000) != 0;
    if (asyncDown == s_vkDown[vk])
      continue;
    if (asyncDown) {
      s_vkDown[vk] = true;
      s_vkPressed[vk] = 1;   // up→down: 补按下边缘（按住期间不重复造沿）
    } else {
      s_vkDown[vk] = false;
      s_vkReleased[vk] = 1;  // down→up: 补释放（防消息层丢 KEYUP 键卡死）
    }
  }
}

#endif
