// ============================================================================
// input_events.cpp — 键盘状态旧 API：input_core 薄适配层 (#3049 序3)
//
// 键盘电平/边沿的单一真值在 input_core(消息驱动状态机, frameBegin 内判定
// 按下/抬起/敲击/键双击/键长按)。本层不再自建 s_vkDown/s_vkPressed 双份状态,
// 只保留 VK↔glfw 映射(keybind 域)与旧 API 外形, 使既有消费方(input_handler
// keybind 分发与捕获、warpboot WARP期按键、plugin_host)零改动走统一事件系统。
// ============================================================================
#ifdef _WIN32
#include "input_events.h"

#include <windows.h>

#include "input_core.h"
#include "platform_time.h"  // platformGetTime(事件时刻基准, 与核心同源)

namespace {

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

}  // namespace

void inputRegisterVkGlfw(int vk, int glfwKey) {
  ensureMapInit();
  if (vk >= 0 && vk < 256)
    s_vkToGlfw[vk] = glfwKey;
}

void inputOnKeyMessage(int vk, bool down, bool isRepeat) {
  if (vk < 0 || vk > 255)
    return;
  // WndProc 同时已喂 inputcore::onWinMessage(同 wParam/同刻); 核心状态机幂等
  // (已按下再按下不重造沿, repeat 只更新 sawRepeat), 故双路转发不会重复计数。
  // repeat 必须透传: 核心据此判定"敲击"(按住自动重复不算敲击)。
  inputcore::internal::noteKeyPress(vk, down, isRepeat, platformGetTime(), false);
}

void inputOnFocusChanged(bool focused) {
  if (!focused) {
    inputcore::internal::clearKeyLevels();  // 失焦: 电平归零防跨窗幽灵按住
    return;
  }
  // 获焦: 从系统键盘状态同步电平(不造边沿), 修"别的应用按住的键残留/漏沿"。
  inputcore::internal::syncKeyboardLevels(platformGetTime());
}

bool inputKeyDown(int vk) {
  if (vk < 0 || vk > 255)
    return false;
  return inputcore::keyDown(vk);
}

bool inputKeyPressed(int vk) {
  if (vk < 0 || vk > 255)
    return false;
  return inputcore::keyPressed(vk);
}

void inputClearEdges() {
  // 边沿由 input_core 在 frameBegin 统一滚动(本帧内查询恒一致, 下一帧自动清),
  // 无需帧末手工清理。保留 API 以兼容既有调用点。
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
  // Media keys often arrive as WM_APPCOMMAND, not WM KEY*.
  static const int kSpecial[] = {
      VK_MEDIA_PLAY_PAUSE, VK_MEDIA_PREV_TRACK, VK_MEDIA_NEXT_TRACK,
      VK_VOLUME_UP,        VK_VOLUME_DOWN,      VK_VOLUME_MUTE};
  for (int vk : kSpecial) {
    bool down = (GetAsyncKeyState(vk) & 0x8000) != 0;
    if (down == inputcore::keyDown(vk))
      continue;
    inputcore::internal::noteKeyPress(vk, down, false, platformGetTime(), false);
  }
}

void inputResyncAsyncEdges() {
  // (#2493) 键边缘异步电平补采 — WM_KEYDOWN 可被环境层截获转译(典型: TSF/IME
  // 把字母合成 VK_PROCESSKEY(0xE5)), 消息层永远无边缘 → keybind 分发/捕获全盲。
  // GetAsyncKeyState 读物理键盘电平不受 IME 影响; 与核心状态一致时零副作用,
  // 分歧时补沿(核心状态机幂等, 按住期间不重复造沿)。
  for (int vk = 0; vk < 256; vk++) {
    if (s_vkToGlfw[vk] < 0)
      continue;  // 未映射键不属于 keybind 域
    bool asyncDown = (GetAsyncKeyState(vk) & 0x8000) != 0;
    if (asyncDown == inputcore::keyDown(vk))
      continue;
    inputcore::internal::noteKeyPress(vk, asyncDown, false, platformGetTime(), false);
  }
}

#endif
