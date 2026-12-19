// ============================================================================
// fcc — 输入处理实现：GLFW 回调 + Win32 原始输入
// ============================================================================
#include "crt_safe.h"
#include "input_handler.h"
#include "input_events.h"
#include "config.h"
#include "crash_report.h" // 崩溃报告窗口键鼠拦截
#include "hot_reload_error.h" // 热重载报错窗口键鼠拦截; Ctrl+C/Ctrl+A实际复制/全选
#include "hot_reload.h"      // requestForceScan (Ctrl+L强制扫描)
#include "curve.h"
#include "weather_system.h" // 天际线拖动 → weather 天际线参数 (#2131)
#include "airwave.h"       // (#2998) 声浪面板统一关闭入口(悬停关闭链接入)
#include "capture_recorder.h"  // #2304 截屏(FB)/录屏/面板
#include "share_program.h"    // #2410 制作分享程序(Alt+S/远程action)
#ifdef _WIN32
#include "screenshot_tool.h"  // #2304 全屏截屏(原屏幕截屏)+热键去重(仅Win)
#endif
#include "file_write_guard.h"
#include "i18n.h"
#include "image_list.h"
#include "image_ops.h"
#include "image_save.h"
#include "keybind_system.h"
#include "zoom_step.h" // 滚轮缩放像素步进(Shift=1显示像素)
#include "input_core.h"     // (#3049) 统一事件系统: 原始滚轮入核心 + 帧手势查询
#include "platform_time.h"  // (#3049) platformGetTime(事件时刻基准)
#include "log.h"
#include "wake_registry.h"   // 序14/16: pending进入编辑器即时唤醒
#include "adaptive_quality.h" // 特效级别切换
#include "dyn_mode.h"         // 动态模式切换(#3443)
#include "debug_server.h"     // toggle_debug_server 动作
#include "env.h"              // debugServerPort 记录
#include "llm/llm_ui.h"       // toggle_llm_chat 动作(AI助手窗口)
#include "pay/pay_stub.h"
#include "updater.h"  // check_update/update_download 动作（关于页按钮同款）     // 付费对话框动作 open_pay_dialog/pay_*（密文侧分发）
#include "dx11_context.h" // g_fastRenderMode
#include "dx11_sky.h"     // #2762 天空右键拖动 shouldRun 判定
#include "warp_boot.h"    // #2785 WARP先行期右键菜单门卫(holdsPresentation)
#include "media_api.h"
#include "music_control_panel.h"
#include "photo_editor/editor.h"
#include "photo_editor/editor_ui.h"
#include "plugins/plugin_host.h"
#include "renderer.h" // 用于 g_window
#include "corner_about.h"  // #3078 #15550: 图片左下角「风吹吹+版本」关于徽标悬停/点击
#include <atomic>     // (#2946) RPC合成拖拽请求队列
#include "settings_ui.h"
#include "softbody.h"
#include "softbody_render.h"
#include "vendored_stb_write.h"
#include "video_control_panel.h"
#include "viewer.h"
#include <imgui.h>
#include "imgui_internal.h"

// 粒子系统
#include "particle/particle_ui.h"

#ifdef _WIN32
#include "platform_win32.h"
#include "desktop_wallpaper.h"
#include "mouse_sampler.h" // setPointerDomain(trackCursor喂入光标命中域)
#endif


// 统一键码常量: GL构建=glfw3.h原文; DX构建(GLFW移除)=本地同值常量
// (F#2173, 见 fcc_keycodes.h)
#include "platform_time.h"
#include "fcc_keycodes.h"
#include <algorithm>
#include <cmath>
#include <filesystem>
#include <map>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <shellapi.h>
#include <shlobj.h>
#include <windows.h>
#endif

namespace fs = std::filesystem;

// ============================================================================
// 视频截帧 — 保存当前视频帧到用户图片目录（或自定义目录）
// ============================================================================
// 宽窄转换：由 str_convert.h 提供
#include "str_convert.h"
using namespace fcc;

static std::string getUserPicturesDir() {
#ifdef _WIN32
  PWSTR path = nullptr;
  if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Pictures, 0, nullptr, &path))) {
    std::wstring ws(path);
    CoTaskMemFree(path);
    return wideToUtf8(ws);
  }
#endif
  return std::string(fcc::envGet("USERPROFILE") ? fcc::envGet("USERPROFILE")
                                                : ".") +
         "\\Pictures";
}

static std::string getVideoFrameSaveDir() {
  // #10893: 视频截帧统一使用截屏录屏保存目录(captureSaveDir, 空=用户图片目录)
  if (!g_config.captureSaveDir.empty() && fs::exists(g_config.captureSaveDir))
    return g_config.captureSaveDir;
  return getUserPicturesDir();
}

// stbi write callback: 写入FILE*
static void stbiWriteCallback(void *context, void *data, int size) {
  fwrite(data, 1, size, (FILE *)context);
}

static std::string sanitizeFileStem(std::string s) {
  for (char &c : s) {
    if (c == '/' || c == '\\' || c == ':' || c == '*' || c == '?' || c == '"' ||
        c == '<' || c == '>' || c == '|')
      c = '_';
  }
  while (!s.empty() && (s.back() == ' ' || s.back() == '.'))
    s.pop_back();
  if (s.empty())
    s = "frame";
  return s;
}

static bool grabVideoFramePixels(std::vector<uint8_t> &pixels, int &fw, int &fh) {
  // 1) 渲染器缓存（DX11 SW / GL FBO 回读），暂停时仍保留最后一帧
  const uint8_t *cached = nullptr;
  int cw = 0, ch = 0;
  if (getLastVideoSWFrame(&cached, &cw, &ch) && cached && cw > 0 && ch > 0) {
    pixels.assign(cached, cached + (size_t)cw * ch * 4);
    fw = cw;
    fh = ch;
    return true;
  }
  // 2) 播放器 triple-buffer 直接 peek（不依赖“未消费新帧”）
  if (media::copyLatestSW(pixels, fw, fh))
    return true;
  // 3) 回退 renderToSW（仅当恰有新帧时成功）
  if (!media::available())
    return false;
  fw = media::frameW();
  fh = media::frameH();
  if (fw <= 0 || fh <= 0)
    return false;
  pixels.resize((size_t)fw * fh * 4);
  if (media::renderToSW(pixels.data(), fw, fh))
    return true;
  // 尺寸可能被渲染封顶，再用缓存尺寸重试
  if (cw > 0 && ch > 0) {
    fw = cw;
    fh = ch;
    pixels.resize((size_t)fw * fh * 4);
    if (media::renderToSW(pixels.data(), fw, fh))
      return true;
  }
  return false;
}

void saveVideoFrame() {
  FileWriteGuard writeGuard;
  auto &v = g_viewer;
  if (!v.isVideo && !v.isAnimatedGif)
    return;

  try {
    std::vector<uint8_t> pixels;
    int fw = 0, fh = 0;
    if (!grabVideoFramePixels(pixels, fw, fh)) {
      dbgPrint("[截帧] 无法获取当前帧 (cached/peek/renderToSW 均失败)\n");
      v.showToast(std::string(_("视频截帧")) + " FAILED");
      return;
    }

    std::string dir = getVideoFrameSaveDir();
    std::wstring wDir = utf8ToWide(dir);
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(wDir), ec);

    // 用宽路径取 stem，避免中文文件名在 path::string() 下损坏/抛异常
    std::string src = v.images.source(v.images.currentIndex());
    if (src.empty())
      src = v.currentSource;
    std::wstring wStem = std::filesystem::path(utf8ToWide(src)).stem().wstring();
    std::string stem = sanitizeFileStem(wideToUtf8(wStem));

    double pos = media::available() ? media::position() : 0.0;
    int totalMs = (int)(pos * 1000);
    if (totalMs < 0)
      totalMs = 0;
    char timeStr[32];
    snprintf(timeStr, sizeof(timeStr), "%02d_%02d_%03d", totalMs / 60000,
             (totalMs / 1000) % 60, totalMs % 1000);
    std::string filename = stem + "_" + timeStr + ".jpg";
    std::string outPath = dir + "\\" + filename;
    int dup = 1;
    while (std::filesystem::exists(std::filesystem::path(utf8ToWide(outPath)),
                                   ec)) {
      filename = stem + "_" + timeStr + "_" + std::to_string(dup++) + ".jpg";
      outPath = dir + "\\" + filename;
    }

    std::wstring wOutPath = utf8ToWide(outPath);
    FILE *fp = fcc::wfopen(wOutPath.c_str(), L"wb");
    if (!fp) {
      dbgPrint("[截帧] 无法创建文件: %s\n", outPath.c_str());
      v.showToast(std::string(_("视频截帧")) + " FAILED");
      return;
    }
    int q = g_config.jpegQuality;
    if (q < 1) q = 1;
    if (q > 100) q = 100;
    int ok = stbi_write_jpg_to_func(stbiWriteCallback, fp, fw, fh, 4,
                                    pixels.data(), q);
    fclose(fp);
    if (ok) {
      dbgPrint("[截帧] 已保存 %dx%d -> %s\n", fw, fh, outPath.c_str());
      capture::noteLastShotPath(outPath);  // #10880: rpc/自动化路径查询
      // (#2893) filename动态 → 稳定身份键
      v.showToast(std::string(_("视频截帧")) + " -> " + filename,
                  g_config.toastDuration, kToastColDefault, "视频截帧");
    } else {
      dbgPrint("[截帧] JPEG 编码失败 %dx%d\n", fw, fh);
      v.showToast(std::string(_("视频截帧")) + " FAILED");
    }
  } catch (const std::exception &e) {
    dbgPrint("[截帧] 异常: %s\n", e.what());
    v.showToast(std::string(_("视频截帧")) + " FAILED");
  } catch (...) {
    dbgPrint("[截帧] 未知异常\n");
    v.showToast(std::string(_("视频截帧")) + " FAILED");
  }
}

// ============================================================================
// 调试标志
// ============================================================================
bool g_noExit = false;  // --no-exit: 不自动退出(鼠标移出图片不退出)
int g_debugExitSec = 0; // --exit-sec N>0: 调试/自动测试模式(旁路驻留门, 允许后台键盘注入)

// F1键状态(全局共享, 避免设置窗口打开/关闭时重复触发)
bool g_f1WasDownGlobal = false;

// 全局按键边缘触发状态（跨设置/非设置模式共享，避免设置关闭后同帧/下帧重复触发）
static bool g_keyWasDown[4608] =
    {}; // indexed by GLFW key code (max=0x1105=4357 for media keys)
static bool g_escWasDownGlobal = false;
static bool g_enterWasDownGlobal = false;

// VK to GLFW key code mapping table (shared)
struct VKMapEntry {
  int vk;
  int glfw;
};
static const VKMapEntry g_vkToGlfw[] = {
    {0x08, 259},
    {0x09, 258},
    {0x0D, 257},
    {0x1B, 256},
    {0x20, 32},
    {0x21, 266},
    {0x22, 267},
    {0x23, 269},
    {0x24, 268},
    {0x25, 263},
    {0x26, 265},
    {0x27, 262},
    {0x28, 264},
    {0x2D, 260},
    {0x2E, 261},
    {0x30, 48},
    {0x31, 49},
    {0x32, 50},
    {0x33, 51},
    {0x34, 52},
    {0x35, 53},
    {0x36, 54},
    {0x37, 55},
    {0x38, 56},
    {0x39, 57},
    {0x41, 65},
    {0x42, 66},
    {0x43, 67},
    {0x44, 68},
    {0x45, 69},
    {0x46, 70},
    {0x47, 71},
    {0x48, 72},
    {0x49, 73},
    {0x4A, 74},
    {0x4B, 75},
    {0x4C, 76},
    {0x4D, 77},
    {0x4E, 78},
    {0x4F, 79},
    {0x50, 80},
    {0x51, 81},
    {0x52, 82},
    {0x53, 83},
    {0x54, 84},
    {0x55, 85},
    {0x56, 86},
    {0x57, 87},
    {0x58, 88},
    {0x59, 89},
    {0x5A, 90},
    {0x70, 290},
    {0x71, 291},
    {0x72, 292},
    {0x73, 293},
    {0x74, 294},
    {0x75, 295},
    {0x76, 296},
    {0x77, 297},
    {0x78, 298},
    {0x79, 299},
    {0x7A, 300},
    {0x7B, 301},
    {0xBA, 59},
    {0xBB, 61},
    {0xBC, 44},
    {0xBD, 45},
    {0xBE, 46},
    {0xBF, 47},
    {0xDB, 91},
    {0xDC, 92},
    {0xDD, 93},
    {0xC0, 96},
    // Media keys (VK -> FCC extended key codes)
    {VK_MEDIA_PLAY_PAUSE, FCC_KEY_MEDIA_PLAY_PAUSE},
    {VK_MEDIA_PREV_TRACK, FCC_KEY_MEDIA_PREV_TRACK},
    {VK_MEDIA_NEXT_TRACK, FCC_KEY_MEDIA_NEXT_TRACK},
    {VK_VOLUME_UP, FCC_KEY_VOLUME_UP},
    {VK_VOLUME_DOWN, FCC_KEY_VOLUME_DOWN},
    {VK_VOLUME_MUTE, FCC_KEY_VOLUME_MUTE},
};
static constexpr int g_vkToGlfwCount =
    sizeof(g_vkToGlfw) / sizeof(g_vkToGlfw[0]);

// GLFW 键码 → Win32 VK（g_vkToGlfw 表反查; 字母数字键两者本就相同, 兜底直返）
static int glfwToVkKey(int glfwKey) {
  for (int i = 0; i < g_vkToGlfwCount; ++i)
    if (g_vkToGlfw[i].glfw == glfwKey) return g_vkToGlfw[i].vk;
  return glfwKey;
}

// (#3049) 统一输入模块读取封装 — 全部键鼠状态改取自 input_core(消息驱动真值+
// 电平对账兜底)。各处不再直接 GetAsyncKeyState/GetCursorPos: 旧逐帧轮询在
// 同帧内 DOWN+UP 或休眠期丢边沿(点击丢失类bug根因), 且各源时刻不一致。
static bool inBtn(int vk) { return inputcore::mouseDown(vk); }
static bool inKey(int vk) { return inputcore::keyDown(vk); }
static bool inCursor(POINT *p) {
  if (!p) return false;
  inputcore::cursor(p);
  return true;
}

// Get current modifier flags (event-driven state)
static int getCurrentMods() {
  return (int)inputcore::mods();  // (#3049) 修饰键单一真值(核心消息态∪异步电平)
}

// (#3049 序3) 通用输入方式绑定注册(定义在 mouseOnAnyUiWindow 之后, 需其判定)
static void inputRegisterGeneralBind();

void inputEnsureVkMap() {
  static bool once = false;
  if (once)
    return;
  once = true;
  for (int i = 0; i < g_vkToGlfwCount; i++)
    inputRegisterVkGlfw(g_vkToGlfw[i].vk, g_vkToGlfw[i].glfw);
  inputRegisterGeneralBind();  // (#3049 序3) 通用输入方式绑定(手势/笔/触摸/手柄)
}

// ============================================================================
// fcc 独立面板窗口统一枚举 — 输入层豁免的根治机制
// ============================================================================
// fcc 的 UI 面板(设置/物理参数/线框设置/粒子特效编辑/天气/关联提示/
// 崩溃报告/热重载报错/AI助手/截屏工具/性能面板/3D查看器/插件面板/
// 右键菜单与下拉框…)都是 ImGui 独立窗口。输入层不再逐面板维护豁免
// 名单, 统一遍历 ImGui 窗口表判定: 新增面板零改动自动纳入速退豁免。
// 排除项(非面板语义, 见各分支注释):
static bool isIndependentPanelWindow(const ImGuiWindow *window) {
  if (!window || !window->Active || window->Hidden) return false;
  if (window->Flags & ImGuiWindowFlags_ChildWindow)
    return false;   // 子区域: 所属父窗口已覆盖
  if (window->Flags & ImGuiWindowFlags_Tooltip)
    return false;   // hover 瞬态提示, 不构成面板
  const char *name = window->Name;
  if (!name) return false;
  if (strcmp(name, "##fcc") == 0)
    return false;   // 全屏主窗口 = 图片本体(速退判定的对象)
  if (strcmp(name, "##vpanel") == 0 || strcmp(name, "##mpanel") == 0)
    return false;   // 视频/音乐控制面板: 常驻且自动淡入淡出, 其速退语义
                    // 由 mouseInPanel 矩形豁免承担(保持"鼠标离视频区即退")
  if (strcmp(name, "##fbx3dpanel") == 0)
    return false;   // FBX 3D查看模式常驻调节面板(#2055, 锚定图片左上角随图
                    // 常驻, 不可关闭): 同 ##vpanel 语义, 其速退豁免由
                    // isMouseOnFbx3DPanel 矩形承担 — 否则面板常驻=速退永久失效
  if (strcmp(name, "###PayBadgeWin") == 0)
    return false;   // 图片右下角常驻徽章隐形热区(非交互面板, 常驻会令
                    // 速退永久失效)
  if (strstr(name, "Raw GLFW events") != nullptr)
    return false;   // 后端调试日志窗口(与滚轮/hitRgn排除名单同款)
  return true;
}

// 是否有任意独立面板窗口打开 — 速退"离图退出"判定/ESC关闭的豁免依据:
// 面板打开期间用户在与 UI 交互, 鼠标不在图片上不应判定为离图退出。
// 注: ImGui 窗口表 Active 为上一渲染帧状态(存在一帧滞后), 打开当帧由
// 各面板的权威即时状态(isSettingsOpen/isPanelVisible…)补充覆盖。
static bool anyPanelWindowOpen(bool excludeEditorUI = false) {
  if (!GImGui) return false;
  for (ImGuiWindow *window : GImGui->Windows) {
    // 编辑器模式: 编辑器自身UI(工具##EdLeft/图层##EdRight/保存确认##EdSaveDlg
    // 等 ##Ed* 顶层窗)是编辑器常驻界面而非"Esc可关面板"。excludeEditorUI 时
    // 跳过(仅escCloseImGuiUI③使用) — 否则编辑模式下③恒"让位", editor_exit
    // (Esc退出编辑器)被挡死。其余调用点(速退/休眠)不受影响。
    if (excludeEditorUI && editor::isEditorActive() && window->Name &&
        strstr(window->Name, "##Ed") != nullptr)
      continue;
    if (isIndependentPanelWindow(window)) return true;
  }
  return false;
}

// (#10885) 光标是否位于任意 ImGui UI 面板/弹窗矩形上 — 粒子鼠标交互的
// 「图片域左键」判定之一(与 anyPanelWindowOpen 的速退语义不同: 那里排除
// vpanel/mpanel/PayBadge 等常驻面板, 这里必须包含它们 — 面板控件上按住
// 左键调参数属于UI操作, 不应触发昆虫/鸟/鱼群驱散模式长按转吸引)。
// 不能用 WantCaptureMouse: 全屏主窗口##fcc内的InvisibleButton会恒置位。
static bool mouseOnAnyUiWindow(const POINT &p) {
  if (!GImGui) return false;
  for (ImGuiWindow *window : GImGui->Windows) {
    if (!window || !window->Active || window->Hidden) continue;
    if (window->Flags & ImGuiWindowFlags_ChildWindow)
      continue; // 子区域: 所属父窗口矩形已覆盖
    if (window->Flags & ImGuiWindowFlags_Tooltip)
      continue; // hover瞬态提示, 不构成面板
    const char *name = window->Name;
    if (!name) continue;
    if (strcmp(name, "##fcc") == 0)
      continue; // 全屏主窗口 = 图片本体(交互对象本身)
    if (strcmp(name, "###PayBadgeWin") == 0)
      continue; // 右下角常驻徽章隐形热区(非交互面板)
    if (strstr(name, "Raw GLFW events") != nullptr)
      continue; // 后端调试日志窗口
    // ImGui窗口Pos=屏幕坐标(与cursorPos同域, 同pluginWindowHovered范式)
    if ((float)p.x >= window->Pos.x && (float)p.x <= window->Pos.x + window->Size.x &&
        (float)p.y >= window->Pos.y && (float)p.y <= window->Pos.y + window->Size.y)
      return true;
  }
  return false;
}

// (#2220) ImGui 独立面板/弹窗打开判定(主循环休眠条件用) — 弹窗打开期间
// 必须保持渲染: ImGui 的鼠标事件队列由消息泵入队、NewFrame 消费, 休眠则
// 事件停滞(菜单点击无反应/迟一拍执行/hover 死)。打开当帧由右键菜单触发
// 标志(输入线程置位, 无渲染帧滞后)权威覆盖; 稳态由窗口表承担(滞后一帧,
// 与 trackCursor settingsActive 同款双保险)。
bool anyPanelOrPopupOpen() {
  if (g_contextMenuTriggered) return true;
  return anyPanelWindowOpen();
}

// ============================================================================
// (#3049 序3, 风主令#15416) 通用输入方式自定义 — input_core 语义手势事件驱动
// ============================================================================
// keybind 新增 Gesture/Pen/Touch/Gamepad 输入类型(#15416「扩展为通用输入方式」):
// 点击/双击/长按/拖动按事件归属设备(物理鼠标→Gesture; pointer_input 触摸/笔合成
// 消息按 dwExtraInfo tag 归因→Touch/Pen; 注入→Gesture; 手柄 provider→Gamepad)
// 映射到绑定并投递动作。原有键盘(processKeyboard)/鼠标键/滚轮分发路径零改动,
// 已存 fcc.json 绑定(type 0/1/2)行为完全不变 → 可用性保持。
static BindInputType bindTypeForDevice(inputcore::Device d) {
  switch (d) {
    case inputcore::Device::Pen:
      return BindInputType::Pen;
    case inputcore::Device::Touch:
    case inputcore::Device::Touchpad:
      return BindInputType::Touch;
    case inputcore::Device::Gamepad:
      return BindInputType::Gamepad;
    default:
      return BindInputType::Gesture;  // Mouse / Virtual(程序化注入)
  }
}

static bool generalBindSubscriber(const inputcore::Event &ev) {
  BindInputType type = bindTypeForDevice(ev.device);
  int code = -1;
  switch (ev.type) {
    case inputcore::EvType::Click:
      code = FCC_GESTURE_KEY(FCC_GESTURE_CLICK, inputcore::buttonIndex(ev.code));
      break;
    case inputcore::EvType::DoubleClick:
      code = FCC_GESTURE_KEY(FCC_GESTURE_DOUBLECLICK, inputcore::buttonIndex(ev.code));
      break;
    case inputcore::EvType::LongPressBegin:
      code = FCC_GESTURE_KEY(FCC_GESTURE_LONGPRESS, inputcore::buttonIndex(ev.code));
      break;
    case inputcore::EvType::DragBegin:
      code = FCC_GESTURE_KEY(FCC_GESTURE_DRAG, inputcore::buttonIndex(ev.code));
      break;
    case inputcore::EvType::KeyDown:  // 手柄: provider 上报的按键按下(预留接口)
      if (ev.device != inputcore::Device::Gamepad) return false;
      code = ev.code;
      break;
    default:
      return false;  // 原子/时序事件不参与绑定
  }
  if (code < 0) return false;

  const int mods = (int)ev.mods;
  if (keybinds().isCapturing()) {
    // UI 面板/弹窗上的手势属于操作控件(点「添加」「取消」), 不参与捕获
    POINT p;
    inCursor(&p);
    if (type != BindInputType::Gamepad && mouseOnAnyUiWindow(p)) return false;
    keybinds().onCaptureInput(type, code, mods);  // 内部含 settingsSave
    return true;
  }

  auto actions = keybinds().findActions(type, code, mods);
  for (const auto &act : actions)
    queueUIAction(act);
  return !actions.empty();
}

// (#3399) 鼠标手势触发项 — 手势事件→action映射与订阅(事件系统注册机制#16518)
static bool isGestureTriggerAction(const std::string &name) {
  return name == "mouse_left_click" || name == "mouse_left_doubleclick" ||
         name == "mouse_left_longpress" || name == "mouse_right_doubleclick" ||
         name == "mouse_right_longpress";
}

// 手势语义事件→手势项action名(左键单击/双击/长按、右键双击/长按)
static const char *gestureTriggerAction(const inputcore::Event &ev) {
  const int btn = inputcore::buttonIndex(ev.code);
  switch (ev.type) {
    case inputcore::EvType::Click:
      return btn == 0 ? "mouse_left_click" : nullptr;  // 右键单击不在5项内
    case inputcore::EvType::DoubleClick:
      if (btn == 0) return "mouse_left_doubleclick";
      return btn == 1 ? "mouse_right_doubleclick" : nullptr;
    case inputcore::EvType::LongPressBegin:
      if (btn == 0) return "mouse_left_longpress";
      return btn == 1 ? "mouse_right_longpress" : nullptr;
    default:
      return nullptr;
  }
}

// 鼠标手势订阅: 手势发生→投递对应action(主线程pumpUIActions分发→触发所绑按键功能)
static bool mouseGestureTriggerSubscriber(const inputcore::Event &ev) {
  const char *action = gestureTriggerAction(ev);
  if (!action)
    return false;
  queueUIAction(action);
  return true;
}

static void inputRegisterGeneralBind() {
  inputcore::subscribe("keybind_general", generalBindSubscriber);
  // (#3399) 鼠标手势触发项订阅(左键单击/双击/长按、右键双击/长按)
  inputcore::subscribe("keybind_mouse_gesture", mouseGestureTriggerSubscriber);
}

// ============================================================================
// #2220 Esc统一关闭链 — 替代旧"ESC名单"三处重复if-else链
// 语义(风主钦定): Esc明确先关闭ImGui界面; 没有弹出ImGui时才退出程序。
// ============================================================================
static bool s_closeImGuiPopupsReq = false;

void requestCloseImGuiPopups() { s_closeImGuiPopupsReq = true; }

void consumeCloseImGuiPopupsRequest() {
  if (!s_closeImGuiPopupsReq) return;
  s_closeImGuiPopupsReq = false;
  // ref=nullptr → 清空整个弹窗栈(右键菜单/嵌套子菜单/下拉框/模态确认框)
  ImGui::ClosePopupsOverWindow(nullptr, true);
}

// ============================================================================
// (#2998) 鼠标悬停 ImGui 面板/窗口 — Esc/退出热键(默认q) 优先关闭之
// ============================================================================
// 风主令: 鼠标位于某个 imgui 面板/窗口上时, 按Esc键/退出热键要优先关闭
// 该面板, 而非直接退出 fcc。按悬停对象精准定位关闭(与 escCloseImGuiUI
// 的键盘Esc关闭链互补, 后者不看鼠标):
//   ① toast/hover提示面板(前景drawlist, 浮于所有窗口之上)在鼠标下→隐藏;
//   ② 有专属关闭入口的面板(设置/物理参数/线框/天气/特效编辑/AI助手/
//     截屏录屏…)→调其关闭函数, 只关悬停者;
//   ③ 无关闭入口的面板(3D查看器调节面板/模型自选/截图工具条/插件面板/
//     视频音乐控制条…)→悬停=用户正与UI交互, 仅拦截(不退出不关闭),
//     面板由各自交互关闭(同escCloseImGuiUI③语义)。
// 编辑器模式不参与: 编辑器骨架面板(工具/图层)常驻全屏, Esc/q的编辑器
// 语义(#2906/#14777互斥链: requestExitEditor)不掺入悬停劫持。
// 注: 窗口表为上一渲染帧状态(一帧滞后, 同anyPanelWindowOpen范式);
// io.MousePos 由 WndProc 即时更新; 窗口名匹配走###稳定ID段或_()运行时
// 译文(与各面板Begin标题同源同值, 语言切换自动一致)。
static bool closeHoveredImGuiPanel() {
  if (!GImGui || editor::isEditorActive())
    return false;
  // 弹窗族(右键菜单/下拉框)打开: 先关弹窗(分层关闭, 同Esc①语义;
  // requestCloseImGuiPopups幂等, 帧内统一消费)
  if (GImGui->OpenPopupStack.Size > 0) {
    requestCloseImGuiPopups();
    return true;
  }
  const ImVec2 mp = ImGui::GetIO().MousePos;
  // ① toast/hover提示面板在鼠标下 → 关闭之(自带矩形为实测显示矩形)
  if (g_toastRect.valid && !g_viewer.toastText.empty() &&
      mp.x >= g_toastRect.x1 && mp.x <= g_toastRect.x2 &&
      mp.y >= g_toastRect.y1 && mp.y <= g_toastRect.y2) {
    g_viewer.hideToast();
    return true;
  }
  if (g_hoverTipRect.valid && !g_viewer.hoverTipText.empty() &&
      mp.x >= g_hoverTipRect.x1 && mp.x <= g_hoverTipRect.x2 &&
      mp.y >= g_hoverTipRect.y1 && mp.y <= g_hoverTipRect.y2) {
    g_viewer.hideHoverTip();
    return true;
  }
  // ② 鼠标下最上层UI窗口(窗口表=提交序, 后者盖前者; 含vpanel/mpanel
  // 控制条——悬停=与UI交互, 排除口径同 mouseOnAnyUiWindow)
  const ImGuiWindow *hover = nullptr;
  for (ImGuiWindow *w : GImGui->Windows) {
    if (!w || !w->Active || w->Hidden)
      continue;
    if (w->Flags & ImGuiWindowFlags_ChildWindow)
      continue;   // 子区域: 所属父窗口矩形已覆盖
    if (w->Flags & ImGuiWindowFlags_Tooltip)
      continue;   // hover瞬态提示, 不构成面板
    const char *name = w->Name;
    if (!name)
      continue;
    if (strcmp(name, "##fcc") == 0)
      continue;   // 全屏主窗口 = 图片本体(退出判定的对象)
    if (strcmp(name, "###PayBadgeWin") == 0)
      continue;   // 右下角常驻徽章隐形热区(非交互面板)
    if (strstr(name, "Raw GLFW events") != nullptr)
      continue;   // 后端调试日志窗口
    if (mp.x < w->Pos.x || mp.x > w->Pos.x + w->Size.x ||
        mp.y < w->Pos.y || mp.y > w->Pos.y + w->Size.y)
      continue;
    hover = w;     // 保留最后命中(绘制序=顶层)
  }
  if (!hover)
    return false;
  const char *n = hover->Name;
  // ③ 专属关闭入口: 精准关闭悬停者(owner状态守卫防一帧滞后误开)
  if (strstr(n, "###SettingsWin")) {
    if (isSettingsOpen()) closeSettings();
    return true;
  }
  if (strstr(n, "###PhysicsParamsWin")) {
    if (isPhysicsParamsOpen()) closePhysicsParams();
    return true;
  }
  if (strstr(n, "###CurvePhysicsWin")) {
    if (isCurvePhysicsOpen()) closeCurvePhysicsParams();
    return true;
  }
  if (strstr(n, "###AssocPrompt")) {
    if (isAssocPromptOpen()) closeAssocPrompt();
    return true;
  }
  if (strstr(n, "###CrashReportWin")) {
    if (crashrep::isCrashReportWindowOpen()) crashrep::closeCrashReportWindow();
    return true;
  }
  if (strstr(n, "##weather")) {   // i18n六语言均保留##weather稳定ID段
    if (weather::isPanelVisible()) weatherTogglePanel();
    return true;
  }
  if (strcmp(n, "Performance") == 0) {   // 未翻译, 恒定名
    if (isPerfPanelVisible()) setPerfPanelVisible(false);
    return true;
  }
  if (strstr(n, _(u8"特效编辑"))) {
    if (particles::g_particleUI && particles::g_particleUI->isPanelOpen())
      particles::g_particleUI->toggleUI();
    return true;
  }
  if (strstr(n, _("AI助手"))) {
    llm::setChatWindowOpen(false);
    return true;
  }
  if (strstr(n, _(u8"截屏录屏设置"))) {
    if (capture::isPanelOpen()) capture::togglePanel();
    return true;
  }
  // (#2998) 声浪/声场设置面板: 宿主ui_begin路径 → 窗口名=译文+"###airwave"
  // (ui_begin把"##airwave"转成"###airwave"稳定ID段, 跨语言恒定匹配)
  if (strstr(n, "###airwave")) {
    if (airwave::isPanelOpenUI()) airwave::closePanelUI();
    return true;
  }
  // ④ 无关闭入口(3D查看器调节面板/模型自选/截图工具条/插件面板/热重载
  // 报错/退出确认/视频音乐控制条…): 悬停=用户在与UI交互 → 仅拦截退出
  return true;
}

bool escCloseImGuiUI() {
  // ① ImGui弹窗族(含右键菜单): 输入线程仅读弹窗栈深度置请求, 帧内统一关闭;
  //    一次Esc清整个弹窗栈(菜单+子菜单/面板+其下拉框逐层关闭体验)
  if (GImGui && GImGui->OpenPopupStack.Size > 0) {
    requestCloseImGuiPopups();
    return true;
  }
  // ①.5 (#2998) 鼠标悬停的独立面板/提示框: Esc优先关闭悬停者(风主令);
  //      鼠标不在面板上时仍走②owner链(键盘Esc不看鼠标的既有语义)
  if (closeHoveredImGuiPanel())
    return true;
  // ② owner面板: 各自专属关闭函数, 即时生效(同旧名单, 新面板补充于此)
  if (isCurvePhysicsOpen()) { closeCurvePhysicsParams(); return true; }
  if (isPhysicsParamsOpen()) { closePhysicsParams(); return true; }
  if (isSettingsOpen()) { closeSettings(); return true; }
  if (isAssocPromptOpen()) { closeAssocPrompt(); return true; }
  if (crashrep::isCrashReportWindowOpen()) { crashrep::closeCrashReportWindow(); return true; }
  if (particles::g_particleUI && particles::g_particleUI->isPanelOpen()) {
    particles::g_particleUI->toggleUI();
    return true;
  }
  if (weather::isPanelVisible()) { weatherTogglePanel(); return true; }
  if (isPerfPanelVisible()) { setPerfPanelVisible(false); return true; }
  if (capture::isPanelOpen()) { capture::togglePanel(); return true; }  // #10879
  // (#2998) 声浪/声场设置面板: 宿主ui_begin路径(非直接ImGui::Begin)的
  // 内置面板, 此前不在owner链 — 统一补齐(键盘Esc同其他owner面板关闭之)
  if (airwave::isPanelOpenUI()) { airwave::closePanelUI(); return true; }
  // ③ 其余独立面板(AI助手/3D查看器/截屏工具/插件面板…): 无统一关闭入口,
  //    保持"打开期间Esc不退出"(与旧行为一致), 由各自交互关闭。
  //    编辑器模式: 编辑器常驻UI(##Ed*)已排除(#3014), 不算"面板让位",
  //    否则Esc永远退出不了编辑器(走editor_exit→requestExitEditor带保存确认)
  if (anyPanelWindowOpen(true)) return true;
  return false;
}

// ============================================================================
// GLFW 回调（非 Windows — Windows 使用 WndProc 事件驱动键盘; F#2173:
// Windows构建(含DX/GL)整段不编译, 消除GLFW类型/函数依赖）
// ============================================================================
#ifndef _WIN32
static bool g_shiftHeldGL = false;  // GLFW滚轮回调无mods → 由键盘事件跟踪Shift
static void keyCallback(GLFWwindow *window, int key, int scancode, int action,
                        int mods) {
  if (key == GLFW_KEY_LEFT_SHIFT || key == GLFW_KEY_RIGHT_SHIFT)
    g_shiftHeldGL = (action != GLFW_RELEASE);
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
        v.showToast(_("已保存"));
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
        v.showToast(_("已复制曲线"));
      }
      return;
    case GLFW_KEY_X:
      if (g_overlay.visible) {
        g_overlay.cutCurves();
        v.showToast(_("已剪切曲线"));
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
                               cx, cy, dispW, dispH, editor::editorOverlayRotDeg(),
                               editor::editorOverlayFlipH());
        if (g_overlay.pasteCurves(mouseNorm)) {
          v.showToast(_("已粘贴曲线"));
          v.needsUpdate = true;
        }
      }
      return;
    }
    case GLFW_KEY_Z:
      // (#2897) 编辑器模式: undo/redo由编辑器统一历史管理(keybind路径同款守卫)
      if (editor::isEditorActive())
        return;
      if (shift) {
        if (g_overlay.redo()) {
          v.showToast(_("重做"));
          v.needsUpdate = true;
        }
      } else {
        if (g_overlay.undo()) {
          v.showToast(_("撤销"));
          v.needsUpdate = true;
        }
      }
      return;
    case GLFW_KEY_Y:
      if (editor::isEditorActive())
        return;
      if (g_overlay.redo()) {
        v.showToast(_("重做"));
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
  case GLFW_KEY_ESCAPE: {
    // ESC同时绑定close_popup和exit(#2220统一关闭链):
    // close_popup优先 — 关闭打开的ImGui UI; 都没开时exit才退出程序
    auto escActions = keybinds().findActions(BindInputType::Keyboard,
                                              GLFW_KEY_ESCAPE, 0);
    bool popupClosed = false;
    for (auto &act : escActions) {
      if (act == "close_popup") {
        popupClosed = escCloseImGuiUI();
      } else if (act == "exit") {
        if (!popupClosed && !g_noExit && requestAppExitConfirm())
          v.shouldExit = true;   // #10645 下载中→弹确认框不退出
      }
    }
    break;
  }
  case GLFW_KEY_Q:
    // (#2998) 鼠标悬停ImGui面板/窗口 → 优先关闭之(而非直接退出)
    if (closeHoveredImGuiPanel())
      break;
    if (!g_noExit && requestAppExitConfirm())
      v.shouldExit = true;
    break;
  case GLFW_KEY_F1:
    // F1 always toggles settings (fixed binding, not rebindable)
    toggleSettings();
    // 面板开关不弹toast
    break;
  case GLFW_KEY_F4: break; // F4不再硬编码, 粒子面板通过keybind系统处理(默认P键)
  case GLFW_KEY_B:
    toggleOverlayWithResident();
    break;
  case GLFW_KEY_W: {
    bool enabled = toggleWind();
    g_config.windEnabled = enabled; // 同步到config以持久化
    v.showToast(enabled ? _("微风开") : _("微风关"));
    break;
  }
  case GLFW_KEY_D:
    // 与keybind默认一致: Shift+D=删除悬停曲线, 裸D=删除悬停控制点
    if (shift) {
      if (g_overlay.hoverCurveIdx >= 0) {
        g_overlay.deleteCurve(g_overlay.hoverCurveIdx);
        g_overlay.hoverCurveIdx = -1;
        g_overlay.hoverAnchorIdx = -1;
        v.showToast(_("曲线已删除"));
        v.needsUpdate = true;
      }
    } else if (!ctrl && !alt && g_overlay.visible &&
               g_overlay.hoverCurveIdx >= 0 && g_overlay.hoverAnchorIdx >= 0) {
      // (#2880) 删除后鼠标吸附到该线框临近控制点
      if (deleteCtrlPointWarpCursor(g_overlay.hoverCurveIdx,
                                    g_overlay.hoverAnchorIdx)) {
        v.needsUpdate = true;
      }
    }
    break;
  case GLFW_KEY_A:
    // A: 添加控制点(复制悬停锚点, 与keybind默认一致)
    if (!ctrl && !shift && !alt && g_overlay.visible &&
        g_overlay.hoverCurveIdx >= 0 && g_overlay.hoverAnchorIdx >= 0) {
      if (g_overlay.duplicateControlPoint(g_overlay.hoverCurveIdx,
                                          g_overlay.hoverAnchorIdx)) {
        v.needsUpdate = true;
      }
    }
    break;
  case GLFW_KEY_SPACE:
    // fcp音频元数据播放中 → 空格暂停/恢复音频(优先于视频togglePause)
    if (imageOpsToggleFcpAudioPause()) break;
    // 内置动画(GIF/WebP/ANI) → 空格暂停/恢复动画
    if (imageOpsToggleAnimPause()) break;
    if ((v.isVideo || v.isAnimatedGif || v.isMusic) && media::available()) {
      media::togglePause();
    }
    break;
  }
}

