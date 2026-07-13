// ============================================================================
// icc — 输入处理实现：GLFW 回调 + Win32 原始输入
// ============================================================================
#include "input_handler.h"
#include "config.h"
#include "curve.h"
#include "image_list.h"
#include "image_ops.h"
#include "image_save.h"
#include "keybind_system.h"
#include "log.h"
#include "renderer.h" // 用于 g_window
#include "softbody.h"
#include "softbody_render.h"
#include "test_runner.h" // 用于 cvScreenshotTest
#include "video_control_panel.h"
#include "video_player.h"
#include "viewer.h"
#include "settings_ui.h"

#ifdef _WIN32
#include "platform_win32.h"
#endif

#ifndef ICC_USE_DX11
#include "imgui_impl_opengl3_loader.h"
#endif

#ifndef GLFW_INCLUDE_NONE
#define GLFW_INCLUDE_NONE
#endif
#include "platform_time.h"
#include <GLFW/glfw3.h>
#include <algorithm>
#include <cmath>
#include <filesystem>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <shellapi.h>
#include <windows.h>
// WIN32_LEAN_AND_MEAN may skip DROPFILES definition
#ifndef DROPFILES
typedef struct _DROPFILES {
  DWORD pFiles;
  POINT pt;
  BOOL fNC;
  BOOL fWide;
} DROPFILES, *LPDROPFILES;
#endif
#endif

namespace fs = std::filesystem;

// ============================================================================
// 测试标志
// ============================================================================
bool g_testAll = false;
bool g_testAllMode = false;
bool g_testDragMode = false;
bool g_logPositions = false;
bool g_noExit = false;

// F1键状态(全局共享, 避免设置窗口打开/关闭时重复触发)
bool g_f1WasDownGlobal = false;

void setTestFlags(bool testAll, bool testDragMode, bool logPositions,
                  bool noExit) {
  g_testAll = testAll;
  g_testAllMode = testAll;
  g_testDragMode = testDragMode;
  g_logPositions = logPositions;
  g_noExit = noExit;
}

// ============================================================================
// GLFW 回调（非 Windows — Windows 使用 GetAsyncKeyState 轮询）
// ============================================================================
static void keyCallback(GLFWwindow *window, int key, int scancode, int action,
                        int mods) {
#ifndef _WIN32
  if (action != GLFW_PRESS && action != GLFW_REPEAT)
    return;
  auto &v = g_viewer;
  bool ctrl = (mods & GLFW_MOD_CONTROL) != 0;
  bool alt = (mods & GLFW_MOD_ALT) != 0;
  bool shift = (mods & GLFW_MOD_SHIFT) != 0;
  if (ctrl) {
    switch (key) {
    case GLFW_KEY_S:
      if (!v.currentSource.empty()) {
        fs::path src(v.currentSource);
        fs::copy_file(src, fs::current_path() / src.filename(),
                      fs::copy_options::overwrite_existing);
        v.showToast("已保存");
      }
      return;
    case GLFW_KEY_LEFT:
      rotateBy90(-90);
      if (alt)
        v.fixedRotation = ((int)std::round(v.rotAnimTarget) % 360 + 360) % 360;
      else
        v.imageRotations[v.images.source(v.images.currentIndex())] =
            ((int)std::round(v.rotAnimTarget) % 360 + 360) % 360;
      g_overlay.save(g_overlay.currentImage);
      v.showInfoBar();
      return;
    case GLFW_KEY_RIGHT:
      rotateBy90(90);
      if (alt)
        v.fixedRotation = ((int)std::round(v.rotAnimTarget) % 360 + 360) % 360;
      else
        v.imageRotations[v.images.source(v.images.currentIndex())] =
            ((int)std::round(v.rotAnimTarget) % 360 + 360) % 360;
      g_overlay.save(g_overlay.currentImage);
      v.showInfoBar();
      return;
    case GLFW_KEY_C:
      if (g_overlay.visible) {
        g_overlay.copyCurves();
        v.showToast("已复制曲线");
      }
      return;
    case GLFW_KEY_X:
      if (g_overlay.visible) {
        g_overlay.cutCurves();
        v.showToast("已剪切曲线");
        v.needsUpdate = true;
      }
      return;
    case GLFW_KEY_V: {
      if (g_overlay.visible) {
        float dispW = v.baseW * v.scale;
        float dispH = v.baseH * v.scale;
        float cx = v.screenW * 0.5f + v.offsetX;
        float cy = v.screenH * 0.5f + v.offsetY;
        ImVec2 mouseNorm =
            screenToNormalized(ImVec2((float)v.lastMouseX, (float)v.lastMouseY),
                               cx, cy, dispW, dispH, (float)v.rotation);
        if (g_overlay.pasteCurves(mouseNorm)) {
          v.showToast("已粘贴曲线");
          v.needsUpdate = true;
        }
      }
      return;
    }
    case GLFW_KEY_Z:
      if (shift) {
        if (g_overlay.redo()) {
          v.showToast("重做");
          v.needsUpdate = true;
        }
      } else {
        if (g_overlay.undo()) {
          v.showToast("撤销");
          v.needsUpdate = true;
        }
      }
      return;
    case GLFW_KEY_Y:
      if (g_overlay.redo()) {
        v.showToast("重做");
        v.needsUpdate = true;
      }
      return;
    }
  }
  if (alt) {
    float step = 20.0f;
    switch (key) {
    case GLFW_KEY_LEFT:
      v.offsetX -= step;
      v.needsUpdate = true;
      v.showInfoBar();
      return;
    case GLFW_KEY_RIGHT:
      v.offsetX += step;
      v.needsUpdate = true;
      v.showInfoBar();
      return;
    case GLFW_KEY_UP:
      v.offsetY -= step;
      v.needsUpdate = true;
      v.showInfoBar();
      return;
    case GLFW_KEY_DOWN:
      v.offsetY += step;
      v.needsUpdate = true;
      v.showInfoBar();
      return;
    }
  }
  switch (key) {
  case GLFW_KEY_UP:
    applyZoomFactor(g_config.keyboardZoomFactor * g_config.zoomSpeedFactor);
    break;
  case GLFW_KEY_DOWN:
    applyZoomFactor(1.0f /
                    (g_config.keyboardZoomFactor * g_config.zoomSpeedFactor));
    break;
  case GLFW_KEY_LEFT:
    showImageSkipSmall(-1);
    break;
  case GLFW_KEY_RIGHT:
    showImageSkipSmall(1);
    break;
  case GLFW_KEY_R:
    rotateBy90(90);
    v.imageRotations[v.images.source(v.images.currentIndex())] =
        ((int)std::round(v.rotAnimTarget) % 360 + 360) % 360;
    g_overlay.save(g_overlay.currentImage);
    v.showInfoBar();
    break;
  case GLFW_KEY_ESCAPE:
    // If settings window is open, Esc closes it instead of exiting
    if (isSettingsOpen()) {
        closeSettings();
        break;
    }
    // fallthrough to exit
  case GLFW_KEY_ENTER:
  case GLFW_KEY_Q:
    v.shouldExit = true;
    break;
  case GLFW_KEY_F1:
    // F1 always toggles settings (fixed binding, not rebindable)
    toggleSettings();
    v.showToast(isSettingsOpen() ? "设置" : "关闭");
    break;
  case GLFW_KEY_B:
    g_overlay.toggleVisible();
    v.showToast(g_overlay.visible ? "软体编辑" : "右键拖拽");
    v.needsUpdate = true;
    break;
  case GLFW_KEY_W: {
    bool enabled = toggleWind();
    v.showToast(enabled ? "微风开" : "微风关");
    break;
  }
  case GLFW_KEY_D:
    if (g_overlay.hoverCurveIdx >= 0) {
      g_overlay.deleteCurve(g_overlay.hoverCurveIdx);
      g_overlay.hoverCurveIdx = -1;
      g_overlay.hoverAnchorIdx = -1;
      v.showToast("曲线已删除");
    } else {
      g_overlay.deleteCurrentCurves();
      v.showToast("所有曲线已删除");
    }
    v.needsUpdate = true;
    break;
  case GLFW_KEY_SPACE:
    if ((v.isVideo || v.isAnimatedGif) && v.videoPlayer) {
      v.videoPlayer->togglePause();
    }
    break;
  }
#endif // !_WIN32
}

static void mouseButtonCallback(GLFWwindow *window, int button, int action,
                                int mods) {
#ifndef _WIN32
  auto &v = g_viewer;
  if (button == GLFW_MOUSE_BUTTON_LEFT) {
    if (action == GLFW_PRESS) {
      v.isDragging = true;
      v.hasDragged = false;
      v.mouseDownTime = platformGetTime();
      double mx, my;
      glfwGetCursorPos(window, &mx, &my);
      v.dragStartX = mx;
      v.dragStartY = my;
      v.dragOffX = v.offsetX;
      v.dragOffY = v.offsetY;
    } else if (action == GLFW_RELEASE) {
      if (v.isDragging) {
        v.isDragging = false;
        if (!v.hasDragged && (platformGetTime() - v.mouseDownTime) * 1000.0 <
                                 g_config.clickThresholdMs)
          toggleWheelMode();
      }
    }
  }
#endif
}