static void mouseButtonCallback(GLFWwindow *window, int button, int action,
                                int mods) {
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
      }
    }
  }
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
  // 非Win32平台：滚轮上=放大，下=缩小；Shift按下=1显示像素步进
  auto &v = g_viewer;
  int dir = yoff > 0 ? FCC_WHEEL_UP : FCC_WHEEL_DOWN;
  float normalFactor = g_config.wheelZoomFactor * g_config.zoomSpeedFactor;
  float refDispPx = std::max(v.baseW * v.scale, v.baseH * v.scale);
  float factor = g_shiftHeldGL
                     ? wheelPixelZoomFactor(refDispPx, dir, normalFactor)
                     : normalFactor;
  double ax, ay;
  getZoomAnchor(ax, ay);
  zoomAtMouse(factor, ax, ay);
}
#endif // !_WIN32

void registerInputCallbacks() {
  // DX11模式: 输入通过 imgui_impl_win32 的 WndProc 处理, 无回调注册;
  // GL模式: ImGui_ImplGlfw 已安装回调, 鼠标/键盘事件由Win32原生处理
  // (processMouse/processKeyboard); GLFW回调仅用于非Win32平台
}

// ============================================================================
// Win32 输入处理（每帧从主循环调用）
// ============================================================================
#ifdef _WIN32

extern HWND g_hwnd; // 来自 platform_win32.h

// 由main_dx11.cpp提供: 判断屏幕坐标是否在交互区域内(图片+面板)
extern "C" bool fccIsPointInteractive(int screenX, int screenY);


// 曲线包围盒长边 → 屏幕显示像素跨度(归一化锚点×显示区尺寸); 不足2锚点返回0
static float curveBboxSpanPx(const std::vector<BezierCurve> &curves, int ci,
                             float dispWpx, float dispHpx) {
  if (ci < 0 || ci >= (int)curves.size() || curves[ci].anchors.size() < 2)
    return 0.0f;
  float minX = 1e30f, minY = 1e30f, maxX = -1e30f, maxY = -1e30f;
  for (const auto &a : curves[ci].anchors) {
    minX = std::min(minX, a.x);
    minY = std::min(minY, a.y);
    maxX = std::max(maxX, a.x);
    maxY = std::max(maxY, a.y);
  }
  return normalizedBboxSpanPx(minX, maxX, minY, maxY, dispWpx, dispHpx);
}

// 曲线锚点重心(归一化坐标)
static ImVec2 curveAnchorsCentroid(const BezierCurve &c) {
  ImVec2 centroid(0, 0);
  if (c.anchors.empty())
    return centroid;
  for (const auto &a : c.anchors) {
    centroid.x += a.x;
    centroid.y += a.y;
  }
  centroid.x /= (float)c.anchors.size();
  centroid.y /= (float)c.anchors.size();
  return centroid;
}

// 绕指定轴心等比缩放曲线锚点(factor=倍率)
static void scaleCurveAnchorsAround(BezierCurve &c, float pivX, float pivY,
                                    float factor) {
  for (auto &a : c.anchors) {
    a.x = pivX + (a.x - pivX) * factor;
    a.y = pivY + (a.y - pivY) * factor;
  }
}

// 以重心为中心等比缩放曲线锚点(factor=倍率)
static void scaleCurveAnchorsToFactor(BezierCurve &c, float factor) {
  if (c.anchors.empty())
    return;
  ImVec2 centroid = curveAnchorsCentroid(c);
  scaleCurveAnchorsAround(c, centroid.x, centroid.y, factor);
}

// ============================================================================
// (#2879风主令) 挖孔跟随: 缩放/移动/旋转线框时, 几何上位于其内部的反相
// 线框(挖孔)同步变换。包含关系在手势开始时快照: 与mask光栅化同口径
// (sampleClosedCurve 8段/弧)采样, 候选全部采样点落入父线框多边形(射线法)
// 才算"内部"; 手势进行中不重判(变换后包含关系改变不影响本组跟随)。
// 挖孔语义=面积次序无关的差集(正相并集/反相挖除), 与图层归属无关 →
// 跟随集跨图层按几何包含判定。
// ============================================================================
static std::vector<int> s_holeFollowSet;   // 跟随的内部反相线框索引集
static int s_holeFollowCi = -1;            // 被变换的父线框索引

// 点在多边形内(射线法); poly=归一化坐标闭合多边形
static bool curvePolyContains(const std::vector<ImVec2> &poly,
                              const ImVec2 &p) {
  bool inside = false;
  const size_t n = poly.size();
  for (size_t i = 0, j = n - 1; i < n; j = i++) {
    const ImVec2 &a = poly[i];
    const ImVec2 &b = poly[j];
    if ((a.y > p.y) != (b.y > p.y) &&
        p.x < (b.x - a.x) * (p.y - a.y) / (b.y - a.y) + a.x)
      inside = !inside;
  }
  return inside;
}

// 快照线框ci的挖孔跟随集(闭合线框才有"内部"; 开曲线/无效曲线无内部概念)
static void captureHoleFollowSet(const std::vector<BezierCurve> &curves,
                                 int ci) {
  s_holeFollowSet.clear();
  s_holeFollowCi = ci;
  if (ci < 0 || ci >= (int)curves.size())
    return;
  const BezierCurve &parent = curves[ci];
  if (parent.open || parent.anchors.size() < 3)
    return;
  std::vector<ImVec2> poly =
      sampleClosedCurve(parent.anchors, 8, parent.isRect);
  if (poly.size() < 3)
    return;
  for (int cj = 0; cj < (int)curves.size(); cj++) {
    if (cj == ci)
      continue;
    const BezierCurve &c = curves[cj];
    if (!c.inverted || c.open || c.anchors.size() < 3)
      continue;
    std::vector<ImVec2> smp = sampleClosedCurve(c.anchors, 8, c.isRect);
    if (smp.size() < 3)
      continue;
    bool allIn = true;
    for (const auto &p : smp) {
      if (!curvePolyContains(poly, p)) {
        allIn = false;
        break;
      }
    }
    if (allIn)
      s_holeFollowSet.push_back(cj);
  }
}

static void clearHoleFollowSet() {
  s_holeFollowSet.clear();
  s_holeFollowCi = -1;
}

// (#2879) 缩放线框(绕其重心, factor=倍率)连同挖孔跟随集(同轴心同倍率)与
// 渐变控制点(#2820/#14018 同公式, 填充与线框绑定不漂移)。调用前须已对ci
// captureHoleFollowSet(悬停滚轮=突发窗口首格/拖拽滚轮=拖拽开始时快照)。
static void scaleCurveWithHoles(std::vector<BezierCurve> &curves, int ci,
                                float factor) {
  if (ci < 0 || ci >= (int)curves.size() || curves[ci].anchors.empty())
    return;
  ImVec2 piv = curveAnchorsCentroid(curves[ci]);
  scaleCurveAnchorsAround(curves[ci], piv.x, piv.y, factor);
  editor::editorCurveGradScaleAround(ci, piv.x, piv.y, factor);
  for (int hi : s_holeFollowSet) {
    if (hi < 0 || hi >= (int)curves.size() || hi == ci)
      continue;
    scaleCurveAnchorsAround(curves[hi], piv.x, piv.y, factor);
    editor::editorCurveGradScaleAround(hi, piv.x, piv.y, factor);
  }
}

// ============================================================================
// (#2880) 线框控制点鼠标归位 — 锚点屏幕坐标转换与#2735滚轮缩放吸附同款
// (SetCursorPos同系; 编辑器模式不做水平翻转, 同旋转/缩放代码口径)
// ============================================================================
// 锚点归一化坐标→屏幕坐标; 索引无效/图未加载返回false
static bool anchorScreenPos(std::vector<BezierCurve> &curves, int ci, int ai,
                            float &ox, float &oy) {
  if (ci < 0 || ci >= (int)curves.size())
    return false;
  const auto &anchors = curves[ci].anchors;
  if (ai < 0 || ai >= (int)anchors.size())
    return false;
  auto &v = g_viewer;
  if (!v.dimsLoaded)
    return false;
  float cx = v.screenW * 0.5f + v.offsetX;
  float cy = v.screenH * 0.5f + v.offsetY;
  ImVec2 s = normalizedToScreen(anchors[ai], cx, cy, v.baseW * v.scale,
                                v.baseH * v.scale, editor::editorOverlayRotDeg(),
                                editor::editorOverlayFlipH());
  ox = s.x;
  oy = s.y;
  return true;
}

void warpCursorToCurveAnchor(int curveIdx, int anchorIdx) {
  auto &curves = g_overlay.currentCurves();
  float sx, sy;
  if (anchorScreenPos(curves, curveIdx, anchorIdx, sx, sy))
    SetCursorPos((int)sx, (int)sy);
}

// (#2880) 删除控制点并鼠标吸附到该线框临近控制点: 先捕获被删点归一化
// 坐标再删除; 删除成功且线框未整条删除(≤2锚点路径会整条删)时, 移到剩余
// 控制点中离被删点屏幕位置最近的一个。
bool deleteCtrlPointWarpCursor(int curveIdx, int anchorIdx) {
  auto &curves = g_overlay.currentCurves();
  ImVec2 delN(0, 0);
  bool haveN = false;
  if (curveIdx >= 0 && curveIdx < (int)curves.size() &&
      anchorIdx >= 0 && anchorIdx < (int)curves[curveIdx].anchors.size()) {
    delN = curves[curveIdx].anchors[anchorIdx];
    haveN = true;
  }
  if (!g_overlay.deleteControlPoint(curveIdx, anchorIdx))
    return false;
  if (!haveN)
    return true;
  if (curveIdx < 0 || curveIdx >= (int)curves.size())
    return true;   // 线框已整条删除
  const auto &anchors = curves[curveIdx].anchors;
  if (anchors.empty())
    return true;   // 线框已整条删除(≤2锚点路径)
  auto &v = g_viewer;
  if (!v.dimsLoaded)
    return true;
  float cx = v.screenW * 0.5f + v.offsetX;
  float cy = v.screenH * 0.5f + v.offsetY;
  float dispW = v.baseW * v.scale, dispH = v.baseH * v.scale;
  float rot = editor::editorOverlayRotDeg();
  bool flip = editor::editorOverlayFlipH();
  ImVec2 ds = normalizedToScreen(delN, cx, cy, dispW, dispH, rot, flip);
  int best = -1;
  float bestD = 1e30f;
  for (int i = 0; i < (int)anchors.size(); i++) {
    ImVec2 s = normalizedToScreen(anchors[i], cx, cy, dispW, dispH, rot, flip);
    float d = (s.x - ds.x) * (s.x - ds.x) + (s.y - ds.y) * (s.y - ds.y);
    if (d < bestD) {
      bestD = d;
      best = i;
    }
  }
  if (best >= 0) {
    ImVec2 s = normalizedToScreen(anchors[best], cx, cy, dispW, dispH, rot, flip);
    SetCursorPos((int)s.x, (int)s.y);
  }
  return true;
}

// (#3030 风主令) Alt+滚轮 是否可用作"临时交换滚轮模式"。出厂绑定里
// Alt+滚轮=视频进度(video_seek_back/fwd)，用户若把 Alt+滚轮改绑到别的动作，
// 自定义绑定优先(返回 false → 交回 keybind 分发)。空绑定也视为可交换。
static bool altWheelFreeForModeSwap(int wheelDir) {
  const auto acts =
      keybinds().findActions(BindInputType::Wheel, wheelDir, BIND_MOD_ALT);
  for (const auto &a : acts) {
    if (a != "video_seek_back" && a != "video_seek_fwd")
      return false;
  }
  return true;
}

// ============================================================================
// 滚轮缩放分发（原始输入门卫通过后的核心处理）
// Shift按下 → 缩放步进=1**显示像素**（精确±1屏幕像素，与 wheelZoomFactor/
// zoomSpeedFactor 无关）；线框曲线亦按包围盒长边±1像素。
// ============================================================================
static void wheelZoomDispatch(int delta, int mods) {
  auto &v = g_viewer;
  const int wheelDir = (delta > 0) ? FCC_WHEEL_UP : FCC_WHEEL_DOWN;
  const bool shiftFine = (mods & BIND_MOD_SHIFT) != 0;
  const float normalFactor = g_config.wheelZoomFactor * g_config.zoomSpeedFactor;
  // 线框曲线普通倍率步进(原语义: wheelZoomFactor增量×0.25, 缩为倒数)
  const float curveStep = (g_config.wheelZoomFactor - 1.0f) *
                          g_config.zoomSpeedFactor * 0.25f;
  const float curveBaseFactor = delta > 0 ? 1.0f + curveStep : 1.0f / (1.0f + curveStep);
  // Shift精细步进的参考边 = 图片当前显示长边(屏幕像素)
  const float refDispPx = std::max(v.baseW * v.scale, v.baseH * v.scale);

  // (#14708) 编辑器模式 Ctrl+滚轮 = 调悬停矢量控制点压力(喷枪压力=浓度当量,
  // 限0.001~256); Ctrl+Shift=微调步进0.001, 单Ctrl步进0.05; 重叠控制点全改。
  // 优先级高于 #2620 线框缩放与画布缩放。
  if ((mods & BIND_MOD_CTRL) && editor::isEditorActive() &&
      g_overlay.visible && g_overlay.hoverCurveIdx >= 0 &&
      g_overlay.hoverAnchorIdx >= 0 && !g_overlay.isDraggingCurve) {
    const float pressureStep = shiftFine ? 0.001f : 0.05f;
    if (editor::editorAdjustHoverAnchorPressure(delta > 0 ? 1.f : -1.f,
                                                pressureStep)) {
      v.needsUpdate = true;
      return;
    }
  }

  // (#2620) 悬停控制点时: 滚轮缩放该线框 (Shift=1像素步进)
  // 优先级低于拖拽中的缩放; 0.8s突发窗口内连续滚轮并入同一条undo/历史
  const bool wheelHoverAnchorZoom = g_overlay.visible &&
                                   g_overlay.hoverCurveIdx >= 0 &&
                                   g_overlay.hoverAnchorIdx >= 0;
  if (!g_overlay.isDraggingCurve && wheelHoverAnchorZoom) {
    auto &curves = g_overlay.currentCurves();
    int ci = g_overlay.hoverCurveIdx;
    float factor = curveBaseFactor;
    if (shiftFine)
      factor = wheelPixelZoomFactor(
          curveBboxSpanPx(curves, ci, v.baseW * v.scale, v.baseH * v.scale),
          wheelDir, curveBaseFactor);
    if (ci >= 0 && ci < (int)curves.size() && !curves[ci].anchors.empty()) {
      // undo/历史: 0.8s突发窗口合并(编辑器模式仅窗口首格置pending,
      // 由per-frame sync回写图层锚点后push统一历史)
      static double s_wheelScaleLast = -1e9;
      double nowT = platformGetTime();
      bool newBurst = nowT - s_wheelScaleLast > 0.8;
      if (newBurst) {
        if (editor::isEditorActive())
          editor::editorNotifyCurveModifiedForHistory();
        else
          g_overlay.pushUndo();
      }
      // (#2879) 新突发窗口/换目标线框: 变换前快照挖孔跟随集
      if (newBurst || s_holeFollowCi != ci)
        captureHoleFollowSet(curves, ci);
      s_wheelScaleLast = nowT;
      scaleCurveWithHoles(curves, ci, factor);
      // (#2735) 缩放后鼠标吸附到悬停锚点的新位置: 锚点绕重心缩放后移位,
      // 原鼠标位置脱离grabRadius会使hover失效, 无法连续滚轮缩放
      int ai = g_overlay.hoverAnchorIdx;
      if (ai >= 0 && ai < (int)curves[ci].anchors.size() &&
          !g_overlay.isDraggingPoint) {
        float cx = v.screenW * 0.5f + v.offsetX;
        float cy = v.screenH * 0.5f + v.offsetY;
        ImVec2 np = normalizedToScreen(
            curves[ci].anchors[ai], cx, cy, v.baseW * v.scale, v.baseH * v.scale,
            editor::editorOverlayRotDeg(),
            editor::editorOverlayFlipH());
        SetCursorPos((int)np.x, (int)np.y);
      }
      if (!editor::isEditorActive())
        g_overlay.save(g_overlay.currentImage);
    }
    v.needsUpdate = true;
    return;
  }

  // (#3489) 长按整体拖动进行中 → 滚轮缩放曲线（上下文相关，不纳入keybind）
  if (g_overlay.isDraggingCurve) {
    auto &curves = g_overlay.currentCurves();
    int ci = g_overlay.dragCurveIdx;
    float factor = curveBaseFactor;
    if (shiftFine)
      factor = wheelPixelZoomFactor(
          curveBboxSpanPx(curves, ci, v.baseW * v.scale, v.baseH * v.scale),
          wheelDir, curveBaseFactor);
    if (ci >= 0 && ci < (int)curves.size()) {
      // (#2879) 拖拽开始已快照挖孔跟随集; 异常态兜底重捕
      if (s_holeFollowCi != ci)
        captureHoleFollowSet(curves, ci);
      scaleCurveWithHoles(curves, ci, factor);
    }
    v.needsUpdate = true;
    return;
  }

  // #2762 (风主令) 悬停太阳/月亮盘: 滚轮缩放天体盘直径 (Shift=1px 精确
  // 步进, 普通步进 4px; px→度 基准=图片显示高对应 fovV = 与屏幕渲染尺寸
  // 同源)。线框隐藏时优先 (天空特效典型态; 线框可见时控制点缩放优先)。
  if (!g_overlay.visible && !editor::isEditorActive() &&
      weather::params().skyEnabled && dx11sky::shouldRun()) {
    float mxB = 0, myB = 0;
    if (mouseScreenToDxPx(mxB, myB)) {
      float diskPx = 0;
      int body = dx11sky::skyBodyHitTest(mxB, myB, &diskPx);
      if (body) {
        float stepPx = shiftFine ? 1.0f : 4.0f;
        weather::zoomSkyBody(body, delta > 0 ? 1 : -1, stepPx,
                             (float)(v.baseH * v.scale));
        v.needsUpdate = true;
        return;   // 消费: 不缩放图片/切图
      }
    }
  }

  // 滚轮模式：无修饰键时 Switch=切图；(#3030 风主令) 纯 Alt(无 Ctrl/Shift
  // 叠加)按下 = 临时交换模式 Zoom↔Switch — Zoom→切图，Switch→缩放(按无修饰
  // 键绑定分发，绕开 Alt+滚轮的出厂视频进度绑定)。列表≤1项时切图不可行，
  // 不交换(交回 keybind)，保住 Alt+滚轮=视频进度等既有语义。
  int bindMods = mods;
  if (mods == BIND_MOD_ALT && altWheelFreeForModeSwap(wheelDir)) {
    if (v.wheelMode == WheelMode::Zoom) {
      if (v.images.size() > 1) {
        showImageSkipSmall(wheelDir > 0 ? -1 : 1);
        return;
      }
    } else {
      bindMods = BIND_MOD_NONE;
    }
  } else if (v.wheelMode == WheelMode::Switch && mods == BIND_MOD_NONE) {
    showImageSkipSmall(wheelDir > 0 ? -1 : 1);
    return;
  }

  // 通过keybind系统分发滚轮操作（支持多action）
  auto wheelActions =
      keybinds().findActions(BindInputType::Wheel, wheelDir, bindMods);
  if (wheelActions.empty()) {
    // 无修饰键fallback：尝试NONE
    if (bindMods != BIND_MOD_NONE)
      wheelActions = keybinds().findActions(BindInputType::Wheel, wheelDir,
                                            BIND_MOD_NONE);
  }
  bool hasZoom = false;
  bool onlyVolume = !wheelActions.empty();
  for (const auto &act : wheelActions) {
    if (act == "zoom_in" || act == "zoom_out")
      hasZoom = true;
    else if (act != "volume_up" && act != "volume_down")
      onlyVolume = false;
  }
  const bool volumeCapable =
      (v.isVideo || v.isAnimatedGif || v.isMusic) && media::available();
  // Shift+滚轮=精细缩放：绑定表里没缩放时，若解出的动作只是音量(且当前无音量
  // 对象=纯图片)或为空 → 按1显示像素步进缩放；媒体保持默认音量语义不变。
  if (shiftFine && !hasZoom &&
      (wheelActions.empty() || (onlyVolume && !volumeCapable))) {
    double ax, ay;
    getZoomAnchor(ax, ay);
    zoomAtMouse(wheelPixelZoomFactor(refDispPx, wheelDir, normalFactor), ax, ay);
    return;
  }

  for (auto &action : wheelActions) {
    // Shift: 按动作方向取1显示像素倍率(zoom_in=+1px, zoom_out=-1px)
    float factorIn = shiftFine ? wheelPixelZoomFactor(refDispPx, +1, normalFactor)
                               : normalFactor;
    float factorOut = shiftFine ? wheelPixelZoomFactor(refDispPx, -1, normalFactor)
                                : 1.0f / normalFactor;
    if (action == "zoom_in") {
      double ax, ay;
      getZoomAnchor(ax, ay);
      zoomAtMouse(factorIn, ax, ay);
    } else if (action == "zoom_out") {
      double ax, ay;
      getZoomAnchor(ax, ay);
      zoomAtMouse(factorOut, ax, ay);
    } else if (action == "next_image") {
      showImageSkipSmall(1);
    } else if (action == "prev_image") {
      showImageSkipSmall(-1);
    } else if (action == "first_image") {
      showImageFirst();
    } else if (action == "last_image") {
      showImageLast();
    } else if (action == "page_up_image") {
      showImagePage(-1);
    } else if (action == "page_down_image") {
      showImagePage(1);
    } else if (action == "video_seek_fwd" &&
               (v.isVideo || v.isAnimatedGif || v.isMusic)) {
      if (media::available())
        media::seekRelative(5.0);
    } else if (action == "video_seek_back" &&
               (v.isVideo || v.isAnimatedGif || v.isMusic)) {
      if (media::available())
        media::seekRelative(-5.0);
    } else if (action == "volume_up" && volumeCapable) {
      int nv = std::min(100, v.videoVolume + 5);
      if (nv != v.videoVolume) {
        v.videoVolume = nv;
        if (media::available())
          media::setVolume(nv);
        char m[64];
        snprintf(m, sizeof(m), _("音量: %d%%"), nv);
        // (#2893) 音量值动态 → 稳定身份键「音量」
        v.showToast(m, g_config.toastDuration, kToastColDefault, "音量");
      }
    } else if (action == "volume_down" && volumeCapable) {
      int nv = std::max(0, v.videoVolume - 5);
      if (nv != v.videoVolume) {
        v.videoVolume = nv;
        if (media::available())
          media::setVolume(nv);
        char m[64];
        snprintf(m, sizeof(m), _("音量: %d%%"), nv);
        // (#2893) 音量值动态 → 稳定身份键「音量」
        v.showToast(m, g_config.toastDuration, kToastColDefault, "音量");
      }
    }
  } // end for wheelActions
}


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
          short delta = (short)ri->data.mouse.usButtonData;
          // (#3049) 统一事件系统: 原始滚轮入核心(帧内 wheelV/wheelH 查询、
          // 订阅分发、事件流真值源)。是否消费由下方既有链决定, 核心只记录。
          inputcore::onRawMouseWheel((float)delta / (float)WHEEL_DELTA, 0.0f,
                                     platformGetTime());

          // 鼠标不在交互区域内，或有其他窗口遮挡时，滚轮不处理
          // RIDEV_INPUTSINK使fcc即使非前台也收到全部鼠标滚轮，必须检查遮挡
          // 桌面壁纸模式：不处理滚轮事件
          if (desktopWallpaperIsActive())
            continue;
          // 滚轮事件广播到插件(5=wheel; key=±delta)
          // 插件消费(返回true)→跳过缩放/切图
          {
            int wheelMods = getCurrentMods();
            POINT wp;
            inCursor(&wp);
            if (plugins().broadcastInputEvent(5, delta, (int)wp.x, (int)wp.y,
                                              wheelMods))
              continue;
          }
          // 粒子面板"固定发射位置"十字星图标拖拽中 —
          // 滚轮调节发射半径(位置+半径=出生圆盘/飞鸟昆虫活动范围),
          // Shift按下=1像素步进; 消费掉事件禁止同时缩放图片/切图
          if (particles::g_particleUI &&
              particles::g_particleUI->isEmitIconDragging()) {
            bool panelOpen4Wheel = particles::g_particleUI->isPanelOpen();
            bool lmbDown4Wheel = inBtn(VK_LBUTTON);
            if (panelOpen4Wheel && lmbDown4Wheel && delta != 0) {
              bool shiftDrag = inKey(VK_SHIFT);
              particles::g_particleUI->emitIconScroll(delta > 0 ? 1 : -1,
                                                      shiftDrag);
              continue;
            }
          }
          // #12295/#2764 固定位置(mode4): 十字标记悬浮(非拖拽)滚轮=缩放,
          // 全类型统一(彩虹=圆半径, 其余=粒子大小, 分流在emitIconHoverWheel)
          if (particles::g_particleUI && delta != 0 &&
              !particles::g_particleUI->isEmitIconDragging() &&
              particles::g_particleUI->isPanelOpen()) {
            // 标记被面板矩形遮住时不拦截(交回ImGui滑条滚动)
            bool overPanelW = false;
            float plW, ptW, prW, pbW;
            particles::g_particleUI->getPanelRect(plW, ptW, prW, pbW);
            POINT wpW;
            if (inCursor(&wpW) &&
                particles::g_particleUI->isPanelRectValid() && prW > plW &&
                pbW > ptW && wpW.x >= (long)plW && wpW.x <= (long)prW &&
                wpW.y >= (long)ptW && wpW.y <= (long)pbW)
              overPanelW = true;
            if (!overPanelW && inCursor(&wpW)) {
              bool shiftW = inKey(VK_SHIFT);
              if (particles::g_particleUI->emitIconHoverWheel(
                      delta > 0 ? 1 : -1, shiftW, (float)wpW.x, (float)wpW.y))
                continue; // 消费: 不缩放图片/切图
            }
          }
          // 编辑器模式：滚轮由编辑器自己处理(画布缩放)，跳过全局滚轮切图/缩放
          // 但拖拽曲线进行中时，滚轮用于缩放曲线，需继续处理;
          // 悬停控制点时(#2620)滚轮缩放线框, 亦需继续处理
          // (editor_ui的画布/图层缩放在hoverAnchorZoom时让位)
          const bool wheelHoverAnchorZoom = g_overlay.visible &&
                                           g_overlay.hoverCurveIdx >= 0 &&
                                           g_overlay.hoverAnchorIdx >= 0;
          if (editor::isEditorActive() && !g_overlay.isDraggingCurve &&
              !wheelHoverAnchorZoom)
            continue;
          {
            POINT cp;
            if (inCursor(&cp)) {
              if (!fccIsPointInteractive(cp.x, cp.y))
                continue;
              // 桌面壁纸模式：窗口 reparent 到 WorkerW，WindowFromPoint 返回桌面图标窗口
              if (WindowFromPoint(cp) != g_hwnd)
                continue;
            }
          }

          // keybind捕获态: 滚轮交键鼠设置捕获 (独立于窗口开合)
          if (keybinds().isCapturing()) {
            int mods2 = getCurrentMods();
            int wheelDir = (delta > 0) ? FCC_WHEEL_UP : FCC_WHEEL_DOWN;
            keybinds().onCaptureInput(BindInputType::Wheel, wheelDir, mods2);
            settingsSave();
            continue;
          }

          // 速退关闭(驻留)：鼠标不在图片区域内时，滚轮不处理
          if (g_viewer.residentMode) {
            POINT cp;
            inCursor(&cp);
            if (!g_viewer.isPointOnImage((float)cp.x, (float)cp.y))
              continue;
          }

          // 鼠标在视频/音乐面板的弹出框上时，滚轮不处理（避免误触发缩放）
          {
            POINT cp;
            inCursor(&cp);
            if ((g_viewer.isVideo || g_viewer.isAnimatedGif)
                    ? isMouseOnVideoPopup((float)cp.x, (float)cp.y)
                : g_viewer.isMusic
                    ? isMouseOnMusicPopup((float)cp.x, (float)cp.y)
                    : false)
              continue;
          }

          // 鼠标在任意ImGui弹出菜单/弹出框/下拉框上时，滚轮交给ImGui处理
          {
            bool wheelOnPopup = false;
            if (GImGui) {
              ImVec2 mp = ImGui::GetMousePos();
              ImGuiContext &gWheel = *GImGui;
              for (ImGuiWindow *window : gWheel.Windows) {
                if (!window->Active || window->Hidden)
                  continue;
                if (!(window->Flags & ImGuiWindowFlags_Popup))
                  continue;
                ImRect wr = window->Rect();
                if (mp.x >= wr.Min.x && mp.x <= wr.Max.x &&
                    mp.y >= wr.Min.y && mp.y <= wr.Max.y) {
                  wheelOnPopup = true;
                  break;
                }
              }
            }
            if (wheelOnPopup)
              continue;
          }

          // 鼠标在插件 ImGui 窗口上（预览条等）时，滚轮交给插件 UI，不缩放/切图
          // 用 ImGui 鼠标坐标（与 window->Pos 同一空间），避免 GetCursorPos 屏幕坐标错位
          if (GImGui) {
            ImVec2 mp = ImGui::GetMousePos();
            ImGuiContext &g = *GImGui;
            bool pluginWin = false;
            // 插件 ImGui 窗口按矩形统一判定（设置/图片参数/线框窗同粒子/天气窗
            // 一致语义: 鼠标在窗内→交该窗滚动, 窗外→缩放图片透传）
            for (ImGuiWindow *window : g.Windows) {
              if (!window->Active || window->Hidden)
                continue;
              if (window->Flags & ImGuiWindowFlags_ChildWindow)
                continue;
              if (strcmp(window->Name, "##fcc") == 0)
                continue;
              if (strstr(window->Name, "Raw GLFW events") != nullptr)
                continue;
              ImVec2 pos = window->Pos;
              ImVec2 size = window->Size;
              if (mp.x >= pos.x && mp.x <= pos.x + size.x &&
                  mp.y >= pos.y && mp.y <= pos.y + size.y) {
                pluginWin = true;
                break;
              }
            }
            if (pluginWin)
              continue;
          }

          wheelZoomDispatch(delta, getCurrentMods());

        }
      }
    }
  }
}


// ============================================================================
// 编程式UI动作通道 — 所有模式所有UI功能的远程调用入口
//
// 键盘路径(processKeyboard扫描)与编程路径(debug-server /lua /rpc ui域、
// --lua脚本经fcc.action触发)共用同一分发链 dispatchUIAction, 保证远程调用
// 与真实按键行为完全一致(含编辑器模式过滤/fastRenderMode禁用/toast等全部语义)。
//
// 线程模型: queueUIAction 任意线程(互斥队列); pumpUIActions 由
// processKeyboard 顶部每帧调用(位于全部键盘门卫之前 — 设置窗口打开/驻留/
// 壁纸/失焦等状态下远程动作依然可达); executeUIActionNow 仅主线程
// (fcc::mainThreadSync 同步路径)。
// ============================================================================
#include <deque>
#include <mutex>

static std::mutex s_uiActionMtx;
static std::deque<std::string> s_uiActionQueue;   // 待主线程执行的动作名

// 3D查看器 WASD 游戏式移动 — 按键vk → 移动方向(0前1后2右3左)。
// dispatch 按下时置位, processKeyboard 每帧检测 keyup 后清除并停移动。
static std::map<int, int> s_fbxMoveKeys;

// (#2906/#14774风主令) 控制点右键菜单动作集 — 鼠标悬浮线框控制点时,
// 这些动作的热键拥有最高优先权, 同键的其余动作一律抑制(不重复触发)。
// 与 settings_ui.cpp 右键菜单两个控制点分支逐项对应:
//   看图模式精简菜单(「精简右键菜单」分支) / 编辑器控制点菜单(编辑器分支)。
// 两分支项目不同(看图菜单有"线框设置/退出区域编辑", 编辑器菜单有"反相/分离
// 线框"), 故按模式取用; close_popup/exit 不在集内(Esc仍走统一关闭链)。
static bool isCtrlPtMenuAction(const std::string &a, bool editorMode) {
  static const char *viewActions[] = {
      "edit_curve_physics", "auto_fit_contour", "copy_curve", "cut_curve",
      "paste_curve", "delete_curve", "sever_curve", "delete_ctrl_point",
      "duplicate_ctrl_point", "merge_overlapping_curves",
      "dedup_overlapping_curves", "undo", "redo", "save_to_metadata",
      "toggle_overlay"};
  static const char *editorActions[] = {
      "editor_invert_curve", "auto_fit_contour", "separate_curve",
      "copy_curve", "cut_curve", "paste_curve", "delete_curve", "sever_curve",
      "delete_ctrl_point", "duplicate_ctrl_point", "merge_overlapping_curves",
      "dedup_overlapping_curves"};
  const char **list = editorMode ? editorActions : viewActions;
  size_t n = editorMode ? sizeof(editorActions) / sizeof(editorActions[0])
                        : sizeof(viewActions) / sizeof(viewActions[0]);
  for (size_t i = 0; i < n; i++)
    if (a == list[i])
      return true;
  return false;
}

// --- dispatchUIAction 分发域函数(#3168项11第二片纯搬运): 命中返回true ---
// 分支条件均为action等值测试(互斥), 拆域后调用顺序不影响语义; 分支体内
// return → return true(同帧动作粒度), 未命中落链尾false由外壳继续分发。

// 暂停/截屏 — fcp音频优先, 动画次之, 视频/音乐再次; 截屏=视频截帧或渲染FB
static bool duaPauseScreenshotActions(const std::string &action, ViewerState &v) {
  if (action == "toggle_pause") {
    // fcp音频元数据播放中 → 空格暂停/恢复音频(优先于视频togglePause)
    if (imageOpsToggleFcpAudioPause()) {
      // 已处理
    } else if (imageOpsToggleAnimPause()) {
      // 内置动画(GIF/WebP/ANI) 已处理
    } else if ((v.isVideo || v.isAnimatedGif || v.isMusic) && media::available())
      media::togglePause();
  } else if (action == "screenshot") {
    // 视频截帧（仅视频/GIF有效，看图时无效）
    if (v.isVideo || v.isAnimatedGif)
      saveVideoFrame();
    else
      capture::screenshotFB();  // #2304: 非视频模式截取渲染FB(不含UI)
  }
  return false;
}

// 星空显示/截屏录屏面板/分享程序/录屏三态/全屏截屏
static bool duaCaptureShareActions(const std::string &action, ViewerState &v) {
  if (action == "toggle_constellations") {
    // #2793 全星座显示 (Alt+C): 连线+名称+行星名+星座星σ×2
    dx11sky::setConstellShowAll(!dx11sky::getConstellShowAll());
    v.needsUpdate = true;
  } else if (action == "toggle_capture_panel") {
    capture::togglePanel();  // #2304 截屏录屏设置面板
  } else if (action == "make_share_program") {
    // #2410 制作分享程序(默认Alt+S, 可改绑/远程action):
    // 视频/3D模型查看模式等不可分享场景静默忽略(不响应)
    if (shareprog::menuAvailable()) shareprog::makeAsync();
  } else if (action == "toggle_recording") {
    capture::toggleRecording();  // #2304 录屏开始/结束(F10)
  } else if (action == "start_recording") {
    capture::startRecording();   // #10880 分离动作(自动化/键鼠可绑)
  } else if (action == "stop_recording") {
    capture::stopRecording();    // #10880 分离动作(自动化/键鼠可绑)
  } else if (action == "screenshot_fullscreen") {
    // #2304: 原「屏幕截屏」; 与截图工具自身热键双入口去重(250ms)
#ifdef _WIN32
    if (!screenshotHotkeyFiredRecently())
      launchScreenshotTool();
#endif
  }
  return false;
}

// 设置窗口/扩展页/安装目录/付费对话框/检查更新/下载更新/键位设置
static bool duaSettingsSystemActions(const std::string &action, ViewerState &v) {
  if (action == "toggle_settings") {
    if (isSettingsOpen())
      closeSettings();
    else
      openSettingsToTab(0);
  } else if (action == "open_extensions_settings") {
    // 打开设置「扩展」页(安装区+插件/扩展管理; 供键位绑定与自动化)
    openSettingsToTab(3);
  } else if (action == "open_about_settings") {
    // 打开设置「关于」页(更新区块所在; 供键位绑定与自动化 #3476)
    openSettingsToTab(4);
  } else if (action == "open_install_dir") {
    // Ctrl+Shift+O: 系统文件管理器打开 exe 所在目录
    // (与设置-关于页「打开安装目录」按钮共用入口; 失败内部弹 toast)
    openInstallDir();
  } else if (action == "open_pay_dialog") {
    pay::dialogAction("open");
  } else if (action.rfind("pay_", 0) == 0) {
    // pay_confirm/pay_check/pay_cancel/pay_close（通道自动决策，无选择页）
    pay::dialogAction(action.c_str() + 4);  // 白名单分发在密文侧
  } else if (action == "check_update") {
    // 关于页「立即检查」同款（debug-server 自动化入口，绕 24h 节流）
    upd::checkNow();
  } else if (action == "update_download") {
    // 关于页「下载并安装」同款（仅在 AVAILABLE 状态生效；就绪后立即安装并重启）
    upd::startDownload(true);
  } else if (action == "update_install") {
    // 关于页「重启以更新」同款（仅在 READY 状态生效；#3550）
    upd::installNow();
  } else if (action == "toggle_keybind_settings") {
    toggleKeybindSettings();
  }
  return false;
}

// 旋转后持久化样板(#3168项11第二片行为等价改写: 5处旋转action共用) —
// rotVal=当前旋转动画目标归一化到[0,360); rotKey=音乐模式存overlay key
// (含封面标签), 普通模式存图片路径; normSrc=反斜杠归一化双写;
// 持久化overlay并刷信息栏
static void duaPersistRotation(ViewerState &v) {
  int rotVal = ((int)std::round(v.rotAnimTarget) % 360 + 360) % 360;
  std::string rotKey = v.isMusic
                           ? g_overlay.currentImage
                           : v.images.source(v.images.currentIndex());
  v.imageRotations[rotKey] = rotVal;
  std::string normSrc = rotKey;
  for (auto &c : normSrc)
    if (c == '\\')
      c = '/';
  v.imageRotations[normSrc] = rotVal;
  g_overlay.save(g_overlay.currentImage);
  v.showInfoBar();
}

// 旋转90°(右/左) — 编辑模式暂停; 旋转持久化(音乐模式存overlay key)
static bool duaRotateActions(const std::string &action, ViewerState &v) {
  if (action == "rotate_right") {
    if (editor::isEditorActive()) return true;  // 编辑模式暂停旋转
    rotateBy90(90);
    duaPersistRotation(v);
  } else if (action == "rotate_left") {
    if (editor::isEditorActive()) return true;  // 编辑模式暂停旋转
    rotateBy90(-90);
    duaPersistRotation(v);
  }
  return false;
}

// 视图开关族 — 硬件直通/覆盖层/翻转/图片隐藏/微风/局部物理/粒子面板/
// 性能面板/强制热重载/全图动感/显示模式循环
static bool duaViewToggleActions(const std::string &action, ViewerState &v) {
  if (action == "toggle_hw_direct") {
    // (#2665风主令) 硬件直通开/关 — 与右键菜单「视频控制」最后一项共用内核
    toggleHardwareDirect();
  } else if (action == "toggle_overlay") {
    toggleOverlayWithResident();
  } else if (action == "toggle_flip_h") {
    // 左右翻转 — 键鼠可绑定/远程action可触发(菜单共用入口)
    toggleFlipH();
  } else if (action == "toggle_image_hidden") {
    // 图片隐藏开关(#12484, 默认H, 与菜单/信息栏共用入口) —
    // 仅看图/音乐模式生效(编辑器/mpv视频/3D模型/壁纸无效);
    // H与线框合并共用: 悬停控制点时让位merge_overlapping_curves
    if (!imageDisplayModeActive())
      return true;
    if (g_overlay.visible && g_overlay.hoverCurveIdx >= 0 &&
        g_overlay.hoverAnchorIdx >= 0)
      return true;
    toggleImageHidden();
  } else if (action == "toggle_wind") {
    // 3D查看器: W键默认绑定fbx_zoom_in, 禁用微风切换
    if (v.fbxPlayer.isLoaded()) return true;
    bool enabled = toggleWind();
    g_config.windEnabled = enabled; // 同步到config以持久化
    v.showToast(enabled ? _("微风开") : _("微风关"));
  } else if (action == "toggle_softbody") {
    // (#3444风主令#16823) 静态档: 局部物理被动态模式门控禁用 → 热键无操作
    if (dynmode::sbGated()) return true;
    setRuntimeSbEnabled(!g_config.sbEnabled); // 含本图swActive覆盖路由(#10838)
    // (#11319) 安装/分享程序版: 用户开启布料 → 延迟预热兜底(sidecar
    // 判定无布料时未预热, 幂等无操作)
    if (g_config.sbEnabled) warmupSoftBodyIfDeferred();
    v.showToast(g_config.sbEnabled ? _("局部物理: 开") : _("局部物理: 关"));
    v.needsUpdate = true;
  } else if (action == "toggle_particle_panel") {
    // 视频模式禁用粒子面板与快捷键 — 视频播放时粒子GL冻结
    // (与视频NV-DX抢设备, pumpParticleAsync直接return), 面板无意义;
    // 与右键菜单一致(菜单本就只在非视频显示特效编辑项)
    // 3D模型查看模式(fbx)不需要特效支持 — 同款禁用(#2636)
    if (v.isVideo || v.isAnimatedGif ||
        v.fbxPlayer.isLoaded() || v.pendingFbxLoad) {
      return true;
    }
    if (particles::g_particleUI) {
      particles::g_particleUI->toggleUI();
      // 面板开关不弹toast
    } else {
      v.requestParticleInit = true;
      v.requestParticlePanel = true;
    }
  } else if (action == "toggle_perf_panel") {
    bool on = togglePerfPanel();
    // 面板开关不弹toast
  } else if (action == "force_hot_reload") {
    // Ctrl+L 强制扫描 shader/lua/extensions/fpk, 变更+
    // 新增文件立即热重载(watcher线程≤150ms拾取, 绕过常规节流/静默窗)
    hotreload::requestForceScan();
  } else if (action == "toggle_cloth") {
    // (#3444) 静态/节能档: 全图动感被动态模式门控禁用 → 热键无操作
    // (相关面板/右键菜单同步显示为未启用且禁用)
    if (dynmode::clothGated()) return true;
    setRuntimeClothEnabled(!g_config.clothEnabled); // 含本图覆盖路由(#10838)
    // (#11319) 安装/分享程序版: 用户开启全图布料 → 延迟预热兜底
    if (g_config.clothEnabled) warmupSoftBodyIfDeferred();
    v.showToast(g_config.clothEnabled ? _("全图动感: 开")
                                      : _("全图动感: 关"));
    v.needsUpdate = true;
  } else if (action == "toggle_fullscreen") {
    cycleDisplayMode();   // (#2690) 三态循环公共实现(image_ops.cpp)，含音乐模式落位
  }
  return false;
}

// 曲线编辑(删/物理窗/全图物理) — Shift+D删悬停曲线, 开关线框/全图参数窗;
// 删除全部线框已移至右键菜单, 禁止按键触发
static bool duaCurveOverlayActions(const std::string &action, ViewerState &v) {
  if (action == "delete_curve") {
    // Shift+D: 仅删除悬停的单条曲线, 不再删除全部线框(全部删除由右键菜单操作)
    if (g_overlay.hoverCurveIdx >= 0) {
      g_overlay.deleteCurve(g_overlay.hoverCurveIdx);
      g_overlay.hoverCurveIdx = -1;
      g_overlay.hoverAnchorIdx = -1;
      v.showToast(_("曲线已删除"));
      v.needsUpdate = true;
    }
  } else if (action == "edit_curve_physics") {
    // 鼠标在控制点上时开关线框设置窗口；已打开时再按可关闭
    if (isCurvePhysicsOpen() &&
        (g_overlay.hoverCurveIdx < 0 || g_overlay.hoverAnchorIdx < 0)) {
      closeCurvePhysicsParams();
    } else if (g_overlay.visible && g_overlay.hoverCurveIdx >= 0 &&
               g_overlay.hoverAnchorIdx >= 0) {
      toggleCurvePhysicsParams(g_overlay.hoverCurveIdx);
    }
  } else if (action == "open_image_physics") {
    // 开关全图物理参数窗口 (非线框编辑模式也有效, 与右键菜单一致)
    if (isPhysicsParamsOpen())
      closePhysicsParams();
    else
      openPhysicsParams();
  } else if (action == "delete_all_curves") {
    // 删除全部线框已移至右键菜单, 禁止按键触发
    return true;
  } else if (action == "delete_ctrl_point") {
    // 删除悬停的控制点(锚点), 默认D键(键鼠设置可自定义)
    if (editor::isEditorActive()) {
      // 编辑器模式: 统一入口(含历史快照)
      editor::editorDeleteHoverCtrlPoint();
      return true;
    }
    if (g_overlay.visible && g_overlay.hoverCurveIdx >= 0 &&
        g_overlay.hoverAnchorIdx >= 0) {
      // (#2880) 删除后鼠标吸附到该线框临近控制点
      if (deleteCtrlPointWarpCursor(g_overlay.hoverCurveIdx,
                                    g_overlay.hoverAnchorIdx)) {
        v.needsUpdate = true;
      }
    }
  } else if (action == "duplicate_ctrl_point") {
    // 添加控制点(复制悬停的锚点), 默认A键(键鼠设置可自定义)
    if (editor::isEditorActive()) {
      // 编辑器模式: 统一入口(含历史快照)
      editor::editorDuplicateHoverCtrlPoint();
      return true;
    }
    if (g_overlay.visible && g_overlay.hoverCurveIdx >= 0 &&
        g_overlay.hoverAnchorIdx >= 0) {
      if (g_overlay.duplicateControlPoint(g_overlay.hoverCurveIdx,
                                          g_overlay.hoverAnchorIdx)) {
        v.needsUpdate = true;
      }
    }
  } else if (action == "sever_curve") {
    // (#2853) 截断线框(悬浮控制点处), 默认J键(键鼠设置可自定义):
    // 闭合线框→非闭合曲线; 非闭合曲线→两段
    if (editor::isEditorActive()) {
      // 编辑器模式: 统一入口(含toast+统一历史)
      editor::editorSeverHoverCtrlPoint();
      return true;
    }
    if (g_overlay.visible && g_overlay.hoverCurveIdx >= 0 &&
        g_overlay.hoverAnchorIdx >= 0) {
      int r = g_overlay.severCurveAtAnchor(g_overlay.hoverCurveIdx,
                                           g_overlay.hoverAnchorIdx);
      if (r == 1) {
        v.showToast(_("线框已截断"));
        v.needsUpdate = true;
      } else if (r == 2) {
        v.showToast(_("曲线已拆为两段"));
        v.needsUpdate = true;
      } else {
        v.showToast(_("端点无法截断"));
      }
    }
  } else if (action == "auto_fit_contour") {
    // 自动匹配轮廓, 默认Shift+A(可自定义): 热键按默认参数直接匹配,
    // 不弹参数面板(面板仅右键菜单"自动匹配轮廓..."打开)
    if (g_overlay.visible && g_overlay.hoverCurveIdx >= 0 &&
        g_overlay.hoverAnchorIdx >= 0) {
      if (autoFitContourDirect(g_overlay.hoverCurveIdx) == 0)
        v.showToast(_("图像像素不可用"));
    }
  } else if (action == "merge_overlapping_curves") {
    // 线框合并(同类型重叠线框并集为单条), 默认H键(可自定义)
    // 仅悬浮在控制点上时有效
    if (g_overlay.visible && g_overlay.hoverCurveIdx >= 0 &&
        g_overlay.hoverAnchorIdx >= 0) {
      // (#14734风主令) H/X仅支持闭合线框(开放曲线非闭合拓扑, 布尔
      // 合并/去重语义不适用)
      if (g_overlay.currentCurves()[g_overlay.hoverCurveIdx].open) {
        v.showToast(_("仅支持闭合线框"));
        return true;
      }
      // (#2778) 编辑器模式: 仅已选中且未锁定的线框图层内的线框参与
      std::vector<uint8_t> scopeMask;
      const std::vector<uint8_t>* allowed = nullptr;
      int hostLayerIdx = -1;
      if (editor::isEditorActive()) {
        if (!editor::editorCurveScopeMask(g_overlay.hoverCurveIdx, scopeMask, &hostLayerIdx)) {
          v.showToast(_("仅对已选中且未锁定的线框图层生效"));
          return true;
        }
        allowed = &scopeMask;
      }
      // (#2778) 合并前快照(结果直接落地: 宿主层锚点更新为并集,
      // 被吸收层/曲线删除+关联继承, syncOverlayFromCurveLayers收尾)
      std::vector<BezierCurve> beforeCurves = g_overlay.currentCurves();
      int merged = curveMergeOverlapping(g_overlay.currentCurves(),
                                         g_overlay.hoverCurveIdx, allowed);
      if (merged > 0) {
        if (editor::isEditorActive() && hostLayerIdx >= 0)
          editor::editorApplyCurveMergeResult(beforeCurves, g_overlay.currentCurves(),
                                              g_overlay.hoverCurveIdx, hostLayerIdx);
        g_overlay.save(g_overlay.currentImage);
        g_overlay.resetInteraction();
        if (editor::isEditorActive())
          editor::editorNotifyCurveModifiedForHistory();
        v.showToast(_("线框已合并"));
        v.needsUpdate = true;
      } else if (merged == 0) {
        v.showToast(_("无重叠线框"));
      }
    }
  } else if (action == "dedup_overlapping_curves") {
    // 线框去重(其余线框裁掉与悬浮线框的重叠), 默认X键(可自定义)
    // 仅悬浮在控制点上时有效
    if (g_overlay.visible && g_overlay.hoverCurveIdx >= 0 &&
        g_overlay.hoverAnchorIdx >= 0) {
      // (#14734风主令) H/X仅支持闭合线框
      if (g_overlay.currentCurves()[g_overlay.hoverCurveIdx].open) {
        v.showToast(_("仅支持闭合线框"));
        return true;
      }
      // (#2778) 编辑器模式: 仅已选中且未锁定的线框图层内的线框参与
      std::vector<uint8_t> scopeMask;
      const std::vector<uint8_t>* allowed = nullptr;
      if (editor::isEditorActive()) {
        if (!editor::editorCurveScopeMask(g_overlay.hoverCurveIdx, scopeMask)) {
          v.showToast(_("仅对已选中且未锁定的线框图层生效"));
          return true;
        }
        allowed = &scopeMask;
      }
      int deduped = curveDedupOverlapping(g_overlay.currentCurves(),
                                          g_overlay.hoverCurveIdx, allowed);
      if (deduped > 0) {
        g_overlay.save(g_overlay.currentImage);
        g_overlay.resetInteraction();
        if (editor::isEditorActive())
          editor::editorNotifyCurveModifiedForHistory();
        v.showToast(_("线框已去重"));
        v.needsUpdate = true;
      } else if (deduped == 0) {
        v.showToast(_("无重叠线框"));
      }
    }
  } else if (action == "separate_curve") {
    // 分离线框为独立线框图层并单独选中, 默认Shift+S(可自定义):
    // 仅悬浮控制点时生效; 线框归属图层需图片编辑模式
    if (g_overlay.visible && g_overlay.hoverCurveIdx >= 0 &&
        g_overlay.hoverAnchorIdx >= 0) {
      if (!editor::isEditorActive()) {
        v.showToast(_("分离线框仅在图片编辑模式生效"));
        return true;
      }
      int sep = editor::editorSeparateCurve(g_overlay.hoverCurveIdx);
      if (sep == 2) {
        v.showToast(_("线框已分离为独立图层"));
        editor::editorNotifyCurveModifiedForHistory();
      } else if (sep == 1) {
        v.showToast(_("已单独选中该线框图层"));
      } else if (sep == 0) {
        v.showToast(_("该线框图层不支持分离"));
      } else {
        v.showToast(_("线框未关联线框图层"));
      }
      v.needsUpdate = true;
    }
  }
  return false;
}

// 桌面壁纸四态(克隆/适应/拉伸/取消) — 仅Win
static bool duaWallpaperActions(const std::string &action, ViewerState &v) {
  (void)v;
#ifdef _WIN32
  if (action == "desktop_wallpaper_clone") {
    desktopWallpaperEnable(DesktopWallpaperFitMode::Clone);
  } else if (action == "desktop_wallpaper_fit") {
    desktopWallpaperEnable(DesktopWallpaperFitMode::Fit);
  } else if (action == "desktop_wallpaper_stretch") {
    desktopWallpaperEnable(DesktopWallpaperFitMode::Stretch);
  } else if (action == "desktop_wallpaper_cancel") {
    desktopWallpaperDisable();
  }
#endif
  return false;
}

// 文件操作 — 删除/打开/打开为图层/复制/剪切/重命名/复制路径/定位
// (让位策略: 线框模式让位曲线剪贴板, 编辑器让位选区)
static bool duaFileOpsActions(const std::string &action, ViewerState &v) {
  (void)v;
  if (action == "delete_file") {
    // 编辑模式下暂停移入回收站功能
    if (!editor::isEditorActive())
      requestDeleteCurrentFile();
  } else if (action == "open_file") {
    // "打开..."文件选择对话框(与右键菜单顶部项共用入口, 所有模式可用)
    openFileDialogPicker();
  } else if (action == "open_as_layer") {
    // "打开为图层..." — 仅编辑器模式(与编辑器右键菜单项共用入口)
    if (editor::isEditorActive())
      openAsLayerPickerDialog();
  } else if (action == "copy_file") {
    // 复制当前文件到剪贴板; 线框模式让位copy_curve(曲线优先),
    // 编辑器模式让位编辑器选区复制(Ctrl+C)
    if (editor::isEditorActive() || g_overlay.visible)
      return true;
    copyCurrentFileToClipboard();
  } else if (action == "cut_file") {
    // 剪切当前文件(Preferred DropEffect=资源管理器粘贴=移动); 让位策略同上
    if (editor::isEditorActive() || g_overlay.visible)
      return true;
    cutCurrentFileToClipboard();
  } else if (action == "rename_file") {
    // 重命名当前文件(编辑器模式暂停: 与编辑器保存源路径冲突)
    if (editor::isEditorActive())
      return true;
    requestRenameCurrentFile();
  } else if (action == "copy_file_path") {
    // 复制当前文件路径文本(任意模式可用)
    copyCurrentFilePathToClipboard();
  } else if (action == "open_file_location") {
    // 资源管理器定位当前文件(任意模式可用)
    openCurrentFileLocation();
  }
  return false;
}

// 编辑器文档动作 — 进入/退出编辑图片, 保存(Ctrl+S)/保存到元数据
static bool duaEditorFileActions(const std::string &action, ViewerState &v) {
  if (action == "edit_image") {
    if (editor::isEditorActive()) {
      // 编辑器已激活: Ctrl+E退出编辑器
      editor::requestExitEditor();
    } else if (!v.embeddedDisplay) {
      // 无参数启动(embeddedDisplay)时禁用编辑图片
      extern bool g_pendingEnterEditor;
      extern std::string g_pendingEditorPath;
      std::string src = v.images.source(v.images.currentIndex());
      // (#2974需求变更) webm=动画视频, 同gif进图片编辑模式(帧图层组);
      // 其余视频(mp4/avi等无帧解码器)仍不支持
      bool webmEditable = false;
      if (v.isVideo && !src.empty()) {
        auto dot = src.find_last_of('.');
        if (dot != std::string::npos) {
          std::string lext = src.substr(dot);
          for (auto& c : lext) c = (char)tolower(c);
          webmEditable = (lext == ".webm");
        }
      }
      if (!src.empty() && ((!v.isVideo && !v.isAnimatedGif && !v.isMusic) || webmEditable)) {
        g_pendingEnterEditor = true;
        g_pendingEditorPath = src;
        wake::notify();   // 序14/16: pending须醒着消费(#2678 Ctrl+E)
      }
    }
  } else if (action == "save_image") {
    // 编辑器模式: Ctrl+S = 保存(统一入口: 工具面板保存按钮逻辑)
    if (editor::isEditorActive()) {
      editor::editorUnifiedSave(std::string());
    } else {
      std::string src = v.images.source(v.images.currentIndex());
      if (!src.empty() && !v.isVideo && !v.isAnimatedGif && !v.isMusic) {
        showSaveAsDialog();
      } else if (v.isVideo || v.isAnimatedGif || v.isMusic) {
        v.showToast(_("不支持视频格式转换"));
      }
    }
  } else if (action == "save_to_metadata") {
    // 编辑器模式: Ctrl+Shift+S = 保存到源路径(填入工具面板输入框+异步保存)
    if (editor::isEditorActive()) {
      editor::editorUnifiedSave(editor::editorCtx().sourceImagePath);
    } else {
      if (saveCurrentToFileMetadata()) {
        v.showToast(_("已保存到文件元数据"));
      } else {
        v.showToast(_("保存失败"));
      }
    }
  }
  return false;
}

// 速退(驻留)模式切换 — 3D查看器W/S键让位; X键与线框去重共用时让位
static bool duaResidentModeAction(const std::string &action, ViewerState &v) {
  if (action == "resident_mode") {
    // 3D查看器: W/S键默认绑定fbx缩放移动, 禁用速退切换
    if (v.fbxPlayer.isLoaded()) return true;
    // X键与线框去重共用 — 悬停控制点时(去重/合并热键上下文)让位,
    // 避免同键双动作(去重+误切速退)
    if (g_overlay.visible && g_overlay.hoverCurveIdx >= 0 &&
        g_overlay.hoverAnchorIdx >= 0)
      return true;
    toggleResidentMode();
  }
  return false;
}

// 曲线剪贴板+撤销重做 — 编辑器模式让位编辑器选区/统一历史
static bool duaClipboardCurveActions(const std::string &action, ViewerState &v) {
  if (action == "copy_curve") {
    // 编辑器模式: Ctrl+C由编辑器处理选区复制
    if (editor::isEditorActive()) return true;
    if (g_overlay.visible) {
      g_overlay.copyCurves();
      int n = (int)g_overlay.clipboard.size();
      if (n > 0) {
        char msg[64];
        snprintf(msg, sizeof(msg), "已复制 %d 条曲线", n);
        // (#2893) 计数动态 → 稳定身份键
        v.showToast(msg, g_config.toastDuration, kToastColDefault, "已复制曲线");
      } else {
        v.showToast(_("无曲线可复制"));
      }
    }
    // 非线框模式: 文件复制由 copy_file action 处理(默认同绑Ctrl+C,
    // 见"文件操作"二级菜单; 此处不再兼做文件复制避免同键双执行)
  } else if (action == "paste_curve") {
    // 编辑器模式: Ctrl+V由编辑器处理选区粘贴
    if (editor::isEditorActive()) return true;
    if (g_overlay.visible) {
      float dispW = v.baseW * v.scale;
      float dispH = v.baseH * v.scale;
      float cx = v.screenW * 0.5f + v.offsetX;
      float cy = v.screenH * 0.5f + v.offsetY;
      ImVec2 mouseNorm = screenToNormalized(
          ImVec2((float)v.lastMouseX, (float)v.lastMouseY), cx, cy, dispW,
          dispH, editor::editorOverlayRotDeg(),
          editor::editorOverlayFlipH());
      if (g_overlay.pasteCurves(mouseNorm)) {
        int n = (int)g_overlay.clipboard.size();
        char msg[64];
        snprintf(msg, sizeof(msg), "已粘贴 %d 条曲线", n);
        // (#2893) 计数动态 → 稳定身份键
        v.showToast(msg, g_config.toastDuration, kToastColDefault, "已粘贴曲线");
        v.needsUpdate = true;
      } else {
        v.showToast(_("剪贴板为空"));
      }
    }
  } else if (action == "cut_curve") {
    // 编辑器模式: Ctrl+X由编辑器处理选区剪切
    if (editor::isEditorActive()) return true;
    if (g_overlay.visible) {
      int before = (int)g_overlay.currentCurves().size();
      g_overlay.cutCurves();
      int n = (int)g_overlay.clipboard.size();
      if (n > 0 && (int)g_overlay.currentCurves().size() < before) {
        char msg[64];
        snprintf(msg, sizeof(msg), "已剪切 %d 条曲线", n);
        // (#2893) 计数动态 → 稳定身份键
        v.showToast(msg, g_config.toastDuration, kToastColDefault, "已剪切曲线");
      } else {
        v.showToast(_("无曲线可剪切"));
      }
      v.needsUpdate = true;
    }
  } else if (action == "undo") {
    // 编辑器模式: undo由编辑器handleKeys统一处理(含编辑器+曲线)
    if (editor::isEditorActive()) return true;
    if (g_overlay.undo()) {
      v.showToast(_("撤销"));
      v.needsUpdate = true;
    }
  } else if (action == "redo") {
    // 编辑器模式: redo由编辑器handleKeys统一处理(含编辑器+曲线)
    if (editor::isEditorActive()) return true;
    if (g_overlay.redo()) {
      v.showToast(_("重做"));
      v.needsUpdate = true;
    } else if (g_overlay.visible) {
      v.showToast(_("无可重做"));
    }
  }
  return false;
}

// 编辑器画布动作 — 选区/退出/预览/图层改名/线框层级/画布方向/工具切换/反相线框
// (editor_exit需要同批共享标志: 界面优先/退出去重, 与主链引用同源)
static bool duaEditorCanvasActions(const std::string &action, ViewerState &v,
                                   bool &popupClosedThisKey,
                                   bool &editorExitThisKey) {
  if (action == "editor_select_all") {
    // 编辑器模式: 由handleKeys统一处理
    if (editor::isEditorActive()) return true;
  } else if (action == "editor_deselect") {
    // 编辑器模式: 清除选区(统一入口, 默认Ctrl+D可自定义)
    if (editor::isEditorActive()) {
      editor::editorClearSelection();
    }
  } else if (action == "editor_delete_sel") {
    // 编辑器模式: Del键删除选区像素
    if (editor::isEditorActive()) {
      editor::editorDeleteSelection();
      g_viewer.needsUpdate = true;
    }
  } else if (action == "editor_invert_sel") {
    // 编辑器模式: 由handleKeys统一处理
    if (editor::isEditorActive()) return true;
  } else if (action == "editor_exit") {
    // 编辑器模式: 退出编辑器。界面优先(#2906/#14777): 本键已关闭ImGui界面
    // 则不再退出编辑器; 同批已请求过退出(editor_exit/exit任一路径)则不重复。
    if (editor::isEditorActive() && !popupClosedThisKey &&
        !editorExitThisKey) {
      // 保存确认框已弹出时, Esc=取消(关闭对话框留在编辑模式), 不重复请求
      if (editor::s_showSaveDialog)
        editor::editorCancelExitSaveDialog();
      else
        editor::requestExitEditor();
      editorExitThisKey = true;
    }
  } else if (action == "editor_preview") {
    // (#3062 F1问题4) 播放/暂停(v键, 与动画设置面板"播放"按钮等效):
    // 帧动画文档=编辑画布帧轮转; 非帧动画文档=看图模式预览fcp图片/动画。
    if (editor::isEditorActive()) {
      editor::editorTogglePlayback();
      g_viewer.needsUpdate = true;
    }
  } else if (action == "editor_rename_layer") {
    // (#2791/#13681) 图层改名: 行内输入框改名(默认活动层, 重名自动后缀)
    if (editor::isEditorActive()) {
      editor::editorBeginLayerRename();
    }
  } else if (action == "editor_curve_forward" ||
             action == "editor_curve_backward") {
    // (#2820/#14000风主令) 鼠标悬停线框控制点时: Tab上移/Shift+Tab下移该线框
    // 在图层内的遮盖次序(图层内曲线数组次序=矢量绘制次序, 后者盖前者)
    // (#2820/#14009-6) editorWantsTabKey同口径守卫: 弹出菜单/文本输入焦点时
    // Tab归ImGui导航(不调整层级)
    if (editor::isEditorActive() && editor::editorWantsTabKey()) {
      editor::editorMoveHoveredCurveZ(action == "editor_curve_forward");
      g_viewer.needsUpdate = true;
    }
  } else if (action == "editor_canvas_rotate" ||
             action == "editor_canvas_flip_h" ||
             action == "editor_canvas_flip_v" ||
             action == "editor_canvas_orient_reset") {
    // (#2957) 画布旋转/翻转(编辑器, 文档级标记): R=顺时针90°, 翻转/复位
    // (Shift+H/V/R默认) — 渲染GPU侧变换, 数据像素/矢量不旋转; 多页统一
    if (editor::isEditorActive()) {
      if (action == "editor_canvas_rotate") editor::editorCanvasRotateCW();
      else if (action == "editor_canvas_flip_h") editor::editorCanvasFlipH();
      else if (action == "editor_canvas_flip_v") editor::editorCanvasFlipV();
      else editor::editorCanvasResetOrient();
      g_viewer.needsUpdate = true;
    }
  } else if (action == "editor_tool_brush" ||
             action == "editor_tool_eraser" ||
             action == "editor_tool_fill" ||
             action == "editor_tool_gradient" ||
             action == "editor_tool_eyedropper" ||
             action == "editor_tool_magic" ||
             action == "editor_tool_move" ||
             action == "editor_tool_hand") {
    // 编辑器工具切换
    if (!editor::isEditorActive()) return true;
    // H键与线框合并共享(悬浮控制点时H=合并优先), 此时跳过切工具
    if (action == "editor_tool_hand" && g_overlay.hoverCurveIdx >= 0 &&
        g_overlay.hoverAnchorIdx >= 0)
      return true;
    auto& ec = editor::editorCtx();
    // 工具切换时重置拖拽状态, 防止上个工具的残留状态干扰新工具
    editor::editorResetInteractionState();
    if (action == "editor_tool_brush") ec.currentTool = editor::Tool::Brush;
    else if (action == "editor_tool_eraser") ec.currentTool = editor::Tool::Eraser;
    else if (action == "editor_tool_fill") ec.currentTool = editor::Tool::Fill;
    else if (action == "editor_tool_gradient") ec.currentTool = editor::Tool::Gradient;
    else if (action == "editor_tool_eyedropper") ec.currentTool = editor::Tool::Eyedropper;
    else if (action == "editor_tool_magic") ec.currentTool = editor::Tool::SelectMagic;
    else if (action == "editor_tool_move") ec.currentTool = editor::Tool::Move;
    else if (action == "editor_tool_hand") ec.currentTool = editor::Tool::Hand;
  } else if (action == "editor_invert_curve") {
    // 反相线框: 翻转悬停曲线的inverted相位
    if (editor::isEditorActive() && g_overlay.visible && g_overlay.hoverCurveIdx >= 0) {
      auto& curves = g_overlay.currentCurves();
      int ci = g_overlay.hoverCurveIdx;
      if (ci < (int)curves.size()) {
        curves[ci].inverted = !curves[ci].inverted;
        g_viewer.needsUpdate = true;
      }
    }
  }
  return false;
}

// 缩放/3D查看器移动/原始尺寸/平移微调 (fbx按下沿需源键码登记移动键)
static bool duaZoomPanActions(const std::string &action, ViewerState &v,
                              int glfwKey) {
  if (action == "zoom_in") {
    float step = g_config.keyboardZoomFactor;
    applyZoomFactor(step);
  } else if (action == "zoom_out") {
    float step = g_config.keyboardZoomFactor;
    applyZoomFactor(1.0f / step);
  } else if (action == "fbx_zoom_in" || action == "fbx_zoom_out" ||
             action == "fbx_pan_left" || action == "fbx_pan_right") {
    // 3D查看器 WASD 游戏式移动: 按下置持续移动标志(update每帧按dt
    // 推进), 抬起由下方 keyup 清理循环检测 inputKeyDown 归零后停止。
    if (v.fbxPlayer.isLoaded()) {
      const int dir = action == "fbx_zoom_in"   ? 0
                      : action == "fbx_zoom_out" ? 1
                      : action == "fbx_pan_right" ? 2
                                                  : 3;
      s_fbxMoveKeys[glfwToVkKey(glfwKey)] = dir;
      v.fbxPlayer.setKeyMove(dir, true);
      v.needsUpdate = true;
    }
  } else if (action == "original_size") {
    // 原始尺寸显示(100%缩放), 默认Y键(键鼠设置可自定义);
    // 与右键菜单"图片显示"子菜单共用入口; 编辑器模式忽略(displayMode为看图概念)
    if (editor::isEditorActive()) return true;
    showOriginalSize();
  } else if (action == "nudge_left") {
    breakDisplayMode();
    v.targetOffsetX -= 60.0f;
    v.offsetAnimating = true;
    v.needsUpdate = true;
    v.showInfoBar();
  } else if (action == "nudge_right") {
    breakDisplayMode();
    v.targetOffsetX += 60.0f;
    v.offsetAnimating = true;
    v.needsUpdate = true;
    v.showInfoBar();
  } else if (action == "nudge_up") {
    breakDisplayMode();
    v.targetOffsetY -= 60.0f;
    v.offsetAnimating = true;
    v.needsUpdate = true;
    v.showInfoBar();
  } else if (action == "nudge_down") {
    breakDisplayMode();
    v.targetOffsetY += 60.0f;
    v.offsetAnimating = true;
    v.needsUpdate = true;
    v.showInfoBar();
  }
  return false;
}

// 视频/音乐 进退5秒/速度±10%
static bool duaVideoSeekSpeedActions(const std::string &action, ViewerState &v) {
  if (action == "video_seek_back") {
    if ((v.isVideo || v.isAnimatedGif || v.isMusic) && media::available()) {
      media::seekRelative(-5.0);
      v.showInfoBar();
    }
  } else if (action == "video_seek_fwd") {
    if ((v.isVideo || v.isAnimatedGif || v.isMusic) && media::available()) {
      media::seekRelative(5.0);
      v.showInfoBar();
    }
  } else if (action == "video_speed_up") {
    if ((v.isVideo || v.isAnimatedGif || v.isMusic) && media::available()) {
      double sp = media::speed() + 0.1;
      media::setSpeed(sp);
      char m[32];
      snprintf(m, sizeof(m), "%.0f%%", sp * 100);
      // (#2893) 速度值动态 → 稳定身份键「播放速度」
      v.showToast(m, g_config.toastDuration, kToastColDefault, "播放速度");
    }
  } else if (action == "video_speed_dn") {
    if ((v.isVideo || v.isAnimatedGif || v.isMusic) && media::available()) {
      double sp = media::speed() - 0.1;
      media::setSpeed(sp);
      char m[32];
      snprintf(m, sizeof(m), "%.0f%%", sp * 100);
      // (#2893) 速度值动态 → 稳定身份键「播放速度」
      v.showToast(m, g_config.toastDuration, kToastColDefault, "播放速度");
    }
  }
  return false;
}

// 精细旋转(±10°/±1°) — 编辑模式暂停; 持久化同90°旋转
static bool duaRotateFineActions(const std::string &action, ViewerState &v) {
  if (action == "rotate_cw_fine") {
    if (editor::isEditorActive()) return true;  // 编辑模式暂停旋转
    rotateBy(10);
    duaPersistRotation(v);
  } else if (action == "rotate_ccw_fine") {
    if (editor::isEditorActive()) return true;  // 编辑模式暂停旋转
    rotateBy(-10);
    duaPersistRotation(v);
  } else if (action == "rotate_cw_1") {
    if (editor::isEditorActive()) return true;  // 编辑模式暂停旋转
    rotateBy(1);
    duaPersistRotation(v);
  }
  return false;
}

// 音量三态(+5/-5/静音切换) — 视频/动图/音乐可用
static bool duaVolumeActions(const std::string &action, ViewerState &v) {
  if (action == "volume_up") {
    if ((v.isVideo || v.isAnimatedGif || v.isMusic) && media::available()) {
      int nv = std::min(100, v.videoVolume + 5);
      if (nv != v.videoVolume) {
        v.videoVolume = nv;
        media::setVolume(nv);
        char m[64];
        snprintf(m, sizeof(m), _("音量: %d%%"), nv);
        // (#2893) 音量值动态 → 稳定身份键「音量」
        v.showToast(m, g_config.toastDuration, kToastColDefault, "音量");
      }
    }
  } else if (action == "volume_down") {
    if ((v.isVideo || v.isAnimatedGif || v.isMusic) && media::available()) {
      int nv = std::max(0, v.videoVolume - 5);
      if (nv != v.videoVolume) {
        v.videoVolume = nv;
        media::setVolume(nv);
        char m[64];
        snprintf(m, sizeof(m), _("音量: %d%%"), nv);
        // (#2893) 音量值动态 → 稳定身份键「音量」
        v.showToast(m, g_config.toastDuration, kToastColDefault, "音量");
      }
    }
  } else if (action == "volume_mute") {
    if ((v.isVideo || v.isAnimatedGif || v.isMusic) && media::available()) {
      if (v.videoVolume > 0) {
        v.mutedVolumeBackup = v.videoVolume;
        v.videoVolume = 0;
        media::setVolume(0);
        v.showToast(_("静音"));
      } else {
        v.videoVolume = v.mutedVolumeBackup > 0 ? v.mutedVolumeBackup : 50;
        media::setVolume(v.videoVolume);
        char m[64];
        snprintf(m, sizeof(m), _("音量: %d%%"), v.videoVolume);
        // (#2893) 音量值动态 → 稳定身份键「音量」
        v.showToast(m, g_config.toastDuration, kToastColDefault, "音量");
      }
    }
  }
  return false;
}

// 单个动作分发 — processKeyboard原分发循环体(continue→return语义等价)。
// glfwKey: 源按键(0=编程调用, 仅exit的Esc特判用);
// popupClosedThisKey/deferredNav: 同批动作间共享状态(close_popup后同键
// exit不退出; 导航类延迟到批末执行)。
// editorExitThisKey(#2906/#14777): 同批已请求退出编辑器 → exit不再退出程序。
// Esc 同时绑定 editor_exit/close_popup/exit, 三者必须按「界面优先 → 退出编辑器
// → 退出程序」互斥, 只走一条路(绑定表顺序与用户改绑均不可靠)。
// ============================================================================
// (#3399) 鼠标手势触发项 — 手势触发所绑键盘按键
// ============================================================================
// 手势项action(mouse_left_click等)是绑定容器: 用户为它绑定键盘按键(如Enter)。
// 手势发生时(订阅者投递action→dispatchUIAction命中), 读取该项的键盘绑定,
// 对每个绑定按键合成完整按键事件(修饰键按下→主键按下/抬起→修饰键抬起)
// 注入输入系统, 走与物理按键完全一致的键盘分发链路(焦点门卫/AI窗口/
// 重命名框/文本编辑焦点/WantTextInput等全部窗口状态检查自然生效)。
// 防递归: findActions(键盘分发#3399)已过滤手势项, 合成按键不会回落到手势
// 项自身。例: 「左键单击」绑定Enter → 左键单击时如同用户按下Enter键,
// 由Enter键的完整分发链路触发其对应功能(如切换预览条)。
static void injectKeyEvent(int vk, bool down) {
  inputcore::Event ev;
  ev.type = down ? inputcore::EvType::KeyDown : inputcore::EvType::KeyUp;
  ev.device = inputcore::Device::Keyboard;
  ev.code = vk;
  inputcore::inject(ev);   // →noteKeyPress: 边沿下帧frameBegin生效
}

static void triggerGestureActionBoundKeys(const std::string &action) {
  for (auto &b : keybinds().bindings()) {
    if (b.action != action || b.inputType != BindInputType::Keyboard)
      continue;
    const int vk = inputGlfwToVk(b.key);
    if (vk <= 0)
      continue;   // 未映射键(无VK对应)无法注入
    // 绑定修饰键先行按下(注入后currentMods()即含修饰键, 主键事件mods正确)
    const int m = b.modifiers;
    const bool ctrl = m & BIND_MOD_CTRL, shift = m & BIND_MOD_SHIFT,
               alt = m & BIND_MOD_ALT;
    if (ctrl) injectKeyEvent(VK_CONTROL, true);
    if (shift) injectKeyEvent(VK_SHIFT, true);
    if (alt) injectKeyEvent(VK_MENU, true);
    injectKeyEvent(vk, true);
    injectKeyEvent(vk, false);
    if (alt) injectKeyEvent(VK_MENU, false);
    if (shift) injectKeyEvent(VK_SHIFT, false);
    if (ctrl) injectKeyEvent(VK_CONTROL, false);
  }
}