static void cursorPosCallback(GLFWwindow *window, double x, double y) {
#ifndef _WIN32
  auto &v = g_viewer;
  v.lastMouseX = x;
  v.lastMouseY = y;
  v.mouseOnImage = v.isPointOnImage((float)x, (float)y);
  if (v.isDragging) {
    double dx = x - v.dragStartX, dy = y - v.dragStartY;
    if (std::abs(dx) > g_config.dragThreshold ||
        std::abs(dy) > g_config.dragThreshold)
      v.hasDragged = true;
    v.offsetX = v.dragOffX + (float)dx;
    v.offsetY = v.dragOffY + (float)dy;
  }
#endif
}

static void scrollCallback(GLFWwindow *window, double xoff, double yoff) {
  auto &v = g_viewer;
  if (v.wheelMode == WheelMode::Switch)
    showImageSkipSmall(yoff > 0 ? -1 : 1);
  else {
    float factor =
        yoff > 0 ? g_config.wheelZoomFactor * g_config.zoomSpeedFactor
                 : 1.0f / (g_config.wheelZoomFactor * g_config.zoomSpeedFactor);
    double ax, ay;
    getZoomAnchor(ax, ay);
    zoomAtMouse(factor, ax, ay);
  }
}

void registerInputCallbacks() {
#ifdef ICC_USE_DX11
  // DX11 模式：输入通过 imgui_impl_win32 的 WndProc 处理
  // 不需要 GLFW 回调注册
#else
  glfwSetKeyCallback(g_window, keyCallback);
  glfwSetMouseButtonCallback(g_window, mouseButtonCallback);
  glfwSetCursorPosCallback(g_window, cursorPosCallback);
#endif
}

// ============================================================================
// Win32 输入处理（每帧从主循环调用）
// ============================================================================
#ifdef _WIN32

extern HWND g_hwnd; // 来自 platform_win32.h

static void processRawInputImpl() {
  MSG msg;
  while (PeekMessageW(&msg, g_hwnd, WM_INPUT, WM_INPUT, PM_REMOVE)) {
    UINT size = 0;
    GetRawInputData((HRAWINPUT)msg.lParam, RID_INPUT, nullptr, &size,
                    sizeof(RAWINPUTHEADER));
    if (size > 0 && size <= 1024) {
      BYTE buf[1024];
      if (GetRawInputData((HRAWINPUT)msg.lParam, RID_INPUT, buf, &size,
                          sizeof(RAWINPUTHEADER)) == size) {
        RAWINPUT *ri = (RAWINPUT *)buf;
        if (ri->header.dwType == RIM_TYPEMOUSE &&
            (ri->data.mouse.usButtonFlags & RI_MOUSE_WHEEL)) {
          // 设置窗口打开时：滚轮事件不透传到图片/视频
          if (isSettingsOpen())
            continue;
          short delta = (short)ri->data.mouse.usButtonData;
          bool shiftDown = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;

          // 驻留模式：鼠标不在图片区域内时，滚轮不处理
          if (g_viewer.residentMode) {
            POINT cp;
            GetCursorPos(&cp);
            if (!g_viewer.isPointOnImage((float)cp.x, (float)cp.y))
              continue;
          }

          // Alt+拖拽曲线进行中 → 滚轮缩放曲线（幅度减半）
          if (g_overlay.isDraggingCurve) {
            float factor =
                delta > 0
                    ? 1.0f + (g_config.wheelZoomFactor - 1.0f) *
                                 g_config.zoomSpeedFactor * 0.25f
                    : 1.0f / (1.0f + (g_config.wheelZoomFactor - 1.0f) *
                                         g_config.zoomSpeedFactor * 0.25f);
            auto &curves = g_overlay.currentCurves();
            int ci = g_overlay.dragCurveIdx;
            if (ci >= 0 && ci < (int)curves.size()) {
              auto &anchors = curves[ci].anchors;
              // 计算质心
              ImVec2 centroid(0, 0);
              for (const auto &a : anchors) {
                centroid.x += a.x;
                centroid.y += a.y;
              }
              centroid.x /= anchors.size();
              centroid.y /= anchors.size();
              // 围绕质心缩放每个锚点
              for (auto &a : anchors) {
                a.x = centroid.x + (a.x - centroid.x) * factor;
                a.y = centroid.y + (a.y - centroid.y) * factor;
              }
            }
            g_viewer.needsUpdate = true;
          } else if (shiftDown &&
                     (g_viewer.isVideo || g_viewer.isAnimatedGif)) {
            int newVol = g_viewer.videoVolume + (delta > 0 ? 5 : -5);
            newVol = std::max(0, std::min(100, newVol));
            if (newVol != g_viewer.videoVolume) {
              g_viewer.videoVolume = newVol;
              if (g_viewer.videoPlayer)
                g_viewer.videoPlayer->setVolume(newVol);
              char m[64];
              snprintf(m, sizeof(m), "音量: %d%%", newVol);
              g_viewer.showToast(m);
            }
          } else if (g_viewer.wheelMode == WheelMode::Switch) {
            showImageSkipSmall(delta > 0 ? -1 : 1);
          } else {
            float baseStep =
                g_config.wheelZoomFactor * g_config.zoomSpeedFactor;
            // 按住Ctrl时缩放速度降低到 ctrlZoomSpeed 比例
            bool ctrlDown = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
            if (ctrlDown) {
              // ctrlZoomSpeed=0.2 → step 接近 1 + (baseStep-1)*0.2
              baseStep = 1.0f + (baseStep - 1.0f) * g_config.ctrlZoomSpeed;
            }
            float factor = delta > 0 ? baseStep : 1.0f / baseStep;
            double ax, ay;
            getZoomAnchor(ax, ay);
            zoomAtMouse(factor, ax, ay);
          }
        }
      }
    }
  }
}