static void dispatchUIAction(const std::string &action, ViewerState &v,
                             int glfwKey,
                             bool &popupClosedThisKey,
                             std::string &deferredNav,
                             bool &editorExitThisKey) {
      // 快速渲染模式(无GPU/VM)旁路态下物理模拟未初始化, 特效运行类action
      // 统一禁用(菜单已同步隐藏)
      // (#2361) fastRenderBypass=仅旁路档; 用户授权档解锁(粒子池已按档分缩)。
      // 图片参数(T)恒可用: 参数编辑UI与特效运行无关(风主令), 右键菜单本就
      // 不受此门控, 按键同步。
      if (aq::fastRenderBypass() &&
          (action == "toggle_overlay" || action == "toggle_softbody" ||
           action == "toggle_cloth" || action == "toggle_wind" ||
           action == "toggle_particle_panel" ||
           action == "edit_curve_physics")) {
        return;   // 单动作粒度=函数返回
      }
      // close_popup(#2220统一关闭链): 关闭打开的ImGui UI, 优先于exit处理
      if (action == "close_popup") {
        popupClosedThisKey = escCloseImGuiUI();
        return;   // 单动作粒度=函数返回
      }
      // exit: 退出程序（若本键已关闭弹窗，则跳过退出）
      if (action == "exit") {
        // (#2906/#14777) 界面优先(#2220钦定: Esc先关ImGui界面, 没开界面才退出):
        // 必须前置于编辑器判定 — 编辑器内打开右键菜单/面板时按Esc只关界面,
        // 不得连带退出编辑器或退出程序。
        if (popupClosedThisKey)
          return;   // 单动作粒度=函数返回
        // 编辑器激活时: exit键改为退出编辑器(带保存提示), 不退出程序
        if (editor::isEditorActive()) {
          editor::requestExitEditor();
          editorExitThisKey = true;
          return;   // 单动作粒度=函数返回
        }
        // (#2906/#14777) 同批已由 editor_exit 退出编辑器 → 本键不再退出程序
        // (旧行为依赖 close_popup③「面板仍注册」偶然兜底, 无面板时Esc会连程序一起退出)
        if (editorExitThisKey)
          return;   // 单动作粒度=函数返回
        // 插件全屏UI（如预览条）打开时：仅 Esc 先关 UI 不退出（同键有 explorer_close）。
        // Q 等其它 exit 绑定仍应直接退出程序。
        if (v.pluginFullscreenUI && glfwKey == GLFW_KEY_ESCAPE) {
          popupClosedThisKey = true;
          return;   // 单动作粒度=函数返回
        }
        // (#2998) 鼠标悬停 ImGui 面板/窗口/提示框上 → 优先关闭之(而非退出
        // 程序)。退出热键(默认q)无close_popup前置(Esc走escCloseImGuiUI
        // 悬停关闭链, popupClosedThisKey=true已挡住本分支), 在此统一拦截。
        if (closeHoveredImGuiPanel()) {
          popupClosedThisKey = true;   // 同键其余退出动作让位(#2220口径)
          return;   // 单动作粒度=函数返回
        }
        if (!g_noExit) {
          dbgPrint("[退出] keybind触发退出\n");
          if (requestAppExitConfirm())   // #10645 下载中→弹确认框不退出
            v.shouldExit = true;
        }
        return;   // 单动作粒度=函数返回
      }
      // (#3399) 鼠标手势触发项: 手势触发后, 合成所绑键盘按键事件注入
      // (走完整键盘分发链路, 与物理按键一致, 窗口状态检查自然生效)
      if (isGestureTriggerAction(action)) {
        triggerGestureActionBoundKeys(action);
        return;   // 单动作粒度=函数返回
      }
      // Plugin-registered actions: dispatch to plugin callback
      // Skip when ImGui has text input focus (e.g. search box) to avoid conflicts
      if (keybinds().isPluginAction(action)) {
        if (!ImGui::GetIO().WantTextInput)
          keybinds().executePluginAction(action);
        return;   // 单动作粒度=函数返回
      }
      // 调试服务开关(F5) — 任意模式可用; 开启时同步开启统一日志文件
      if (action == "toggle_debug_server") {
        if (debugServerRunning()) {
          debugServerStop();
          v.showToast(_("调试服务已停止"));
        } else {
          setDebugEnabled(true);   // debug-server=调试模式, 日志文件同步开启
          int want = Env::instance().debugServerPort > 0
                         ? Env::instance().debugServerPort : 8620;
          int got = debugServerStart(want);
          if (got > 0) {
            Env::instance().debugServerPort = got;
            // (#2893) 端口号动态 → 稳定身份键
            v.showToast("debug-server: http://127.0.0.1:" +
                            std::to_string(got), 4.0,
                        kToastColDefault, "调试服务");
          } else {
            v.showToast(_("调试服务启动失败(端口被占用)"));
          }
        }
        v.needsUpdate = true;
        return;   // 单动作粒度=函数返回
      }
      // AI助手窗口开关(Ctrl+I) — 任意模式可用; 开窗时确保debug-server+日志
      if (action == "toggle_llm_chat") {
        llm::toggleChatWindow();
        v.needsUpdate = true;
        return;   // 单动作粒度=函数返回
      }
      // 编辑器模式: 跳过看图模式全局快捷键(与编辑器工具切换键冲突)
      // 编辑器专用action在下面单独处理
      // 注意: delete_curve/delete_all_curves 不跳过, 需要到达后面的处理逻辑
      if (editor::isEditorActive()) {
        if (action == "toggle_overlay" || action == "toggle_wind" ||
            action == "toggle_fullscreen" || action == "toggle_softbody" ||
            action == "toggle_cloth" || action == "toggle_particle_panel" ||
            action == "edit_curve_physics" || action == "open_image_physics" ||
            action == "close_popup" || action == "exit")
          return;   // 单动作粒度=函数返回
      }
      if (action == "next_image" || action == "prev_image" ||
          action == "first_image" || action == "last_image" ||
          action == "page_up_image" || action == "page_down_image") {
        // 编辑器模式：暂停按键切图
        if (editor::isEditorActive())
          return;   // 单动作粒度=函数返回
        deferredNav = action; // 延迟到循环结束后执行
        return;   // 单动作粒度=函数返回
      }
      // 分发域函数链(#3168项11第二片): action等值测试互斥 → 命中即停,
      // 域函数返回true=已消费本动作(同帧动作粒度)
      if (duaPauseScreenshotActions(action, v)) return;
      if (duaCaptureShareActions(action, v)) return;
      if (duaSettingsSystemActions(action, v)) return;
      if (duaRotateActions(action, v)) return;
      if (duaViewToggleActions(action, v)) return;
      if (duaCurveOverlayActions(action, v)) return;
      if (duaWallpaperActions(action, v)) return;
      if (duaFileOpsActions(action, v)) return;
      if (duaEditorFileActions(action, v)) return;
      if (duaResidentModeAction(action, v)) return;
      if (duaClipboardCurveActions(action, v)) return;
      if (duaEditorCanvasActions(action, v, popupClosedThisKey,
                                 editorExitThisKey))
        return;
      if (duaZoomPanActions(action, v, glfwKey)) return;
      if (duaVideoSeekSpeedActions(action, v)) return;
      if (duaRotateFineActions(action, v)) return;
      duaVolumeActions(action, v);
  return;   // 分发链为if-else链; 未知动作空过(已知性由isKnownUIAction校验)
}

// 导航类动作延迟执行 — processKeyboard批末与编程路径共用
static void execDeferredNav(const std::string &nav) {
  auto &v = g_viewer;
  if (nav == "next_image")
    showImageSkipSmall(1);
  else if (nav == "prev_image")
    showImageSkipSmall(-1);
  else if (nav == "first_image")
    showImageFirst();
  else if (nav == "last_image")
    showImageLast();
  else if (nav == "page_up_image")
    showImagePage(-1);
  else if (nav == "page_down_image")
    showImagePage(1);
}

// 动作名是否已注册(内置keybind action + 插件注册action均在actions()表)。
// 任意线程安全(actions()只读遍历; 注册仅启动期发生)。
bool isKnownUIAction(const std::string &action) {
  for (const auto &a : keybinds().actions())
    if (a.name == action)
      return true;
  return false;
}

// 投递动作到主线程队列(下一帧pump执行, 异步)。任意线程安全。
void queueUIAction(const std::string &action) {
  std::lock_guard<std::mutex> lk(s_uiActionMtx);
  if (s_uiActionQueue.size() < 64)   // 防御性上限: 远程洪泛不拖垮主循环
    s_uiActionQueue.push_back(action);
}

// 主线程每帧消费队列(processKeyboard顶部调用)。pump位于全部键盘门卫之前,
// 任何UI状态下远程动作均可达 — 这正是"所有模式所有UI功能调用能力"的语义。
void pumpUIActions() {
  std::deque<std::string> q;
  {
    std::lock_guard<std::mutex> lk(s_uiActionMtx);
    q.swap(s_uiActionQueue);
  }
  for (auto &action : q)
    executeUIActionNow(action);
}

// 主线程立即执行一个动作并等待完成(同步; fcc::mainThreadSync路径调用)。
// 显式编程调用意图明确, 不受WantTextInput误触发保护限制(该门卫仅防打字
// 误触发, 编程调用无此风险)。未知动作返回false。
bool executeUIActionNow(const std::string &action) {
  if (!isKnownUIAction(action))
    return false;
  auto &v = g_viewer;
  bool popupClosed = false;
  bool editorExit = false;
  std::string deferredNav;
  dispatchUIAction(action, v, 0, popupClosed, deferredNav, editorExit);
  if (!deferredNav.empty())
    execDeferredNav(deferredNav);
  return true;
}

// ============================================================================
// (#3479) 文本输入焦点守卫 — 主分发循环与设置窗口分支共用(单一口径)
// ============================================================================
// ImGui输入框持有焦点(WantTextInput)时, 字符类按键归输入框打字/编辑, 不透传
// keybind分发 — 防打字误触单字母快捷键(q=exit关闭面板、D=删除控制点、
// A=添加控制点等)。带Ctrl/Alt组合键不属于文本输入, 放行(#2794口径)。
// ESC=离开输入框(同改名InputText取消编辑), 不透传(#2791/#13681)。
// 设置窗口分支曾缺本守卫: 愿望树输入框按q误触exit→closeHoveredImGuiPanel
// 关闭整个设置窗(#3479)。
static bool textInputConsumesKey(int glfwKey, bool ctrl, bool alt) {
  if (!ImGui::GetIO().WantTextInput)
    return false;
  bool isCharKey = !ctrl && !alt &&
      ((glfwKey >= GLFW_KEY_A && glfwKey <= GLFW_KEY_Z) ||
       (glfwKey >= GLFW_KEY_0 && glfwKey <= GLFW_KEY_9) ||
       glfwKey == GLFW_KEY_SPACE || glfwKey == GLFW_KEY_APOSTROPHE ||
       glfwKey == GLFW_KEY_COMMA || glfwKey == GLFW_KEY_MINUS ||
       glfwKey == GLFW_KEY_PERIOD || glfwKey == GLFW_KEY_SLASH ||
       glfwKey == GLFW_KEY_SEMICOLON || glfwKey == GLFW_KEY_EQUAL ||
       glfwKey == GLFW_KEY_LEFT_BRACKET || glfwKey == GLFW_KEY_RIGHT_BRACKET ||
       glfwKey == GLFW_KEY_BACKSLASH || glfwKey == GLFW_KEY_GRAVE_ACCENT);
  if (glfwKey == GLFW_KEY_ESCAPE)
    isCharKey = true;
  return isCharKey;
}

// 输入控件聚焦(WantCaptureKeyboard=ActiveId≠0, 覆盖ReadOnly输入框如AI助手
// running态): Del/Backspace归输入框编辑, 不透传keybind(曾致AI输入框按Del
// 误触发"删除图片")
static bool textInputConsumesEditKey(int glfwKey) {
  return ImGui::GetIO().WantCaptureKeyboard &&
      (glfwKey == GLFW_KEY_DELETE || glfwKey == GLFW_KEY_BACKSPACE);
}

static void processKeyboard(double curTime) {
  auto &v = g_viewer;
  // 编程式UI动作队列消费 — 必须在全部键盘门卫(设置窗口/驻留/失焦/
  // 壁纸模式提前return)之前, 保证任意UI状态下远程动作可达
  pumpUIActions();
  inputEnsureVkMap();
  // (#2925) 媒体键全局电平轮询 — 仅窗口真实持有键盘焦点时执行。
  // 后台启动的窗口从未获焦也收不到 WM_KILLFOCUS, g_fccKeyboardFocusLost
  // 恒 false, 无条件轮询会把用户在其它应用按的媒体键误引入本程序。
  // GetFocus()=本线程焦点电平(主线程=消息泵线程), 与焦点转移同步无消息
  // 延迟; 失焦期电平由获焦时 inputOnFocusChanged 的 GetKeyboardState 兜底。
  if (GetFocus() == g_hwnd)
    inputPollSpecialKeys(); // media keys etc.

  // (#2493) 键边缘异步电平补采 — 真实按键的 WM_KEYDOWN 可被环境层截获
  // 转译(典型: TSF/IME 把字母合成 VK_PROCESSKEY(0xE5), WndProc 收到的
  // wParam 不再是字母 VK 本体) → 消息层永远无边缘: keybind 分发/捕获
  // 全盲(音乐/视频模式按Q不退出、键鼠UI字母键绑不上)。GetAsyncKeyState
  // 读物理键盘电平不受 IME 影响, 分歧时补造边缘即可恢复。
  // 门卫(#2925): 窗口真实持有键盘焦点才补采 — WM_KILLFOCUS 未置位≠有
  // 焦点(后台启动的窗口从未获焦也收不到 KILLFOCUS), 须叠加 GetFocus()
  // 电平检查, 否则会把用户在其它应用的击键误引入本程序。
  extern bool g_fccKeyboardFocusLost;
  if (!g_fccKeyboardFocusLost && GetFocus() == g_hwnd)
    inputResyncAsyncEdges();

  // 更新全局按键边缘触发状态（事件驱动；跨设置/非设置模式共享）
  bool escNow = inputKeyDown(VK_ESCAPE);
  bool enterNow = inputKeyDown(VK_RETURN);
  bool f1Now = inputKeyDown(VK_F1);
  bool f10Now = inputKeyDown(VK_F10);
  bool qNow = inputKeyDown(0x51);

  // 设置窗口/模态窗打开时：处理Esc关闭，其他键盘事件不透传到图片/视频
  // 必须放在所有其他检查之前！
  // 图片参数窗/线框设置窗=键盘透传(#风主令 面板开启时快捷键大部分失效)：
  // 走下方主keybind分发(同粒子面板原则——面板不阻止键盘操作)，快捷键全可用；
  // Esc关闭链由escCloseImGuiUI②owner面板分支承担(线框→图片参数→设置优先序)、
  // T再按关闭/开关语义在dispatchUIAction open_image_physics分支同源；
  // 面板输入框(BGM路径)打字防误触由主分发WantTextInput/WantCaptureKeyboard守卫承担。
  if (isSettingsOpen() || isAssocPromptOpen() ||
      crashrep::isCrashReportWindowOpen()) {
    // 如果按键绑定系统正在捕获：所有按键（含Esc）都被捕获为绑定
    if (keybinds().isCapturing()) {
      g_f1WasDownGlobal = f1Now;
      g_escWasDownGlobal = escNow;
      g_enterWasDownGlobal = enterNow;

      // 扫描键盘按键，检测新按下 — 仅看本帧 pressed 边缘
      {
        int mods = getCurrentMods();
        for (int i = 0; i < g_vkToGlfwCount; i++) {
          int vk = g_vkToGlfw[i].vk;
          if (!inputKeyPressed(vk))
            continue;
          keybinds().onCaptureInput(BindInputType::Keyboard,
                                    g_vkToGlfw[i].glfw, mods);
          settingsSave();
          break;
        }
      }
      return;
    }

    // 非捕获模式：仅放行关闭/开关弹窗类快捷键，阻止其它操作透传到看图
    // close_popup：按优先级关闭 线框物理 → 图片物理 → 设置
    // 各窗口自身开关：再按同一快捷键可关闭（不要求鼠标仍在控制点上）
    {
      int popupMods = getCurrentMods();
      bool ctrlNow = inputKeyDown(VK_CONTROL);
      bool altNow = inputKeyDown(VK_MENU);
      for (int i = 0; i < g_vkToGlfwCount; i++) {
        int glfwKey = g_vkToGlfw[i].glfw;
        int vk = g_vkToGlfw[i].vk;
        bool down = inputKeyDown(vk);
        bool pressed = inputKeyPressed(vk);
        g_keyWasDown[glfwKey] = down;
        if (!pressed)
          continue;
        // (#3479) 文本输入焦点(设置窗内各输入框): 字符类按键归打字, 不透传
        // keybind(曾致愿望树输入框按q误触exit→closeHoveredImGuiPanel关闭整个
        // 设置窗; 与主分发循环同口径: Ctrl/Alt组合放行, ESC=离开输入框)
        if (textInputConsumesKey(glfwKey, ctrlNow, altNow))
          continue;
        if (textInputConsumesEditKey(glfwKey))
          continue;
        auto acts =
            keybinds().findActions(BindInputType::Keyboard, glfwKey, popupMods);

        auto has = [&](const char *id) {
          return std::find(acts.begin(), acts.end(), id) != acts.end();
        };

        if (has("close_popup")) {
          escCloseImGuiUI();   // #2220统一关闭链(此处必然命中owner面板分支)
          break;
        }
        // (#2998) 退出热键: 鼠标悬停ImGui面板/窗口 → 优先关闭之 — 弹窗
        // 打开期q本被吞(无响应), 悬停面板时升级为关闭该面板
        if (has("exit") && closeHoveredImGuiPanel())
          break;
        // 设置 / 键鼠设置：只开关设置窗，不误关物理参数窗
        if (has("toggle_settings")) {
          if (isSettingsOpen())
            closeSettings();
          else
            openSettingsToTab(0);
          break;
        }
        if (has("toggle_keybind_settings")) {
          toggleKeybindSettings();
          break;
        }
        // 全图物理参数：窗口已开则关闭
        if (has("open_image_physics")) {
          if (isPhysicsParamsOpen())
            closePhysicsParams();
          break;
        }
        // 线框设置：窗口已开则关闭（不依赖控制点悬停）
        if (has("edit_curve_physics")) {
          if (isCurvePhysicsOpen())
            closeCurvePhysicsParams();
          break;
        }
        // 调试服务/AI助手开关: 工具类开关, 弹窗打开时仍可用(F5/L)
        // #2304: 录屏/截屏录屏面板同为工具类开关, 弹窗打开时仍可用(F10)
        if (has("toggle_debug_server") || has("toggle_llm_chat") ||
            has("toggle_recording") || has("start_recording") ||
            has("stop_recording") || has("toggle_capture_panel") ||
            has("screenshot_fullscreen") || has("screenshot")) {
          bool dummyClosed = false;
          bool dummyEditorExit = false;
          std::string dummyNav;
          for (const auto &a : acts) {
            if (a == "toggle_debug_server" || a == "toggle_llm_chat" ||
                a == "toggle_recording" || a == "start_recording" ||
                a == "stop_recording" || a == "toggle_capture_panel" ||
                a == "screenshot_fullscreen" || a == "screenshot")
              dispatchUIAction(a, v, glfwKey, dummyClosed,
                               dummyNav, dummyEditorExit);
          }
          break;
        }
      }
    }
    g_escWasDownGlobal = escNow;
    g_enterWasDownGlobal = enterNow;
    g_f1WasDownGlobal = f1Now;
    return;
  }

  // 粒子面板打开时：不阻止键盘操作！
  // ESC关闭面板和退出程序统一由keybind dispatch循环处理（close_popup + exit双绑定）
  // 所有其他按键继续走keybind dispatch（粒子面板不阻止图片操作）

  // 速退关闭(驻留)（含音乐模式）：窗口在后台时不响应键盘操作
  // 避免用户在其他应用中按ESC/Q/Enter时意外关闭fcc（如关闭浏览器弹窗、游戏ESC等）
  // 注意: 不使用GetForegroundWindow()检查 — WS_EX_NOREDIRECTIONBITMAP窗口可能永远不是前台窗口
  // --exit-sec调试/自动测试模式旁路: 无用户在场不存在误触, 允许PostMessage后台注入键盘
  if (v.residentMode && GetForegroundWindow() != g_hwnd && g_debugExitSec <= 0) {
    g_escWasDownGlobal = escNow;
    g_enterWasDownGlobal = enterNow;
    // 焦点外：清空边缘，同步电平，避免回来后误触发
    for (int i = 0; i < g_vkToGlfwCount; i++)
      g_keyWasDown[g_vkToGlfw[i].glfw] = inputKeyDown(g_vkToGlfw[i].vk);
    return;
  }

  // fcc失去键盘焦点时（用户切换到其他窗口），不处理任何键盘操作
  // 使用WM_KILLFOCUS消息追踪，比GetForegroundWindow()更可靠（NOREDIRECTIONBITMAP窗口）
  // 比WindowFromPoint更全面（不依赖鼠标位置）
  // (#2925) 叠加 GetFocus() 电平检查: 后台启动的窗口从未获焦也收不到
  // WM_KILLFOCUS, g_fccKeyboardFocusLost 恒 false → 单靠消息标志守卫失效,
  // 用户在其它应用的击键(经inputResyncAsyncEdges等电平路径)会被误分发。
  // 调试/自动测试模式(--exit-sec N>0)旁路 — 允许后台键盘注入(与上方驻留门卫同语义)
  extern bool g_fccKeyboardFocusLost;
  if ((g_fccKeyboardFocusLost || GetFocus() != g_hwnd) &&
      g_debugExitSec <= 0) {
    g_escWasDownGlobal = escNow;
    g_enterWasDownGlobal = enterNow;
    for (int i = 0; i < g_vkToGlfwCount; i++)
      g_keyWasDown[g_vkToGlfw[i].glfw] = inputKeyDown(g_vkToGlfw[i].vk);
    return;
  }

  // 桌面壁纸模式：完全不接收键盘事件
  if (desktopWallpaperIsActive()) {
    g_escWasDownGlobal = escNow;
    g_enterWasDownGlobal = enterNow;
    g_f1WasDownGlobal = f1Now;
    for (int i = 0; i < g_vkToGlfwCount; i++)
      g_keyWasDown[g_vkToGlfw[i].glfw] = inputKeyDown(g_vkToGlfw[i].vk);
    return;
  }

  // 所有退出/关闭弹窗逻辑统一由下方keybind dispatch循环处理
  // close_popup: 关闭粒子面板/设置窗口（ESC同时绑定close_popup和exit）
  // exit: 退出程序（ESC/Q绑定）
  // 两遍扫描确保：close_popup优先，若关闭了弹窗则跳过exit（不同时退出）
  g_escWasDownGlobal = escNow;
  g_enterWasDownGlobal = enterNow;

  // 如果要退出了，不需要处理后续
  if (v.shouldExit)
    return;

  bool ctrl = inputKeyDown(VK_CONTROL);
  bool shift = inputKeyDown(VK_SHIFT);
  bool alt = inputKeyDown(VK_MENU);
  int mods = getCurrentMods();

  // ========================================================================
  // 事件驱动 keybind 分发：仅处理本帧 pressed 边缘（WndProc → input_events）
  // ========================================================================
  for (int i = 0; i < g_vkToGlfwCount; i++) {
    int glfwKey = g_vkToGlfw[i].glfw;
    int vk = g_vkToGlfw[i].vk;
    bool down = inputKeyDown(vk);
    bool pressed = inputKeyPressed(vk);
    bool wasDownKey = g_keyWasDown[glfwKey];
    g_keyWasDown[glfwKey] = down;

    // 键盘事件广播到插件: 宿主API input_register 契约
    // (0=key_down/1=key_up)。插件返回true=消费(捕获态) → 跳过keybind分发;
    // ImGui键盘焦点(WantCaptureKeyboard)优先于插件捕获(输入框打字场景)。
    if (pressed || (wasDownKey && !down)) {
      bool consumedK = plugins().broadcastInputEvent(
          pressed ? 0 : 1, glfwKey, (int)v.lastMouseX, (int)v.lastMouseY, mods);
      if (pressed && consumedK && !ImGui::GetIO().WantCaptureKeyboard)
        continue;
    }

    if (!pressed)
      continue; // 只处理边缘触发

    // 热重载报错窗口激活时(焦点=本窗/子窗/右键菜单), Ctrl+C/
    // Ctrl+A 不透传到全局keybind(copy_file复制文件、editor_select_all
    // 等泄漏且覆盖剪贴板), 由报错窗口实际执行复制/全选报错文本。
    // WantTextInput守卫不覆盖ReadOnly文本框(仅IME置位), 故须在此显式拦截。
    if (hotreload::isErrorWindowFocused() && ctrl && !shift && !alt &&
        (glfwKey == GLFW_KEY_C || glfwKey == GLFW_KEY_A)) {
      if (glfwKey == GLFW_KEY_C)
        hotreload::copyShortcut();
      else
        hotreload::selectAllShortcut();
      continue;
    }

    // AI助手窗口持有键盘焦点: 仅面板自身消费的按键(打字/文本编辑/Esc/
    // 历史键控)不透传全局keybind; 其余按键(如Ctrl+I切换AI面板/F5/F11等
    // 面板不处理的热键)投射给全局keybind主流程处理(#2794)。
    if (llm::consumesKey(glfwKey, mods))
      continue;

    // 文件重命名对话框打开: 全部按键归对话框(Esc取消/Enter确定)与输入框
    // 打字, 不透传全局keybind(防误触Del删除文件/exit退出程序/F2重复开窗等)
    if (isRenameDialogOpen())
      continue;

    // (#2952 R3 风主令) 画布文本直编焦点期(Text 工具 + 焦点文本项, imgui 无输入
    // 控件持有键盘): 与 WantTextInput 同等让路 — 无 Ctrl/Alt 的按键(字符类、
    // Backspace/Delete/方向键、Esc)全归文本编辑消费(esc 语义见 editorTextInputTick
    // R7), 不再透传全局 keybind(旧漏: 打字误触 D=删除控制点/Del=删除图片, Esc
    // 误触 editor_exit); 带 Ctrl/Alt 组合键仍放行(#2794 口径: Ctrl+Z/Ctrl+S 可用)
    if (editor::isEditorActive() && editor::editorTextEditingActive() && !ctrl && !alt)
      continue;

    // (#3285) 直编态 Ctrl+C/V/X/A 归文本编辑(剪贴板/全选), 不透传全局 keybind
    // (旧漏: Ctrl+V=paste_curve、Ctrl+C=copy_file 泄漏覆盖剪贴板)
    if (editor::isEditorActive() && editor::editorTextEditingActive() && ctrl && !alt &&
        (glfwKey == GLFW_KEY_C || glfwKey == GLFW_KEY_V || glfwKey == GLFW_KEY_X ||
         glfwKey == GLFW_KEY_A))
      continue;

    // (#3479) 文本输入焦点守卫(与设置窗口分支共用, 见textInputConsumesKey注释):
    // 字符类按键归输入框打字, 不透传keybind; Ctrl/Alt组合放行(#2794);
    // ESC=离开输入框(#2791/#13681); Del/Backspace归输入框编辑
    if (textInputConsumesKey(glfwKey, ctrl, alt))
      continue;
    if (textInputConsumesEditKey(glfwKey))
      continue;

    // 查找此按键+modifier对应的所有action（允许一个按键触发多个操作）
    auto actions =
        keybinds().findActions(BindInputType::Keyboard, glfwKey, mods);

    if (actions.empty())
      continue;

    // (#2906/#14774风主令) 悬浮线框控制点时: 控制点右键菜单动作优先,
    // 同键其余动作全部抑制。判定必须在分发**之前**快照——菜单动作内部
    // resetInteraction()会清空hover索引(旧实现H合并成功后, 同批的
    // toggle_image_hidden失去悬停条件而把图片错误隐藏)。
    if (g_overlay.visible && g_overlay.hoverCurveIdx >= 0 &&
        g_overlay.hoverAnchorIdx >= 0) {
      const bool ed = editor::isEditorActive();
      bool hasMenuAct = false;
      for (const auto &a : actions)
        if (isCtrlPtMenuAction(a, ed)) {
          hasMenuAct = true;
          break;
        }
      if (hasMenuAct) {
        actions.erase(std::remove_if(actions.begin(), actions.end(),
                                     [&](const std::string &a) {
                                       return !isCtrlPtMenuAction(a, ed);
                                     }),
                      actions.end());
      }
    }

    // 执行所有匹配的action（先执行非切换图片的操作，最后执行图片切换）
    // 这样切换图片不会影响其他操作在同一张图片上执行
    std::string deferredNav; // "next_image" or "prev_image", 延迟执行
    bool popupClosedThisKey = false; // close_popup是否已处理（防止同键exit重复退出）
    bool editorExitThisKey = false;  // (#2906/#14777) 同批已请求退出编辑器

    // (#2906/#14777) close_popup 恒定优先执行: Esc 同绑 editor_exit/close_popup/
    // exit, 而绑定表顺序(默认 editor_exit 在前)+用户改绑均不可靠 → 先跑关闭链,
    // 关到界面则同键其余退出动作(编辑器/程序)全部让位(#2220钦定语义)。
    if (std::find(actions.begin(), actions.end(), "close_popup") !=
        actions.end())
      dispatchUIAction("close_popup", v, glfwKey, popupClosedThisKey,
                       deferredNav, editorExitThisKey);

    for (auto &action : actions) {
      if (action == "close_popup")
        continue; // 已在上方优先执行
      dispatchUIAction(action, v, glfwKey,
                       popupClosedThisKey, deferredNav, editorExitThisKey);
    }

    execDeferredNav(deferredNav);
  }

  // ========================================================================
  // 3D查看器 WASD 持续移动的 keyup 检测（游戏模式: 抬起停止移动）。
  // 按下由上方 edge dispatch 置 s_fbxMoveKeys, 此处每帧扫描已按住的键,
  // 松开(也可在窗口失焦等丢事件场景兜底)即停 FbxPlayer 持续移动。
  // ========================================================================
  if (!s_fbxMoveKeys.empty()) {
    for (auto it = s_fbxMoveKeys.begin(); it != s_fbxMoveKeys.end();) {
      if (!inputKeyDown(it->first)) {
        if (v.fbxPlayer.isLoaded())
          v.fbxPlayer.setKeyMove(it->second, false);
        it = s_fbxMoveKeys.erase(it);
      } else {
        ++it;
      }
    }
  }

  // ========================================================================
  // 带长按重复的keybind驱动操作（方向键等需要连续触发的操作）
  // 扫描需要repeat的按键，用findAction查找action，用config的repeat参数控制频率
  // ========================================================================
  {
    // 需要长按repeat的action集合
    auto isRepeatable = [](const std::string &action) -> bool {
      return action == "next_image" || action == "prev_image" ||
             action == "page_up_image" || action == "page_down_image" ||
             action == "zoom_in" || action == "zoom_out" ||
             action == "nudge_left" || action == "nudge_right" ||
             action == "nudge_up" || action == "nudge_down" ||
             action == "video_seek_back" || action == "video_seek_fwd" ||
             action == "video_speed_up" || action == "video_speed_dn" ||
             action == "rotate_cw_fine" || action == "rotate_ccw_fine" ||
             action == "rotate_right" || action == "rotate_left" ||
             action == "rotate_cw_1";
      // 注意: 插件动作(toggle类)默认不可repeat — 避免Enter键疯狂抖动
      // first/last 到端即止，不参与长按重复
      // (fbx_* 游戏式移动不走离散步进repeat — dispatch置标志后由
      //  FbxPlayer::update 每帧按dt连续推进, 下方 keyup 清理循环负责停止)
    };

    // 用于长按repeat的状态
    struct RepeatState {
      bool wasDown;
      double holdStart;
      double lastRepeat;
    };
    static std::map<int, RepeatState> s_repeatStates; // key=glfwKey

    // IMPORTANT: only resolve bindings for keys that are currently down.
    // Previously this loop called findActions() for ~80 keys every frame
    // (heap alloc + linear scan) even when idle — that alone could show as
    // Input ~30% of a short frame.
    for (int i = 0; i < g_vkToGlfwCount; i++) {
      int glfwKey = g_vkToGlfw[i].glfw;
      int vk = g_vkToGlfw[i].vk;
      bool down = inputKeyDown(vk);

      // 捕获键长按repeat不触发keybind(边沿按下路径同样跳过)
      if (down && plugins().queryInputCaptured(glfwKey)) {
        auto itR = s_repeatStates.find(glfwKey);
        if (itR != s_repeatStates.end())
          itR->second.wasDown = false;
        continue;
      }

      // 用专属mods（当前实际按住的修饰键）
      int repMods = getCurrentMods();

      // AI助手面板消费中的按键(输入框方向键等)/任意ImGui输入控件激活
      // (重命名/搜索框等): repeatable导航操作(切图/缩放/微调...)不触发 —
      // 方向键归输入框光标移动(边沿分发循环同款守卫; 缺守卫曾致AI输入框
      // 内按住方向键连续切图/缩放); 面板不处理的键(热键类)照常透传(#2794)
      if (down && (llm::consumesKey(glfwKey, repMods) ||
                   ImGui::GetIO().WantCaptureKeyboard)) {
        auto itR = s_repeatStates.find(glfwKey);
        if (itR != s_repeatStates.end())
          itR->second.wasDown = false;
        continue;
      }

      if (!down) {
        auto it = s_repeatStates.find(glfwKey);
        if (it != s_repeatStates.end())
          it->second.wasDown = false;
        continue;
      }

      auto repActions =
          keybinds().findActions(BindInputType::Keyboard, glfwKey, repMods);
      // 过滤出可repeat的action
      repActions.erase(std::remove_if(repActions.begin(), repActions.end(),
                                      [&](const std::string &a) {
                                        return !isRepeatable(a);
                                      }),
                       repActions.end());
      if (repActions.empty()) {
        // 更新状态防止残留
        if (s_repeatStates.count(glfwKey)) {
          s_repeatStates[glfwKey].wasDown = down;
        }
        continue;
      }

      auto &st = s_repeatStates[glfwKey];
      if (down && !st.wasDown) {
        // 边缘触发：首次按下执行一次（复用上面的dispatch）
        // 这里直接调用executeAction
        // 注意：上面的统一扫描已经处理了首次边缘触发，但那需要key+mods完全匹配
        // 对于repeatable操作，我们在这里统一处理边缘+repeat
        // 但需要避免与上面统一扫描重复——上面扫描的g_keyWasDown已经更新了
        // 所以这里只处理repeat（wasDown=true && down=true的情况）
        st.holdStart = curTime;
        st.lastRepeat = curTime;
      } else if (down && st.wasDown) {
        // 长按repeat。旋转类action使用专属速率：
        //   90°步进(R/Ctrl+→/Ctrl+←) 2次/秒，1°步进(Shift+R) 30次/秒，
        //   10°微调沿用全局 keyRepeatRate
        float rate = g_config.keyRepeatRate;
        for (auto &a : repActions) {
          if (a == "rotate_right" || a == "rotate_left") { rate = 2.0f; break; }
          if (a == "rotate_cw_1") { rate = 30.0f; break; }
        }
        if (curTime - st.holdStart >= g_config.longPressHoldSec &&
            curTime - st.lastRepeat >= 1.0 / rate) {
          // 执行所有匹配的repeatable action
          for (auto &action : repActions) {
            // 编辑器模式：暂停按键切图
            if (editor::isEditorActive() &&
                (action == "next_image" || action == "prev_image" ||
                 action == "first_image" || action == "last_image" ||
                 action == "page_up_image" || action == "page_down_image"))
              continue;
            if (keybinds().isPluginAction(action)) {
              keybinds().executePluginAction(action);
            } else if (action == "next_image")
              showImageSkipSmall(1);
            else if (action == "prev_image")
              showImageSkipSmall(-1);
            else if (action == "page_up_image")
              showImagePage(-1);
            else if (action == "page_down_image")
              showImagePage(1);
            else if (action == "zoom_in") {
              float step = g_config.keyboardZoomFactor;
              if (ctrl)
                step = 1.0f + (step - 1.0f) * g_config.ctrlZoomSpeed;
              applyZoomFactor(step);
            } else if (action == "zoom_out") {
              float step = g_config.keyboardZoomFactor;
              if (ctrl)
                step = 1.0f + (step - 1.0f) * g_config.ctrlZoomSpeed;
              applyZoomFactor(1.0f / step);
            } else if (action == "nudge_left") {
              breakDisplayMode();
              v.targetOffsetX -= 60.0f;
              v.offsetAnimating = true;
              v.needsUpdate = true;
              v.showInfoBar();
            } else if (action == "nudge_right") {
              breakDisplayMode();
              v.targetOffsetX += 60.0f;
              v.offsetAnimating = true;
              v.needsUpdate = true;
              v.showInfoBar();
            } else if (action == "nudge_up") {
              breakDisplayMode();
              v.targetOffsetY -= 60.0f;
              v.offsetAnimating = true;
              v.needsUpdate = true;
              v.showInfoBar();
            } else if (action == "nudge_down") {
              breakDisplayMode();
              v.targetOffsetY += 60.0f;
              v.offsetAnimating = true;
              v.needsUpdate = true;
              v.showInfoBar();
            } else if (action == "video_seek_back") {
              if ((v.isVideo || v.isAnimatedGif || v.isMusic) &&
                  media::available()) {
                media::seekRelative(-5.0);
                v.showInfoBar();
              }
            } else if (action == "video_seek_fwd") {
              if ((v.isVideo || v.isAnimatedGif || v.isMusic) &&
                  media::available()) {
                media::seekRelative(5.0);
                v.showInfoBar();
              }
            } else if (action == "video_speed_up") {
              if ((v.isVideo || v.isAnimatedGif || v.isMusic) &&
                  media::available()) {
                double sp = media::speed() + 0.1;
                media::setSpeed(sp);
                char m[32];
                snprintf(m, sizeof(m), "%.0f%%", sp * 100);
                v.showToast(m);
              }
            } else if (action == "video_speed_dn") {
              if ((v.isVideo || v.isAnimatedGif || v.isMusic) &&
                  media::available()) {
                double sp = media::speed() - 0.1;
                media::setSpeed(sp);
                char m[32];
                snprintf(m, sizeof(m), "%.0f%%", sp * 100);
                v.showToast(m);
              }
            } else if (action == "rotate_cw_fine") {
              if (editor::isEditorActive()) continue; // 编辑模式暂停旋转
              rotateBy(10);
              int rotVal = ((int)std::round(v.rotAnimTarget) % 360 + 360) % 360;
              std::string rotKey =
                  v.isMusic ? g_overlay.currentImage
                            : v.images.source(v.images.currentIndex());
              v.imageRotations[rotKey] = rotVal;
              std::string normSrc = rotKey;
              for (auto &c : normSrc)
                if (c == '\\')
                  c = '/';
              v.imageRotations[normSrc] = rotVal;
              g_overlay.save(g_overlay.currentImage);
              v.showInfoBar();
            } else if (action == "rotate_ccw_fine") {
              if (editor::isEditorActive()) continue; // 编辑模式暂停旋转
              rotateBy(-10);
              int rotVal = ((int)std::round(v.rotAnimTarget) % 360 + 360) % 360;
              std::string rotKey =
                  v.isMusic ? g_overlay.currentImage
                            : v.images.source(v.images.currentIndex());
              v.imageRotations[rotKey] = rotVal;
              std::string normSrc = rotKey;
              for (auto &c : normSrc)
                if (c == '\\')
                  c = '/';
              v.imageRotations[normSrc] = rotVal;
              g_overlay.save(g_overlay.currentImage);
              v.showInfoBar();
            } else if (action == "rotate_cw_1") {
              if (editor::isEditorActive()) continue; // 编辑模式暂停旋转
              rotateBy(1);
              int rotVal = ((int)std::round(v.rotAnimTarget) % 360 + 360) % 360;
              std::string rotKey =
                  v.isMusic ? g_overlay.currentImage
                            : v.images.source(v.images.currentIndex());
              v.imageRotations[rotKey] = rotVal;
              std::string normSrc = rotKey;
              for (auto &c : normSrc)
                if (c == '\\')
                  c = '/';
              v.imageRotations[normSrc] = rotVal;
              g_overlay.save(g_overlay.currentImage);
              v.showInfoBar();
            } else if (action == "rotate_right") {
              // 长按R：每秒2次连续旋转90°（与单次触发同一动画管线）
              if (editor::isEditorActive()) continue; // 编辑模式暂停旋转
              rotateBy90(90.0f);
              int rotVal = ((int)std::round(v.rotAnimTarget) % 360 + 360) % 360;
              std::string rotKey =
                  v.isMusic ? g_overlay.currentImage
                            : v.images.source(v.images.currentIndex());
              v.imageRotations[rotKey] = rotVal;
              std::string normSrc = rotKey;
              for (auto &c : normSrc)
                if (c == '\\')
                  c = '/';
              v.imageRotations[normSrc] = rotVal;
              g_overlay.save(g_overlay.currentImage);
              v.showInfoBar();
            } else if (action == "rotate_left") {
              if (editor::isEditorActive()) continue; // 编辑模式暂停旋转
              rotateBy90(-90.0f);
              int rotVal = ((int)std::round(v.rotAnimTarget) % 360 + 360) % 360;
              std::string rotKey =
                  v.isMusic ? g_overlay.currentImage
                            : v.images.source(v.images.currentIndex());
              v.imageRotations[rotKey] = rotVal;
              std::string normSrc = rotKey;
              for (auto &c : normSrc)
                if (c == '\\')
                  c = '/';
              v.imageRotations[normSrc] = rotVal;
              g_overlay.save(g_overlay.currentImage);
              v.showInfoBar();
            }
          } // end for repActions
          st.lastRepeat = curTime;
        }
      }
      st.wasDown = down;
    }
  }
}

// ── 曲线绘制采样: LMB/RMB共用 ──
// 矩形模式只保留起点+当前点; 曲线模式做≥2px最小距离过滤
static void sampleDrawPoint(float mx, float my) {
  if (!g_overlay.isDrawing) return;
  ImVec2 newPt(mx, my);
  if (g_overlay.drawRectMode) {
    if (g_overlay.drawPoints.size() > 1)
      g_overlay.drawPoints.pop_back();
    g_overlay.drawPoints.push_back(newPt);
  } else {
    const auto &last = g_overlay.drawPoints.back();
    float dx = newPt.x - last.x, dy = newPt.y - last.y;
    if (dx * dx + dy * dy >= 4.0f) // ≥2px
      g_overlay.drawPoints.push_back(newPt);
  }
}

// ── 曲线绘制启动: LMB/RMB共用 ──
static void startDrawing(float mx, float my) {
  bool rectMode = false;
  if (editor::isEditorActive() &&
      editor::editorCtx().currentTool == editor::Tool::Curve &&
      editor::editorCtx().curve.rectMode)
    rectMode = true;
  if ((getCurrentMods() & BIND_MOD_CTRL) != 0)
    rectMode = true;
  g_overlay.isDrawing = true;
  g_overlay.drawPoints.clear();
  g_overlay.drawPoints.push_back(ImVec2(mx, my));
  g_overlay.drawStartPoint = ImVec2(mx, my);
  g_overlay.drawRectMode = rectMode;
  // (#2820/#14009-3) 反相绘制模式已删除: 反相只通过右键菜单和快捷键切换;
  // Shift键功能=矢量渐变填充(见LMB按下处editorVectorGradientPress)
  // (#2820/#13997) 按住Alt画线=非闭合曲线(首尾不自动连接)
  g_overlay.drawOpenMode = (getCurrentMods() & BIND_MOD_ALT) != 0;
}


// ── 曲线绘制完成: RMB和LMB(编辑器Curve工具)共用 ──
// 将overlay.drawPoints转为贝塞尔曲线/圆形/椭圆/矩形, 含弧线判断+最小直径过滤
// relX/relY=鼠标释放点屏幕坐标 (#2820/#14009-7: 非闭合曲线严格以抬起点为结束端点)
static void finalizeOverlayDrawing(ViewerState& v, double drawDuration,
                                   float relX, float relY) {
  if (!g_overlay.isDrawing) return;
  // (#2820/#14009-7) 非闭合曲线: 采样间隔≥2px, 释放点可能未被采样 —
  // 追加精确释放点, 保证尾锚点严格=鼠标抬起点(首锚点=startDrawing按下点)
  if (g_overlay.drawOpenMode && !g_overlay.drawRectMode)
    g_overlay.drawPoints.push_back(ImVec2(relX, relY));
  // 矩形模式: 只需起点+终点2个点; 曲线模式: 至少5个采样点
  int minPoints = g_overlay.drawRectMode ? 2 : 5;
  if ((int)g_overlay.drawPoints.size() >= minPoints) {
    float dispW = v.baseW * v.scale;
    float dispH = v.baseH * v.scale;
    float cx = v.screenW * 0.5f + v.offsetX;
    float cy = v.screenH * 0.5f + v.offsetY;
    // 看图模式线框随图像镜像; 编辑器画布不镜像 → 不翻转
    const bool flipH = editor::editorOverlayFlipH();

    float maxDim = computeScreenBBoxMaxDim(g_overlay.drawPoints);
    if (maxDim >= g_config.sbRmbDrawMinDiameter) {
      if (g_overlay.drawRectMode) {
        // 矩形线框: 用起点+当前点作为对角线, 生成4角矩形
        ImVec2 p0 = g_overlay.drawStartPoint;
        ImVec2 p1 = g_overlay.drawPoints.back();
        float minX = std::min(p0.x, p1.x), maxX = std::max(p0.x, p1.x);
        float minY = std::min(p0.y, p1.y), maxY = std::max(p0.y, p1.y);
        std::vector<ImVec2> rectAnchors;
        rectAnchors.reserve(4);
        rectAnchors.push_back(screenToNormalized(ImVec2(minX, minY), cx, cy,
                                                 dispW, dispH, editor::editorOverlayRotDeg(),
                                                 flipH));
        rectAnchors.push_back(screenToNormalized(ImVec2(maxX, minY), cx, cy,
                                                 dispW, dispH, editor::editorOverlayRotDeg(),
                                                 flipH));
        rectAnchors.push_back(screenToNormalized(ImVec2(maxX, maxY), cx, cy,
                                                 dispW, dispH, editor::editorOverlayRotDeg(),
                                                 flipH));
        rectAnchors.push_back(screenToNormalized(ImVec2(minX, maxY), cx, cy,
                                                 dispW, dispH, editor::editorOverlayRotDeg(),
                                                 flipH));
        g_overlay.currentCurves().push_back(makeRectCurve(std::move(rectAnchors)));
        g_overlay.save(g_overlay.currentImage);
        v.showToast(_("已添加矩形线框"));
      } else {
      std::vector<ImVec2> normPoints;
      normPoints.reserve(g_overlay.drawPoints.size());
      for (const auto& sp : g_overlay.drawPoints) {
        normPoints.push_back(
            screenToNormalized(sp, cx, cy, dispW, dispH, editor::editorOverlayRotDeg(),
                               flipH));
      }

      // 曲线精度: 编辑器Curve工具的曲线精度滑动条控制控制点数量
      // 精度值越小→控制点越多, 值越大→控制点越少
      // 映射: numAnchors = 16 / precision, 范围 [4, 24]
      int numAnchors = g_config.bezierControlPoints;
      // 复杂曲线(拐点>3)精确拟合的渲染偏差目标(像素) —
      // 编辑器=曲线精度滑条值(0.1~3.0px), 非编辑器=2px 精确匹配默认
      float freehandPrecisionPx = kFreehandPrecisionDefault;
      if (editor::isEditorActive()) {
        float prec = editor::editorCtx().curve.precision;
        numAnchors = (int)std::lround(16.0f / prec);
        numAnchors = std::clamp(numAnchors, 4, 24);
        freehandPrecisionPx = std::clamp(prec, 0.1f, 3.0f);
      }
      // 自由手绘曲线: 编辑器低精度时简单曲线也要精确匹配实际画线轨迹,
      // 锚点上限放宽到轨迹点数; 复杂曲线(拐点>3)在 addCurveFromFreehand
      // 内部走精确拟合分支(不限控制点数, ≤256), 不受此数约束
      int freehandAnchors = numAnchors;
      if (editor::isEditorActive()) {
        float prec = editor::editorCtx().curve.precision;
        freehandAnchors = (int)std::lround(16.0f / prec);
        int cap = std::max(24, (int)normPoints.size());
        freehandAnchors = std::clamp(freehandAnchors, 4, std::min(cap, 192));
      }

      // (#2895/#14683风主令) 成形口径抽为共用函数(与矢量图右键笔画同一条链):
      // 最小直径过滤 → 快速弧圆/椭圆识别 → 闭合/开放拟合(Alt=非闭合)
      WireframeFit fit = fitWireframeFromFreehand(
          g_overlay.drawPoints, normPoints, drawDuration, numAnchors, freehandAnchors,
          dispW, dispH, freehandPrecisionPx, g_overlay.drawOpenMode,
          [&](const ImVec2 &sp) {
            return screenToNormalized(sp, cx, cy, dispW, dispH, editor::editorOverlayRotDeg(), flipH);
          });
      switch (fit.kind) {
      case WireframeFit::Circle:
        if (g_overlay.addCurveFromAnchors(std::move(fit.anchors), false))
          v.showToast(_("已添加圆形"));
        break;
      case WireframeFit::Ellipse:
        if (g_overlay.addCurveFromAnchors(std::move(fit.anchors), false))
          v.showToast(_("已添加椭圆"));
        break;
      case WireframeFit::Curve:
        if (g_overlay.addCurveFromAnchors(std::move(fit.anchors), g_overlay.drawOpenMode))
          v.showToast(g_overlay.drawOpenMode ? _("已添加曲线（非闭合）")
                                             : _("已添加曲线"));
        break;
      default:
        break;   // None=低于最小直径/识别失败, 与旧行为一致(不入库)
      }
      }
    }
  }
  g_overlay.isDrawing = false;
  g_overlay.drawPoints.clear();
  v.needsUpdate = true;
}

// (#2920) 自动化测试: 模拟右键画线框完整链路(与真实右键主链4509同一组函数,
// GetAsyncKeyState硬件态不可注入 → RPC走真实函数序列驱动, 含全部副作用:
// editorCurveDrawnWithRmb/pushUndo/save/拟合/最小直径过滤)
void inputSimRmbDraw(const std::vector<std::pair<float, float>>& screenPts) {
  if (screenPts.size() < 2) return;
  auto& v = g_viewer;
  if (!v.dimsLoaded) return;
  editor::editorCurveDrawnWithRmb = true;   // 右键语义(真实链4521同位)
  startDrawing(screenPts[0].first, screenPts[0].second);
  for (size_t i = 1; i < screenPts.size(); i++)
    sampleDrawPoint(screenPts[i].first, screenPts[i].second);
  const auto& last = screenPts.back();
  finalizeOverlayDrawing(v, 0.5, last.first, last.second);
  // editorCurveDrawnWithRmb保持true(真实链同语义: 直到左键画线框5023才复位)
}

// Cursor tracking only (GetCursorPos / region / WindowFromPoint / hide).
// Returns false if mouse button path should be skipped this frame.
struct CursorTrackState {
  POINT cursorPos{};
  bool onImg = false;
  bool mouseOnOurWindow = false;
  bool settingsActive = false;
  double mouseMoveDist = 0;
};

static void processMouse(double curTime, bool wasSettingsOpen,
                         const CursorTrackState &track);
// (#2946) 拖拽沿统一实现 + RPC合成拖拽(定义在文件末 processWin32Input 之前,
// lua_plugin.cpp 取证入口 extern 引用 fccRequestSynthDrag)
void fccDragBeginAt(double x, double y);
void fccDragMoveTo(double x, double y);
void fccRequestSynthDrag(int phase, double x, double y);
// (#3390 UI优先) renderer.cpp 实现: 按下点命中 SVG JS 交互元素(滑杆/按钮) —
// 图片拖动启动判定用(滑杆拖动与视图pan冲突, 风主令: UI操作优先)。
namespace svgjs { bool pointerCaptured(); }
static bool trackCursor(double curTime, bool wasSettingsOpen, CursorTrackState &s) {
  auto &v = g_viewer;

  bool particlePanelOpen =
      (particles::g_particleUI && particles::g_particleUI->isPanelOpen());
  // 统一面板豁免: 任意独立面板窗口(粒子/天气/AI助手/插件面板/右键菜单
  // 与下拉框…, 见 anyPanelWindowOpen)打开期间, 鼠标不在图片上不算"离图",
  // 速退不触发 — 新面板零改动自动纳入, 不再逐面板维护豁免名单。
  // isSettingsOpen等权威即时状态保留: 覆盖面板打开当帧(窗口表滞后一帧)。
  s.settingsActive = isSettingsOpen() || isPhysicsParamsOpen() ||
                     isCurvePhysicsOpen() || isAssocPromptOpen() ||
                     crashrep::isCrashReportWindowOpen() ||
                     wasSettingsOpen || particlePanelOpen ||
                     anyPanelWindowOpen();

  // (#2703统一采样) 消费统一鼠标采样器(mousesample::update 已在本帧开头按
  // mouseFps 90Hz 真采样推进, 每步直接读硬件光标) — 拖动offset/区域判定/
  // 水波轨迹/粒子交互全链同源同时刻, 不再独立 GetCursorPos(采样点分裂)。
  {
    const mousesample::State &ms = mousesample::get();
    if (!ms.valid) return false;
    s.cursorPos.x = (LONG)ms.rawX;
    s.cursorPos.y = (LONG)ms.rawY;
  }

  s.onImg = v.isPointOnImage((float)s.cursorPos.x, (float)s.cursorPos.y);
  bool inInteractive = fccIsPointInteractive(s.cursorPos.x, s.cursorPos.y);

  // Topmost window under cursor — avoids ghost clicks when covered.
  HWND hwndAtPoint = WindowFromPoint(s.cursorPos);
  bool fccOnTop = (hwndAtPoint == g_hwnd);
  // 桌面壁纸模式：窗口 reparent 到 WorkerW，WindowFromPoint 返回桌面图标窗口，
  // 而非 g_hwnd。此时仅靠 fccIsPointInteractive + isPointOnImage 判断是否在交互区域。
  if (!fccOnTop && desktopWallpaperIsActive())
    fccOnTop = true;
  s.mouseOnOurWindow =
      (inInteractive || s.onImg) && (fccOnTop || v.isDragging);

  // (#10885) 喂入光标命中域 → mousesample 组合出「图片域左键」(leftDown):
  // 粒子鼠标吸引/水波点击消费。须在 residentMode 早退之前(每帧必达)。
  // 壁纸模式 fccOnTop 恒 true = 桌面即画布, 互动保持全局响应(壁纸特性);
  // 非壁纸模式被其它程序窗口遮挡处按住左键(操作属他窗)不算图片交互。
  // 窗口表滞后一帧(ImGui Active=上一渲染帧), 对0.3s长按判定无感知影响。
  const bool onUiPanel = mouseOnAnyUiWindow(s.cursorPos);
  mousesample::setPointerDomain(fccOnTop, onUiPanel);

  // 位移基准 = 上次 trackCursor 看到的光标位置。不能用 v.lastMouseX/Y 作基准:
  // mousesample::stepOnce 每采样步把 lastMouseX/Y 回写成本步 rawX/Y(#2703),
  // 而本函数光标正是读 ms.rawX → 差值恒 0 → 速退 mouseMoveDist>1 / 光标自动
  // 唤醒 / toast 拖动位移累计全部失效(#3519)。
  static double s_prevTrackX = 0.0, s_prevTrackY = 0.0;
  static bool s_prevTrackValid = false;
  const double newMouseX = (double)s.cursorPos.x;
  const double newMouseY = (double)s.cursorPos.y;
  s.mouseMoveDist = s_prevTrackValid
                        ? std::sqrt((newMouseX - s_prevTrackX) *
                                        (newMouseX - s_prevTrackX) +
                                    (newMouseY - s_prevTrackY) *
                                        (newMouseY - s_prevTrackY))
                        : 0.0;
  s_prevTrackX = newMouseX;
  s_prevTrackY = newMouseY;
  s_prevTrackValid = true;

  if (g_config.cursorHideDelay < 10.0f) {
    if (s.mouseMoveDist > 1.0) {
      if (v.cursorHidden) {
        while (ShowCursor(TRUE) < 0) {
        }
        v.cursorHidden = false;
      }
      v.cursorHiddenTime = curTime;
    } else if (!v.cursorHidden &&
               (curTime - v.cursorHiddenTime) >= g_config.cursorHideDelay) {
      while (ShowCursor(FALSE) >= 0) {
      }
      v.cursorHidden = true;
    }
  }

  v.lastMouseX = newMouseX;
  v.lastMouseY = newMouseY;

  // 图片右上角最小化/关闭按钮 — 鼠标进入触发区时唤醒渲染（淡入）。
  // 必须放在输入路径：主循环脏标志跳过渲染时 updateViewerFrameLogic 不执行，
  // 悬浮检测若只在渲染帧做，静止画面下按钮永远无法出现。
  // 悬停期间持续置 needsUpdate（悬停高亮/按下反馈实时刷新）。
  if (imgCornerHovered())
    v.needsUpdate = true;

  // (#3078 #15550) 图片左下角「风吹吹+版本」关于徽标 — 悬停唤醒渲染。
  // 同右上角按钮: 静止休眠期主循环跳渲染, 悬停检测必须走输入路径;
  // UI 面板(视频/音乐控制面板等)覆盖处不显示(防遮挡 + 防误吞面板点击)。
  if (cornerabout::updateHover(s.cursorPos, onUiPanel))
    v.needsUpdate = true;

  // 信息栏隐藏时鼠标贴近屏幕顶部边缘 → 唤醒渲染以触发显示。
  // 同上原因：静止休眠画面 updateViewerFrameLogic 不执行，若只在渲染帧
  // 检测贴顶，信息栏永远无法弹出。仅信息栏可显示的场景唤醒（桌面壁纸模式
  // 不显示信息栏），且窗口可交互（mouseOnOurWindow 含顶部触发条命中）时
  // 才唤醒，被其他窗口遮挡时不弹。信息栏已显示时由 needsRefresh 保持渲染。
  if (!v.infoBarVisible && !desktopWallpaperIsActive() && s.mouseOnOurWindow &&
      v.lastMouseY >= 0 && v.lastMouseY < kInfoBarTopEdgeH)
    v.needsUpdate = true;

  // (#2868) toast 拖动推进 — 必须置于速退早退之前: WndProc 吞掉按下沿置
  // toastDragging 后, 无论鼠标扫出交互区/速退区域本块每帧恒执行(位置取
  // 统一采样器, 不依赖消息路由)。松开且累计位移超拖拽阈值 → 持久化锚点
  // (客户区内钳制, 渲染侧另有盒级钳制); toast 中途消失仅中止拖动。
  // 释放当帧同步清 lmbWasDown/mouseWasOnImage: 防释放沿落入单击/移出图片
  // 速退判定(拖 toast 离开图片属正常操作, 不应切图/退出)。
  if (v.toastDragging) {
    const bool lmb = inBtn(VK_LBUTTON);
    // 挂起态(计时到但悬停/拖动中)同alive — 拖动可从挂起toast继续
    const bool alive = !v.toastText.empty() &&
                       (v.currentTime < v.toastHideTime || v.toastHoverHold);
    if (lmb && alive) {
      v.toastX = (float)s.cursorPos.x + v.toastGrabDX;
      v.toastY = (float)s.cursorPos.y + v.toastGrabDY;
      v.toastDragMoveDist += s.mouseMoveDist;
      v.needsUpdate = true;   // 逐帧渲染: 锚点移动+存活顺延+命中区跟随
    } else {
      if (!lmb && v.toastDragMoveDist > (double)g_config.dragThreshold) {
        g_config.toastAnchorX =
            std::max(0.0f, std::min(v.toastX, (float)v.screenW));
        g_config.toastAnchorY =
            std::max(0.0f, std::min(v.toastY, (float)v.screenH));
        g_config.toastAnchorValid = true;
        settingsSave();
        // (#2868风主令) 计时持续走不冻结: 拖完不重置hideTime, 挂起
        // (toastHoverHold, 鼠标仍在盒内)只挡"消失"动作, 移开立刻消失。
      }
      v.toastDragging = false;
      v.toastDragMoveDist = 0;
      v.lmbWasDown = lmb;
      v.mouseWasOnImage = false;
    }
  }

  // (#2876) hover 提示面板拖动推进 — 同 toast 机制(trackCursor 恒执行块,
  // 位置取统一采样器, 不依赖消息路由)。与 toast 不同: 释放不持久化锚点
  // (新 hover 提示重弹鼠标旁)。面板消失(hoverTipText 空)即中止拖动。
  if (v.hoverTipDragging) {
    const bool lmb = inBtn(VK_LBUTTON);
    const bool alive = !v.hoverTipText.empty() &&
                       (v.currentTime < v.hoverTipHideTime ||
                        v.hoverTipHoverHold);
    if (lmb && alive) {
      v.hoverTipX = (float)s.cursorPos.x + v.hoverTipGrabDX;
      v.hoverTipY = (float)s.cursorPos.y + v.hoverTipGrabDY;
      v.needsUpdate = true;   // 逐帧渲染: 面板移动+命中区跟随
    } else {
      v.hoverTipDragging = false;
      v.lmbWasDown = lmb;
      v.mouseWasOnImage = false;
    }
  }

  if (v.residentMode) {
    if (!s.mouseOnOurWindow && !v.isDragging) {
      v.mouseWasOnImage = false;
      return false;
    }
  }
  v.mouseOnImage = s.onImg;
  return true;
}

// --- processMouse 前半子函数(#3168项11第二片纯搬运): 守卫/按钮/热区族 ---
// 返回true=本帧已拦截(原块内return); toast/hoverTip命中框经出参供拖动推进块读。

// (#2868/#2876) toast盒/hover提示面板按下沿拦截: 按下起于盒内即吞交互,
// 冻结已启动的图片拖拽; 位置推进在trackCursor恒执行块
static bool pmLmbToastHoverGuard(ViewerState &v, const POINT &cursorPos,
                                 bool &onToastBox) {
  static bool s_lmbOnToastSession = false;   // 本次按下起于toast盒
  static bool s_lmbOnHoverTipSession = false;   // (#2876) 本次按下起于hover提示面板
  bool onHoverTipBox = false;
  onToastBox =
      g_toastRect.valid && !v.toastText.empty() &&
      (v.currentTime < v.toastHideTime || v.toastHoverHold) &&
      cursorPos.x >= (long)g_toastRect.x1 && cursorPos.x <= (long)g_toastRect.x2 &&
      cursorPos.y >= (long)g_toastRect.y1 && cursorPos.y <= (long)g_toastRect.y2;
  onHoverTipBox =
      g_hoverTipRect.valid && !v.hoverTipText.empty() &&
      (v.currentTime < v.hoverTipHideTime || v.hoverTipHoverHold) &&
      cursorPos.x >= (long)g_hoverTipRect.x1 && cursorPos.x <= (long)g_hoverTipRect.x2 &&
      cursorPos.y >= (long)g_hoverTipRect.y1 && cursorPos.y <= (long)g_hoverTipRect.y2;
  {
    const bool lmbNow = inBtn(VK_LBUTTON);
    if (lmbNow && !v.lmbWasDown && onToastBox) {
      if (!v.toastDragging) {
        v.toastGrabDX = v.toastX - (float)cursorPos.x;
        v.toastGrabDY = v.toastY - (float)cursorPos.y;
        v.toastDragging = true;
        v.toastDragMoveDist = 0;
      }
      s_lmbOnToastSession = true;
    }
    if (lmbNow && !v.lmbWasDown && onHoverTipBox) {
      if (!v.hoverTipDragging) {
        v.hoverTipGrabDX = v.hoverTipX - (float)cursorPos.x;
        v.hoverTipGrabDY = v.hoverTipY - (float)cursorPos.y;
        v.hoverTipDragging = true;
      }
      s_lmbOnHoverTipSession = true;
    }
    if (!lmbNow) {
      s_lmbOnToastSession = false;   // 释放: 会话结束(下一按下沿重判)
      s_lmbOnHoverTipSession = false;
    }
    if (v.toastDragging || s_lmbOnToastSession ||
        v.hoverTipDragging || s_lmbOnHoverTipSession) {
      if (v.isDragging) {            // 竞态已启动的图片拖拽立即终止
        v.isDragging = false;
        v.needsUpdate = true;
      }
      v.lmbWasDown = lmbNow;         // 边沿同步防幽灵释放/误单击
      v.mouseOnImage = false;
      return true;                   // 位置推进在trackCursor, 此处仅吞交互
    }
  }
  return false;
}

// 粒子面板"固定发射位置"十字星图标拖拽中 — 实时更新发射位置, 按住期间
// 抑制其他左键逻辑(置于所有早退路径之前, 保证拖拽更新/释放沿任何路径都执行)
static bool pmEmitIconDragTick(ViewerState &v, const POINT &cursorPos,
                               bool particlePanelOpen) {
  if (particles::g_particleUI && particles::g_particleUI->isEmitIconDragging()) {
    bool lmbDownNow0 = inBtn(VK_LBUTTON);
    if (lmbDownNow0 && particlePanelOpen) {
      particles::g_particleUI->emitIconDragTo((float)cursorPos.x,
                                              (float)cursorPos.y);
      v.needsUpdate = true;
      v.lmbWasDown = lmbDownNow0;
      return true; // 拖图标期间不处理图片拖拽/长按速退/单击双击/曲线
    }
    // 松开或面板被关闭(Esc/快捷键): 结束拖拽
    particles::g_particleUI->emitIconEndDrag();
  }
  return false;
}

// 桌面壁纸模式：仅允许鼠标粒子互动（水波），禁止拖拽/缩放/右键菜单/面板/信息栏
static bool pmWallpaperGuard(ViewerState &v, bool onImg) {
  if (desktopWallpaperIsActive()) {
    v.mouseOnImage = onImg;
    v.isDragging = false;
    v.lmbWasDown = false;
    return true;
  }
  return false;
}

// 独立面板窗口刚被关闭（X按钮/Esc/快捷键）: 鼠标可能停留在原面板区域
// (不在图片上)，此时不应触发"鼠标移出图片区域退出"，直接重置为未进入
// 图片状态。统一枚举覆盖粒子/天气/设置…所有面板的关闭沿(新面板零改动)。
// 注: 窗口表滞后一帧, 关闭当帧 settingsActive 仍为 true 兜住, 下一帧
// 此处重置后才解除豁免。
static void pmPanelCloseReset(ViewerState &v) {
  static bool s_anyPanelWasOpen = false;
  bool anyPanelOpen = anyPanelWindowOpen();
  if (s_anyPanelWasOpen && !anyPanelOpen)
    v.mouseWasOnImage = false;
  s_anyPanelWasOpen = anyPanelOpen;
}

// 设置窗口/右键菜单类模态打开时：鼠标事件不透传到图片区域（全量抑制）。
// 图片参数窗/线框设置窗=矩形级抑制(#风主令 图片参数面板开启时拖图)：
// 仅鼠标在窗口矩形内才交ImGui并抑制图片交互；矩形外图片正常拖拽/单击，
// 与热重载报错窗口同原则(参照下方hotreload块)。按住扫入窗口=冻结现有
// 拖拽(不更新offset)，出矩形恢复；按下点在窗口内不启动拖拽。
// 设置窗保持全量抑制：点击外部在renderSettingsWindow自动关闭(渲染阶段有准确rect)。
static bool pmSettingsModalGuard(ViewerState &v, const POINT &cursorPos) {
  if (isSettingsOpen() || isAssocPromptOpen() ||
      crashrep::isCrashReportWindowOpen()) {
    v.isDragging = false;
    // 线框设置窗同时开启时仍更新控制点悬停，以便手柄显示放大版本
    if (isCurvePhysicsOpen() && g_overlay.visible && v.dimsLoaded &&
        v.baseW > 0) {
      float mx = (float)cursorPos.x;
      float my = (float)cursorPos.y;
      int prevCi = g_overlay.hoverCurveIdx;
      int prevAi = g_overlay.hoverAnchorIdx;
      bool overUi = isPointInCurvePhysicsWindow(mx, my) ||
                    isPointInPhysicsParamsWindow(mx, my) ||
                    isPointInSettingsWindow(mx, my);
      if (overUi) {
        g_overlay.hoverCurveIdx = -1;
        g_overlay.hoverAnchorIdx = -1;
      } else {
        float dispW = v.baseW * v.scale;
        float dispH = v.baseH * v.scale;
        float cx = v.screenW * 0.5f + v.offsetX;
        float cy = v.screenH * 0.5f + v.offsetY;
        int ci = -1, ai = -1;
        if (findNearestAnchor(mx, my, cx, cy, dispW, dispH, editor::editorOverlayRotDeg(),
                              g_config.bezierHandleRadius, ci, ai,
                              editor::editorOverlayFlipH())) {
          g_overlay.hoverCurveIdx = ci;
          g_overlay.hoverAnchorIdx = ai;
        } else {
          g_overlay.hoverCurveIdx = -1;
          g_overlay.hoverAnchorIdx = -1;
        }
      }
      if (g_overlay.hoverCurveIdx != prevCi ||
          g_overlay.hoverAnchorIdx != prevAi)
        v.needsUpdate = true;
    }
    // 点击外部关闭设置窗口的逻辑已移至 renderSettingsWindow（ImGui渲染阶段）
    // 因为渲染阶段才有准确的设置窗口rect
    // 更新按键状态防止状态残留
    bool lmbDownNow = inBtn(VK_LBUTTON);
    static bool s_settingsLmbWasDown = false;
    s_settingsLmbWasDown = lmbDownNow;
    bool rmbDownNow = inBtn(VK_RBUTTON);
    static bool s_settingsRmbWasDown = false;
    s_settingsRmbWasDown = rmbDownNow;
    return true;
  }
  return false;
}

// 图片参数窗/线框设置窗：鼠标在窗口矩形内→交ImGui，抑制图片交互；矩形外→透传
static bool pmPhysicsPanelGuard(ViewerState &v, const POINT &cursorPos) {
  if (isPhysicsParamsOpen() || isCurvePhysicsOpen()) {
    float px = (float)cursorPos.x;
    float py = (float)cursorPos.y;
    bool overPanel = isPointInPhysicsParamsWindow(px, py) ||
                     isPointInCurvePhysicsWindow(px, py);
    if (overPanel) {
      v.isDragging = false; // 按住扫入窗口：终止冻结(出矩形重新按下不启动)
      v.lmbWasDown = inBtn(VK_LBUTTON);
      v.mouseOnImage = false;
      return true;
    }
    // 线框设置窗开启且鼠标在窗口外：更新控制点悬停，以便手柄显示放大版本
    if (isCurvePhysicsOpen() && g_overlay.visible && v.dimsLoaded &&
        v.baseW > 0) {
      int prevCi = g_overlay.hoverCurveIdx;
      int prevAi = g_overlay.hoverAnchorIdx;
      float dispW = v.baseW * v.scale;
      float dispH = v.baseH * v.scale;
      float cx = v.screenW * 0.5f + v.offsetX;
      float cy = v.screenH * 0.5f + v.offsetY;
      int ci = -1, ai = -1;
      if (findNearestAnchor(px, py, cx, cy, dispW, dispH, editor::editorOverlayRotDeg(),
                            g_config.bezierHandleRadius, ci, ai,
                            editor::editorOverlayFlipH())) {
        g_overlay.hoverCurveIdx = ci;
        g_overlay.hoverAnchorIdx = ai;
      } else {
        g_overlay.hoverCurveIdx = -1;
        g_overlay.hoverAnchorIdx = -1;
      }
      if (g_overlay.hoverCurveIdx != prevCi ||
          g_overlay.hoverAnchorIdx != prevAi)
        v.needsUpdate = true;
    }
  }
  return false;
}

// ImGui弹出菜单/弹出框/下拉框区域内的鼠标事件，不透传给图片
// 遍历ImGui窗口堆栈，检测鼠标是否在任何Popup/Tooltip窗口上
// 这些窗口由BeginPopup/BeginCombo/BeginPopupModal等创建，带ImGuiWindowFlags_Popup标志
static bool pmImGuiPopupGuard(ViewerState &v, bool onImg) {
  {
    ImVec2 mp = ImGui::GetMousePos();
    ImGuiContext &gCtx = *GImGui;
    bool mouseOverPopup = false;
    for (ImGuiWindow *window : gCtx.Windows) {
      if (!window->Active || window->Hidden)
        continue;
      // Popup窗口（弹出菜单/弹出框/下拉框/Tooltip）
      if (!(window->Flags & ImGuiWindowFlags_Popup))
        continue;
      ImRect wr = window->Rect();
      if (mp.x >= wr.Min.x && mp.x <= wr.Max.x &&
          mp.y >= wr.Min.y && mp.y <= wr.Max.y) {
        mouseOverPopup = true;
        break;
      }
    }
    if (mouseOverPopup) {
      // 同步LMB状态：松开时清除拖拽防止幽灵状态
      bool lmbDownNow2 = inBtn(VK_LBUTTON);
      if (!lmbDownNow2) {
        v.isDragging = false;
        v.lmbWasDown = false;
      }
      // 鼠标在弹出框上但不在图片区域内时，重置为未进入图片状态
      // 防止速退模式下关闭弹出框后立即触发退出
      if (!onImg)
        v.mouseWasOnImage = false;
      v.mouseOnImage = false;
      return true;
    }
  }
  return false;
}

// 热重载报错窗口 — 仅鼠标在窗口矩形内时抑制图片交互
// (文本框选/按钮/标题栏拖拽, 右键不触发图片右键菜单),
// 窗口打开不再整体拦截: 窗口外的图片仍可正常拖拽/缩放/切图。
static bool pmHotreloadGuard(ViewerState &v, const POINT &cursorPos, bool onImg) {
  if (hotreload::isPointOnWindow((float)cursorPos.x, (float)cursorPos.y)) {
    bool lmbDownErr = inBtn(VK_LBUTTON);
    if (!lmbDownErr)
      v.isDragging = false;      // 松开时终止拖拽(按住期间冻结)
    v.lmbWasDown = lmbDownErr;   // 同步边沿: 窗口内按下→移出不得启动图片拖拽
    if (!onImg)
      v.mouseWasOnImage = false; // 图片→报错窗口移动不触发速退
    v.mouseOnImage = false;
    return true;
  }
  return false;
}