static void processKeyboard(double curTime) {
  auto &v = g_viewer;

  // 非置顶模式：如果前台不是我们的窗口，不处理键盘输入
  if (!g_config.alwaysOnTop && GetForegroundWindow() != g_hwnd) {
    // 但仍允许ESC退出
    static bool s_exitKeyDown = false;
    bool exitKeyNow = (GetAsyncKeyState(VK_ESCAPE) & 0x8000) ||
                      (GetAsyncKeyState(0x51) & 0x8000); // 0x51 = 'Q'
    if (exitKeyNow && !s_exitKeyDown)
      v.shouldExit = true;
    s_exitKeyDown = exitKeyNow;
    return;
  }

  // 设置窗口打开时：处理F1/Esc/按键捕获，其他键盘事件不透传到图片/视频
  if (isSettingsOpen()) {
    extern bool g_f1WasDownGlobal;
    bool f1Now = (GetAsyncKeyState(VK_F1) & 0x8000) != 0;
    bool escNow = (GetAsyncKeyState(VK_ESCAPE) & 0x8000) != 0;

    // 如果按键绑定系统正在捕获：Esc取消捕获（不关闭设置），其他键被捕获
    if (keybinds().isCapturing()) {
      static bool s_escWasDownCapture = false;
      if (escNow && !s_escWasDownCapture) {
        keybinds().cancelCapture();
      }
      s_escWasDownCapture = escNow;
      g_f1WasDownGlobal = f1Now; // 防止F1重复触发

      // 扫描键盘按键，检测新按下
      if (!escNow) {
        int mods = 0;
        if (GetAsyncKeyState(VK_CONTROL) & 0x8000) mods |= 1;
        if (GetAsyncKeyState(VK_SHIFT) & 0x8000) mods |= 2;
        if (GetAsyncKeyState(VK_MENU) & 0x8000) mods |= 4;

        // 扫描 A-Z, 0-9, F1-F12, 方向键等常用键
        static bool s_keyWasDown[512] = {};
        // VK_A(0x41)..VK_Z(0x5A) → GLFW 65..90
        // VK_0(0x30)..VK_9(0x39) → GLFW 48..57
        // VK_F1(0x70)..VK_F12(0x7B) → GLFW 290..301
        // VK_LEFT(0x25)..VK_DOWN(0x28) → GLFW 263,262,267,264
        // VK_SPACE(0x20) → GLFW 32
        // VK_RETURN(0x0D) → GLFW 257
        // VK_TAB(0x09) → GLFW 258
        // VK_BACK(0x08) → GLFW 259
        // VK_INSERT(0x2D) → GLFW 260
        // VK_DELETE(0x2E) → GLFW 261
        // VK_HOME(0x24) → GLFW 268
        // VK_END(0x23) → GLFW 269
        // VK_PRIOR(0x21) → GLFW 266 (PageUp)
        // VK_NEXT(0x22) → GLFW 267 (PageDown)
        struct VKMap { int vk; int glfw; };
        static const VKMap keyMap[] = {
          {0x08, 259}, {0x09, 258}, {0x0D, 257}, {0x20, 32},
          {0x21, 266}, {0x22, 267}, {0x23, 269}, {0x24, 268},
          {0x25, 263}, {0x26, 265}, {0x27, 264}, {0x28, 262},
          {0x2D, 260}, {0x2E, 261},
          {0x30, 48}, {0x31, 49}, {0x32, 50}, {0x33, 51}, {0x34, 52},
          {0x35, 53}, {0x36, 54}, {0x37, 55}, {0x38, 56}, {0x39, 57},
          {0x41, 65}, {0x42, 66}, {0x43, 67}, {0x44, 68}, {0x45, 69},
          {0x46, 70}, {0x47, 71}, {0x48, 72}, {0x49, 73}, {0x4A, 74},
          {0x4B, 75}, {0x4C, 76}, {0x4D, 77}, {0x4E, 78}, {0x4F, 79},
          {0x50, 80}, {0x51, 81}, {0x52, 82}, {0x53, 83}, {0x54, 84},
          {0x55, 85}, {0x56, 86}, {0x57, 87}, {0x58, 88}, {0x59, 89},
          {0x5A, 90},
          {0x70, 290}, {0x71, 291}, {0x72, 292}, {0x73, 293},
          {0x74, 294}, {0x75, 295}, {0x76, 296}, {0x77, 297},
          {0x78, 298}, {0x79, 299}, {0x7A, 300}, {0x7B, 301},
          {0xBA, 59},  // ;:
          {0xBB, 61},  // =+
          {0xBC, 44},  // ,<
          {0xBD, 45},  // -_
          {0xBE, 46},  // .>
          {0xBF, 47},  // /?
          {0xDB, 91},  // [{
          {0xDC, 92},  // \|
          {0xDD, 93},  // ]}
          {0xC0, 96},  // `~
        };
        for (auto& km : keyMap) {
          bool down = (GetAsyncKeyState(km.vk) & 0x8000) != 0;
          if (down && !s_keyWasDown[km.glfw]) {
            // 忽略修饰键单独按下（只捕获非修饰键）
            if (km.vk == 0xA0 || km.vk == 0xA1 || km.vk == 0xA2 || km.vk == 0xA3 ||
                km.vk == 0xA4 || km.vk == 0xA5)
              continue;
            keybinds().onCaptureInput(BindInputType::Keyboard, km.glfw, mods);
            break;
          }
          s_keyWasDown[km.glfw] = down;
        }
      }
      return;
    }

    // 非捕获模式：F1关闭设置，Esc关闭设置
    if (f1Now && !g_f1WasDownGlobal) {
      closeSettings();
    }
    g_f1WasDownGlobal = f1Now;
    static bool s_escWasDownSettings = false;
    if (escNow && !s_escWasDownSettings) {
      closeSettings();
    }
    s_escWasDownSettings = escNow;
    return;  // 其他所有按键不处理
  }

  // 驻留模式：鼠标不在图片区域内时，所有键盘事件透传给桌面，不处理
  if (v.residentMode) {
    POINT cp;
    GetCursorPos(&cp);
    if (!v.isPointOnImage((float)cp.x, (float)cp.y)) {
      return;
    }
  }

  // 退出键（边缘触发）
  static bool s_exitKeyDown = false;
  bool exitKeyNow = (GetAsyncKeyState(VK_ESCAPE) & 0x8000) ||
                    (GetAsyncKeyState(VK_RETURN) & 0x8000) ||
                    (GetAsyncKeyState(0x51) & 0x8000); // 0x51 = 'Q'
  if (exitKeyNow && !s_exitKeyDown)
    v.shouldExit = true;
  s_exitKeyDown = exitKeyNow;

  // 空格：切换视频暂停/播放（边缘触发）
  static bool s_spaceWasDown = false;
  bool spaceNow = (GetAsyncKeyState(VK_SPACE) & 0x8000) != 0;
  if (spaceNow && !s_spaceWasDown) {
    if ((v.isVideo || v.isAnimatedGif) && v.videoPlayer)
      v.videoPlayer->togglePause();
  }
  s_spaceWasDown = spaceNow;

  // 多媒体键：播放/暂停、上一曲(后退5s)、下一曲(前进5s)、音量
  {
    bool isMedia = (v.isVideo || v.isAnimatedGif) && v.videoPlayer;
    // VK_MEDIA_PLAY_PAUSE: 边缘触发
    static bool s_mediaPlayWasDown = false;
    bool mediaPlayNow = (GetAsyncKeyState(VK_MEDIA_PLAY_PAUSE) & 0x8000) != 0;
    if (mediaPlayNow && !s_mediaPlayWasDown && isMedia) {
      v.videoPlayer->togglePause();
      v.showToast(v.videoPlayer->isPaused() ? "暂停" : "播放");
    }
    s_mediaPlayWasDown = mediaPlayNow;

    // VK_MEDIA_PREV_TRACK / VK_MEDIA_NEXT_TRACK: 边缘触发，seek ±5s
    static bool s_mediaPrevWasDown = false;
    bool mediaPrevNow = (GetAsyncKeyState(VK_MEDIA_PREV_TRACK) & 0x8000) != 0;
    if (mediaPrevNow && !s_mediaPrevWasDown && isMedia) {
      v.videoPlayer->seekRelative(-5.0);
      v.showInfoBar();
    }
    s_mediaPrevWasDown = mediaPrevNow;

    static bool s_mediaNextWasDown = false;
    bool mediaNextNow = (GetAsyncKeyState(VK_MEDIA_NEXT_TRACK) & 0x8000) != 0;
    if (mediaNextNow && !s_mediaNextWasDown && isMedia) {
      v.videoPlayer->seekRelative(5.0);
      v.showInfoBar();
    }
    s_mediaNextWasDown = mediaNextNow;

    // 音量键: VK_VOLUME_UP / VK_VOLUME_DOWN / VK_VOLUME_MUTE
    static bool s_volUpWasDown = false;
    bool volUpNow = (GetAsyncKeyState(VK_VOLUME_UP) & 0x8000) != 0;
    if (volUpNow && !s_volUpWasDown && isMedia) {
      int nv = std::min(100, v.videoVolume + 5);
      if (nv != v.videoVolume) {
        v.videoVolume = nv;
        v.videoPlayer->setVolume(nv);
        char m[64];
        snprintf(m, sizeof(m), "音量: %d%%", nv);
        v.showToast(m);
      }
    }
    s_volUpWasDown = volUpNow;

    static bool s_volDnWasDown = false;
    bool volDnNow = (GetAsyncKeyState(VK_VOLUME_DOWN) & 0x8000) != 0;
    if (volDnNow && !s_volDnWasDown && isMedia) {
      int nv = std::max(0, v.videoVolume - 5);
      if (nv != v.videoVolume) {
        v.videoVolume = nv;
        v.videoPlayer->setVolume(nv);
        char m[64];
        snprintf(m, sizeof(m), "音量: %d%%", nv);
        v.showToast(m);
      }
    }
    s_volDnWasDown = volDnNow;

    static bool s_volMuteWasDown = false;
    static int s_mutedVolBackup = -1;
    bool volMuteNow = (GetAsyncKeyState(VK_VOLUME_MUTE) & 0x8000) != 0;
    if (volMuteNow && !s_volMuteWasDown && isMedia) {
      if (v.videoVolume > 0) {
        s_mutedVolBackup = v.videoVolume;
        v.videoVolume = 0;
        v.videoPlayer->setVolume(0);
        v.showToast("静音");
      } else {
        v.videoVolume = s_mutedVolBackup > 0 ? s_mutedVolBackup : 50;
        v.videoPlayer->setVolume(v.videoVolume);
        char m[64];
        snprintf(m, sizeof(m), "音量: %d%%", v.videoVolume);
        v.showToast(m);
      }
    }
    s_volMuteWasDown = volMuteNow;
  }

  // F11：FBO 截图测试
  static bool s_f11WasDown = false;
  if (GetAsyncKeyState(VK_F11) & 0x8000) {
    if (!s_f11WasDown) {
      cvScreenshotTest();
      s_f11WasDown = true;
    }
  } else
    s_f11WasDown = false;

  // F1：切换设置窗口（固定绑定，不可重绑定）
  // 打开时自动切换到键鼠设置标签页
  bool f1Now = (GetAsyncKeyState(VK_F1) & 0x8000) != 0;
  if (f1Now && !g_f1WasDownGlobal) {
    openSettingsToTab(2);  // 2 = Input tab (键鼠设置)
  }
  g_f1WasDownGlobal = f1Now;

  bool ctrl = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
  bool shift = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
  bool alt = (GetAsyncKeyState(VK_MENU) & 0x8000) != 0;

  // Alt+方向键：微调图像位置（Ctrl+Alt时不触发，留给旋转）
  if (alt && !ctrl) {
    float step = 60.0f;
    auto doNudge = [&](int vk, float ddx, float ddy) {
      if (GetAsyncKeyState(vk) & 0x8000) {
        static double s_last = 0;
        if (curTime - s_last > 0.05) {
          v.targetOffsetX += ddx;
          v.targetOffsetY += ddy;
          v.offsetAnimating = true;
          v.needsUpdate = true;
          v.showInfoBar();
          s_last = curTime;
        }
      }
    };
    doNudge(VK_LEFT, -step, 0);
    doNudge(VK_RIGHT, step, 0);
    doNudge(VK_UP, 0, -step);
    doNudge(VK_DOWN, 0, step);
  }

  // Shift+方向键：视频控制
  if (shift && (v.isVideo || v.isAnimatedGif) && v.videoPlayer) {
    auto doShift = [&](int vk, auto fn) {
      if (GetAsyncKeyState(vk) & 0x8000) {
        static double s_last = 0;
        if (curTime - s_last > 0.2) {
          fn();
          v.showInfoBar();
          s_last = curTime;
        }
      }
    };
    doShift(VK_LEFT, [&] { v.videoPlayer->seekRelative(-5.0); });
    doShift(VK_RIGHT, [&] { v.videoPlayer->seekRelative(5.0); });
    doShift(VK_UP, [&] {
      double sp = v.videoPlayer->speed() + 0.1;
      v.videoPlayer->setSpeed(sp);
      char m[32];
      snprintf(m, sizeof(m), "%.0f%%", sp * 100);
      v.showToast(m);
    });
    doShift(VK_DOWN, [&] {
      double sp = v.videoPlayer->speed() - 0.1;
      v.videoPlayer->setSpeed(sp);
      char m[32];
      snprintf(m, sizeof(m), "%.0f%%", sp * 100);
      v.showToast(m);
    });
  } else if (!alt || ctrl) {
    // 常规方向键（边缘触发首次 + 长按后连续触发）
    // Ctrl+Alt+方向键时也进入此分支（ctrl=true）
    auto doArrow = [&](int vk, bool &wasDown, double &holdStart,
                       double &lastRepeat, auto fn) {
      bool now = (GetAsyncKeyState(vk) & 0x8000) != 0;
      if (now && !wasDown) {
        fn(); // 边缘触发：首次按下立即执行一次
        holdStart = curTime;
        lastRepeat = curTime;
      } else if (now && wasDown) {
        // 长按：超过keyHoldDelay后按keyRepeatRate连续触发
        if (curTime - holdStart >= g_config.keyHoldDelay &&
            curTime - lastRepeat >= 1.0 / g_config.keyRepeatRate) {
          fn();
          lastRepeat = curTime;
        }
      }
      wasDown = now;
    };
    static double s_leftHold = 0, s_leftRep = 0, s_rightHold = 0,
                  s_rightRep = 0;
    static double s_upHold = 0, s_upRep = 0, s_downHold = 0, s_downRep = 0;
    static bool s_leftDown = false, s_rightDown = false, s_upDown = false,
                s_downDown = false;
    doArrow(VK_LEFT, s_leftDown, s_leftHold, s_leftRep, [&] {
      if (ctrl && alt) {
        // Ctrl+Alt+左：逆时针10度
        rotateBy(-10);
        int rotVal = ((int)std::round(v.rotAnimTarget) % 360 + 360) % 360;
        std::string src = v.images.source(v.images.currentIndex());
        v.imageRotations[src] = rotVal;
        std::string normSrc = src;
        for (auto &c : normSrc)
          if (c == '\\')
            c = '/';
        v.imageRotations[normSrc] = rotVal;
        g_overlay.save(g_overlay.currentImage);
        v.showInfoBar();
      } else if (ctrl) {
        rotateBy90(-90);
        int rotVal = ((int)std::round(v.rotAnimTarget) % 360 + 360) % 360;
        std::string src = v.images.source(v.images.currentIndex());
        v.imageRotations[src] = rotVal;
        std::string normSrc = src;
        for (auto &c : normSrc)
          if (c == '\\')
            c = '/';
        v.imageRotations[normSrc] = rotVal;
        g_overlay.save(g_overlay.currentImage);
        v.showInfoBar();
      } else
        showImageSkipSmall(-1);
    });
    doArrow(VK_RIGHT, s_rightDown, s_rightHold, s_rightRep, [&] {
      if (ctrl && alt) {
        // Ctrl+Alt+右：顺时针10度
        rotateBy(10);
        int rotVal = ((int)std::round(v.rotAnimTarget) % 360 + 360) % 360;
        std::string src = v.images.source(v.images.currentIndex());
        v.imageRotations[src] = rotVal;
        std::string normSrc = src;
        for (auto &c : normSrc)
          if (c == '\\')
            c = '/';
        v.imageRotations[normSrc] = rotVal;
        g_overlay.save(g_overlay.currentImage);
        v.showInfoBar();
      } else if (ctrl) {
        rotateBy90(90);
        int rotVal = ((int)std::round(v.rotAnimTarget) % 360 + 360) % 360;
        std::string src = v.images.source(v.images.currentIndex());
        v.imageRotations[src] = rotVal;
        std::string normSrc = src;
        for (auto &c : normSrc)
          if (c == '\\')
            c = '/';
        v.imageRotations[normSrc] = rotVal;
        g_overlay.save(g_overlay.currentImage);
        v.showInfoBar();
      } else
        showImageSkipSmall(1);
    });
    doArrow(VK_UP, s_upDown, s_upHold, s_upRep, [&] {
      float step = g_config.keyboardZoomFactor;
      bool ctrlDown = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
      if (ctrlDown)
        step = 1.0f + (step - 1.0f) * g_config.ctrlZoomSpeed;
      applyZoomFactor(step);
    });
    doArrow(VK_DOWN, s_downDown, s_downHold, s_downRep, [&] {
      float step = g_config.keyboardZoomFactor;
      bool ctrlDown = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
      if (ctrlDown)
        step = 1.0f + (step - 1.0f) * g_config.ctrlZoomSpeed;
      applyZoomFactor(1.0f / step);
    });
  }

  // Ctrl+C：线框可见时复制曲线，否则复制当前图片文件到系统剪贴板
  if (ctrl && (GetAsyncKeyState(0x43) & 0x8000)) { // 0x43 = 'C'
    static double s_lastCopy = 0;
    if (curTime - s_lastCopy > 0.3) {
      if (g_overlay.visible) {
        // 线框模式: 复制曲线到内部剪贴板
        g_overlay.copyCurves();
        int n = (int)g_overlay.clipboard.size();
        if (n > 0) {
          char msg[64];
          snprintf(msg, sizeof(msg), "已复制 %d 条曲线", n);
          v.showToast(msg);
        } else {
          v.showToast("无曲线可复制");
        }
      } else {
        // 非线框模式: 复制文件到系统剪贴板
        std::string path = v.images.source(v.images.currentIndex());
        // 转wide string
        int wlen =
            MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
        std::wstring wpath(wlen, 0);
        MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, wpath.data(), wlen);

        // DROPFILES + double-null-terminated wide string
        size_t dropSize = sizeof(DROPFILES) + wpath.size() * sizeof(wchar_t) +
                          sizeof(wchar_t);
        HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, dropSize);
        if (hMem) {
          auto *df = (DROPFILES *)GlobalLock(hMem);
          memset(df, 0, dropSize);
          df->pFiles = sizeof(DROPFILES);
          df->fWide = TRUE;
          wchar_t *dst = (wchar_t *)((char *)df + sizeof(DROPFILES));
          wcscpy(dst, wpath.c_str());
          dst[wpath.size()] = 0; // double null terminator
          GlobalUnlock(hMem);

          if (OpenClipboard(g_hwnd)) {
            EmptyClipboard();
            SetClipboardData(CF_HDROP, hMem);
            CloseClipboard();
            v.showToast("已复制: " +
                        std::filesystem::path(path).filename().string());
          } else {
            GlobalFree(hMem);
          }
        }
      }
      s_lastCopy = curTime;
    }
  }

  // Ctrl+V：线框可见时粘贴曲线（出现在鼠标位置）
  if (ctrl && (GetAsyncKeyState(0x56) & 0x8000)) { // 0x56 = 'V'
    static double s_lastPaste = 0;
    if (curTime - s_lastPaste > 0.3) {
      if (g_overlay.visible) {
        float dispW = v.baseW * v.scale;
        float dispH = v.baseH * v.scale;
        float cx = v.screenW * 0.5f + v.offsetX;
        float cy = v.screenH * 0.5f + v.offsetY;
        ImVec2 mouseNorm =
            screenToNormalized(ImVec2((float)v.lastMouseX, (float)v.lastMouseY),
                               cx, cy, dispW, dispH, (float)v.rotation);
        if (g_overlay.pasteCurves(mouseNorm)) {
          int n = (int)g_overlay.clipboard.size();
          char msg[64];
          snprintf(msg, sizeof(msg), "已粘贴 %d 条曲线", n);
          v.showToast(msg);
          v.needsUpdate = true;
        } else {
          v.showToast("剪贴板为空");
        }
      }
      s_lastPaste = curTime;
    }
  }

  // Ctrl+X：线框可见时剪切曲线（复制 + 删除）
  if (ctrl && (GetAsyncKeyState(0x58) & 0x8000)) { // 0x58 = 'X'
    static double s_lastCut = 0;
    if (curTime - s_lastCut > 0.3) {
      if (g_overlay.visible) {
        int before = (int)g_overlay.currentCurves().size();
        g_overlay.cutCurves();
        int n = (int)g_overlay.clipboard.size();
        if (n > 0 && (int)g_overlay.currentCurves().size() < before) {
          char msg[64];
          snprintf(msg, sizeof(msg), "已剪切 %d 条曲线", n);
          v.showToast(msg);
        } else {
          v.showToast("无曲线可剪切");
        }
        v.needsUpdate = true;
      }
      s_lastCut = curTime;
    }
  }

  // Ctrl+Z：撤销 (Shift+Ctrl+Z = 重做)
  if (ctrl && (GetAsyncKeyState(0x5A) & 0x8000)) { // 0x5A = 'Z'
    static double s_lastUndo = 0;
    if (curTime - s_lastUndo > 0.2) {
      if (shift) {
        if (g_overlay.redo()) {
          v.showToast("重做");
          v.needsUpdate = true;
        }
      } else {
        if (g_overlay.undo()) {
          v.showToast("撤销");
          v.needsUpdate = true;
        }
      }
      s_lastUndo = curTime;
    }
  }

  // Ctrl+Y：重做
  if (ctrl && (GetAsyncKeyState(0x59) & 0x8000)) { // 0x59 = 'Y'
    static double s_lastRedo = 0;
    if (curTime - s_lastRedo > 0.2) {
      if (g_overlay.redo()) {
        v.showToast("重做");
        v.needsUpdate = true;
      }
      s_lastRedo = curTime;
    }
  }

  // Del键：移动当前文件到回收站 + 更新列表
  if (GetAsyncKeyState(VK_DELETE) & 0x8000) {
    static double s_lastDel = 0;
    if (curTime - s_lastDel > 0.3) {
      std::string path = v.images.source(v.images.currentIndex());
      // 转wide string
      int wlen = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
      std::wstring wpath(wlen, 0);
      MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, wpath.data(), wlen);

      // SHFileOperationW 移动到回收站
      wpath.push_back(L'\0'); // double null terminator
      SHFILEOPSTRUCTW fos = {};
      fos.hwnd = g_hwnd;
      fos.wFunc = FO_DELETE;
      fos.pFrom = wpath.c_str();
      fos.fFlags = FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_SILENT;
      int result = SHFileOperationW(&fos);
      if (result == 0) {
        // 提取文件名
        std::string filename = std::filesystem::path(path).filename().string();
        // 从列表中删除并切换到下一张
        int newIdx = v.images.removeAt(v.images.currentIndex());
        if (v.images.empty()) {
          v.shouldExit = true;
        } else {
          showImage(newIdx);
          v.showToast("已删除: " + filename);
        }
      } else {
        v.showToast("删除失败");
      }
      s_lastDel = curTime;
    }
  }

  // R 键：顺时针旋转 90 度
  if (GetAsyncKeyState(0x52) & 0x8000) {
    static double s_lastR = 0;
    if (curTime - s_lastR > 0.2) {
      rotateBy90(90);
      int rotVal = ((int)std::round(v.rotAnimTarget) % 360 + 360) % 360;
      // 同时存两种路径格式
      std::string src = v.images.source(v.images.currentIndex());
      v.imageRotations[src] = rotVal;
      std::string normSrc = src;
      for (auto &c : normSrc)
        if (c == '\\')
          c = '/';
      v.imageRotations[normSrc] = rotVal;
      g_overlay.save(g_overlay.currentImage);
      v.showInfoBar();
      s_lastR = curTime;
    }
  }

  // B 键：切换贝塞尔曲线覆盖层
  if (GetAsyncKeyState(0x42) & 0x8000) {
    static double s_lastB = 0;
    if (curTime - s_lastB > 0.2) {
      g_overlay.toggleVisible();
      v.showToast(g_overlay.visible ? "软体编辑" : "右键拖拽");
      v.needsUpdate = true;
      s_lastB = curTime;
    }
  }

  // W 键：切换微风开关
  if (GetAsyncKeyState(0x57) & 0x8000) {
    static double s_lastW = 0;
    if (curTime - s_lastW > 0.2) {
      bool enabled = toggleWind();
      v.showToast(enabled ? "微风开" : "微风关");
      s_lastW = curTime;
    }
  }

  // D 键：删除曲线
  if (GetAsyncKeyState(0x44) & 0x8000) {
    static double s_lastD = 0;
    if (curTime - s_lastD > 0.2) {
      if (g_overlay.hoverCurveIdx >= 0) {
        g_overlay.deleteCurve(g_overlay.hoverCurveIdx);
        g_overlay.hoverCurveIdx = -1;
        g_overlay.hoverAnchorIdx = -1;
        v.showToast("曲线已删除");
      } else {
        g_overlay.deleteCurrentCurves();
        v.showToast("所有曲线已删除");
      }
      v.needsUpdate = true;
      s_lastD = curTime;
    }
  }

  // Ctrl+S：另存为（格式转换）
  if (ctrl && (GetAsyncKeyState(0x53) & 0x8000)) {
    static double s_lastCtrlS = 0;
    if (curTime - s_lastCtrlS > 0.5) {
      std::string src = v.images.source(v.images.currentIndex());
      if (!src.empty() && !v.isVideo && !v.isAnimatedGif) {
        showSaveAsDialog();
      } else if (v.isVideo || v.isAnimatedGif) {
        v.showToast("不支持视频格式转换");
      }
      s_lastCtrlS = curTime;
    }
  }

  // S 键：切换驻留模式（Ctrl+S 时不触发）
  if (!ctrl && (GetAsyncKeyState(0x53) & 0x8000)) {
    static double s_lastS = 0;
    if (curTime - s_lastS > 0.3) {
      v.residentMode = !v.residentMode;
#ifdef _WIN32
      setResidentMode(v.residentMode);
#endif
      v.showToast(v.residentMode ? "驻留模式: 开" : "驻留模式: 关");
      v.needsUpdate = true;
      s_lastS = curTime;
    }
  }
}