// 长按速退判定 — Ctrl按住不积累"进入图片"状态; 鼠标在视频控制面板区
// (含fcp/gif/webp/cursor/fbx动画)不算"离开图片"; 移出图片且非驻留等
// 豁免态 → 触发退出确认(下载中不退出)
static void pmFastExitHover(ViewerState &v, const POINT &cursorPos, bool onImg,
                            bool mouseOnOurWindow, bool settingsActive,
                            double mouseMoveDist) {
  // 粒子面板打开时不阻止鼠标操作！
  // ImGui面板自动捕获其窗口区域内的鼠标，面板外的鼠标事件正常透传到图片区域
  // 注意：settingsActive 已含 particlePanelOpen + anyPanelWindowOpen()
  // (统一枚举所有独立面板窗口)，不会因鼠标离开图片而触发退出
  bool ctrlDown = inputKeyDown(VK_CONTROL);
  // 视频控制面板区域不算"离开图片"（防止面板上移动鼠标导致退出）
  // 计算视频显示底部位置，面板在视频底部下方
  // fcp动画音频/所有内置动画(GIF/WebP/ANI/FCP)上下文同样适用
  bool isVideoMedia = (v.isVideo || v.isAnimatedGif || v.isMusic) ||
                      v.fcpAudioActive ||
                      (v.fcpPlayer.isLoaded() && v.fcpPlayer.isAnimated()) ||
                      (v.gifPlayer.isLoaded() && v.gifPlayer.isAnimated()) ||
                      (v.webpPlayer.isLoaded() && v.webpPlayer.isAnimated()) ||
                      (v.cursorPlayer.isLoaded() && v.cursorPlayer.isAnimated()) ||
                      // FBX 骨骼动画同有播放控制面板 — 速退模式下鼠标
                      // 移到面板上不算"离开图片", 不触发退出（与内置动画同款豁免）
                      (v.fbxPlayer.isLoaded() && v.fbxPlayer.isAnimated());
  bool mouseInPanel = false;
  if (isVideoMedia && v.dimsLoaded && v.baseW > 0) {
    float dispW = v.baseW * v.scale;
    float dispH = v.baseH * v.scale;
    float imgCX = v.screenW * 0.5f + v.offsetX;
    float imgCY = v.screenH * 0.5f + v.offsetY;
    float panelH = (float)dpii(g_config.videoPanelHeight);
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
  // 离图位移累计(#3519): 光标由采样器按 mouseFps 离散步进提供, 单次迭代位移
  // 可≤1px(慢速移出/空闲期), "单帧位移>1px"永不成立 → 速退死区; 改为离图期间
  // 累计位移>1px 即确认"鼠标真的动了"(图动鼠标不动: 累计恒0 不误退)。
  // 回到图上/任一豁免态(面板/拖拽/隐藏…)期间清零。
  static double s_offImgMove = 0.0;
  const bool fastExitAllowed =
      !g_noExit && !v.residentMode && !v.isMusic && !settingsActive &&
      !v.pluginFullscreenUI && v.mouseWasOnImage && !v.isDragging &&
      !g_overlay.isDrawing && !g_overlay.isDraggingPoint &&
      !g_overlay.isDraggingCurve && !editor::isEditorActive() &&
      !v.imageHidden; // 图片隐藏期间禁止速退(否则隐藏后鼠标一动就退出)
  // FBX 3D查看模式常驻调节面板(锚定图片左上角)上不算"离开图片"(与视频面板同款)
  const bool onMouseMediaPanel =
      mouseInPanel || (v.fbxPlayer.isLoaded() &&
                       isMouseOnFbx3DPanel((float)cursorPos.x, (float)cursorPos.y));
  if (ctrlDown) {
    v.mouseWasOnImage = false;
    s_offImgMove = 0.0;
  } else if ((onImg || onMouseMediaPanel) && mouseOnOurWindow) {
    v.mouseWasOnImage = true;
    s_offImgMove = 0.0;
  } else if (fastExitAllowed) {
    s_offImgMove += mouseMoveDist;
    if (s_offImgMove > 1.0) {
      dbgPrint("[退出] 鼠标移出图片区域触发退出(离图累计位移 %.1fpx)\n",
               s_offImgMove);
      if (requestAppExitConfirm())   // #10645 下载中→弹确认框不退出
        v.shouldExit = true;
    }
  } else {
    s_offImgMove = 0.0;
  }
}

// 鼠标不在我们的窗口上（被其他窗口遮挡或区域外）→ 不处理拖拽等交互
// SetWindowRgn裁剪的区域外WindowFromPoint返回桌面；交互区域内被遮挡返回遮挡窗口
static bool pmOffWindowGuard(ViewerState &v, bool mouseOnOurWindow) {
  if (!mouseOnOurWindow && !v.isDragging) {
    // 同步鼠标按键状态，防止其他窗口遮挡期间积累幽灵状态
    // (不更新会导致回到fcc区域时误触发释放事件→渐变应用/曲线收尾等交互)
    if (!(inBtn(VK_LBUTTON)))
      v.lmbWasDown = false;
    v.mouseOnImage = false;
    return true;
  }
  return false;
}

// 图片隐藏模式 — 点击信息栏(g_infoBarH，随字号自适应)恢复显示图片与阴影。
// 按下→释放均在信息栏内判定（与按钮一致的防误触模式）；
// 不拦截后续：信息栏各按钮(关闭/最小化/导航/开关)仍按原逻辑处理。
// "隐藏"开关矩形内的点击由开关自身处理(切换而非单向恢复)，
// 排除整体恢复 — 防止恢复与开关toggle在同一帧互相抵消。
static void pmHiddenRestore(ViewerState &v, const POINT &cursorPos) {
  if (v.imageHidden && cursorPos.y >= 0 &&
      cursorPos.y <= (long)g_infoBarH && cursorPos.x >= 0 &&
      cursorPos.x <= (long)v.screenW) {
    bool onHideSwitch = g_infoBarHideBtn.valid &&
                        cursorPos.x >= (long)g_infoBarHideBtn.x1 &&
                        cursorPos.x <= (long)g_infoBarHideBtn.x2 &&
                        cursorPos.y >= (long)g_infoBarHideBtn.y1 &&
                        cursorPos.y <= (long)g_infoBarHideBtn.y2;
    if (!onHideSwitch) {
      static bool s_lmbPressedOnBar = false;
      bool lmbDownNow = inBtn(VK_LBUTTON);
      if (lmbDownNow && !v.lmbWasDown)
        s_lmbPressedOnBar = true;
      if (!lmbDownNow && v.lmbWasDown && s_lmbPressedOnBar) {
        s_lmbPressedOnBar = false;
        v.imageHidden = false;
        v.needsUpdate = true;
        v.showInfoBar();
        dbgPrint("[#1857] 点击信息栏，恢复图片显示\n");
      }
      if (!lmbDownNow)
        s_lmbPressedOnBar = false;
    }
  }
}

// 信息栏右上角"退出"/"最小化"按钮：左键点击退出程序/最小化窗口
// 拦截此区域的点击，不进入图片拖拽/单击逻辑
static bool pmInfoBarCloseMinButtons(ViewerState &v, const POINT &cursorPos) {
  {
    bool lmbDownNow = inBtn(VK_LBUTTON);
    bool onCloseBtn = g_infoBarCloseBtn.valid &&
                      cursorPos.x >= (long)g_infoBarCloseBtn.x1 &&
                      cursorPos.x <= (long)g_infoBarCloseBtn.x2 &&
                      cursorPos.y >= (long)g_infoBarCloseBtn.y1 &&
                      cursorPos.y <= (long)g_infoBarCloseBtn.y2;
    bool onMinBtn = g_infoBarMinBtn.valid &&
                    cursorPos.x >= (long)g_infoBarMinBtn.x1 &&
                    cursorPos.x <= (long)g_infoBarMinBtn.x2 &&
                    cursorPos.y >= (long)g_infoBarMinBtn.y1 &&
                    cursorPos.y <= (long)g_infoBarMinBtn.y2;
    if (onCloseBtn || onMinBtn) {
      // 仅当按下动作也发生在按钮上时才触发（防止从图片拖拽到此释放误触发）
      static bool s_lmbPressedOnCloseBtn = false;
      static bool s_lmbPressedOnMinBtn = false;
      if (lmbDownNow && !v.lmbWasDown) {
        if (onCloseBtn) s_lmbPressedOnCloseBtn = true;
        if (onMinBtn) s_lmbPressedOnMinBtn = true;
      }
      if (!lmbDownNow && v.lmbWasDown) {
        if (s_lmbPressedOnCloseBtn && onCloseBtn) {
          dbgPrint("[退出] 信息栏退出按钮被点击\n");
          if (requestAppExitConfirm())   // #10645 下载中→弹确认框不退出
            v.shouldExit = true;
        }
        if (s_lmbPressedOnMinBtn && onMinBtn) {
          dbgPrint("[最小化] 信息栏最小化按钮被点击\n");
          ShowWindow(g_hwnd, SW_MINIMIZE);
        }
        s_lmbPressedOnCloseBtn = false;
        s_lmbPressedOnMinBtn = false;
      }
      if (!lmbDownNow) {
        s_lmbPressedOnCloseBtn = false;
        s_lmbPressedOnMinBtn = false;
      }
      // 在按钮区域：更新按键状态并阻止后续拖拽逻辑
      v.lmbWasDown = lmbDownNow;
      v.mouseOnImage = false;
      return true;
    }
  }
  return false;
}

// 图片区域右上角"最小化/关闭"按钮（鼠标悬浮显示）：点击拦截
// 与信息栏按钮同样的按下→释放同区域判定；矩形仅按钮实际显示时有效
// （g_imgCornerXxxBtn.valid 由 renderFrame 按 s_imgCornerAlpha 更新）
static bool pmImgCornerButtons(ViewerState &v, const POINT &cursorPos) {
  {
    bool lmbDownNow = inBtn(VK_LBUTTON);
    bool onCloseBtn = g_imgCornerCloseBtn.valid &&
                      cursorPos.x >= (long)g_imgCornerCloseBtn.x1 &&
                      cursorPos.x <= (long)g_imgCornerCloseBtn.x2 &&
                      cursorPos.y >= (long)g_imgCornerCloseBtn.y1 &&
                      cursorPos.y <= (long)g_imgCornerCloseBtn.y2;
    bool onMinBtn = g_imgCornerMinBtn.valid &&
                    cursorPos.x >= (long)g_imgCornerMinBtn.x1 &&
                    cursorPos.x <= (long)g_imgCornerMinBtn.x2 &&
                    cursorPos.y >= (long)g_imgCornerMinBtn.y1 &&
                    cursorPos.y <= (long)g_imgCornerMinBtn.y2;
    if (onCloseBtn || onMinBtn) {
      // 仅当按下动作也发生在按钮上时才触发（防止从图片拖拽到此释放误触发）
      static bool s_lmbPressedOnImgCloseBtn = false;
      static bool s_lmbPressedOnImgMinBtn = false;
      if (lmbDownNow && !v.lmbWasDown) {
        if (onCloseBtn) s_lmbPressedOnImgCloseBtn = true;
        if (onMinBtn) s_lmbPressedOnImgMinBtn = true;
      }
      if (!lmbDownNow && v.lmbWasDown) {
        if (s_lmbPressedOnImgCloseBtn && onCloseBtn) {
          dbgPrint("[退出] 图片右上角退出按钮被点击\n");
          if (requestAppExitConfirm())   // #10645 下载中→弹确认框不退出
            v.shouldExit = true;
        }
        if (s_lmbPressedOnImgMinBtn && onMinBtn) {
          // 图片右上角最小化按钮 → 隐藏图片与图片阴影（不最小化窗口）。
          // 全屏粒子在独立 overlay 窗口继续显示；点击任务栏 fcc 图标或信息栏恢复。
          dbgPrint("[#1857] 图片右上角最小化按钮被点击 → 隐藏图片与阴影\n");
          setImageHidden(true); // 统一内核（菜单/信息栏/快捷键同源，含per-image覆盖写回）
        }
        s_lmbPressedOnImgCloseBtn = false;
        s_lmbPressedOnImgMinBtn = false;
      }
      if (!lmbDownNow) {
        s_lmbPressedOnImgCloseBtn = false;
        s_lmbPressedOnImgMinBtn = false;
      }
      // 在按钮区域：更新按键状态并阻止后续拖拽逻辑
      v.lmbWasDown = lmbDownNow;
      v.mouseOnImage = false;
      return true;
    }
  }
  return false;
}

// (#3078 #15550) 图片左下角「风吹吹+版本」关于徽标 — 点击→设置「关于」标签页。
// 与信息栏/右上角按钮同款按下→释放同区域判定; 矩形仅徽标实际显示期有效
// (cornerabout::draw 每帧发布), 命中即拦截后续拖拽(防误平移图片)。
static bool pmCornerAboutBadge(ViewerState &v, const POINT &cursorPos) {
  {
    const cornerabout::HitRect& cab = cornerabout::hitRect();
    const bool onCornerAbout =
        cab.valid && cursorPos.x >= (long)cab.x1 && cursorPos.x <= (long)cab.x2 &&
        cursorPos.y >= (long)cab.y1 && cursorPos.y <= (long)cab.y2;
    if (onCornerAbout) {
      bool lmbDownNow = inBtn(VK_LBUTTON);
      static bool s_lmbPressedOnCornerAbout = false;
      if (lmbDownNow && !v.lmbWasDown) s_lmbPressedOnCornerAbout = true;
      if (!lmbDownNow && v.lmbWasDown) {
        if (s_lmbPressedOnCornerAbout) {
          openSettingsToAbout();   // settings_ui.cpp: 设置窗口切「关于」页
          v.showInfoBar();
        }
        s_lmbPressedOnCornerAbout = false;
      }
      if (!lmbDownNow) s_lmbPressedOnCornerAbout = false;
      v.lmbWasDown = lmbDownNow;
      v.mouseOnImage = false;
      return true;
    }
  }
  return false;
}

// 拖动推进(按住移动图片) — (#2868) toast盒内冻结; (#10830) 插件capture
// 矩形(如block-ai棋盘)内冻结: 不更新offset/hasDragged, 出矩形恢复跟随
static void pmDragAdvance(ViewerState &v, const POINT &cursorPos, bool onToastBox) {
  if (v.isDragging && !onToastBox) {
    // #10830: 光标处于插件capture矩形内(如block-ai棋盘) → 本帧冻结图片
    // 拖动(需求: 鼠标在游戏区域内禁用左键拖图) — 不更新offset/hasDragged;
    // 棋盘外起手扫入棋盘的场景同样冻结, 出矩形后恢复跟随
    if (!plugins().queryMouseCapturedAt(0, (int)cursorPos.x,
                                        (int)cursorPos.y)) {
      fccDragMoveTo((double)cursorPos.x, (double)cursorPos.y);  // (#2946) 统一实现
    }
  }
}

// 信息栏可点击文字区域：滚轮模式 / 隐藏开关 / 顶置 / 速退 / 多实例 / FPS /
// 特效级别 / 关于 / 导航三按钮 — 检测点击（按下→释放在同一区域内）切换模式
static bool pmInfoBarTextHotspots(ViewerState &v, const POINT &cursorPos) {
  {
    bool lmbDownNow = inBtn(VK_LBUTTON);

    auto checkClickRect = [&](const InfoBarClickRect& rect) -> bool {
      return rect.valid &&
             cursorPos.x >= (long)rect.x1 &&
             cursorPos.x <= (long)rect.x2 &&
             cursorPos.y >= (long)rect.y1 &&
             cursorPos.y <= (long)rect.y2;
    };

    bool onWheelMode = checkClickRect(g_infoBarWheelModeBtn);
    bool onHide = checkClickRect(g_infoBarHideBtn); // 隐藏开关
    bool onTopMost = checkClickRect(g_infoBarTopMostBtn);
    bool onResident = checkClickRect(g_infoBarResidentBtn);
    bool onMultiInst = checkClickRect(g_infoBarMultiInstBtn); // 多实例开关
    bool onFps = checkClickRect(g_infoBarFpsBtn);
    // 特效级别开关 — 安装程序版 renderer 不发布热区(valid恒false),
    // 点击不触发切换(#10892)
    bool onFx = checkClickRect(g_infoBarFxBtn);
    bool onAbout = checkClickRect(g_infoBarAboutBtn); // #10882 关于入口
    // 导航三按钮（文件名左侧：左切换/播放暂停/右切换）
    bool onNavPrev = checkClickRect(g_infoBarPrevBtn);
    bool onNavPlay = checkClickRect(g_infoBarPlayBtn);
    bool onNavNext = checkClickRect(g_infoBarNextBtn);

    if (onWheelMode || onHide || onTopMost || onResident || onFps || onFx ||
        onMultiInst ||
        onAbout ||
        onNavPrev || onNavPlay || onNavNext) {
      static bool s_lmbPressedOnText = false;
      static bool s_pressedOnWheel = false;  // 记录按下时在哪个文字上
      static bool s_pressedOnHide = false;   // 隐藏开关
      static bool s_pressedOnTopMost = false;
      static bool s_pressedOnResident = false;
      static bool s_pressedOnMultiInst = false; // 多实例开关
      static bool s_pressedOnFps = false;
      static bool s_pressedOnFx = false;
      static bool s_pressedOnAbout = false;  // #10882 关于入口
      static bool s_pressedOnNavPrev = false; // 导航按钮
      static bool s_pressedOnNavPlay = false;
      static bool s_pressedOnNavNext = false;

      if (lmbDownNow && !v.lmbWasDown) {
        s_lmbPressedOnText = true;
        s_pressedOnWheel = onWheelMode;
        s_pressedOnHide = onHide;
        s_pressedOnTopMost = onTopMost;
        s_pressedOnResident = onResident;
        s_pressedOnMultiInst = onMultiInst;
        s_pressedOnFps = onFps;
        s_pressedOnFx = onFx;
        s_pressedOnAbout = onAbout;
        s_pressedOnNavPrev = onNavPrev;
        s_pressedOnNavPlay = onNavPlay;
        s_pressedOnNavNext = onNavNext;
      }
      if (!lmbDownNow && v.lmbWasDown && s_lmbPressedOnText) {
        if (s_pressedOnWheel && onWheelMode) {
          // 音乐模式：滚轮强制缩放，点击时提示禁止切换（复用 toggleWheelMode 内的强制逻辑）
          if (v.isMusic) {
            v.showToast(_("音乐模式禁止滚轮切换"));
            v.wheelMode = WheelMode::Zoom;
          } else {
            toggleWheelMode();
          }
          v.showInfoBar();
        }
        if (s_pressedOnHide && onHide) {
          // 隐藏开关 — 切换图片隐藏状态(图片与阴影隐藏, 信息栏保持可见作
          // 恢复入口)。统一内核 toggleImageHidden(): 本图“设置”覆盖
          // (settingsActive)存在时同步写回覆盖并持久化(与图片参数窗口
          // 勾选框同源), 隐藏时并关闭设置类窗口(防自动恢复抵消)。
          toggleImageHidden();
        }
        if (s_pressedOnAbout && onAbout) {
          // #10882: 点击信息栏"风吹吹 x.xx.xx"打开设置「关于」页
          // (原右键菜单"关于 风吹吹"入口移除, 此为替代入口)
          openSettingsToTab(4);
        }
        if (s_pressedOnTopMost && onTopMost) {
          // 顶置开关：切换并立即应用到窗口 + 持久化
          // 本图“设置”覆盖(settingsActive)存在时改写per-image覆盖,
          // 否则切换全局 — 开关显示与控制的都是当前有效状态(见renderer)。
          {
            auto pit = g_overlay.imagePhysics.find(g_overlay.currentImage);
            if (pit != g_overlay.imagePhysics.end() && pit->second.settingsActive) {
              pit->second.topmost = !pit->second.topmost;
              g_overlay.save(g_overlay.currentImage);
            } else {
              g_config.alwaysOnTop = !g_config.alwaysOnTop;
              settingsSave();
            }
          }
          applyAlwaysOnTop();
          v.showToast(imageAlwaysOnTop() ? _("顶置: 开") : _("顶置: 关"));
          v.showInfoBar();
          v.needsUpdate = true;
        }
        if (s_pressedOnResident && onResident) {
          if (v.isMusic && v.residentMode) {
            // 音乐模式驻留中不允许关闭速退：复用 toggleResidentMode 的禁止逻辑与提示
            toggleResidentMode();
          } else {
            // 直接调用 applyResidentMode 避免 toggleResidentMode 内部的 toast
            applyResidentMode(!v.residentMode);
            // 持久化到 fcc.json
            g_config.defaultResidentMode = !v.residentMode;
            settingsSave();
            v.needsUpdate = true;
          }
          v.showInfoBar();
        }
        if (s_pressedOnMultiInst && onMultiInst) {
          // 多实例开关 = 设置窗口"允许多开"(allow_multi_instance) — 点击立即生效：
          // 开 → 本实例即刻转驻留(速退关)，与新实例驻留启动互不击杀（并存）；
          // 关 → 严格单实例，即刻清除其他同路径实例(壁纸/截屏/插件忙碌受保护)
          g_config.allowMultiInstance = !g_config.allowMultiInstance;
          settingsSave();
          applyMultiInstanceMode(g_config.allowMultiInstance);
          v.showToast(g_config.allowMultiInstance ? _("多实例: 开")
                                                  : _("多实例: 关"));
          v.showInfoBar();
          v.needsUpdate = true;
        }
        if (s_pressedOnFps && onFps) {
          // FPS 模式循环切换: 0=垂直同步 → 1=自定义FPS上限 → 2=无限制 → 0
          int newMode = (g_config.fpsMode + 1) % 3;
          applyFpsMode(newMode);
          settingsSave();
          // 显示 toast 提示当前模式
          const char* modeName = nullptr;
          switch (newMode) {
            case 0: modeName = _("垂直同步"); break;
            case 1: modeName = _("自定义FPS上限"); break;
            case 2: modeName = _("无限制"); break;
          }
          if (modeName) v.showToast(std::string(_("FPS模式")) + ": " + modeName,
                                    g_config.toastDuration, kToastColDefault,
                                    "FPS模式");
          v.showInfoBar();
          v.needsUpdate = true;
        }
        if (s_pressedOnFx && onFx) {
          // 动态模式正向循环 静态→节能→动态→静态 (#3443: 接管原特效级别设置位)
          int newDyn = (dynmode::mode() + 1) % 3;
          dynmode::setMode(newDyn);
          // 不用static缓存 — 每次调用即查表(与上方modeName同模式)
          const char* dynLabels[3] = {_("静态"), _("节能"), _("动态")};
          v.showToast(std::string(_("动态模式")) + ": " + dynLabels[newDyn],
                      g_config.toastDuration, kToastColDefault, "动态模式");
          v.showInfoBar();
          v.needsUpdate = true;
        }
        // 导航三按钮 — 左切换/右切换=切图；播放/暂停=媒体控制(同空格键)或幻灯片开关
        if (s_pressedOnNavPrev && onNavPrev) {
          showImageSkipSmall(-1);
          v.showInfoBar();
        }
        if (s_pressedOnNavPlay && onNavPlay) {
          // 播放/暂停（语义与图标渲染端对齐，见 renderer.cpp）：
          //   fcp音频/动画fcp → 空格键同款处理（音频+动画同步暂停/恢复）
          //   mpv视频/动图/音乐 → media::togglePause()（与视频/音乐控制面板播放按钮一致）
          //   纯图片模式（含内置GIF/WebP/Cursor/FBX看图动画）→ 幻灯片开关
          if (!imageOpsToggleFcpAudioPause()) {
            if ((v.isVideo || v.isAnimatedGif || v.isMusic) && media::available()) {
              media::togglePause(); // 媒体播放/暂停（同音乐/视频面板按钮）
            } else {
              v.slideshowActive = !v.slideshowActive;
              v.slideshowNextTime = v.currentTime + g_config.slideshowInterval;
              v.showToast(v.slideshowActive ? _("幻灯片: 开") : _("幻灯片: 关"));
            }
          }
          v.showInfoBar();
          v.needsUpdate = true;
        }
        if (s_pressedOnNavNext && onNavNext) {
          showImageSkipSmall(1);
          v.showInfoBar();
        }
        s_lmbPressedOnText = false;
        s_pressedOnWheel = false;
        s_pressedOnHide = false;
        s_pressedOnTopMost = false;
        s_pressedOnResident = false;
        s_pressedOnMultiInst = false;
        s_pressedOnFps = false;
        s_pressedOnFx = false;
        s_pressedOnNavPrev = false;
        s_pressedOnNavPlay = false;
        s_pressedOnNavNext = false;
      }
      if (!lmbDownNow) {
        s_lmbPressedOnText = false;
        s_pressedOnWheel = false;
        s_pressedOnHide = false;
        s_pressedOnTopMost = false;
        s_pressedOnResident = false;
        s_pressedOnFps = false;
        s_pressedOnMultiInst = false; // 多实例开关
        s_pressedOnFx = false;
        s_pressedOnNavPrev = false;
        s_pressedOnNavPlay = false;
        s_pressedOnNavNext = false;
      }
      // 在文字区域：更新按键状态并阻止后续拖拽逻辑
      v.lmbWasDown = lmbDownNow;
      v.mouseOnImage = false;
      return true;
    }
  }
  return false;
}

// --- processMouse 后半子函数(#3168项11第二片纯搬运): RMB/LMB交互族 ---
// 跨块共享static提升文件级(值初始化语义不变): RMB主链登记族被渐变沿/旋转/
// FBX orbit/VR pan/摆放旋转/天空拖动/主链七块共写; orbit/placeRot/skyDrag
// 被主链长按判定读; edgePick/drag族/lmbPressCaptured被按下沿/更新/释放块共享。
static bool s_rmbWasDown = false;
static double s_rmbDownTime = 0;
static float s_rmbDownX = 0, s_rmbDownY = 0;
static bool s_rmbLongPressed = false; // 右键长按已判定(松开时抑制单击检测)
static bool s_rmbOnControlPoint = false;     // 右键按下时在控制点上
static int s_rmbControlPointCurveIdx = -1;   // 控制点所属曲线索引
static int s_rmbControlPointAnchorIdx = -1;  // 控制点锚点索引
static bool s_rmbRotCurve = false;    // 控制点旋转进行中(编辑工具置位块跨块读)
static bool s_rmbOrbitFbx = false;    // FBX orbit拖拽中(主链柔体判定读)
static bool s_rmbPlaceRot = false;    // 摆放标记旋转中(主链长按判定读)
static bool s_rmbSkyDrag = false;     // #2762 天空右键拖动中(主链长按判定读)
static int s_edgePickCurve = -1;      // 待拾取的overlay曲线序(-1=无)
static long s_edgePickX = 0, s_edgePickY = 0;   // 按下点(屏幕像素)
static bool s_edgePickMoved = false;  // 按住期间已移动(=拖拽, 非点击)
static int s_dragCurveIdx = -1, s_dragAnchorIdx = -1;   // LMB锚点拖拽中
static bool s_dragWholeCurve = false; // (#3489) 长按启动的整条线框拖拽模式
static bool s_lmbAnchorLongArm = false;  // (#3489) 锚点按住待长按判定(未移动)
static double s_lmbAnchorDownTime = 0.0; // (#3489) 锚点按下时刻(长按计时)
static float s_lmbAnchorDownX = 0.0f, s_lmbAnchorDownY = 0.0f; // (#3489) 按下点(吸附后)
static bool s_lmbPressCaptured = false; // #10830 LMB按下沿被插件capture消费
static bool s_mergeHintShown = false;   // (#2855) 合并提示每次按下仅一次(按下沿写, 合并tick读写)

// 屏幕像素→overlay归一化(原screenToNorm lambda提升文件级, v参数化)
static ImVec2 pmScreenToNorm(ViewerState &v, const POINT &cp) {
  float dispW = v.baseW * v.scale;
  float dispH = v.baseH * v.scale;
  float cx = v.screenW * 0.5f + v.offsetX;
  float cy = v.screenH * 0.5f + v.offsetY;
  return screenToNormalized(ImVec2((float)cp.x, (float)cp.y), cx, cy, dispW,
                            dispH, editor::editorOverlayRotDeg(),
                            editor::editorOverlayFlipH());
}

// (#2131) 天际线屏幕线段最近距离(原skyLineDist lambda提升文件级;
// seg出参可空) — 供按下沿拖拽启动与hover扫描共用
static float pmSkyLineDist(ViewerState &v, const POINT &cursorPos,
                           float *segX1, float *segY1, float *segX2,
                           float *segY2) {
  float dispW = v.baseW * v.scale;
  float dispH = v.baseH * v.scale;
  float cx = v.screenW * 0.5f + v.offsetX;
  float cy = v.screenH * 0.5f + v.offsetY;
  ImVec2 sa, sb;
  if (!skyLineSegmentScreen(sa, sb, cx, cy, dispW, dispH, editor::editorOverlayRotDeg(),
                            editor::editorOverlayFlipH()))
    return 1e9f;
  if (segX1) { *segX1 = sa.x; *segY1 = sa.y; *segX2 = sb.x; *segY2 = sb.y; }
  // 点到线段最近距离 (旋转下线段可能任意方向, 用参数投影)
  float mx = (float)cursorPos.x, my = (float)cursorPos.y;
  float ex = sb.x - sa.x, ey = sb.y - sa.y;
  float len2 = ex * ex + ey * ey;
  float t = len2 > 1e-12f
                ? ((mx - sa.x) * ex + (my - sa.y) * ey) / len2
                : 0.0f;
  t = std::clamp(t, 0.0f, 1.0f);
  float px = sa.x + ex * t, py = sa.y + ey * t;
  return std::sqrt((mx - px) * (mx - px) + (my - py) * (my - py));
}

// 编辑器面板区域检测: 右键在面板内时不触发任何画布右键逻辑
static bool pmRmbOnEditorPanel(const POINT &cursorPos) {
  bool onPanel = false;
  if (editor::isEditorActive()) {
    auto lp = editor::getLeftPanelState();
    auto rp = editor::getRightPanelState();
    if (lp.valid && cursorPos.x >= (long)lp.pos_x && cursorPos.x <= (long)(lp.pos_x + lp.w) &&
        cursorPos.y >= (long)lp.pos_y && cursorPos.y <= (long)(lp.pos_y + lp.h))
      onPanel = true;
    if (rp.valid && cursorPos.x >= (long)rp.pos_x && cursorPos.x <= (long)(rp.pos_x + rp.w) &&
        cursorPos.y >= (long)rp.pos_y && cursorPos.y <= (long)(rp.pos_y + rp.h))
      onPanel = true;
  }
  return onPanel;
}

// (#14072-5) Shift+右键=矢量渐变填充(固定功能): 优先于控制点旋转/
// 右键功能映射(编辑工具)/曲线绘制 — 在此之前激活并消费按下沿
static void pmRmbGradPressEdge(ViewerState &v, const POINT &cursorPos,
                               bool rmbDown, bool rmbOnEditorPanel,
                               double curTime) {
  static bool s_rmbGradWasDown = false;
  if (editor::isEditorActive() && rmbDown && !s_rmbGradWasDown &&
      !rmbOnEditorPanel && (getCurrentMods() & BIND_MOD_SHIFT) != 0 &&
      v.dimsLoaded && v.isPointOnImage((float)cursorPos.x, (float)cursorPos.y)) {
    if (editor::editorVectorGradientPress((float)cursorPos.x, (float)cursorPos.y)) {
      g_viewer.showToast(_("在画布拖动确定渐变的两个控制点"));
      s_rmbWasDown = true;     // 消费RMB按下沿: 旋转/主链/编辑工具映射全跳过
      s_rmbLongPressed = false;
      s_rmbDownTime = curTime;
      s_rmbDownX = (float)cursorPos.x;
      s_rmbDownY = (float)cursorPos.y;
    }
  }
  s_rmbGradWasDown = rmbDown;
}

// --- (#2620) 右键按住控制点 → 以线框中心为轴旋转线框 ---
// 独立状态机+消费按下沿(s_rmbWasDown=true): FBX orbit/VR pan/摆放旋转/
// 主链(绘制曲线/柔体拖拽/菜单起点)均不再触发。拖动旋转过松开不弹菜单;
// 纯单击(未移动)保留按下沿供主链释放分支弹控制点右键菜单。
// 旋转在屏幕像素空间进行(normalizedToScreen→绕轴心→screenToNormalized),
// 图像旋转/镜像下所见即所得; 轴心=锚点重心(与拖拽滚轮缩放同款)。
static void pmRmbCtrlPtRotate(ViewerState &v, const POINT &cursorPos,
                              bool rmbDown, bool rmbOnEditorPanel,
                              double curTime) {
  static bool s_rmbRotMoved = false;    // 已发生旋转位移
  static bool s_rmbRotWasDown = false;  // 独立RMB边沿(编辑器右键工具模式s_rmbWasDown恒false)
  static float s_rmbRotCX = 0, s_rmbRotCY = 0; // 轴心屏幕坐标
  static float s_rmbRotAng = 0;         // 鼠标相对轴心角度(增量基准)
  static int s_rmbRotIdx = -1;          // 旋转中的线框索引
  static int s_rmbRotAnchor = -1;       // (#2880) 按下时命中的控制点索引(释放归位目标)
  if (rmbDown && !s_rmbRotWasDown) {
    // 按下沿: 命中控制点 → 接管旋转
    s_rmbRotCurve = false;
    s_rmbRotAnchor = -1;
    if (!rmbOnEditorPanel && !editor::editorVectorGradientDragActive() &&
        g_overlay.visible && v.dimsLoaded) {
      float dispW_rot = v.baseW * v.scale, dispH_rot = v.baseH * v.scale;
      float cx_rot = v.screenW * 0.5f + v.offsetX, cy_rot = v.screenH * 0.5f + v.offsetY;
      const bool flipRot = editor::editorOverlayFlipH();
      int ci_rot, ai_rot;
      if (findNearestAnchor((float)cursorPos.x, (float)cursorPos.y, cx_rot,
                            cy_rot, dispW_rot, dispH_rot, editor::editorOverlayRotDeg(),
                            g_config.bezierHandleRadius, ci_rot, ai_rot,
                            flipRot)) {
        auto &curvesRot = g_overlay.currentCurves();
        if (ci_rot >= 0 && ci_rot < (int)curvesRot.size() &&
            !curvesRot[ci_rot].anchors.empty()) {
          ImVec2 centroid(0, 0);
          for (const auto &a : curvesRot[ci_rot].anchors) {
            centroid.x += a.x;
            centroid.y += a.y;
          }
          centroid.x /= curvesRot[ci_rot].anchors.size();
          centroid.y /= curvesRot[ci_rot].anchors.size();
          ImVec2 cS = normalizedToScreen(centroid, cx_rot, cy_rot, dispW_rot,
                                         dispH_rot, editor::editorOverlayRotDeg(), flipRot);
          s_rmbRotCX = cS.x;
          s_rmbRotCY = cS.y;
          s_rmbRotAng =
              atan2f((float)cursorPos.y - cS.y, (float)cursorPos.x - cS.x);
          s_rmbRotIdx = ci_rot;
          s_rmbRotAnchor = ai_rot;   // (#2880) 记录按下时控制点(释放归位)
          s_rmbRotCurve = true;
          s_rmbRotMoved = false;
          // (#2879) 旋转整条线框: 变换前快照挖孔跟随集(绕同轴心同步旋转)
          captureHoleFollowSet(curvesRot, ci_rot);
          // (#14072-8) 接管即取消滞留的overlay绘制(防旋转期间被4132采样成新线框)
          if (g_overlay.isDrawing) g_overlay.isDrawing = false;
          // 供主链释放分支判定(纯单击弹控制点菜单)
          s_rmbOnControlPoint = true;
          s_rmbControlPointCurveIdx = ci_rot;
          s_rmbControlPointAnchorIdx = ai_rot;
          s_rmbLongPressed = false;
          s_rmbDownTime = curTime;
          s_rmbDownX = (float)cursorPos.x;
          s_rmbDownY = (float)cursorPos.y;
          // 消费按下沿: 主链按下分支(绘制曲线/柔体拖拽)不再启动
          s_rmbWasDown = true;
        }
      }
    }
  } else if (rmbDown && s_rmbRotWasDown && s_rmbRotCurve) {
    // 按住: 绕轴心旋转(位移超阈值才启动, 防误触)
    float rotDx = (float)cursorPos.x - s_rmbDownX;
    float rotDy = (float)cursorPos.y - s_rmbDownY;
    float ang =
        atan2f((float)cursorPos.y - s_rmbRotCY, (float)cursorPos.x - s_rmbRotCX);
    if (s_rmbRotMoved ||
        std::abs(rotDx) + std::abs(rotDy) > g_config.dragThreshold) {
      float dAng = ang - s_rmbRotAng;
      if (dAng > 3.14159265f)
        dAng -= 2.0f * 3.14159265f;
      else if (dAng < -3.14159265f)
        dAng += 2.0f * 3.14159265f;
      if (!s_rmbRotMoved) {
        s_rmbRotMoved = true;
        if (!editor::isEditorActive())
          g_overlay.pushUndo(); // 修改前快照(编辑器由统一历史管理)
      }
      float dispW_rot = v.baseW * v.scale, dispH_rot = v.baseH * v.scale;
      float cx_rot = v.screenW * 0.5f + v.offsetX,
            cy_rot = v.screenH * 0.5f + v.offsetY;
      const bool flipRot = editor::editorOverlayFlipH();
      auto &curvesRot = g_overlay.currentCurves();
      if (s_rmbRotIdx >= 0 && s_rmbRotIdx < (int)curvesRot.size()) {
        float rc = cosf(dAng), rs = sinf(dAng);
        for (auto &a : curvesRot[s_rmbRotIdx].anchors) {
          ImVec2 s = normalizedToScreen(a, cx_rot, cy_rot, dispW_rot, dispH_rot,
                                        editor::editorOverlayRotDeg(), flipRot);
          float dx = s.x - s_rmbRotCX, dy = s.y - s_rmbRotCY;
          ImVec2 s2(s_rmbRotCX + rc * dx - rs * dy, s_rmbRotCY + rs * dx + rc * dy);
          a = screenToNormalized(s2, cx_rot, cy_rot, dispW_rot, dispH_rot,
                                 editor::editorOverlayRotDeg(), flipRot);
        }
        // (#2879) 内部反相线框(挖孔)绕同轴心同步旋转
        for (int hi : s_holeFollowSet) {
          if (hi < 0 || hi >= (int)curvesRot.size() || hi == s_rmbRotIdx)
            continue;
          for (auto &a : curvesRot[hi].anchors) {
            ImVec2 s = normalizedToScreen(a, cx_rot, cy_rot, dispW_rot,
                                          dispH_rot, editor::editorOverlayRotDeg(), flipRot);
            float dx = s.x - s_rmbRotCX, dy = s.y - s_rmbRotCY;
            ImVec2 s2(s_rmbRotCX + rc * dx - rs * dy,
                      s_rmbRotCY + rs * dx + rc * dy);
            a = screenToNormalized(s2, cx_rot, cy_rot, dispW_rot, dispH_rot,
                                   editor::editorOverlayRotDeg(), flipRot);
          }
        }
        // (#2820/#14018) 矢量线框旋转: 渐变控制点绕固定轴心(按下时质心)同步旋转
        ImVec2 pivN = screenToNormalized(ImVec2(s_rmbRotCX, s_rmbRotCY),
                                         cx_rot, cy_rot, dispW_rot, dispH_rot,
                                         editor::editorOverlayRotDeg(), flipRot);
        editor::editorCurveGradRotateAround(s_rmbRotIdx, pivN.x, pivN.y, dAng);
        // (#2879) 挖孔渐变控制点绕同轴心同步旋转
        for (int hi : s_holeFollowSet)
          if (hi >= 0 && hi < (int)curvesRot.size() && hi != s_rmbRotIdx)
            editor::editorCurveGradRotateAround(hi, pivN.x, pivN.y, dAng);
      }
      v.needsUpdate = true;
    }
    s_rmbRotAng = ang;
  } else if (!rmbDown && s_rmbRotWasDown && s_rmbRotCurve) {
    // 释放: 旋转过→持久化+不弹菜单; 纯单击→走主链释放分支弹控制点菜单
    s_rmbRotCurve = false;
    clearHoleFollowSet();   // (#2879) 旋转手势结束: 挖孔跟随集失效
    if (s_rmbRotMoved) {
      if (editor::isEditorActive())
        editor::editorNotifyCurveModifiedForHistory(); // sync回写+统一历史
      else
        g_overlay.save(g_overlay.currentImage);
      s_rmbWasDown = false; // 主链释放分支跳过(不弹菜单)
      // (#2880) 旋转结束抬起右键: 鼠标归位到原控制点(锚点随线框旋转已移位,
      // 吸附到其当前屏幕位置, 同#2735滚轮缩放吸附语义)
      warpCursorToCurveAnchor(s_rmbRotIdx, s_rmbRotAnchor);
    }
  }
  s_rmbRotWasDown = rmbDown;
}

// FBX 查看模式: 右键拖拽=旋转模型（按住右键移动鼠标）, 快速单击仍弹菜单。
// 优先于柔体/曲线绘制（FBX 无布料物理; 曲线覆盖层极罕见, 旋转优先）
// #2055: 仅当右键**按下瞬间**在3D调节面板上才不启动orbit(滑条交互);
// 拖拽中途经过面板区域不中断旋转。(s_rmbOrbitFbx文件级: 主链柔体判定读)
static void pmRmbFbxOrbit(ViewerState &v, const POINT &cursorPos,
                          bool rmbDown, bool rmbOnEditorPanel, double curTime) {
  static bool s_rmbOrbitFbxMoved = false;
  static float s_rmbOrbitLastX = 0, s_rmbOrbitLastY = 0;
  static bool s_rmbOrbitPanelStart = false;
  const bool fbxViewActive = v.fbxPlayer.isLoaded() && !rmbOnEditorPanel;
  if (fbxViewActive) {
    if (rmbDown && !s_rmbWasDown) {
      s_rmbOrbitPanelStart = isMouseOnFbx3DPanel((float)cursorPos.x, (float)cursorPos.y);
      s_rmbOrbitFbx = !s_rmbOrbitPanelStart;
      s_rmbOrbitFbxMoved = false;
      s_rmbOrbitLastX = (float)cursorPos.x;
      s_rmbOrbitLastY = (float)cursorPos.y;
      s_rmbDownTime = curTime;
      s_rmbDownX = (float)cursorPos.x;
      s_rmbDownY = (float)cursorPos.y;
    } else if (rmbDown && s_rmbWasDown && s_rmbOrbitFbx) {
      float dx = (float)cursorPos.x - s_rmbOrbitLastX;
      float dy = (float)cursorPos.y - s_rmbOrbitLastY;
      if (s_rmbOrbitFbxMoved ||
          std::abs(dx) + std::abs(dy) > g_config.dragThreshold) {
        if (!s_rmbOrbitFbxMoved) {
          s_rmbOrbitFbxMoved = true;
          // 手动视角接管: 停止自动旋转避免与拖拽互搏
          v.fbxPlayer.setAutoRotate(false);
        }
        v.fbxPlayer.orbitDrag(dx, dy);
        v.needsUpdate = true;
        s_rmbOrbitLastX = (float)cursorPos.x;
        s_rmbOrbitLastY = (float)cursorPos.y;
      }
    } else if (!rmbDown && s_rmbWasDown && s_rmbOrbitFbx) {
      s_rmbOrbitFbx = false;
      // 拖拽旋转过 → 置 s_rmbWasDown=false 让主链释放分支整体跳过(不弹菜单);
      // 纯单击(未动) → 保留 s_rmbWasDown, 主链正常走释放分支弹右键菜单
      if (s_rmbOrbitFbxMoved) s_rmbWasDown = false;
    }
  }
}

// VR立体模式(equirect180/360, mode>=3)右键拖拽=球面视角旋转, 快速单击
// 仍弹右键菜单。仿 FBX orbit 模式接管主链。视角是渲染端 GPU shader 的透视相机
// uniform(setVrViewParams), 每帧应用零成本 → 无需节流, 丝滑无畸变。
static void pmRmbVrPan(ViewerState &v, const POINT &cursorPos,
                       bool rmbDown, bool rmbOnEditorPanel, double curTime) {
  static bool s_rmbVrPan = false;
  static bool s_rmbVrPanMoved = false;
  static float s_rmbVrPanLastX = 0, s_rmbVrPanLastY = 0;
  static std::string s_vrLastSource;
  const bool vrPanActive =
      (v.isVideo || v.isAnimatedGif) &&
      g_overlay.vrStereoModeFor(v.currentSource) >= 3 && !rmbOnEditorPanel;
  if (vrPanActive) {
    // 换视频: 视角归零(每片源独立视角)
    if (s_vrLastSource != v.currentSource) {
      s_vrLastSource = v.currentSource;
      v.vrYaw = 0;
      v.vrPitch = 0;
    }
    if (rmbDown && !s_rmbWasDown) {
      s_rmbVrPan = true;
      s_rmbVrPanMoved = false;
      s_rmbVrPanLastX = (float)cursorPos.x;
      s_rmbVrPanLastY = (float)cursorPos.y;
      s_rmbDownTime = curTime;
      s_rmbDownX = (float)cursorPos.x;
      s_rmbDownY = (float)cursorPos.y;
    } else if (rmbDown && s_rmbWasDown && s_rmbVrPan) {
      float dx = (float)cursorPos.x - s_rmbVrPanLastX;
      float dy = (float)cursorPos.y - s_rmbVrPanLastY;
      if (s_rmbVrPanMoved ||
          std::abs(dx) + std::abs(dy) > g_config.dragThreshold) {
        s_rmbVrPanMoved = true;
        // 灵敏度: 0.16°/px(VR播放器常用手感); 鼠标上移(dy<0)=视角向上
        constexpr float kDegPerPx = 0.16f;
        v.vrYaw += dx * kDegPerPx;
        v.vrPitch -= dy * kDegPerPx;
        // VR180(mode3/4): 源经度仅±90°, 拼接黑边弧形区约从±85°开始
        // (非90°硬边界), 视窗超出即露黑区; 主体越接近视窗边缘 rectilinear
        // 拉伸越重(1/cos²) → yaw 按FOV动态钳制在源内容内, 余量7°避开黑边弧:
        // e.g. FOV130° → yaw≤±18°, 主体相对视窗偏角≤18° → 拉伸≤1.11倍(几乎无感)。
        // pitch: 两重约束 —
        //   a) 极区(|lat|>75°)为源强拉伸区+黑边(天顶/天底整行像素展开);
        //   b) pitch 倾斜时视窗"斜角"经度会向±90°收敛(数值: FOV110/pitch34
        //      时角点 lon_final=88° → 四角黑弧, 上下两端畸变严重),
        //      要求角点 lon_f ≤ 82°: tan82·(C·cos p − S·sin p) ≥ X,
        //      C=cos hHalf·cos vHalf, S=sin vHalf, X=sin hHalf·cos vHalf
        //      → p ≤ acos(X/R) − φ,  R=√(C²+S²), φ=atan2(S,C)。
        // 360(mode5/6): yaw 可绕圈不钳; pitch 同样钳制防极点拉丝入画。
        constexpr float kD2R = 0.0174532925f;
        constexpr float kYawMargin = 7.0f;    // 源经度黑边弧起始≈±85°
        constexpr float kPolarSafe = 75.0f;   // 极区安全纬度: 以上内容拉伸+黑边
        constexpr float kSeamSafe = 82.0f;    // 角点经度安全界: 黑边弧再留3°
        const float halfFov = g_config.vrFovDeg * 0.5f;
        const float aspect =
            g_viewer.screenW > 1.0f ? g_viewer.screenH / g_viewer.screenW
                                    : 0.5625f;
        const float vHalfFov =
            atanf(tanf(halfFov * kD2R) * aspect) / kD2R;  // 垂直视窗半角(度)
        if (g_overlay.vrStereoModeFor(v.currentSource) <= 4) {
            const float yawMax = 90.0f - halfFov - kYawMargin;
            v.vrYaw = std::clamp(v.vrYaw, -yawMax, yawMax);
        }
        // pitch 上限 = min(极区约束, 角点经度约束)
        const float hHalfRad = halfFov * kD2R;
        const float vHalfRad = vHalfFov * kD2R;
        const float Cc = cosf(hHalfRad) * cosf(vHalfRad);
        const float Sv = sinf(vHalfRad);
        const float Rr = sqrtf(Cc * Cc + Sv * Sv);
        const float Xr = sinf(hHalfRad) * cosf(vHalfRad) /
                         tanf(kSeamSafe * kD2R) / Rr;
        float pCorner = 90.0f;
        if (Xr < 1.0f) pCorner = acosf(Xr) / kD2R - atan2f(Sv, Cc) / kD2R;
        const float pitchMax = std::min(kPolarSafe - vHalfFov - 2.0f,
                                        std::max(0.0f, pCorner - 2.0f));
        v.vrPitch = std::clamp(v.vrPitch, -pitchMax, pitchMax);
        v.needsUpdate = true;
        s_rmbVrPanLastX = (float)cursorPos.x;
        s_rmbVrPanLastY = (float)cursorPos.y;
      }
    } else if (!rmbDown && s_rmbWasDown && s_rmbVrPan) {
      s_rmbVrPan = false;
      // 拖拽旋转过 → 主链释放分支跳过(不弹菜单); 纯单击 → 主链弹右键菜单
      if (s_rmbVrPanMoved) s_rmbWasDown = false;
    }
  }
}

// #12295/#2764 固定位置(mode4): 十字标记右键拖拽=旋转 — 全类型统一
// (仿FBX orbit模式; 彩虹=弧方位/摆放冻结=姿态/其余暂存, 分流在RotateBy)
// 接管主链; 命中判定含面板矩形遮挡守卫(标记被面板遮住时交回ImGui)。
// (s_rmbPlaceRot文件级: 主链长按判定读)
static void pmRmbPlaceRot(ViewerState &v, const POINT &cursorPos,
                          bool rmbDown, bool rmbOnEditorPanel,
                          bool particlePanelOpen, double curTime) {
  static bool s_rmbPlaceRotMoved = false;
  static float s_rmbPlaceRotLastX = 0, s_rmbPlaceRotLastY = 0;
  if (particlePanelOpen && particles::g_particleUI && !rmbOnEditorPanel) {
    if (rmbDown && !s_rmbWasDown) {
      // 按下瞬间在标记上(且不在面板矩形内) → 开始旋转拖拽
      bool hitPlace = false;
      float plR, ptR, prR, pbR;
      particles::g_particleUI->getPanelRect(plR, ptR, prR, pbR);
      bool overPanelR =
          particles::g_particleUI->isPanelRectValid() && prR > plR && pbR > ptR &&
          cursorPos.x >= (long)plR && cursorPos.x <= (long)prR &&
          cursorPos.y >= (long)ptR && cursorPos.y <= (long)pbR;
      if (!overPanelR) {
        int hitSlotR = particles::g_particleUI->emitIconHitAll(
            (float)cursorPos.x, (float)cursorPos.y);
        if (hitSlotR >= 0)
          hitPlace = particles::g_particleUI->emitIconRotateStart(hitSlotR);
      }
      if (hitPlace) {
        s_rmbPlaceRot = true;
        s_rmbPlaceRotMoved = false;
        s_rmbPlaceRotLastX = (float)cursorPos.x;
        s_rmbPlaceRotLastY = (float)cursorPos.y;
        s_rmbDownTime = curTime;
        s_rmbDownX = (float)cursorPos.x;
        s_rmbDownY = (float)cursorPos.y;
        // 消费按下沿: 主链不再走控制点/柔体拖拽/曲线绘制启动分支
        s_rmbWasDown = true;
      }
    } else if (rmbDown && s_rmbWasDown && s_rmbPlaceRot) {
      float dxR = (float)cursorPos.x - s_rmbPlaceRotLastX;
      float dyR = (float)cursorPos.y - s_rmbPlaceRotLastY;
      if (s_rmbPlaceRotMoved ||
          std::abs(dxR) + std::abs(dyR) > g_config.dragThreshold) {
        s_rmbPlaceRotMoved = true;
        bool fineR = inKey(VK_SHIFT);
        particles::g_particleUI->emitIconRotateBy(dxR, dyR, fineR);
        s_rmbPlaceRotLastX = (float)cursorPos.x;
        s_rmbPlaceRotLastY = (float)cursorPos.y;
      }
    } else if (!rmbDown && s_rmbWasDown && s_rmbPlaceRot) {
      s_rmbPlaceRot = false;
      particles::g_particleUI->emitIconRotateEnd();
      // 拖拽旋转过 → 跳过释放沿菜单; 纯单击(未动) → 主链正常弹菜单
      if (s_rmbPlaceRotMoved) s_rmbWasDown = false;
    }
  } else if (!rmbDown) {
    s_rmbPlaceRot = false;
  }
}

// ── #2762 天空右键拖动: 白天=转太阳(水平方位), 夜晚=整体转星空 ──
// 仿 #2620 三态模式: 线框隐藏 (天空特效典型态; 线框可见时右键=绘制曲线
// 优先不接管) + 天空在渲 + 按下在图片内地平线以上 → 拖动接管; 拖动过
// 松开不弹菜单, 纯单击保留主链右键菜单。拖动模式按下时按太阳高度锁定
// (白天太阳/夜晚星空, 防拖动中太阳被拖到地平线瞬间切换)。
// #3029 垂直轴统一=24h时间轮回 (dragSkyTime): 拖下=时间前进, 太阳沿弧
// 线连续沉升跨昼夜 → 白天↔星空随时刻平滑切换 (不再地平线卡死); 夜晚
// 模式与 dragStars 叠加 = 星空跟手转同时时间变化 (风主令)。
// (s_rmbSkyDrag文件级: 主链长按判定读)
static void pmRmbSkyRotate(ViewerState &v, const POINT &cursorPos,
                           bool rmbDown, bool rmbOnEditorPanel, double curTime) {
  static bool s_rmbSkyMoved = false;      // 已发生拖动位移
  static bool s_rmbSkyModeStars = false;  // 按下时锁定: 夜晚星空模式
  static float s_rmbSkyLastX = 0, s_rmbSkyLastY = 0;
  if (!rmbOnEditorPanel && !editor::isEditorActive() && !g_overlay.visible &&
      v.dimsLoaded && weather::params().skyEnabled && dx11sky::shouldRun()) {
    if (rmbDown && !s_rmbWasDown) {
      s_rmbSkyDrag = false;
      s_rmbSkyMoved = false;
      if (v.isPointOnImage((float)cursorPos.x, (float)cursorPos.y)) {
        ImVec2 n0 = pmScreenToNorm(v, cursorPos);
        if (n0.y < weather::state().horizonV) {   // 地平线以上=天空区
          s_rmbSkyDrag = true;
          // 星空模式=真夜晚: 太阳沉过星可见曲线中点 (ps_sky.hlsl
          // starDayK=1-smoothstep(-0.22,-0.02,sunY), sunY<-0.12 星半亮且
          // dayF=0 天空全暗) 且星空未关 (starIntensity>0.05, 同 hover
          // 阈值)。暮光/日出线星不可见 → 太阳模式 (#2886: 旧阈值 0.02,
          // 太阳拖到地平线即锁星空模式 → 太阳卡死, 无星空可见时月亮挂球
          // 独自随拖动乱飞)
          s_rmbSkyModeStars = weather::state().sunDir[1] < -0.12f &&
                              weather::params().starIntensity > 0.05f;
          s_rmbSkyLastX = (float)cursorPos.x;
          s_rmbSkyLastY = (float)cursorPos.y;
          // 接管必须同时登记按下时刻/按下点并复位主链释放分支的单击判定输入
          // (同FBX orbit/VR pan/摆放旋转块): 旧行为只消费按下沿不登记 →
          // 释放帧 pressDur=curTime-陈旧值(启动以来恒>0.3s)、moveDist=相对
          // 陈旧按下点(可>阈值) → 天空区纯右键单击永不弹右键菜单(#3049)。
          s_rmbDownTime = curTime;
          s_rmbDownX = (float)cursorPos.x;
          s_rmbDownY = (float)cursorPos.y;
          s_rmbLongPressed = false;
          s_rmbOnControlPoint = false;
          s_rmbControlPointCurveIdx = -1;
          s_rmbControlPointAnchorIdx = -1;
          // 消费按下沿: 主链不走控制点/柔体拖拽/曲线绘制启动分支
          s_rmbWasDown = true;
        }
      }
    } else if (rmbDown && s_rmbWasDown && s_rmbSkyDrag) {
      float dxS = (float)cursorPos.x - s_rmbSkyLastX;
      float dyS = (float)cursorPos.y - s_rmbSkyLastY;
      if (s_rmbSkyMoved || std::abs(dxS) + std::abs(dyS) > g_config.dragThreshold) {
        s_rmbSkyMoved = true;
        float dispW = (float)(v.baseW * v.scale);   // 灵敏度基准=图片显示宽
        float dispH = (float)(v.baseH * v.scale);   // 垂直轮回基准=图片显示高
        if (s_rmbSkyModeStars)
          weather::dragStars(dxS, dyS, dispW);   // 夜: 星空跟手(水平+垂直)
        else
          weather::dragSun(dxS, dispW);          // 昼: 水平=太阳方位
        // #3029: 垂直=24h轮回(所有模式), 拖下=时间前进 — 昼↔星平滑切换;
        // 夜晚与 dragStars 叠加=跟手转星空同时改变时间
        weather::dragSkyTime(dyS, dispH);
        v.needsUpdate = true;
        s_rmbSkyLastX = (float)cursorPos.x;
        s_rmbSkyLastY = (float)cursorPos.y;
      }
    } else if (!rmbDown && s_rmbWasDown && s_rmbSkyDrag) {
      s_rmbSkyDrag = false;
      // 拖动过 → 主链释放沿跳过(不弹菜单); 纯单击 → 主链正常弹菜单
      if (s_rmbSkyMoved) s_rmbWasDown = false;
    }
  } else {
    s_rmbSkyDrag = false;
  }
}

// #2793 (风主令) 鼠标悬停行星/星座星 → 即时 hover 信息 (替代旧 1s 延迟
// toast): 命中即显示名称 (overlay 鼠标旁标签, dx11sky::drawAstroOverlay),
// 对应星座所有恒星显示大小加倍 (GPU CB hoverCon) + 星座连线 (前景层)。
// 激活半径=max(3px, 渲染光晕半径); 仅实际渲染亮度>20% 时命中 (白天/
// 暮光/浊雾不可见 → 不激活)。纯提示无操作冲突 — 线框可见时同样生效。
// 鼠标移动本身驱动重绘 (主循环静态签名含鼠标位置); 星座切换沿补
// needsUpdate 一帧 (GPU σ×2 状态变化)。
static void pmAstroHover(ViewerState &v, const POINT &cursorPos,
                         bool rmbOnEditorPanel) {
  if (!rmbOnEditorPanel && !editor::isEditorActive() &&
      v.dimsLoaded && weather::params().skyEnabled && dx11sky::shouldRun()) {
    static int s_astroHoverLastCon = -1;
    float mxA = 0, myA = 0;
    std::string astroName;
    int astroCon = 0;
    bool astroHit = mouseScreenToDxPx(mxA, myA) &&
                    dx11sky::skyAstroHitTest(mxA, myA, astroName, &astroCon);
    if (astroHit) {
      dx11sky::setAstroHover(astroCon, astroName.c_str(),
                             (float)cursorPos.x, (float)cursorPos.y);
    } else {
      dx11sky::setAstroHover(0, nullptr, 0.0f, 0.0f);
      astroCon = 0;
    }
    if (astroCon != s_astroHoverLastCon) v.needsUpdate = true;
    s_astroHoverLastCon = astroCon;
  }
}

// RMB 主链三态: 按下沿(登记+控制点检测+柔体拖拽判定+绘制启动) /
// 按住(长按判定+柔体拖拽推进+绘制采样) / 释放(渐变应用+finalize+单击判定
// +softbody冲量+右键菜单抑制五条件)。
// (#14072-8) 右键功能=编辑工具时rmbOnEditorPanel已置位: press块必须跳过
// — 旧行为泄漏startDrawing(RMB画笔同时启动overlay曲线绘制且永不finalize)
// → isDrawing滞留, 后续右键旋转线框时4132持续采样 → "旋转时同时画出新线框"。
static void pmRmbMainChain(ViewerState &v, const POINT &cursorPos,
                           bool rmbDown, bool rmbOnEditorPanel, double curTime) {
  if (!rmbOnEditorPanel && rmbDown && !s_rmbWasDown) {
    LOGD("[输入] #3452diag RMB down-edge t=%.3f\n", curTime);
    s_rmbDownTime = curTime;
    s_rmbDownX = (float)cursorPos.x;
    s_rmbDownY = (float)cursorPos.y;
    s_rmbLongPressed = false;
    s_rmbOnControlPoint = false;
    s_rmbControlPointCurveIdx = -1;
    s_rmbControlPointAnchorIdx = -1;

    // 线框可见时: 检测右键是否在控制点上 → 不启动绘制
    if (g_overlay.visible && v.dimsLoaded) {
      float dispW_cp = v.baseW * v.scale;
      float dispH_cp = v.baseH * v.scale;
      float cx_cp = v.screenW * 0.5f + v.offsetX;
      float cy_cp = v.screenH * 0.5f + v.offsetY;
      int ci_cp, ai_cp;
      if (findNearestAnchor((float)cursorPos.x, (float)cursorPos.y, cx_cp,
                            cy_cp, dispW_cp, dispH_cp, editor::editorOverlayRotDeg(),
                            g_config.bezierHandleRadius, ci_cp, ai_cp,
                            editor::editorOverlayFlipH())) {
        s_rmbOnControlPoint = true;
        s_rmbControlPointCurveIdx = ci_cp;
        s_rmbControlPointAnchorIdx = ai_cp;
      }
    }

    // 线框可见时同时可以绘制曲线 (但右键在控制点上时不绘制)
    // FBX 模式右键=旋转模型, 不启动曲线绘制
    if (g_overlay.visible && v.dimsLoaded && !s_rmbOnControlPoint &&
        !s_rmbOrbitFbx &&
        v.isPointOnImage((float)cursorPos.x, (float)cursorPos.y)) {
      // (#2820/#14019风主令) 右键功能为线框时: Shift+右键=矢量渐变填充
      // (与Shift+左键同语义, 拖动两点=渐变控制点); 无矢量目标退回普通画线
      // (#14072-5) Shift+右键渐变已由专用块优先激活(矢量层存在即消费按下沿),
      // 此处Shift分支仅剩"无矢量层"回退画线; (#14072-2) 标记右键画出(建层用背景色)
      bool shiftHeld = (getCurrentMods() & BIND_MOD_SHIFT) != 0;
      if (shiftHeld && editor::editorVectorGradientPress((float)cursorPos.x,
                                                          (float)cursorPos.y)) {
        g_viewer.showToast(_("在画布拖动确定渐变的两个控制点"));
      } else {
        editor::editorCurveDrawnWithRmb = true;   // (#14072-2) 右键画线框
        startDrawing((float)cursorPos.x, (float)cursorPos.y);
      }
      v.needsUpdate = true;
    }
  } else if (rmbDown && s_rmbWasDown) {
    // 按住期间: 长按事件检测
    float moveDist = std::sqrt((float)std::pow(cursorPos.x - s_rmbDownX, 2) +
                               (float)std::pow(cursorPos.y - s_rmbDownY, 2));
    // FBX 模式按住右键旋转模型, 不标记长按
    // #12295 摆放旋转拖拽同理 — 不进入长按判定
    if (moveDist > g_config.dragThreshold) {
      // 已开始拖动, 取消长按判定
      s_rmbLongPressed = false;
    } else if (!s_rmbOrbitFbx && !s_rmbPlaceRot && !s_rmbSkyDrag) {
      // 未移动, 到时间标记长按(#16994 统一长按判定阈值+长按判定上限)
      double holdDur = curTime - s_rmbDownTime;
      if (holdDur >= g_config.longPressHoldSec &&
          holdDur <= g_config.longPressMaxDuration) {
        s_rmbLongPressed = true;
      } else if (holdDur > g_config.longPressMaxDuration) {
        s_rmbLongPressed = false;
      }
    }
    // 绘制曲线采样
    if (g_overlay.isDrawing) {
      sampleDrawPoint((float)cursorPos.x, (float)cursorPos.y);
      v.needsUpdate = true;
    }
  } else if (!rmbDown && s_rmbWasDown) {
    LOGD("[输入] #3452diag RMB release longPressed=%d pressDur=%.3f\n",
         (int)s_rmbLongPressed, curTime - s_rmbDownTime);
    // RMB释放
    // (#2820/#14019) Shift+右键矢量渐变填充拖拽: 释放应用渐变(两点=控制点)
    if (editor::editorVectorGradientDragActive()) {
      editor::editorVectorGradientRelease();
      v.needsUpdate = true;
    }
    // 绘制曲线完成处理
    if (g_overlay.isDrawing) {
      double drawDuration = curTime - s_rmbDownTime;
      finalizeOverlayDrawing(v, drawDuration, (float)cursorPos.x, (float)cursorPos.y);
    }
    // 计算实际移动距离(用于判定是否为纯单击)
    float releaseMoveDist =
        std::sqrt((float)std::pow(cursorPos.x - s_rmbDownX, 2) +
                  (float)std::pow(cursorPos.y - s_rmbDownY, 2));

    // 长按松开不触发单击检测(单击/菜单)
    if (!s_rmbLongPressed) {
      // 右键单击检测 (快速松开+无拖拽)
      double pressDur = curTime - s_rmbDownTime;
      float moveDist = releaseMoveDist;
      if (pressDur < 0.3 && moveDist < g_config.dragThreshold &&
          !g_overlay.isDrawing) {
        // 设置控制点信息到全局变量（供右键菜单使用）
        extern int g_contextMenuCtrlPtCurve;
        extern int g_contextMenuCtrlPtAnchor;
        extern bool g_contextMenuOnCtrlPt;
        g_contextMenuCtrlPtCurve =
            s_rmbOnControlPoint ? s_rmbControlPointCurveIdx : -1;
        g_contextMenuCtrlPtAnchor =
            s_rmbOnControlPoint ? s_rmbControlPointAnchorIdx : -1;
        g_contextMenuOnCtrlPt = s_rmbOnControlPoint;

        // 通过keybind判断右键单击的所有操作（允许一个按键触发多个操作）
        {
        // (#12470) 右键在插件事件capture矩形内(预览条经 fcc.events
        // capture认领其矩形内的RMB — 归缩略图右键菜单): 本轮右键单击
        // 动作(主图片菜单)全部跳过。否则双路(ImGui层缩略图
        // popup+主菜单)同帧竞争弹窗栈, 谁后开谁在顶 → "随机"弹出其一。
        // 只读查询(同#10830按下沿豁免的 queryMouseCapturedAt, 无副作用)。
        bool rmbCapturedByPlugin =
            plugins().queryMouseCapturedAt(2, (int)cursorPos.x, (int)cursorPos.y);

        // 弹出右键菜单
        // 编辑器模式下的右键菜单抑制条件:
        // 1. 取色器: 右键取背景色
        // 2. 面板区域: 面板有自己的右键功能
        // 3. 右键功能配置为编辑工具(非Curve): 右键执行编辑操作, 不弹菜单
        //    (#14072-7) 悬停控制点例外: 控制点右键菜单优先于右键编辑功能
        // 4. (#12470) 右键已被插件capture矩形认领(见上方rmbCapturedByPlugin)
        // 5. (#2785) WARP速览图先行期(含主循环已起但NV帧未上前台的窗口段)
        //    — 右键由warpboot pumpMessage记录延迟操作, DX正式图接管时统一
        //    弹出; 本检测源为GetAsyncKeyState物理轮询(与消息无关, 消费消息
        //    挡不住), 必须在此抑制防接管后双弹。
        bool suppressMenu = false;
        if(editor::isEditorActive() && editor::editorCtx().currentTool == editor::Tool::Eyedropper)
          suppressMenu = true;
        if(rmbOnEditorPanel)
          suppressMenu = true;
        if(editor::isEditorActive() && editor::editorRightClickIsEditTool() &&
           !g_contextMenuOnCtrlPt)
          suppressMenu = true;
        if(rmbCapturedByPlugin)
          suppressMenu = true;
        if (warpboot::interactionActive())
          suppressMenu = true;
        if (!suppressMenu) {
          g_contextMenuTriggered = true;
          g_contextMenuX = (float)cursorPos.x;
          g_contextMenuY = (float)cursorPos.y;
          LOGI("[输入] 右键菜单触发 (%.0f,%.0f) press=%.0fms move=%.1fpx\n",
               (float)cursorPos.x, (float)cursorPos.y, pressDur * 1000.0,
               moveDist);
        } else {
          LOGD("[输入] 右键菜单抑制 (%.0f,%.0f) eyedropper=%d "
               "panel=%d rmbTool=%d plugin=%d warp=%d press=%.0fms move=%.1fpx\n",
               (float)cursorPos.x, (float)cursorPos.y,
               (int)(editor::isEditorActive() &&
                     editor::editorCtx().currentTool == editor::Tool::Eyedropper),
               (int)rmbOnEditorPanel,
               (int)(editor::isEditorActive() && editor::editorRightClickIsEditTool()),
               (int)rmbCapturedByPlugin, (int)warpboot::interactionActive(),
               pressDur * 1000.0, moveDist);
        }
        } // end block
      }
    }
  }
}

// 视频/音乐控制面板命中计算: 面板可见时拦截区域=仅面板自身矩形(触发区
// 仅用于面板自动显示, 不拦截鼠标操作); 面板弹出框(选歌/字幕/音轨)同样命中
static void pmVideoPanelHit(ViewerState &v, const POINT &cursorPos,
                            bool &mouseOnPanel, bool &mouseOnPopup) {
  float dispW_x = v.baseW * v.scale;
  float dispH_x = v.baseH * v.scale;
  float imgCX_x = v.screenW * 0.5f + v.offsetX;
  float imgCY_x = v.screenH * 0.5f + v.offsetY;
  float panelH_x = (float)dpii(g_config.videoPanelHeight);
  float panelX_x = imgCX_x - dispW_x * 0.5f;
  float panelW_x = dispW_x;
  float panelY_x = imgCY_x + dispH_x * 0.5f;
  if (panelY_x + panelH_x > v.screenH)
    panelY_x = v.screenH - panelH_x;
  if (panelY_x < 0)
    panelY_x = 0;
  float trigTop = panelY_x - panelH_x * 0.8f;
  bool panelVisible =
      v.isMusic ? musicControlPanelVisible() : videoControlPanelVisible();
  float panelTop = panelY_x;
  mouseOnPanel = (v.isVideo || v.isAnimatedGif || v.isMusic) &&
                 panelVisible && cursorPos.x >= (long)panelX_x &&
                 cursorPos.x <= (long)(panelX_x + panelW_x) &&
                 cursorPos.y >= (long)panelTop &&
                 cursorPos.y <= (long)(panelY_x + panelH_x);
  mouseOnPopup =
      (v.isVideo || v.isAnimatedGif)
          ? isMouseOnVideoPopup((float)cursorPos.x, (float)cursorPos.y)
      : v.isMusic ? isMouseOnMusicPopup((float)cursorPos.x, (float)cursorPos.y)
                  : false;
  if (mouseOnPopup)
    mouseOnPanel = true;
}

// (#3006/#15283风主令) 矢量图线框/曲线控制点**点击**拾取状态机:
// 按下命中曲线(画笔标签页激活, 非绑定模式)→记待拾; 按住期间累计位移超过
// g_config.dragThreshold=拖拽(作废, 不拾取); 抬起时未移动→把该线框边线
// 参数设为当前画笔参数。置于各早退分支之前, 保证抬起帧必达。
static void pmEdgePickTick(const POINT &cursorPos, bool lmbDown) {
  if (s_edgePickCurve >= 0) {
    if (lmbDown) {
      if (!s_edgePickMoved &&
          std::abs(cursorPos.x - s_edgePickX) + std::abs(cursorPos.y - s_edgePickY) >
              g_config.dragThreshold)
        s_edgePickMoved = true;
    } else {
      if (!s_edgePickMoved && editor::isEditorActive() &&
          editor::editorCtx().currentTool == editor::Tool::Brush &&
          !editor::editorCtx().brush.bindFrame)
        editor::editorPickBrushFromEdge(s_edgePickCurve);
      s_edgePickCurve = -1;
      s_edgePickMoved = false;
    }
  }
}

// 面板区域：控件交给ImGui，空白区域允许拖动图片/视频
static bool pmPanelAreaIntercept(ViewerState &v, const POINT &cursorPos,
                                 bool lmbDown, double curTime,
                                 bool mouseOnPanel, bool mouseOnPopup) {
  if (mouseOnPanel) {
    // 弹出框（选歌/字幕/音轨等）上不启动拖拽——交给ImGui处理
    // 面板空白区域（无ImGui控件）允许拖动图片/视频，面板跟随图片移动
    bool onWidget = mouseOnPopup ||
                    (ImGui::GetHoveredID() != 0) ||
                    (ImGui::GetActiveID() != 0);

    if (!onWidget) {
      if (lmbDown && !v.lmbWasDown && !s_lmbPressCaptured) {
        v.isDragging = true;
        v.hasDragged = false;
        v.mouseDownTime = curTime;
        v.dragStartX = cursorPos.x;
        v.dragStartY = cursorPos.y;
        v.dragOffX = v.offsetX;
        v.dragOffY = v.offsetY;
      }
    }
    // 面板上释放鼠标：重置拖拽状态
    if (!lmbDown && v.lmbWasDown) {
      v.isDragging = false;
    }
    v.lmbWasDown = lmbDown;
    return true; // 面板区域不处理后续（贝塞尔曲线、右键等）
  }
  return false;
}

// ImGui插件窗口(声浪面板等)正在捕获鼠标时, 不处理图片交互
// 注意: 不能用WantCaptureMouse, 因为全屏主窗口##fcc也会设置它
// 用IsWindowHovered(AnyWindow)+排除主窗口来检测插件窗口hover
static bool pmPluginWindowGuard(ViewerState &v, const POINT &cursorPos,
                                bool lmbDown) {
  {
    bool pluginWindowHovered = false;
    ImGuiContext& g = *GImGui;
    for (ImGuiWindow* window : g.Windows) {
      if (!window->Active || window->Hidden) continue;
      if (window->Flags & ImGuiWindowFlags_ChildWindow) continue;
      if (strcmp(window->Name, "##fcc") == 0) continue;
      if (strstr(window->Name, "Raw GLFW events") != nullptr) continue;
      if (strstr(window->Name, "###Settings") != nullptr) continue;
      if (strstr(window->Name, "###PhysicsParamsWin") != nullptr) continue;
      if (strstr(window->Name, "###CurvePhysics") != nullptr) continue;
      // 设置/物理参数窗口已有独立拦截逻辑, 跳过
      // 检查鼠标是否在此窗口上
      ImVec2 pos = window->Pos;
      ImVec2 size = window->Size;
      if (cursorPos.x >= pos.x && cursorPos.x <= pos.x + size.x &&
          cursorPos.y >= pos.y && cursorPos.y <= pos.y + size.y) {
        pluginWindowHovered = true;
        break;
      }
    }
    if (pluginWindowHovered) {
      if (!lmbDown && v.lmbWasDown) {
        v.isDragging = false;
      }
      v.lmbWasDown = lmbDown;
      return true;
    }
  }
  return false;
}

// #10830: 按下点被插件capture消费(棋盘矩形内) → 整个按下沿交互块跳过
// (粒子发射图标/锚点拖拽/天际线/图片平移/曲线绘制均不启动)。
// 返回true=本帧拦截(粒子图标/面板ImGui捕获两处早退)
static bool pmLmbPressInteractions(ViewerState &v, const POINT &cursorPos,
                                   bool lmbDown, bool particlePanelOpen,
                                   bool onInfoBarStrip, double curTime) {
  if (lmbDown && !v.lmbWasDown && !s_lmbPressCaptured) {
    // 粒子面板"固定发射位置"十字星图标 — 优先于图片拖拽/锚点拖拽
    // (图标可能被面板遮挡 → 粒子面板矩形内的点击交给ImGui控件)
    if (particlePanelOpen && particles::g_particleUI) {
      bool overPanel = false;
      float pl, pt, pr, pb;
      particles::g_particleUI->getPanelRect(pl, pt, pr, pb);
      if (particles::g_particleUI->isPanelRectValid() && pr > pl && pb > pt &&
          cursorPos.x >= (long)pl && cursorPos.x <= (long)pr &&
          cursorPos.y >= (long)pt && cursorPos.y <= (long)pb)
        overPanel = true;
      if (!overPanel) {
        int hitSlot = particles::g_particleUI->emitIconHitAll(
            (float)cursorPos.x, (float)cursorPos.y);
        if (hitSlot >= 0) {
          // 点击非当前slot的图标 → 自动切换到对应slot再开始拖拽
          particles::g_particleUI->emitIconBeginDrag(hitSlot);
          v.lmbWasDown = true;
          return true;
        }
      }
    }
    // 粒子面板打开且ImGui正在捕获鼠标(Widget交互)→不启动图片拖拽
    if (particlePanelOpen && ImGui::GetIO().WantCaptureMouse) {
      v.lmbWasDown = true;
      return true;
    }
    bool startedAnchorDrag = false;
    bool startedSkyLineDrag = false;
    // (#14072-5) Shift+左键=矢量渐变填充(固定功能): 跳过控制点拖拽拦截
    // (旧实现按下点在控制点上时被锚点拖拽抢走 → 渐变"经常失效")
    if (v.dimsLoaded && g_overlay.visible &&
        !(editor::isEditorActive() &&
          (getCurrentMods() & BIND_MOD_SHIFT) != 0) &&
        !editor::editorReadOnlyBlocked()) {   // (#3038) 只读模式: 线框控制点拖拽禁用
      float dispW = v.baseW * v.scale;
      float dispH = v.baseH * v.scale;
      float cx = v.screenW * 0.5f + v.offsetX;
      float cy = v.screenH * 0.5f + v.offsetY;
      int ci, ai;

      // 优先：控制点拖拽
      if (findNearestAnchor((float)v.lastMouseX, (float)v.lastMouseY, cx, cy,
                            dispW, dispH, editor::editorOverlayRotDeg(),
                            g_config.bezierHandleRadius, ci, ai,
                            editor::editorOverlayFlipH())) {
        // (#3478风主令) 按下命中控制点→光标自动吸附到控制点中心: 单点拖拽
        // 每帧anchors[ai]=npos取鼠标归一化位置, 若按下点偏离中心, 首帧控制点
        // 即跳变到鼠标处; 吸附后lastMouseX/Y/dragCurveLastNorm/待拾基准全部
        // 取控制点中心, 按下动作不再改变控制点位置(线框/矢量图/曲线通用)。
        {
          float warpX = 0, warpY = 0;
          if (anchorScreenPos(g_overlay.currentCurves(), ci, ai, warpX, warpY)) {
            SetCursorPos((int)warpX, (int)warpY);
            v.lastMouseX = warpX;
            v.lastMouseY = warpY;
          }
        }
        // (#2759/#13506) 取消"仅选中图层的曲线可直接拖拽"门控:
        // 只要鼠标命中控制点即可直接拖拽编辑对应线框图层(未选中的线框层
        // 同样可编辑); 编辑器模式Ctrl+拖拽=线框范围内像素变形(#2735)。
        // (#3006/#15283风主令) 画笔标签页激活: 按下命中矢量图线框/曲线控制点
        // →记入待拾(抬起且未移动才把边线参数设为当前画笔, 见上方状态机);
        // 按下沿不被消费, 锚点拖拽照常开始。绑定模式(#2830)保持切换绑定语义。
        if (editor::isEditorActive() &&
            editor::editorCtx().currentTool == editor::Tool::Brush &&
            !editor::editorCtx().brush.bindFrame) {
          s_edgePickCurve = ci;
          s_edgePickX = (int)v.lastMouseX;
          s_edgePickY = (int)v.lastMouseY;
          s_edgePickMoved = false;
        }
        // (#2830) 绑定线框模式: 画笔工具左键点击锚点=切换该线框边线与画笔的
        // 绑定; 此模式下左键不得拖动锚点(防误拖动), 也不做任何绘制
        // (#14072-2) 消费标志: 锚点按下的整个按住期间编辑工具不起笔迹
        if (editor::isEditorActive() &&
            editor::editorCtx().currentTool == editor::Tool::Brush &&
            editor::editorCtx().brush.bindFrame) {
          editor::editorToggleBrushBoundEdge(ci);
          editor::editorNotifyAnchorLmbConsumed();
          v.needsUpdate = true;
          startedAnchorDrag = true;   // 拦截本次按下(不进入拖拽/绘制)
        } else {
        if (!editor::isEditorActive())
          g_overlay.pushUndo(); // 拖拽前保存快照(编辑器模式由统一历史管理)
        // (#3489) 线框整体拖动改为长按启动: 按下先单点拖拽, 按住未移动
        // 超过 g_config.longPressHoldSec 后由 pmAnchorDragUpdate 切换为整条
        // 线框拖动; 按下即移动超阈值则取消长按判定(保持单点拖拽, 合并
        // 控制点功能照常)。
        s_dragWholeCurve = false;
        s_lmbAnchorLongArm = true;
        s_lmbAnchorDownTime = curTime;
        s_lmbAnchorDownX = (float)v.lastMouseX;
        s_lmbAnchorDownY = (float)v.lastMouseY;
        g_overlay.anchorLongPressProgress = 0.0f;
        g_overlay.isDraggingPoint = true;
        g_overlay.dragCurveIdx = ci;
        g_overlay.dragAnchorIdx = ai;
        s_dragCurveIdx = ci;
        s_dragAnchorIdx = ai;
        s_mergeHintShown = false;   // (#2855) 本次按住重置合并提示
        g_overlay.dragCurveLastNorm =
            screenToNormalized(ImVec2((float)v.lastMouseX, (float)v.lastMouseY),
                               cx, cy, dispW, dispH, editor::editorOverlayRotDeg(),
                               editor::editorOverlayFlipH());
        v.needsUpdate = true;
        startedAnchorDrag = true;
        if (editor::isEditorActive())
          editor::editorNotifyAnchorLmbConsumed();   // (#14072-2) 锚点拖拽同样不起笔迹
        }   // (#2830) else: 非绑定模式才进入拖拽
      }
    }
    // 次优先：天际线拖拽 (#2131) — 控制点未命中且非编辑器模式;
    // 浅蓝横线上按下 → 上下拖动同步 weather 天际线参数 (转手动)
    if (!startedAnchorDrag && !editor::isEditorActive() && v.dimsLoaded &&
        g_overlay.visible &&
        pmSkyLineDist(v, cursorPos, nullptr, nullptr, nullptr, nullptr) <= 8.0f) {
      g_overlay.skyLineDragging = true;
      startedSkyLineDrag = true;
      v.needsUpdate = true;
    }
    if (!startedAnchorDrag && !startedSkyLineDrag && !editor::isEditorActive() &&
        !onInfoBarStrip && !svgjs::pointerCaptured()) {   // (#3390 UI优先): SVG滑杆/按钮上按下不启动图片拖动
      // (#2678B/#12736) 按下=缩放意图终结: 动画未到位时一步收敛到终态
      // (scale 与锚点偏移同帧落定, 与逐帧插值的闭式终点一致)。旧版中间态
      // scale 被冻结帧沿用 → 平移源内容/几何与当前 scale 不符 = 大小衔接
      // 错误+图片平移拷贝残缺(风主#12722实锤)。
      if (v.zoomAnimating) {
        float cx = v.screenW * 0.5f, cy = v.screenH * 0.5f;
        float mx = (float)v.zoomAnimMouseX, my = (float)v.zoomAnimMouseY;
        float ratio = v.scale > 0.0f ? v.targetScale / v.scale : 1.0f;
        v.offsetX = mx - cx - (mx - cx - v.offsetX) * ratio;
        v.offsetY = my - cy - (my - cy - v.offsetY) * ratio;
        v.scale = v.targetScale;
        v.zoomAnimating = false;
        v.needsUpdate = true;
      }
      fccDragBeginAt((double)v.lastMouseX, (double)v.lastMouseY);  // (#2946) 统一沿实现
    }
    // 编辑器模式: Shift+左键=矢量渐变填充(#14073-2 任意工具对选中矢量线框
    // 图层有效); Curve工具左键启动曲线绘制(Shift无矢量目标时也退回画线框)
    // (#14072-5) 不要求overlay可见(固定功能, 矢量层存在即渐变)
    if (!startedAnchorDrag && !startedSkyLineDrag && editor::isEditorActive() &&
        v.dimsLoaded &&
        v.isPointOnImage((float)cursorPos.x, (float)cursorPos.y)) {
      // (#2820/#14009-3) Shift+左键=矢量渐变填充: 选中矢量线框图层时拖动
      // 两点=渐变控制点(不画线框); 无矢量目标且Curve工具时退回普通画线框
      bool shiftHeld = (getCurrentMods() & BIND_MOD_SHIFT) != 0;
      if (shiftHeld && editor::editorVectorGradientPress((float)cursorPos.x,
                                                           (float)cursorPos.y)) {
        g_viewer.showToast(_("在画布拖动确定渐变的两个控制点"));
      } else if (editor::editorCtx().currentTool == editor::Tool::Curve) {
        // 画线框仅Curve工具(Shift但无矢量目标时退回普通画线框)
        editor::editorCurveDrawnWithRmb = false;   // (#14072-2) 左键画线框=前景色
        startDrawing((float)cursorPos.x, (float)cursorPos.y);
      }
      v.needsUpdate = true;
    }
  }
  return false;
}

// 拖拽时更新控制点位置(锚点单点/整条线框/挖孔集/渐变点同步; 4角矩形保形)
// (#3489) 单点拖拽期间长按未移动超阈值 → 切换整条线框拖动模式
static void pmAnchorDragUpdate(ViewerState &v, bool lmbDown, double curTime) {
  if ((g_overlay.isDraggingPoint || g_overlay.isDraggingCurve) && lmbDown &&
      s_dragCurveIdx >= 0) {
    float dispW = v.baseW * v.scale;
    float dispH = v.baseH * v.scale;
    float cx = v.screenW * 0.5f + v.offsetX;
    float cy = v.screenH * 0.5f + v.offsetY;
    ImVec2 npos =
        screenToNormalized(ImVec2((float)v.lastMouseX, (float)v.lastMouseY), cx,
                           cy, dispW, dispH, editor::editorOverlayRotDeg(),
                           editor::editorOverlayFlipH());
    auto &curves = g_overlay.currentCurves();
    if (g_overlay.isDraggingPoint && s_lmbAnchorLongArm) {
      float ddx = (float)v.lastMouseX - s_lmbAnchorDownX;
      float ddy = (float)v.lastMouseY - s_lmbAnchorDownY;
      float thr = (float)g_config.dragThreshold;
      if (ddx * ddx + ddy * ddy > thr * thr) {
        // 已开始移动: 取消长按判定(保持单点拖拽, 合并控制点可用)
        s_lmbAnchorLongArm = false;
        g_overlay.anchorLongPressProgress = 0.0f;
      } else {
        double hold = curTime - s_lmbAnchorDownTime;
        if (hold > g_config.longPressMaxDuration) {
          // (#16998) 超上限: 长按判定失败(与右键长按[阈值,上限]窗口
          // 语义一致), 视觉恢复
          s_lmbAnchorLongArm = false;
          g_overlay.anchorLongPressProgress = 0.0f;
        } else if (hold >= g_config.longPressHoldSec) {
          // 长按到期: 切换为整条线框拖动(线框/矢量图/曲线控制点通用)
          s_lmbAnchorLongArm = false;
          s_dragWholeCurve = true;
          g_overlay.isDraggingPoint = false;
          g_overlay.isDraggingCurve = true;
          // (#2879) 拖拽整条线框: 变换前快照挖孔跟随集(移动/滚轮缩放共用)
          captureHoleFollowSet(curves, s_dragCurveIdx);
          // 切换瞬间以当前鼠标位置为基准(单点拖拽未移动, 无位置跳变)
          g_overlay.dragCurveLastNorm = npos;
          // (#16998) 整体拖动中当前线框控制点全部填充橙(视觉指示即反馈)
          g_overlay.anchorLongPressProgress = 1.0f;
          v.needsUpdate = true;
        } else {
          // (#16998) 判定期间: 当前控制点填充色按阈值时间渐变橙
          g_overlay.anchorLongPressProgress = (float)(hold / std::max(
              g_config.longPressHoldSec, 0.01f));
        }
      }
    } else if (g_overlay.isDraggingCurve && s_dragWholeCurve &&
               g_overlay.anchorLongPressProgress > 0.0f &&
               curTime - s_lmbAnchorDownTime >
                   g_config.longPressMaxDuration) {
      // (#16998) 整体拖动(长按效果)超上限失效: 退出整体拖动恢复单点
      // 拖拽与原视觉。整体拖动期间锚点随鼠标同步平移, 恢复单点拖拽
      // 从原锚点继续, 无位置跳变
      g_overlay.isDraggingCurve = false;
      g_overlay.isDraggingPoint = true;
      s_dragWholeCurve = false;
      clearHoleFollowSet();
      g_overlay.anchorLongPressProgress = 0.0f;
      v.needsUpdate = true;
    }
    if (s_dragCurveIdx < (int)curves.size()) {
      if (g_overlay.isDraggingCurve) {
        ImVec2 delta(npos.x - g_overlay.dragCurveLastNorm.x,
                     npos.y - g_overlay.dragCurveLastNorm.y);
        for (auto &a : curves[s_dragCurveIdx].anchors) {
          a.x += delta.x;
          a.y += delta.y;
        }
        // (#2879) 内部反相线框(挖孔)同步平移 + 渐变控制点随锚点同公式平移
        for (int hi : s_holeFollowSet) {
          if (hi < 0 || hi >= (int)curves.size() || hi == s_dragCurveIdx)
            continue;
          for (auto &a : curves[hi].anchors) {
            a.x += delta.x;
            a.y += delta.y;
          }
          editor::editorCurveGradTranslate(hi, delta.x, delta.y);
        }
        g_overlay.dragCurveLastNorm = npos;
        // (#2820/#14018) 整条移动: 矢量线框渐变控制点随锚点同步平移
        editor::editorCurveGradTranslate(s_dragCurveIdx, delta.x, delta.y);
      } else {
        if (s_dragAnchorIdx < (int)curves[s_dragCurveIdx].anchors.size()) {
          // 旧式4角矩形线框: 拖拽角点时保持矩形形状(对角点固定, 相邻角点同步)
          // 16点直角贝塞尔矩形(size==16)走通用锚点拖拽(逐点自由编辑)
          if (curves[s_dragCurveIdx].isRect &&
              curves[s_dragCurveIdx].anchors.size() == 4) {
            auto &anchors = curves[s_dragCurveIdx].anchors;
            int di = s_dragAnchorIdx;
            anchors[di] = npos;
            int opp = (di + 2) % 4;
            ImVec2 &o = anchors[opp];
            ImVec2 &cur = anchors[di];
            if (di == 0) { anchors[1].x = cur.x; anchors[1].y = o.y; anchors[3].x = o.x; anchors[3].y = cur.y; anchors[2] = o; }
            else if (di == 1) { anchors[0].x = cur.x; anchors[0].y = o.y; anchors[2].x = o.x; anchors[2].y = cur.y; anchors[3] = o; }
            else if (di == 2) { anchors[3].x = cur.x; anchors[3].y = o.y; anchors[1].x = o.x; anchors[1].y = cur.y; anchors[0] = o; }
            else if (di == 3) { anchors[2].x = cur.x; anchors[2].y = o.y; anchors[0].x = o.x; anchors[0].y = cur.y; anchors[1] = o; }
          } else {
            curves[s_dragCurveIdx].anchors[s_dragAnchorIdx] = npos;
          }
        }
      }
    }
    v.needsUpdate = true;
  }
}

// (#2855) 控制点拖拽合并: 拖动中的锚点吸附到另一控制点(或自身另一
// 控制点)上持续停留 kCtrlPtMergeHoldSec 秒 → 自动合并(两曲线并一/
// 两线框并一/自合并拓扑变换), 合并后控制点结构已变 → 终止本次拖拽
static void pmCtrlPtMergeTick(ViewerState &v, bool lmbDown, double curTime) {
  static int s_mergeTgtCurve = -1, s_mergeTgtAnchor = -1;
  static double s_mergeHoldStart = 0.0;
  if (g_overlay.isDraggingPoint && lmbDown && s_dragCurveIdx >= 0) {
    auto &curves = g_overlay.currentCurves();
    if (s_dragCurveIdx < (int)curves.size()) {
      // 编辑器作用域(#2778口径): 源/目标曲线均须"已选中且未锁定"线框层
      std::vector<uint8_t> scopeMask;
      const std::vector<uint8_t> *scope = nullptr;
      bool srcInScope = true;   // 看图模式恒true
      if (editor::isEditorActive()) {
        editor::editorCurveScopeMask(s_dragCurveIdx, scopeMask); // 掩码仍填充
        srcInScope = s_dragCurveIdx < (int)scopeMask.size() &&
                     scopeMask[s_dragCurveIdx];
        if (srcInScope)
          scope = &scopeMask;   // 源不在作用域: 整体不合并
      }
      // 最近有效合并目标(排除拖动锚点自身): 两开曲线=首/尾端点相吸;
      // 两闭线框=任意锚点; 开闭混合不合并
      int tc = -1, ta = -1;
      if (srcInScope) {
        const auto &src = curves[s_dragCurveIdx];
        const float mx = (float)v.lastMouseX, my = (float)v.lastMouseY;
        const float r2 = g_config.bezierHandleRadius * g_config.bezierHandleRadius;
        float best = r2;
        float dispW = v.baseW * v.scale;
        float dispH = v.baseH * v.scale;
        float cx = v.screenW * 0.5f + v.offsetX;
        float cy = v.screenH * 0.5f + v.offsetY;
        bool flipH = editor::editorOverlayFlipH();
        for (size_t ci = 0; ci < curves.size(); ci++) {
          if (scope && (ci >= scope->size() || !(*scope)[ci]))
            continue;   // 目标层未选中/锁定: 不参与
          const bool self = (int)ci == s_dragCurveIdx;
          const auto &cand = curves[ci];
          for (size_t ai = 0; ai < cand.anchors.size(); ai++) {
            if (self && (int)ai == s_dragAnchorIdx)
              continue;   // 排除拖动锚点自身
            if (!self) {
              if (cand.open != src.open)
                continue;   // 开闭混合不合并
              if (src.open &&
                  (s_dragAnchorIdx != 0 &&
                   s_dragAnchorIdx != (int)src.anchors.size() - 1))
                continue;   // 开曲线: 拖动点须首/尾端点
              if (src.open && ai != 0 && ai != cand.anchors.size() - 1)
                continue;   // 开曲线: 目标点须首/尾端点
            }
            ImVec2 sp = normalizedToScreen(cand.anchors[ai], cx, cy, dispW,
                                           dispH, editor::editorOverlayRotDeg(), flipH);
            float dx = sp.x - mx, dy = sp.y - my;
            float d2 = dx * dx + dy * dy;
            if (d2 < best) {
              best = d2;
              tc = (int)ci;
              ta = (int)ai;
            }
          }
        }
      }
      if (tc >= 0) {
        if (tc != s_mergeTgtCurve || ta != s_mergeTgtAnchor) {
          s_mergeTgtCurve = tc;   // 目标变更: 计时重置
          s_mergeTgtAnchor = ta;
          s_mergeHoldStart = curTime;
          if (!s_mergeHintShown) {
            v.showToast(_("停留1秒合并控制点"));
            s_mergeHintShown = true;
          }
        }
        g_overlay.mergeHoverCurveIdx = tc;
        g_overlay.mergeHoverAnchorIdx = ta;
        g_overlay.mergeHoldProgress = (float)std::min(
            (curTime - s_mergeHoldStart) / kCtrlPtMergeHoldSec, 1.0);
        v.needsUpdate = true;
        if (curTime - s_mergeHoldStart >= kCtrlPtMergeHoldSec) {
          // 触发合并(按住中自动发生): 编辑器=层=权威+统一历史; 看图=
          // 按下沿快照覆盖(拖动+合并=单步撤销)
          int r = editor::isEditorActive()
                      ? editor::editorMergeControlPoints(
                            s_dragCurveIdx, s_dragAnchorIdx, tc, ta)
                      : g_overlay.mergeControlPoints(s_dragCurveIdx,
                                                     s_dragAnchorIdx, tc, ta);
          if (r == 1)
            v.showToast(_("曲线已合并"));
          else if (r == 2)
            v.showToast(_("线框已合并"));
          else if (r == 3)
            v.showToast(_("控制点已合并"));
          else if (r == 4)
            v.showToast(_("曲线已删除"));
          else if (r == -2)
            v.showToast(_("该图层已锁定，无法合并"));
          // 拖拽终止(编辑器路径syncOverlayFromCurveLayers已复位overlay
          // 交互状态, 此处补复位input_handler静态)
          g_overlay.isDraggingPoint = false;
          g_overlay.dragCurveIdx = -1;
          g_overlay.dragAnchorIdx = -1;
          s_dragCurveIdx = -1;
          s_dragAnchorIdx = -1;
          s_dragWholeCurve = false;
          s_lmbAnchorLongArm = false;
          g_overlay.anchorLongPressProgress = 0.0f;
          clearHoleFollowSet();   // (#2879) 曲线结构已变: 挖孔跟随集失效
          s_mergeTgtCurve = -1;
          s_mergeTgtAnchor = -1;
          s_mergeHoldStart = 0.0;
          g_overlay.mergeHoverCurveIdx = -1;
          g_overlay.mergeHoverAnchorIdx = -1;
          g_overlay.mergeHoldProgress = 0.0f;
          v.needsUpdate = true;
        }
      } else {
        s_mergeTgtCurve = -1;   // 无有效目标: 状态复位
        s_mergeTgtAnchor = -1;
        s_mergeHoldStart = 0.0;
        if (g_overlay.mergeHoverCurveIdx != -1) {
          g_overlay.mergeHoverCurveIdx = -1;
          g_overlay.mergeHoverAnchorIdx = -1;
          g_overlay.mergeHoldProgress = 0.0f;
          v.needsUpdate = true;
        }
      }
    }
  } else if (s_mergeTgtCurve != -1 || g_overlay.mergeHoverCurveIdx != -1) {
    // 拖拽结束/未拖点: 复位合并悬停状态
    s_mergeTgtCurve = -1;
    s_mergeTgtAnchor = -1;
    s_mergeHoldStart = 0.0;
    g_overlay.mergeHoverCurveIdx = -1;
    g_overlay.mergeHoverAnchorIdx = -1;
    g_overlay.mergeHoldProgress = 0.0f;
  }
}

// 天际线拖动更新 (#2131): 鼠标位置反算图片v → 直接写 weather 参数(转手动);
// 越界仅clamp到[0,1], 线框编辑外拖出图片边缘也不失效
static void pmSkyLineDragUpdate(ViewerState &v, bool lmbDown) {
  if (g_overlay.skyLineDragging && lmbDown && v.dimsLoaded) {
    float dispW = v.baseW * v.scale;
    float dispH = v.baseH * v.scale;
    float cx = v.screenW * 0.5f + v.offsetX;
    float cy = v.screenH * 0.5f + v.offsetY;
    ImVec2 npos =
        screenToNormalized(ImVec2((float)v.lastMouseX, (float)v.lastMouseY), cx,
                           cy, dispW, dispH, editor::editorOverlayRotDeg(), false);
    float hv = std::clamp(npos.y, 0.0f, 1.0f);
    weather::mutateParams([hv](weather::Params& p) { p.horizonV = hv; });
    v.needsUpdate = true;
  }
}

// 更新悬停状态（线框可见时）。全帧率扫锚点在 uncapped FPS 下很贵；
// 限到 ~120Hz，且仅在 hover 索引变化时置 needsUpdate。
// 天际线悬停 (#2131): 控制点未命中时检测浅蓝横线 (仅非编辑器模式)
static void pmHoverScan(ViewerState &v, const POINT &cursorPos,
                        bool lmbDown, double curTime) {
  if (!lmbDown && v.dimsLoaded && g_overlay.visible) {
    static double s_lastHoverScan = -1e9;
    static float s_hoverScanX = 1e30f, s_hoverScanY = 1e30f;
    const float mx = (float)v.lastMouseX;
    const float my = (float)v.lastMouseY;
    const bool moved =
        (std::fabs(mx - s_hoverScanX) > 0.5f) ||
        (std::fabs(my - s_hoverScanY) > 0.5f);
    if (moved || (curTime - s_lastHoverScan) >= (1.0 / 120.0)) {
      s_lastHoverScan = curTime;
      s_hoverScanX = mx;
      s_hoverScanY = my;
      float dispW = v.baseW * v.scale;
      float dispH = v.baseH * v.scale;
      float cx = v.screenW * 0.5f + v.offsetX;
      float cy = v.screenH * 0.5f + v.offsetY;
      int ci = -1, ai = -1;
      int prevCi = g_overlay.hoverCurveIdx;
      int prevAi = g_overlay.hoverAnchorIdx;
      if (findNearestAnchor(mx, my, cx, cy, dispW, dispH, editor::editorOverlayRotDeg(),
                            g_config.bezierHandleRadius, ci, ai,
                            editor::editorOverlayFlipH())) {
        g_overlay.hoverCurveIdx = ci;
        g_overlay.hoverAnchorIdx = ai;
      } else {
        g_overlay.hoverCurveIdx = -1;
        g_overlay.hoverAnchorIdx = -1;
      }
      if (g_overlay.hoverCurveIdx != prevCi ||
          g_overlay.hoverAnchorIdx != prevAi)
        v.needsUpdate = true;

      // 控制点悬浮提示 (#2838): 已由事件驱动 toast 改为状态驱动 hover —
      // 渲染层 drawCurveAnchorHoverTip 依据此处维护的 hover 状态在鼠标旁
      // 持续绘制, 离开即隐/再入自动重显, 操作进行中(按键/拖拽/绘制)隐藏
      // (#2632), 不再占用 toast 通道

      bool prevSky = g_overlay.skyLineHover;
      g_overlay.skyLineHover =
          g_overlay.hoverCurveIdx < 0 && !editor::isEditorActive() &&
          pmSkyLineDist(v, cursorPos, nullptr, nullptr, nullptr,
                        nullptr) <= 8.0f;
      if (g_overlay.skyLineHover != prevSky)
        v.needsUpdate = true;
      if (g_overlay.skyLineHover && !prevSky) {
        g_viewer.showToast(_("拖动调节天际线"));  // 再入显示#2621, 时长随全局设置
      }
    }
  }
}

// LMB 释放: 渐变应用 / 编辑器曲线绘制finalize(含非Curve残留清除) /
// 锚点拖拽收尾(统一历史+持久化) / 天际线释放 / 图片拖拽释放收尾
static void pmLmbRelease(ViewerState &v, const POINT &cursorPos,
                         bool lmbDown) {
  if (!lmbDown && v.lmbWasDown) {
    // (#2820/#14009-3) Shift+左键矢量渐变填充拖拽: 释放应用渐变(两点=控制点)
    if (editor::editorVectorGradientDragActive()) {
      editor::editorVectorGradientRelease();
      v.needsUpdate = true;
    }
    // 编辑器模式: LMB释放完成曲线绘制 (复用公共函数)
    // 注意: 即使当前工具不是Curve(例如右键功能临时覆盖currentTool后切回),
    // 只要g_overlay.isDrawing残留为true就必须清除, 防止下次LMB按下误入画曲线模式
    if (g_overlay.isDrawing && editor::isEditorActive()) {
      if (editor::editorCtx().currentTool == editor::Tool::Curve) {
        finalizeOverlayDrawing(v, 0.5, (float)cursorPos.x, (float)cursorPos.y); // LMB无精确按下时间, 用保守值
      } else {
        // 当前工具不是Curve: 曲线绘制不可能真正发生, 仅清除残留状态
        g_overlay.isDrawing = false;
        g_overlay.drawPoints.clear();
        v.needsUpdate = true;
      }
    }
    if (g_overlay.isDraggingPoint || g_overlay.isDraggingCurve) {
      // 编辑器模式: 控制点拖拽结束 → 置pending统一历史
      // (editor_ui的per-frame curve-layer sync回写图层锚点+mask重建后push,
      //  保证undo快照中overlayCurves与curveAnchors一致)
      // 注: 不能在此直接pushHistorySnapshot — 此时图层锚点尚未同步, 快照会不一致
      if (editor::isEditorActive())
        editor::editorNotifyCurveModifiedForHistory();
      g_overlay.isDraggingPoint = false;
      g_overlay.isDraggingCurve = false;
      g_overlay.dragCurveIdx = -1;
      g_overlay.dragAnchorIdx = -1;
      s_dragCurveIdx = -1;
      s_dragAnchorIdx = -1;
      s_dragWholeCurve = false;
      s_lmbAnchorLongArm = false;
      g_overlay.anchorLongPressProgress = 0.0f;
      clearHoleFollowSet();   // (#2879) 拖拽手势结束: 挖孔跟随集失效
      g_overlay.save(g_overlay.currentImage);
      v.needsUpdate = true;
    }
    // 天际线拖拽释放 (#2131): 参数由 weather autoSaveIfChanged 持久化
    if (g_overlay.skyLineDragging) {
      g_overlay.skyLineDragging = false;
      v.needsUpdate = true;
    }
    if (v.isDragging)
      v.isDragging = false;
  }
}

// 广播鼠标事件到插件（event_type: 2=move, 3=mouse_down, 4=mouse_up）
// 全键(L/M/R)+移动(变化帧)
static void pmPluginEventBroadcast(ViewerState &v, bool rmbDown, bool lmbDown) {
  {
    static bool s_lastLmb = false;
    static bool s_lastMmb = false;
    static bool s_lastRmb = false;
    static float s_lastBcastX = -1e9f, s_lastBcastY = -1e9f;
    int mods = getCurrentMods();
    bool mmbDown = inBtn(VK_MBUTTON);
    if (lmbDown != s_lastLmb) {
      if (lmbDown) {
        plugins().broadcastInputEvent(3, 0 /*LMB*/, (int)v.lastMouseX,
                                      (int)v.lastMouseY, mods);
      } else {
        plugins().broadcastInputEvent(4, 0 /*LMB*/,
                                      (int)v.lastMouseX, (int)v.lastMouseY, mods);
      }
      s_lastLmb = lmbDown;
    }
    if (mmbDown != s_lastMmb) {
      plugins().broadcastInputEvent(mmbDown ? 3 : 4, 1 /*MMB*/,
                                    (int)v.lastMouseX, (int)v.lastMouseY, mods);
      s_lastMmb = mmbDown;
    }
    if (rmbDown != s_lastRmb) {
      plugins().broadcastInputEvent(rmbDown ? 3 : 4, 2 /*RMB*/,
                                    (int)v.lastMouseX, (int)v.lastMouseY, mods);
      s_lastRmb = rmbDown;
    }
    if (v.lastMouseX != s_lastBcastX || v.lastMouseY != s_lastBcastY) {
      plugins().broadcastInputEvent(2 /*move*/, 0, (int)v.lastMouseX,
                                    (int)v.lastMouseY, mods);
      s_lastBcastX = (float)v.lastMouseX;
      s_lastBcastY = (float)v.lastMouseY;
    }
  }
}

static void processMouse(double curTime, bool wasSettingsOpen,
                         const CursorTrackState &track) {
  auto &v = g_viewer;
  const POINT &cursorPos = track.cursorPos;
  const bool onImg = track.onImg;
  const bool mouseOnOurWindow = track.mouseOnOurWindow;
  const bool settingsActive = track.settingsActive;
  const double mouseMoveDist = track.mouseMoveDist;
  (void)wasSettingsOpen;
  bool particlePanelOpen =
      (particles::g_particleUI && particles::g_particleUI->isPanelOpen());

  // 前半子函数族(#3168项11第二片纯搬运): 守卫/按钮/热区按域拆分,
  // 返回true=本帧拦截(原块内return语义); toast命中框供拖动推进冻结用
  bool onToastBox = false;
  if (pmLmbToastHoverGuard(v, cursorPos, onToastBox)) return;
  if (pmEmitIconDragTick(v, cursorPos, particlePanelOpen)) return;
  if (pmWallpaperGuard(v, onImg)) return;
  pmPanelCloseReset(v);
  if (pmSettingsModalGuard(v, cursorPos)) return;
  if (pmPhysicsPanelGuard(v, cursorPos)) return;
  if (pmImGuiPopupGuard(v, onImg)) return;
  if (pmHotreloadGuard(v, cursorPos, onImg)) return;
  pmFastExitHover(v, cursorPos, onImg, mouseOnOurWindow, settingsActive,
                  mouseMoveDist);
  if (pmOffWindowGuard(v, mouseOnOurWindow)) return;
  pmHiddenRestore(v, cursorPos);
  if (pmInfoBarCloseMinButtons(v, cursorPos)) return;
  if (pmImgCornerButtons(v, cursorPos)) return;
  if (pmCornerAboutBadge(v, cursorPos)) return;
  if (pmInfoBarTextHotspots(v, cursorPos)) return;
  pmDragAdvance(v, cursorPos, onToastBox);

  // 后半子函数族(#3168项11第二片纯搬运): RMB/LMB交互按域拆分;
  // 跨块共享static已提升文件级(见上方声明区)
  bool rmbDown = inBtn(VK_RBUTTON);
  bool rmbOnEditorPanel = pmRmbOnEditorPanel(cursorPos);
  pmRmbGradPressEdge(v, cursorPos, rmbDown, rmbOnEditorPanel, curTime);
  pmRmbCtrlPtRotate(v, cursorPos, rmbDown, rmbOnEditorPanel, curTime);
  // 编辑器模式: 右键功能是编辑工具(非Curve)时, 跳过所有画布右键交互(曲线绘制/戳刺/菜单)
  // 右键编辑功能由editor_ui.cpp的handleCanvasInteraction处理(rmb→lmb映射)
  // 控制点旋转进行中不置位(保住s_rmbWasDown翻转, 释放逻辑正常)
  // (#14072-7) 右键在控制点上: 控制点右键菜单优先(不跳过, 纯单击弹菜单)
  // (#14072-5) Shift+右键渐变拖拽中: 不跳过(释放分支需应用渐变)
  if (editor::isEditorActive() && editor::editorRightClickIsEditTool() &&
      !s_rmbRotCurve && !s_rmbOnControlPoint &&
      !editor::editorVectorGradientDragActive())
    rmbOnEditorPanel = true; // 复用rmbOnEditorPanel标志跳过所有右键逻辑
  pmRmbFbxOrbit(v, cursorPos, rmbDown, rmbOnEditorPanel, curTime);
  pmRmbVrPan(v, cursorPos, rmbDown, rmbOnEditorPanel, curTime);
  pmRmbPlaceRot(v, cursorPos, rmbDown, rmbOnEditorPanel, particlePanelOpen,
                curTime);
  pmRmbSkyRotate(v, cursorPos, rmbDown, rmbOnEditorPanel, curTime);
  pmAstroHover(v, cursorPos, rmbOnEditorPanel);
  pmRmbMainChain(v, cursorPos, rmbDown, rmbOnEditorPanel, curTime);
  // 面板内右键: 更新状态但不触发任何画布右键逻辑
  s_rmbWasDown = rmbDown && !rmbOnEditorPanel;

  bool mouseOnPanel = false, mouseOnPopup = false;
  pmVideoPanelHit(v, cursorPos, mouseOnPanel, mouseOnPopup);
  bool lmbDown = inBtn(VK_LBUTTON);
  pmEdgePickTick(cursorPos, lmbDown);
  // #10830: LMB按下沿的插件capture消费判定(位置相关 — 带rect的capture
  // 只在矩形内消费, 如block-ai棋盘矩形) → 按下点被消费=本轮按下归插件:
  // 不启动图片拖拽/锚点/天际线等左键交互(棋盘内禁用拖图)。
  if (lmbDown && !v.lmbWasDown) {
    s_lmbPressCaptured = plugins().queryMouseCapturedAt(
        0, (int)cursorPos.x, (int)cursorPos.y);
  } else if (!lmbDown) {
    s_lmbPressCaptured = false;
  }
  // (#2493) 信息栏条带=UI区: bar可见时其矩形内的左键不启动图片拖拽。
  // 无GPU VM(逐像素alpha窗口)上, 全屏适配套图时信息栏区与图片区重叠,
  // 点击信息栏非交互区曾落入图片按下沿→启动拖拽→交互呈现队列重启
  // →信息栏(UI层)闪烁; 且从bar起手拖图本就是误交互。
  bool onInfoBarStrip = v.infoBarVisible && !editor::isEditorActive() &&
                        cursorPos.y >= 0 && cursorPos.y <= (long)g_infoBarH &&
                        cursorPos.x >= 0 && cursorPos.x <= (long)v.screenW;
  if (pmPanelAreaIntercept(v, cursorPos, lmbDown, curTime, mouseOnPanel,
                           mouseOnPopup))
    return;
  if (pmPluginWindowGuard(v, cursorPos, lmbDown)) return;
  if (pmLmbPressInteractions(v, cursorPos, lmbDown, particlePanelOpen,
                             onInfoBarStrip, curTime))
    return;
  // 左键长按不切换速退模式(易误触发); 速退入口仅快捷键(resident_mode,
  // 默认Shift+Q)与信息栏"速退"按钮两个。
  pmAnchorDragUpdate(v, lmbDown, curTime);
  pmCtrlPtMergeTick(v, lmbDown, curTime);
  pmSkyLineDragUpdate(v, lmbDown);
  // LMB 曲线绘制采样 (编辑器模式 + Curve工具)
  // 注意: 严格检查currentTool==Curve, 防止右键功能切换工具后(临时覆盖currentTool)
  // 左键按住期间误把普通工具操作当成曲线绘制采样
  if (lmbDown && v.lmbWasDown && g_overlay.isDrawing && editor::isEditorActive() &&
      editor::editorCtx().currentTool == editor::Tool::Curve) {
    sampleDrawPoint((float)v.lastMouseX, (float)v.lastMouseY);
    v.needsUpdate = true;
  }
  pmHoverScan(v, cursorPos, lmbDown, curTime);
  pmLmbRelease(v, cursorPos, lmbDown);
  pmPluginEventBroadcast(v, rmbDown, lmbDown);
  v.lmbWasDown = lmbDown;
}

void processRawInput() { processRawInputImpl(); }

// ============================================================================
// 速退模式公共接口实现
// ============================================================================
void applyResidentMode(bool enabled) {
  auto &v = g_viewer;
  v.residentMode = enabled;
#ifdef _WIN32
  setResidentMode(enabled);
#endif
}

// "允许多开"立即生效公共实现（信息栏开关/设置窗口复选框共用）：
// 开=即刻转驻留(速退关)，与新实例驻留启动互不击杀；关=严格单实例，
// 立即终止其他同路径实例（壁纸/截屏/插件忙碌受保护）。调用方写config+保存
void applyMultiInstanceMode(bool on) {
  if (on) {
    // 与新实例启动语义一致（多开→驻留启动，互不击杀）：本实例即刻驻留
    if (!g_viewer.residentMode) applyResidentMode(true);
  } else {
#ifdef _WIN32
    // 严格单实例（保留新的关闭老的）：立即终止其他同路径实例；
    // 壁纸/截屏/插件忙碌实例仍受保护不受影响（本进程pid在函数内排除）
    killExistingInstance(true);
#endif
  }
}

void toggleOverlayWithResident() {
  auto &v = g_viewer;
  // 风主令: 视频模式禁止进入线框编辑 (退出方向不限)
  if (v.isVideo && !g_overlay.visible) {
    v.showToast(_("视频模式禁止切换线框编辑"));
    return;
  }
  // 3D模型查看模式(fbx)不需要特效支持 — 线框是布料/天空/水波特效的
  // 编辑基础, 同视频模式禁止进入 (退出方向不限, #2636)
  if ((v.fbxPlayer.isLoaded() || v.pendingFbxLoad) && !g_overlay.visible) {
    v.showToast(_("3D模型模式禁止切换线框编辑"));
    return;
  }
  g_overlay.toggleVisible();
  if (g_overlay.visible) {
    // 进入线框编辑：保存当前速退状态，临时启用驻留(速退关闭)
    v.savedResidentMode = v.residentMode;
    if (!v.residentMode) {
      applyResidentMode(true);
    }
  } else {
    // 退出线框编辑：恢复之前的速退状态
    if (v.residentMode != v.savedResidentMode) {
      applyResidentMode(v.savedResidentMode);
    }
  }
  if (g_overlay.visible)
    v.showToast(_("按住右键画线框"));
  v.needsUpdate = true;
}

void toggleResidentMode() {
  auto &v = g_viewer;
  // 音乐模式下不允许关闭速退（驻留是音乐播放的基础）
  if (v.isMusic && v.residentMode) {
    v.showToast(_("音乐模式禁止速退"));
    return;
  }
  applyResidentMode(!v.residentMode);
  // residentMode=true → 速退关闭；residentMode=false → 速退开启
  // 持久化到 fcc.json: residentMode=true → defaultResidentMode=false; 反之亦然
  g_config.defaultResidentMode = !v.residentMode;
  settingsSave();
  v.showToast(v.residentMode ? _("速退模式: 关") : _("速退模式：鼠标离图即退出"));
  v.needsUpdate = true;
}

// ============================================================================
// (#2946) 图片拖拽沿函数化 + RPC合成拖拽队列(取证通道)
// processMouse真实路径与 debug-server lua 合成拖拽共用同一实现(统一流程,
// 无格式特判)。键鼠禁令下物理光标无法程序化移动: 合成请求排队, 由主线程
// 本帧消费 → 与真实输入同线程同时序; 同时把注入坐标喂给渲染段拖拽即时重算
// (renderer.cpp #2703块), 两侧同公式同数据源。
// ============================================================================
static std::atomic<int> s_synthDrag{0};  // 0=无请求 1=按下沿 2=移动 3=松开沿
static double s_synthX = 0.0, s_synthY = 0.0;

void fccDragBeginAt(double x, double y) {
  auto &v = g_viewer;
  v.isDragging = true;
  v.hasDragged = false;
  v.mouseDownTime = platformGetTime();
  v.dragStartX = x;
  v.dragStartY = y;
  v.dragOffX = v.offsetX;
  v.dragOffY = v.offsetY;
}

void fccDragMoveTo(double x, double y) {
  auto &v = g_viewer;
  double dx = x - v.dragStartX;
  double dy = y - v.dragStartY;
  if (std::abs(dx) > g_config.dragThreshold ||
      std::abs(dy) > g_config.dragThreshold) {
    if (!v.hasDragged) breakDisplayMode();  // 首次拖动: 退出全屏/原始尺寸模式
    v.hasDragged = true;
    v.needsUpdate = true;
  }
  v.offsetX = (float)(v.dragOffX + (float)dx);
  v.offsetY = (float)(v.dragOffY + (float)dy);
  v.targetOffsetX = v.offsetX;
  v.targetOffsetY = v.offsetY;
  extern double g_dragMouseT;
  g_dragMouseT = platformGetTime();
}

void fccRequestSynthDrag(int phase, double x, double y) {
  s_synthX = x;
  s_synthY = y;
  s_synthDrag.store(phase, std::memory_order_release);
}

static void consumeSynthDrag() {
  const int ph = s_synthDrag.exchange(0, std::memory_order_acq_rel);
  if (ph == 0) return;
  extern void fccSetDragCursorInject(bool active, float x, float y);
  auto &v = g_viewer;
  if (ph == 1) {
    fccDragBeginAt(s_synthX, s_synthY);
    fccSetDragCursorInject(true, (float)s_synthX, (float)s_synthY);
  } else if (ph == 2) {
    v.isDragging = true;              // (#2946) 手势持续断言(等效真实按住;
                                       // 真实释放沿/看门狗被外部输入打断时不
                                       // 中断合成轨迹, 取证会话稳定)
    v.mouseDownTime = platformGetTime();  // 防看门狗复位(同真实按住期)
    fccDragMoveTo(s_synthX, s_synthY);
    fccSetDragCursorInject(true, (float)s_synthX, (float)s_synthY);
    v.needsUpdate = true;
  } else {
    v.isDragging = false;
    fccSetDragCursorInject(false, 0.0f, 0.0f);
    v.needsUpdate = true;
  }
}

void processWin32Input(double curTime, Win32InputBreakdown *out) {
  // 在processKeyboard之前记录设置窗口/物理参数窗口状态
  // 因为processKeyboard可能关闭设置窗口，processMouse不应该在同一帧因设置刚关闭而退出
  bool wasSettingsOpen =
      isSettingsOpen() || isPhysicsParamsOpen() || isCurvePhysicsOpen() ||
      isAssocPromptOpen() || crashrep::isCrashReportWindowOpen();

  double t0 = platformGetTime();
  processKeyboard(curTime);
  inputClearEdges(); // 边缘已在本帧分发完毕
  double t1 = platformGetTime();

  CursorTrackState track{};
  bool doButtons = trackCursor(curTime, wasSettingsOpen, track);
  consumeSynthDrag();  // (#2946) RPC合成拖拽请求消费(与真实输入同线程同帧序)
  double t2 = platformGetTime();

  if (doButtons)
    processMouse(curTime, wasSettingsOpen, track);
  double t3 = platformGetTime();

  // displayMode 0（当前尺寸）时：持续追踪用户的缩放和偏移，
  // 这样三态循环回到"当前尺寸"时恢复的是最新位置
  {
    auto &v = g_viewer;
    if (v.displayMode == 0) {
      v.savedScale = v.scale;
      v.savedOffsetX = v.offsetX;
      v.savedOffsetY = v.offsetY;
    }
  }

  if (out) {
    out->kbMouseSec = (t1 - t0) + (t3 - t2);
    out->cursorSec = t2 - t1;
  }
}

#else
void processWin32Input(double, Win32InputBreakdown *out) {
  if (out)
    *out = {};
}
#endif