static void processMouse(double curTime) {
  auto &v = g_viewer;

  // 鼠标位置跟踪
  POINT cursorPos;
  if (!GetCursorPos(&cursorPos))
    return;

  // 检查鼠标是否真的在我们的窗口上（而非上层窗口）
  // always_on_top=false时，其他窗口可能在icc上面
  HWND hwndUnderCursor = WindowFromPoint(cursorPos);
  bool mouseOnOurWindow = (hwndUnderCursor == g_hwnd);

  // 更新鼠标位置（无论在哪个窗口上都需要跟踪）
  double newMouseX = (double)cursorPos.x;
  double newMouseY = (double)cursorPos.y;
  double mouseMoveDist =
      std::sqrt((newMouseX - v.lastMouseX) * (newMouseX - v.lastMouseX) +
                (newMouseY - v.lastMouseY) * (newMouseY - v.lastMouseY));
  v.lastMouseX = newMouseX;
  v.lastMouseY = newMouseY;

  // 鼠标穿透由 updateWindowHitRegion 处理（每帧更新窗口命中区域）
  bool onImg = v.isPointOnImage((float)cursorPos.x, (float)cursorPos.y);
  if (v.residentMode) {
    if (!onImg) {
      v.mouseWasOnImage = false;
      v.isDragging = false;
      return; // 驻留模式：鼠标不在图片上→不处理后续鼠标逻辑
    }
  }
  v.mouseOnImage = onImg;
  
  // 设置窗口/右键菜单打开时：鼠标事件不透传到图片区域
  // 注意：不能用ImGui::GetIO().WantCaptureMouse，因为主渲染窗口##icc也是ImGui窗口，
  // WantCaptureMouse在鼠标位于主窗口时也为true，会导致所有鼠标操作被拦截。
  if (isSettingsOpen()) {
      v.isDragging = false;
      // 更新RMB状态防止状态残留
      bool rmbDownNow = (GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0;
      static bool s_settingsRmbWasDown = false;
      s_settingsRmbWasDown = rmbDownNow;
      return;
  }
  bool ctrlDown = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
  // 视频控制面板区域不算"离开图片"（防止面板上移动鼠标导致退出）
  // 计算视频显示底部位置，面板在视频底部下方
  bool isVideoMedia = (v.isVideo || v.isAnimatedGif);
  bool mouseInPanel = false;
  if (isVideoMedia && v.dimsLoaded && v.baseW > 0) {
    float dispW = v.baseW * v.scale;
    float dispH = v.baseH * v.scale;
    float imgCX = v.screenW * 0.5f + v.offsetX;
    float imgCY = v.screenH * 0.5f + v.offsetY;
    float panelH = (float)g_config.videoPanelHeight;
    float panelX = imgCX - dispW * 0.5f;
    float panelW = dispW;
    float panelY = imgCY + dispH * 0.5f;
    if (panelY + panelH > v.screenH)
      panelY = v.screenH - panelH;
    if (panelY < 0)
      panelY = 0;
    float triggerTop = panelY - panelH * 0.8f;
    mouseInPanel = cursorPos.x >= (long)panelX &&
                   cursorPos.x <= (long)(panelX + panelW) &&
                   cursorPos.y >= (long)triggerTop &&
                   cursorPos.y <= (long)(panelY + panelH);
  }
  if (ctrlDown) {
    v.mouseWasOnImage = false;
  } else if ((onImg || mouseInPanel) && mouseOnOurWindow) {
    v.mouseWasOnImage = true;
  } else if (!g_testAll && !g_noExit && !v.residentMode && v.mouseWasOnImage &&
             !v.isDragging && !g_overlay.isDrawing &&
             !g_overlay.isDraggingPoint && !g_overlay.isDraggingCurve &&
             mouseMoveDist > 1.0) {
    v.shouldExit = true;
  }

  // 鼠标不在我们的窗口上（被其他窗口遮挡或已穿透到桌面）→ 不处理拖拽等交互
  if (!mouseOnOurWindow && !v.isDragging) {
    return;
  }

  // 图像拖拽 — 布料模式下同样更新offsetX/offsetY
  // 布料物理变形由updateSoftBody中的速度力驱动（叠加在位移之上）
  if (v.isDragging) {
    double dx = cursorPos.x - v.dragStartX;
    double dy = cursorPos.y - v.dragStartY;
    if (std::abs(dx) > g_config.dragThreshold ||
        std::abs(dy) > g_config.dragThreshold) {
      v.hasDragged = true;
      v.needsUpdate = true;
    }
    v.offsetX = v.dragOffX + (float)dx;
    v.offsetY = v.dragOffY + (float)dy;
    v.targetOffsetX = v.offsetX;
    v.targetOffsetY = v.offsetY;
  }

  // --- 右键交互: 线框可见→绘制曲线, 线框隐藏→戳刺+拖拽质点 ---
  bool rmbDown = (GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0;
  static bool s_rmbWasDown = false;
  static double s_rmbDownTime = 0;
  static double s_lastRmbClickTime = 0;
  static float s_rmbDownX = 0, s_rmbDownY = 0;
  static bool s_rmbDraggingParticle = false;
  static bool s_rmbLongPressed = false; // 长按已触发(防止松开时再触发单击)
  static bool s_dragInCurve = false;    // 拖动起点在曲线内

  auto screenToNorm = [&](POINT cp) -> ImVec2 {
    float dispW = v.baseW * v.scale;
    float dispH = v.baseH * v.scale;
    float cx = v.screenW * 0.5f + v.offsetX;
    float cy = v.screenH * 0.5f + v.offsetY;
    return screenToNormalized(ImVec2((float)cp.x, (float)cp.y), cx, cy, dispW,
                              dispH, (float)v.rotation);
  };

  if (rmbDown && !s_rmbWasDown) {
    s_rmbDownTime = curTime;
    s_rmbDownX = (float)cursorPos.x;
    s_rmbDownY = (float)cursorPos.y;
    s_rmbDraggingParticle = false;
    s_rmbLongPressed = false;
    s_dragInCurve = false;

    // 右键拖拽质点: 仅线框隐藏时生效(线框可见时用于绘制曲线)
    if (!g_overlay.visible && v.dimsLoaded && g_softbody.active &&
        v.isPointOnImage((float)cursorPos.x, (float)cursorPos.y)) {
      s_rmbDraggingParticle = true;
      // 判断按下位置在曲线内还是外
      ImVec2 downN = screenToNorm(cursorPos);
      s_dragInCurve = false;
      for (const auto &curve : g_softbody.curves) {
        if (downN.x >= curve.bbMin.x && downN.x <= curve.bbMax.x &&
            downN.y >= curve.bbMin.y && downN.y <= curve.bbMax.y) {
          if (pointInPolygon(downN.x, downN.y, curve.densePath)) {
            s_dragInCurve = true;
            break;
          }
        }
      }
    }
    // 线框可见时同时可以绘制曲线
    if (g_overlay.visible && v.dimsLoaded &&
        v.isPointOnImage((float)cursorPos.x, (float)cursorPos.y)) {
      g_overlay.isDrawing = true;
      g_overlay.drawPoints.clear();
      g_overlay.drawPoints.push_back(
          ImVec2((float)cursorPos.x, (float)cursorPos.y));
      v.needsUpdate = true;
    }
  } else if (rmbDown && s_rmbWasDown) {
    // 按住期间: 检测是否开始拖动, 取消绘制/柔体拖拽
    float moveDist = std::sqrt((float)std::pow(cursorPos.x - s_rmbDownX, 2) +
                               (float)std::pow(cursorPos.y - s_rmbDownY, 2));
    if (moveDist > g_config.dragThreshold) {
      // 已开始拖动, 取消可能的长按
      s_rmbLongPressed = false;
    } else {
      // 未移动, 到时间标记长按(释放时才真正触发)
      double holdDur = curTime - s_rmbDownTime;
      if (holdDur >= g_config.rmbHoldDuration &&
          holdDur <= g_config.longPressMaxDuration) {
        s_rmbLongPressed = true;
      } else if (holdDur > g_config.longPressMaxDuration) {
        s_rmbLongPressed = false;
      }
    }
    // 拖拽优先于绘制: 先处理drag, 再处理绘制
    if (s_rmbDraggingParticle) {
      float curMoveDist =
          std::sqrt((float)std::pow(cursorPos.x - s_rmbDownX, 2) +
                    (float)std::pow(cursorPos.y - s_rmbDownY, 2));
      if (curMoveDist > g_config.dragThreshold) {
        ImVec2 npos = screenToNorm(cursorPos);
        float scale = g_config.sbScale;
        float targetX = (npos.x * 2.0f - 1.0f) * scale;
        float targetY = (npos.y * 2.0f - 1.0f) * scale;

        // 截断检查: 拖拽距离过大则释放
        float dragBreak;
        if (g_softbody.hybridMode && s_dragInCurve) {
          dragBreak = g_config.sbRmbDragBreak;
        } else if (g_softbody.fullMeshMode) {
          dragBreak = (!g_config.clothEnabled && !g_softbody.hybridMode) ? 0.0f : g_config.sbClothRmbDragBreak;
        } else {
          dragBreak = g_config.sbRmbDragBreak;
        }
        // 计算从按下点到当前的归一化位移
        ImVec2 downNorm = screenToNorm({(LONG)s_rmbDownX, (LONG)s_rmbDownY});
        float dispNDC =
            sqrtf(powf(npos.x - downNorm.x, 2) + powf(npos.y - downNorm.y, 2));
        if (dispNDC > dragBreak) {
          s_rmbDraggingParticle = false;
        } else {
          // 混合模式: 曲线内drag用柔体参数(更小半径=更局部化), 曲线外用布料参数
          float dragRadius, dragStrength;
          if (g_softbody.hybridMode && s_dragInCurve) {
            dragRadius = g_config.sbRmbDragRadius;
            dragStrength = g_config.sbRmbDragStrength;
          } else if (g_softbody.fullMeshMode) {
            dragRadius = g_config.sbClothRmbDragRadius;
            dragStrength = g_config.sbClothRmbDragStrength;
          } else {
            dragRadius = g_config.sbRmbDragRadius;
            dragStrength = g_config.sbRmbDragStrength;
          }
          // type编码: 2=布料drag, 12=曲线内drag
          int dragType = (g_softbody.hybridMode && s_dragInCurve) ? 12 : 2;
          setGPUInteraction(dragType, downNorm.x, downNorm.y, 0, dragRadius,
                            targetX, targetY, dragStrength);
          v.needsUpdate = true;
        }
      }
    }
    // 绘制曲线(拖拽时不绘制)
    if (g_overlay.isDrawing && !s_rmbDraggingParticle) {
      g_overlay.drawPoints.push_back(
          ImVec2((float)cursorPos.x, (float)cursorPos.y));
      v.needsUpdate = true;
    }
  } else if (!rmbDown && s_rmbWasDown) {
    // RMB释放
    // 右键单击：同时弹出右键菜单（不影响柔体/布料冲击功能）
    if (!g_overlay.isDrawing) {
      double pressDur = curTime - s_rmbDownTime;
      float moveDist = std::sqrt(
          (float(cursorPos.x) - s_rmbDownX) * (float(cursorPos.x) - s_rmbDownX) +
          (float(cursorPos.y) - s_rmbDownY) * (float(cursorPos.y) - s_rmbDownY));
      if (pressDur < 0.3 && moveDist < g_config.dragThreshold) {
        // 弹出右键菜单（在鼠标位置）
        g_contextMenuTriggered = true;
        g_contextMenuX = (float)cursorPos.x;
        g_contextMenuY = (float)cursorPos.y;
      }
    }
    if (g_overlay.isDrawing) {
      if (g_overlay.drawPoints.size() >= 5) {
        float dispW = v.baseW * v.scale;
        float dispH = v.baseH * v.scale;
        float cx = v.screenW * 0.5f + v.offsetX;
        float cy = v.screenH * 0.5f + v.offsetY;
        std::vector<ImVec2> normPoints;
        normPoints.reserve(g_overlay.drawPoints.size());
        for (const auto &sp : g_overlay.drawPoints) {
          normPoints.push_back(
              screenToNormalized(sp, cx, cy, dispW, dispH, (float)v.rotation));
        }
        ImVec2 lineStart, lineEnd;
        if (isApproximatelyLinear(normPoints, 8.0f, lineStart, lineEnd)) {
          auto circle = circleAnchors(
              lineStart, lineEnd, g_config.bezierControlPoints, dispW, dispH);
          if (circle.size() >= 3) {
            g_overlay.pushUndo();
            g_overlay.currentCurves().push_back(BezierCurve{circle});
            g_overlay.save(g_overlay.currentImage);
            v.showToast("已添加圆形");
          }
        } else {
          if (g_overlay.addCurveFromFreehand(normPoints,
                                             g_config.bezierControlPoints))
            v.showToast("已添加曲线");
        }
      }
      g_overlay.isDrawing = false;
      g_overlay.drawPoints.clear();
      v.needsUpdate = true;
    }
    bool wasDragged = s_rmbDraggingParticle;
    if (s_rmbDraggingParticle) {
      g_softbody.releaseGrabbed();
      s_rmbDraggingParticle = false;
    }

    // 计算实际移动距离(用于判定是否为纯单击)
    float releaseMoveDist =
        std::sqrt((float)std::pow(cursorPos.x - s_rmbDownX, 2) +
                  (float)std::pow(cursorPos.y - s_rmbDownY, 2));
    // wasDragged应为"实际发生了拖拽移动", 而非仅按下时设的标志
    wasDragged = wasDragged && (releaseMoveDist >= g_config.dragThreshold);

    // 右键长按触发（鼠标抬起时判定）
    if (s_rmbLongPressed) {
      g_overlay.toggleVisible();
      v.showToast(g_overlay.visible ? "软体编辑" : "右键拖拽");
      v.needsUpdate = true;
    } else {
      // 右键单击检测 (快速松开+无拖拽, 且非长按)
      // 拖动过后不触发冲击，避免冲突
      double pressDur = curTime - s_rmbDownTime;
      float moveDist = releaseMoveDist;
      if (pressDur < 0.3 && moveDist < g_config.dragThreshold && !wasDragged) {
        // 单击: 仅线框隐藏时施加深度冲量
        if (!g_overlay.visible && g_softbody.active && v.dimsLoaded) {
          ImVec2 npos = screenToNorm(cursorPos);
          // 判断点击在曲线内还是外
          bool clickInCurve = false;
          if (g_softbody.hybridMode) {
            for (const auto &curve : g_softbody.curves) {
              if (npos.x >= curve.bbMin.x && npos.x <= curve.bbMax.x &&
                  npos.y >= curve.bbMin.y && npos.y <= curve.bbMax.y) {
                if (pointInPolygon(npos.x, npos.y, curve.densePath)) {
                  clickInCurve = true;
                  break;
                }
              }
            }
          }
          // 混合模式: 曲线内→柔体参数, 曲线外→布料参数
          float impulse, radius;
          if (g_softbody.hybridMode && clickInCurve) {
            impulse = g_config.sbRmbImpulse;
            radius = g_config.sbRmbImpulseRadius;
          } else if (g_softbody.fullMeshMode) {
            impulse = (!g_config.clothEnabled && !g_softbody.hybridMode) ? 0.0f : g_config.sbClothRmbImpulse;
            radius = g_config.sbClothRmbImpulseRadius;
          } else {
            impulse = g_config.sbRmbImpulse;
            radius = g_config.sbRmbImpulseRadius;
          }
          int pokeType = (g_softbody.hybridMode && clickInCurve) ? 11 : 1;
          // radius单位=米, 转为归一化坐标传给GPU: normDist = meters / (2*scale)
          float radiusNorm = radius / (2.0f * g_config.sbScale);
          setGPUInteraction(pokeType, npos.x, npos.y, impulse, radiusNorm, 0, 0, 0);
          v.needsUpdate = true;
        }
      }
    }
  }
  s_rmbWasDown = rmbDown;

  // --- 检查鼠标是否在视频控制面板区域 ---
  // 面板区域的左键点击由ImGui控件处理，不进入图片拖拽/单击逻辑
  float dispW_x = v.baseW * v.scale;
  float dispH_x = v.baseH * v.scale;
  float imgCX_x = v.screenW * 0.5f + v.offsetX;
  float imgCY_x = v.screenH * 0.5f + v.offsetY;
  float panelH_x = (float)g_config.videoPanelHeight;
  float panelX_x = imgCX_x - dispW_x * 0.5f;
  float panelW_x = dispW_x;
  float panelY_x = imgCY_x + dispH_x * 0.5f;
  if (panelY_x + panelH_x > v.screenH)
    panelY_x = v.screenH - panelH_x;
  if (panelY_x < 0)
    panelY_x = 0;
  float trigTop = panelY_x - panelH_x * 0.8f;
  bool panelVisible = videoControlPanelVisible();
  // 面板可见时拦截区域=面板自身+上方0.8倍面板高度的触发区
  float panelTop = trigTop;
  bool mouseOnPanel = (v.isVideo || v.isAnimatedGif) && panelVisible &&
                      cursorPos.x >= (long)panelX_x &&
                      cursorPos.x <= (long)(panelX_x + panelW_x) &&
                      cursorPos.y >= (long)panelTop &&
                      cursorPos.y <= (long)(panelY_x + panelH_x);

  // --- 贝塞尔曲线：左键拖拽控制点 ---
  bool lmbDown = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
  static int s_dragCurveIdx = -1, s_dragAnchorIdx = -1;
  static bool s_dragWholeCurve = false;
  static bool s_softBodyPoking = false;

  // 面板区域的左键操作交给ImGui控件，不处理图片拖拽/单击
  if (mouseOnPanel) {
    // 面板上释放鼠标：重置拖拽状态
    if (!lmbDown && v.lmbWasDown) {
      v.isDragging = false;
    }
    v.lmbWasDown = lmbDown;
    return; // 面板区域不处理后续
  }

  if (lmbDown && !v.lmbWasDown) {
    bool startedAnchorDrag = false;
    bool startedSoftBodyPoke = false;
    if (v.dimsLoaded && g_overlay.visible) {
      float dispW = v.baseW * v.scale;
      float dispH = v.baseH * v.scale;
      float cx = v.screenW * 0.5f + v.offsetX;
      float cy = v.screenH * 0.5f + v.offsetY;
      int ci, ai;

      // 优先：控制点拖拽
      if (findNearestAnchor((float)v.lastMouseX, (float)v.lastMouseY, cx, cy,
                            dispW, dispH, (float)v.rotation,
                            g_config.bezierHandleRadius, ci, ai)) {
        g_overlay.pushUndo(); // 拖拽前保存快照
        bool altDown = (GetAsyncKeyState(VK_MENU) & 0x8000) != 0;
        s_dragWholeCurve = altDown;
        if (s_dragWholeCurve)
          g_overlay.isDraggingCurve = true;
        else
          g_overlay.isDraggingPoint = true;
        g_overlay.dragCurveIdx = ci;
        g_overlay.dragAnchorIdx = ai;
        s_dragCurveIdx = ci;
        s_dragAnchorIdx = ai;
        g_overlay.dragCurveLastNorm =
            screenToNormalized(ImVec2((float)v.lastMouseX, (float)v.lastMouseY),
                               cx, cy, dispW, dispH, (float)v.rotation);
        v.needsUpdate = true;
        startedAnchorDrag = true;
      }
      // 次选：柔体戳刺（Shift+左键 或 中键）
      else if (g_softbody.active &&
               ((GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0 ||
                (GetAsyncKeyState(VK_MBUTTON) & 0x8000) != 0)) {
        ImVec2 npos =
            screenToNormalized(ImVec2((float)v.lastMouseX, (float)v.lastMouseY),
                               cx, cy, dispW, dispH, (float)v.rotation);
        setGPUInteraction(3, npos.x, npos.y, g_config.sbPokeStrength, 0.15f, 0,
                          0, 0);
        s_softBodyPoking = true;
        startedSoftBodyPoke = true;
        v.needsUpdate = true;
      }
    }
    if (!startedAnchorDrag && !startedSoftBodyPoke) {
      v.isDragging = true;
      v.hasDragged = false;
      v.mouseDownTime = curTime;
      v.dragStartX = v.lastMouseX;
      v.dragStartY = v.lastMouseY;
      v.dragOffX = v.offsetX;
      v.dragOffY = v.offsetY;
    }
  }

  // 左键长按状态跟踪（在释放时判定）
  // 有效区间 [residentHoldDuration, longPressMaxDuration]，超过上限取消
  static bool s_lmbLongPressed = false;
  if (lmbDown && v.lmbWasDown && !s_lmbLongPressed && v.isDragging &&
      !v.hasDragged && !g_overlay.isDraggingPoint &&
      !g_overlay.isDraggingCurve && !s_softBodyPoking) {
    double holdDur = curTime - v.mouseDownTime;
    float moveDist = std::sqrt((float)std::pow(v.lastMouseX - v.dragStartX, 2) +
                               (float)std::pow(v.lastMouseY - v.dragStartY, 2));
    if (holdDur >= g_config.residentHoldDuration &&
        holdDur <= g_config.longPressMaxDuration &&
        moveDist < g_config.dragThreshold * 3) {
      s_lmbLongPressed = true;
    }
  } else if (lmbDown && v.lmbWasDown && s_lmbLongPressed) {
    if (curTime - v.mouseDownTime > g_config.longPressMaxDuration)
      s_lmbLongPressed = false;
  }

  // 拖拽时更新控制点位置
  if ((g_overlay.isDraggingPoint || g_overlay.isDraggingCurve) && lmbDown &&
      s_dragCurveIdx >= 0) {
    float dispW = v.baseW * v.scale;
    float dispH = v.baseH * v.scale;
    float cx = v.screenW * 0.5f + v.offsetX;
    float cy = v.screenH * 0.5f + v.offsetY;
    ImVec2 npos =
        screenToNormalized(ImVec2((float)v.lastMouseX, (float)v.lastMouseY), cx,
                           cy, dispW, dispH, (float)v.rotation);
    auto &curves = g_overlay.currentCurves();
    if (s_dragCurveIdx < (int)curves.size()) {
      if (g_overlay.isDraggingCurve) {
        ImVec2 delta(npos.x - g_overlay.dragCurveLastNorm.x,
                     npos.y - g_overlay.dragCurveLastNorm.y);
        for (auto &a : curves[s_dragCurveIdx].anchors) {
          a.x += delta.x;
          a.y += delta.y;
        }
        g_overlay.dragCurveLastNorm = npos;
      } else {
        if (s_dragAnchorIdx < (int)curves[s_dragCurveIdx].anchors.size())
          curves[s_dragCurveIdx].anchors[s_dragAnchorIdx] = npos;
      }
    }
    v.needsUpdate = true;
  }

  // 柔体持续戳刺（按住时）
  if (s_softBodyPoking && lmbDown && g_softbody.active) {
    float dispW = v.baseW * v.scale;
    float dispH = v.baseH * v.scale;
    float cx = v.screenW * 0.5f + v.offsetX;
    float cy = v.screenH * 0.5f + v.offsetY;
    ImVec2 npos =
        screenToNormalized(ImVec2((float)v.lastMouseX, (float)v.lastMouseY), cx,
                           cy, dispW, dispH, (float)v.rotation);
    setGPUInteraction(3, npos.x, npos.y, g_config.sbPokeStrength * 0.3f, 0.15f,
                      0, 0, 0);
    v.needsUpdate = true;
  }
  // 更新悬停状态
  if (!lmbDown && v.dimsLoaded && g_overlay.visible) {
    float dispW = v.baseW * v.scale;
    float dispH = v.baseH * v.scale;
    float cx = v.screenW * 0.5f + v.offsetX;
    float cy = v.screenH * 0.5f + v.offsetY;
    int ci, ai;
    if (findNearestAnchor((float)v.lastMouseX, (float)v.lastMouseY, cx, cy,
                          dispW, dispH, (float)v.rotation,
                          g_config.bezierHandleRadius, ci, ai)) {
      g_overlay.hoverCurveIdx = ci;
      g_overlay.hoverAnchorIdx = ai;
      v.needsUpdate = true;
    } else {
      if (g_overlay.hoverCurveIdx >= 0) {
        g_overlay.hoverCurveIdx = -1;
        g_overlay.hoverAnchorIdx = -1;
        v.needsUpdate = true;
      }
    }
  }

  // LMB 释放
  if (!lmbDown && v.lmbWasDown) {
    if (g_overlay.isDraggingPoint || g_overlay.isDraggingCurve) {
      g_overlay.isDraggingPoint = false;
      g_overlay.isDraggingCurve = false;
      g_overlay.dragCurveIdx = -1;
      g_overlay.dragAnchorIdx = -1;
      s_dragCurveIdx = -1;
      s_dragAnchorIdx = -1;
      s_dragWholeCurve = false;
      g_overlay.save(g_overlay.currentImage);
      v.needsUpdate = true;
    }
    if (s_softBodyPoking) {
      s_softBodyPoking = false;
    }
    // 左键长按触发驻留模式（鼠标抬起时判定）
    if (s_lmbLongPressed) {
      s_lmbLongPressed = false;
      v.isDragging = false;
      v.residentMode = !v.residentMode;
#ifdef _WIN32
      setResidentMode(v.residentMode);
#endif
      v.showToast(v.residentMode ? "驻留模式: 开" : "驻留模式: 关");
      v.needsUpdate = true;
    } else if (v.isDragging) {
      v.isDragging = false;
      if (!v.hasDragged &&
          (curTime - v.mouseDownTime) * 1000.0 < g_config.clickThresholdMs) {
        if ((curTime - v.lastClickTime) < 0.35) {
          // 双击：撤销第一次单击的滚轮模式切换，取消toast，改为切换全屏
          toggleWheelMode();
          v.pendingWheelToast = false;
          v.videoFullscreen = !v.videoFullscreen;
          if (v.videoFullscreen) {
            v.savedScale = v.scale;
            v.savedOffsetX = v.offsetX;
            v.savedOffsetY = v.offsetY;
            v.scale = 1.0f;
            v.offsetY = 0;
            if (v.currentNaturalW > 0 && v.currentNaturalH > 0) {
              float maxW = v.screenW, maxH = v.screenH;
              float ratio =
                  std::min(maxW / v.currentNaturalW, maxH / v.currentNaturalH);
              v.baseW = (float)v.currentNaturalW * ratio;
              v.baseH = (float)v.currentNaturalH * ratio;
            }
          } else {
            v.scale = v.savedScale;
            v.offsetX = v.savedOffsetX;
            v.offsetY = v.savedOffsetY;
            v.calcBaseSize(v.currentNaturalW, v.currentNaturalH);
          }
          v.targetScale = v.scale;
          v.needsUpdate = true;
        } else {
          // 单击：立即切换滚轮模式，toast延迟到确认不是双击后显示
          toggleWheelMode();
          v.pendingWheelToast = true;
          v.pendingWheelToastTime = curTime;
        }
        v.lastClickTime = curTime;
      }
    }
  }
  v.lmbWasDown = lmbDown;

  // 延迟显示滚轮模式toast（确认不是双击后才显示）
  if (v.pendingWheelToast && (curTime - v.pendingWheelToastTime) > 0.35) {
    v.pendingWheelToast = false;
    v.showToast(v.wheelMode == WheelMode::Zoom ? "滚轮: 缩放" : "滚轮: 切换");
  }
}

void processRawInput() { processRawInputImpl(); }

void processWin32Input(double curTime) {
  processKeyboard(curTime);
  processMouse(curTime);
}

#else
void processWin32Input(double) {}
#endif
