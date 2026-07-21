// ============================================================================
// fcc — DX11 + DirectComposition 透明窗口入口
// 全 GPU 管线：D3D11 渲染 → SwapChain → DirectComposition → DWM
// 零 CPU 像素回读（测试模式用 staging texture 回读）
// ============================================================================
#include "backward.hpp"

#include "config.h"
#include "curve.h"
#include "image_list.h"
#include "softbody.h"
#include "softbody_render.h"
#include "viewer.h"

#include "file_association.h"
#include "gl_helpers.h" // g_pixelBuffer, g_fboW, g_fboH, ensureFBO, initFBOFuncs
#include "i18n.h"
#include "fcc_jpg.h"
#include "fcc_version.h"
#include "image_ops.h"
#include "image_save.h"
#include "input_handler.h"
#include "keybind_system.h"
#include "log.h"
#include "platform_time.h"
#include "preloader.h"
#include "render_backend.h"
#include "renderer.h"
#include "settings_ui.h"
#include "test_runner.h"
#include "texture_cache.h"
#include "font_registry.h"
#include "particle/particle_demo.h"

#ifdef _WIN32
#include "dx11_context.h"
#include "platform_win32.h"
#include <windowsx.h>
#endif

// DX11 纹理管理接口（定义在 render_backend_dx11.cpp 中）
extern "C" void *dx11GetTextureSRV(uint32_t handle);
extern "C" uint32_t dx11CreateTexture(const uint8_t *rgba, int w, int h);
extern "C" void dx11DestroyTexture(uint32_t handle);
extern "C" void dx11UpdateTexture(uint32_t handle, const uint8_t *rgba, int w, int h);
// 全屏alpha blend叠加（定义在 render_backend_dx11.cpp 中）
void dx11DrawFullscreen(uint32_t texId, bool alphaBlend);
// OpenGL函数加载器初始化（定义在 imgui_impl_opengl3.cpp 中）
extern "C" int imgl3wInit(void);

#define IMGUI_DEFINE_MATH_OPERATORS
#include "imgui.h"
#include "imgui_freetype.h"

#include "imgui_impl_dx11.h"
#include "imgui_impl_win32.h"

#ifndef GLFW_INCLUDE_NONE
#define GLFW_INCLUDE_NONE
#endif
#include <GLFW/glfw3.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <io.h>
#include <iostream>
#include <string>
#include <set>
#include <thread>

#include "argparse.hpp"

namespace fs = std::filesystem;

// 全局查看器状态
ViewerState g_viewer;

// 字体注册表全局变量（定义在font_registry.cpp中）
// g_fontFamilies, g_lyricsDisplayHeight, getLyricsFont 均在 font_registry.cpp

#include "media_api.h"
#include "plugins/plugin_host.h"

// DX11 后端实例（g_mesh 定义在 renderer.cpp 中）
extern HWND g_hwnd;

// Win32 ImGui 后端需要的外部函数声明
extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND, UINT, WPARAM,
                                                             LPARAM);

// ImGui Win32 需要的 time 函数
double platformGetTime() {
  static LARGE_INTEGER freq = {};
  static LARGE_INTEGER start = {};
  if (freq.QuadPart == 0) {
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&start);
  }
  LARGE_INTEGER now;
  QueryPerformanceCounter(&now);
  return (double)(now.QuadPart - start.QuadPart) / (double)freq.QuadPart;
}

// 检查屏幕坐标点是否在交互区域内
static bool isPointInteractive(POINT screenPt) {
    extern HRGN getInteractiveRgn();
    HRGN rgn = getInteractiveRgn();
    if (!rgn) return false;
    POINT pt = screenPt;
    ScreenToClient(g_hwnd, &pt);
    return PtInRegion(rgn, pt.x, pt.y) != FALSE;
}

// 全局函数: 供input_handler调用 — 判断屏幕坐标是否在交互区域内
extern "C" bool fccIsPointInteractive(int screenX, int screenY) {
    return isPointInteractive({screenX, screenY});
}

// 将鼠标滚轮消息转发给鼠标下方的窗口(桌面)
static void forwardWheelToDesktop(HWND hWnd, WPARAM wParam, LPARAM lParam) {
    // WM_MOUSEWHEEL的lParam是屏幕坐标
    POINT pt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
    // 枚举顶层窗口找到鼠标下方非本窗口的窗口
    struct EnumData { POINT pt; HWND result; HWND skip; };
    EnumData data = { pt, nullptr, hWnd };
    EnumWindows([](HWND hw, LPARAM lp) -> BOOL {
        EnumData* d = (EnumData*)lp;
        if (hw == d->skip) return TRUE;
        if (!IsWindowVisible(hw)) return TRUE;
        RECT rc;
        if (!GetWindowRect(hw, &rc)) return TRUE;
        if (d->pt.x < rc.left || d->pt.x >= rc.right ||
            d->pt.y < rc.top || d->pt.y >= rc.bottom) return TRUE;
        d->result = hw;
        return FALSE;
    }, (LPARAM)&data);
    HWND target = data.result;
    if (!target) target = GetDesktopWindow();
    if (target && target != hWnd) {
        // WM_MOUSEWHEEL的wParam保持不变(键状态+delta), lParam改为目标窗口的客户区坐标
        POINT clientPt = pt;
        ScreenToClient(target, &clientPt);
        PostMessage(target, WM_MOUSEWHEEL, wParam, MAKELPARAM(clientPt.x, clientPt.y));
    }
}

// Win32 消息处理
static LRESULT WINAPI WndProc(HWND hWnd, UINT msg, WPARAM wParam,
                              LPARAM lParam) {
  // WM_NCHITTEST: 控制鼠标穿透
  if (msg == WM_NCHITTEST) {
    extern HRGN getInteractiveRgn();
    bool forceClient = isContextMenuOpen() || g_viewer.isDragging ||
                       isSettingsOpen() || isPhysicsParamsOpen() || isCurvePhysicsOpen();
    if (forceClient)
      return HTCLIENT;
    HRGN rgn = getInteractiveRgn();
    if (rgn) {
      POINT pt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
      ScreenToClient(hWnd, &pt);
      if (PtInRegion(rgn, pt.x, pt.y))
        return HTCLIENT;
    }
    return HTTRANSPARENT;
  }

  // 鼠标穿透: 交互区域外的鼠标消息直接转发给桌面
  // HTTRANSPARENT对WS_POPUP+NOREDIRECTIONBITMAP窗口不够可靠
  // 需要主动转发: 鼠标点击、滚轮在交互区域外时, SendMessage给桌面
  if (msg == WM_LBUTTONDOWN || msg == WM_LBUTTONUP ||
      msg == WM_RBUTTONDOWN || msg == WM_RBUTTONUP ||
      msg == WM_MBUTTONDOWN || msg == WM_MBUTTONUP ||
      msg == WM_MOUSEWHEEL || msg == WM_MOUSEHWHEEL) {
    bool forceClient = isContextMenuOpen() || g_viewer.isDragging ||
                       isSettingsOpen() || isPhysicsParamsOpen() || isCurvePhysicsOpen();
    // 获取屏幕坐标
    // WM_MOUSEWHEEL的lParam是屏幕坐标; 其他鼠标消息的lParam是客户区坐标
    POINT screenPt;
    if (msg == WM_MOUSEWHEEL || msg == WM_MOUSEHWHEEL) {
      screenPt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
    } else {
      screenPt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
      ClientToScreen(hWnd, &screenPt);
    }
    if (!forceClient && !isPointInteractive(screenPt)) {
      // 找到鼠标下方的窗口(跳过本窗口)
      struct EnumData { POINT pt; HWND result; HWND skip; };
      EnumData ed = { screenPt, nullptr, hWnd };
      EnumWindows([](HWND hw, LPARAM lp) -> BOOL {
        EnumData* d = (EnumData*)lp;
        if (hw == d->skip) return TRUE;
        if (!IsWindowVisible(hw)) return TRUE;
        RECT rc;
        if (!GetWindowRect(hw, &rc)) return TRUE;
        if (d->pt.x < rc.left || d->pt.x >= rc.right ||
            d->pt.y < rc.top || d->pt.y >= rc.bottom) return TRUE;
        d->result = hw;
        return FALSE;
      }, (LPARAM)&ed);
      HWND target = ed.result;
      if (!target) target = GetDesktopWindow();
      if (target && target != hWnd) {
        POINT clientPt = screenPt;
        ScreenToClient(target, &clientPt);
        SendMessageW(target, msg, wParam, MAKELPARAM(clientPt.x, clientPt.y));
      }
      return 0; // 吞掉消息
    }
  }

  if (ImGui_ImplWin32_WndProcHandler(hWnd, msg, wParam, lParam))
    return true;
  switch (msg) {
  case WM_CLOSE:
    dbgPrint("[窗口] 收到WM_CLOSE\n");
    DestroyWindow(hWnd);
    return 0;
  case WM_DESTROY:
    dbgPrint("[窗口] 收到WM_DESTROY\n");
    ::PostQuitMessage(0);
    return 0;
  case WM_INPUT:
    break;
  }
  return DefWindowProc(hWnd, msg, wParam, lParam);
}

int main(int argc, char **argv) {
  backward::SignalHandling sh;

  // Vectored Exception Handler: 捕获所有线程的崩溃（包括 mpv 内部线程）
  // 在崩溃时立即写入崩溃日志（backward 的 SetUnhandledExceptionFilter
  // 只截获主线程）
  static auto s_vehHandler = [](PEXCEPTION_POINTERS ep) -> LONG {
    DWORD code = ep ? ep->ExceptionRecord->ExceptionCode : 0;
    // 只处理真正的致命异常（忽略 C++ 异常、断点等）
    if (code == 0xE06D7363 ||         // C++ exception — 已有 try-catch
        code == 0x80000003 ||         // breakpoint
        code == 0x406D1388 ||         // SetThreadName (MSVC线程命名，正常行为)
        code == DBG_PRINTEXCEPTION_C) // OutputDebugString
      return EXCEPTION_CONTINUE_SEARCH;

    char tmp[512];
    DWORD len = GetTempPathA(sizeof(tmp), tmp);
    if (len > 0) {
      char path[MAX_PATH];
      snprintf(path, sizeof(path), "%sfcc_crash.txt", tmp);
      FILE *f = fopen(path, "a");
      if (f) {
        fprintf(f, "\n!!! VEH CAUGHT CRASH !!!\n");
        fprintf(f, "ExceptionCode: 0x%08X\n", code);
        fprintf(f, "ExceptionAddress: 0x%016llX\n",
                (unsigned long long)(ep ? (uintptr_t)ep->ExceptionRecord
                                              ->ExceptionAddress
                                        : 0));
        if (code == 0xC0000005 && ep &&
            ep->ExceptionRecord->NumberParameters >= 2) {
          fprintf(
              f, "Access type: %s, Address: 0x%016llX\n",
              ep->ExceptionRecord->ExceptionInformation[0] == 0   ? "READ"
              : ep->ExceptionRecord->ExceptionInformation[0] == 1 ? "WRITE"
                                                                  : "EXECUTE",
              (unsigned long long)ep->ExceptionRecord->ExceptionInformation[1]);
        }
        fprintf(f, "Thread ID: %lu\n", GetCurrentThreadId());
        fflush(f);
        fclose(f);
      }
    }
    return EXCEPTION_CONTINUE_SEARCH; // 让 backward/WER 继续处理
  };
  AddVectoredExceptionHandler(1, (PVECTORED_EXCEPTION_HANDLER)s_vehHandler);

  // 尽早加载配置，读取 debug 开关决定是否启用日志
  {
    char exePath[MAX_PATH];
    std::string configPathStr;
    if (GetModuleFileNameA(nullptr, exePath, MAX_PATH) > 0) {
      fs::path exeDir = fs::path(exePath).parent_path();
      fs::path parentIni = exeDir.parent_path() / "fcc.ini";
      configPathStr = fs::exists(parentIni) ? parentIni.string()
                                            : (exeDir / "fcc.ini").string();
    } else {
      configPathStr = "fcc.ini";
    }
    if (!fs::exists(configPathStr))
      g_config.save(configPathStr);
    g_config.load(configPathStr);
    // 日志写到 TEMP 目录
    setDebugEnabled(g_config.debug, "");
    dbgPrint("[fcc] main 入口, argc=%d\n", argc);
    for (int i = 0; i < argc; i++)
      dbgPrint("[fcc] argv[%d]=%s\n", i, argv[i]);
  }

#if defined(NDEBUG) && defined(_DEBUG)
#define FCC_DEBUG_INFO "Debug"
#elif defined(NDEBUG)
#define FCC_DEBUG_INFO "无调试信息"
#else
#define FCC_DEBUG_INFO "带调试信息"
#endif

  // 全局启动时间戳（从main入口开始计时）
  static LARGE_INTEGER s_freq = {};
  static LARGE_INTEGER s_mainEntry = {};
  QueryPerformanceFrequency(&s_freq);
  QueryPerformanceCounter(&s_mainEntry);
  auto msSinceMainEntry = []() -> double {
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return (double)(now.QuadPart - s_mainEntry.QuadPart) * 1000.0 /
           (double)s_freq.QuadPart;
  };

#ifdef _WIN32
  // -mwindows (GUI 子系统)：无控制台窗口，Explorer 打开图片不闪黑窗。
  // CLI 模式时手动 AttachConsole 挂接父进程(cmd)的控制台使 WriteFile 可用。
  {
    bool isCli = false;
    for (int i = 1; i < argc && !isCli; i++) {
      if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help") ||
          !strncmp(argv[i], "--convert", 9)) {
        isCli = true;
      }
    }
    // Plugin subcommand mode: ONLY exact known plugin names trigger CLI console.
    // A picture path like "d:\img.png" must NOT trigger this.
    if (argc >= 2 && argv[1][0] != '-' && !strchr(argv[1], '\\') &&
        !strchr(argv[1], '/') && !strchr(argv[1], '.')) {
      isCli = true;
    }
    if (isCli) {
      // -mwindows 程序无控制台：AttachConsole 挂接父进程(cmd)控制台
      // But only if stdout/stderr are not already valid (e.g. piped or redirected)
      HANDLE hStdOut = GetStdHandle(STD_OUTPUT_HANDLE);
      DWORD ft = hStdOut ? GetFileType(hStdOut) : FILE_TYPE_UNKNOWN;
      bool stdoutValid = (ft == FILE_TYPE_CHAR || ft == FILE_TYPE_PIPE || ft == FILE_TYPE_DISK);
      if (!stdoutValid) {
        // Try to attach to parent process console (cmd.exe).
        // NEVER AllocConsole — that would pop up an ugly window for GUI usage.
        BOOL ac = AttachConsole(ATTACH_PARENT_PROCESS);
        if (ac) {
          SetConsoleOutputCP(CP_UTF8);
          HANDLE hCon = CreateFileW(L"CONOUT$", GENERIC_READ | GENERIC_WRITE,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                    OPEN_EXISTING, 0, nullptr);
          if (hCon && hCon != INVALID_HANDLE_VALUE) {
            SetStdHandle(STD_OUTPUT_HANDLE, hCon);
            SetStdHandle(STD_ERROR_HANDLE, hCon);
            int fdCon = _open_osfhandle((intptr_t)hCon, _O_TEXT);
            if (fdCon >= 0) {
              _dup2(fdCon, 1);
              _dup2(fdCon, 2);
              setCliOutput((void *)(intptr_t)fdCon);
            }
          }
        }
      }
    }
  }
#endif
  // 手动拦截 -h/--help
  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
      cliPrint(
          "fcc %s (%s) — 极简图片浏览工具\n\n"
          "用法:\n"
          "  fcc <图片路径|目录> [选项]\n"
          "  fcc python <command>     Python脚本/pip管理\n\n"
          "选项:\n"
          "  --convert <输出路径>    格式转换（无UI），扩展名决定格式\n"
          "  --quality <N>           JPEG/WebP 质量 1-100（默认95，读 ini）\n"
          "  --shot <输出.png>       截图模式\n"
          "  --auto-test             自动化测试\n"
          "  --test-all              全量测试\n"
          "  --log-positions         记录位置\n"
          "  --no-exit               不自动退出\n"
          "  -h, --help              显示帮助\n\n"
          "支持格式: PNG JPEG WebP BMP TIFF GIF TGA PCX\n",
          FCC_VERSION_STR, FCC_BUILD_TYPE);
      return 0;
    }
  }

#ifdef _WIN32
  killExistingInstance();
  auto utf8Argv = getUtf8Argv();
  int realArgc = (int)utf8Argv.size();
  std::vector<char *> argvPtrs;
  for (auto &s : utf8Argv)
    argvPtrs.push_back(s.data());
  argvPtrs.push_back(nullptr);
  argv = argvPtrs.data();
  argc = realArgc;
#endif

  // ---- Plugin subcommand dispatch ----
  // e.g. "fcc python pip install numpy" → python plugin handles it
  if (plugins().tryCommand(argc, argv)) return 0;

  // ---- argparse 命令行解析 ----
  argparse::ArgumentParser ap("fcc", "1.0", argparse::default_arguments::none);

  ap.add_argument("path")
      .help("图片路径或目录")
      .nargs('?')
      .default_value(std::string{});

  ap.add_argument("--auto-test").flag().help("自动化测试");
  ap.add_argument("--test-all").flag().help("全量测试");
  ap.add_argument("--test-drag").flag().help("拖拽测试");
  ap.add_argument("--log-positions").flag().help("记录位置");
  ap.add_argument("--shot").help("截图输出路径");
  ap.add_argument("--no-exit").flag().help("不自动退出");
  ap.add_argument("--particle").flag().help("启动时自动打开粒子面板");

  // 格式转换模式
  ap.add_argument("--convert")
      .help("格式转换目标路径（无 UI，扩展名决定格式）");
  ap.add_argument("--quality")
      .help("JPEG/WebP 质量 (1-100)")
      .scan<'i', int>()
      .default_value(0);

  try {
    ap.parse_args(argc, argv);
  } catch (const std::exception &e) {
    cliPrint("错误: %s\n", e.what());
    return 1;
  }

  std::string pathArg = ap.get<std::string>("path");
  dbgPrint("[fcc] 版本: %s 构建类型: %s 调试信息: %s 编译时间: %s %s\n",
           FCC_VERSION_STR, FCC_BUILD_TYPE, FCC_DEBUG_INFO, FCC_BUILD_DATE,
           FCC_BUILD_TIME);
  dbgPrint("[fcc] 输入=%s 索引=%d 来源=%s\n", pathArg.c_str(), 0,
           pathArg.c_str());
  bool autoTest = ap.get<bool>("--auto-test");
  bool testAll = ap.get<bool>("--test-all");
  bool testDragMode = ap.get<bool>("--test-drag");
  bool logPositions = ap.get<bool>("--log-positions");
  bool noExit = ap.get<bool>("--no-exit");
  bool shotMode = ap.is_used("--shot");
  std::string shotOut =
      ap.is_used("--shot") ? ap.get<std::string>("--shot") : "";
  bool openParticle = ap.get<bool>("--particle");

  // ---- 配置（已在 main 入口处加载，这里获取路径供热重载用） ----
  std::string configPathStr;
  {
    fs::path configPath;
    char exePath[MAX_PATH];
    if (GetModuleFileNameA(nullptr, exePath, MAX_PATH) > 0) {
      fs::path exeDir = fs::path(exePath).parent_path();
      fs::path parentIni = exeDir.parent_path() / "fcc.ini";
      configPath = fs::exists(parentIni) ? parentIni : (exeDir / "fcc.ini");
    } else
      configPath = "fcc.ini";
    configPathStr = configPath.string();
  }

  // ---- 命令行转换模式：无 UI，直接转换后退出 ----
  if (ap.is_used("--convert")) {
    std::string dstPath = ap.get<std::string>("--convert");
    int quality = ap.get<int>("--quality");
    if (pathArg.empty()) {
      printf("错误: --convert 需要指定源图片路径\n");
      return 1;
    }
    bool ok = convertImage(pathArg, dstPath, quality);
    return ok ? 0 : 1;
  }

  if (pathArg.empty()) {
    if (autoTest) {
      // auto-test模式: 生成800x600 BMP, 黑色背景 + 白色碰撞几何体(障碍物)
      // 障碍物: 横条(模拟墙壁/平台), 用于测试碰撞检测+风力效果
      std::string testDir = "D:\\work\\fcc\\temp";
      CreateDirectoryA(testDir.c_str(), nullptr);
      pathArg = testDir + "\\particle_test.bmp";
      {
        FILE* fp = fopen(pathArg.c_str(), "wb");
        if (fp) {
          int w = 800, h = 600;
          int rowSize = ((w * 3 + 3) / 4) * 4;
          uint8_t hdr[54] = {};
          hdr[0]='B'; hdr[1]='M';
          *(int*)(hdr+2)=54+rowSize*h; *(int*)(hdr+10)=54;
          *(int*)(hdr+14)=40; *(int*)(hdr+18)=w; *(int*)(hdr+22)=h;
          *(short*)(hdr+26)=1; *(short*)(hdr+28)=24;
          fwrite(hdr,1,54,fp);
          // 像素缓冲 (BGR, bottom-up for BMP)
          // BMP rows stored bottom-to-top: row 0 in file = bottom of image
          std::vector<uint8_t> img(rowSize * h, 0); // 黑色背景
          auto setPx = [&](int x, int y, uint8_t r, uint8_t g, uint8_t b) {
            if (x < 0 || x >= w || y < 0 || y >= h) return;
            // BMP: row 0 in file = bottom scanline, so flip Y
            int rowIdx = (h - 1 - y);
            img[rowIdx * rowSize + x * 3 + 0] = b;
            img[rowIdx * rowSize + x * 3 + 1] = g;
            img[rowIdx * rowSize + x * 3 + 2] = r;
          };
          auto fillRect = [&](int x0, int y0, int x1, int y1, uint8_t r, uint8_t g, uint8_t b) {
            for (int y = y0; y < y1; y++)
              for (int x = x0; x < x1; x++)
                setPx(x, y, r, g, b);
          };
          // 障碍物1: 水平白条 (中间, 模拟墙壁)
          fillRect(200, 250, 600, 270, 255, 255, 255);
          // 障碍物2: 垂直白条 (左侧偏中, 模拟柱子)
          fillRect(100, 150, 120, 450, 255, 255, 255);
          // 障碍物3: 水平白条 (下方, 模拟平台)
          fillRect(300, 400, 700, 420, 255, 255, 255);
          fwrite(img.data(), 1, rowSize * h, fp);
          fclose(fp);
        }
      }
      dbgPrint("[fcc] auto-test: 生成碰撞测试图片 %s (黑底+白色障碍物)\n", pathArg.c_str());
    } else {
      // No arguments: display embedded fcc.jpg directly from memory
      g_viewer.embeddedDisplay = true;
      pathArg = "embedded://fcc.jpg";
      dbgPrint("[fcc] 无参数启动，显示内嵌 fcc.jpg（内存解码）\n");
    }
  }

  setTestFlags(testAll, testDragMode, logPositions, noExit);
  initTestRunner(autoTest);
  // ---- 启动计时 ----
  double tStart = platformGetTime();

  // ---- 多语言 + 设置初始化（必须尽早执行，mpvPluginEnabled 等配置在此加载） ----
  I18n::instance().init();
  {
    char exePathBuf[MAX_PATH];
    GetModuleFileNameA(nullptr, exePathBuf, MAX_PATH);
    char *s = strrchr(exePathBuf, '\\');
    if (s)
      *s = '\0';
    settingsInit(exePathBuf);
  }

  // ---- MPV插件可用性检查（用于决定视频是否进入图片列表） ----
  bool mpvPluginAvailable = false;
  if (g_config.mpvPluginEnabled) {
    char exeDirBuf[MAX_PATH];
    if (GetModuleFileNameA(nullptr, exeDirBuf, MAX_PATH) > 0) {
      char *slash = strrchr(exeDirBuf, '\\');
      if (slash)
        *slash = '\0';
      std::string exeDir(exeDirBuf);
      // 检查 exe 目录、plugins 子目录
      std::string dllPath1 = exeDir + "\\fcc_mpv_plugin.dll";
      std::string dllPath2 = exeDir + "\\plugins\\fcc_mpv_plugin.dll";
      mpvPluginAvailable =
          (GetFileAttributesA(dllPath1.c_str()) != INVALID_FILE_ATTRIBUTES ||
           GetFileAttributesA(dllPath2.c_str()) != INVALID_FILE_ATTRIBUTES);
    }
  }
  ImageList::setIncludeVideos(mpvPluginAvailable);
  // 音乐文件：仅当命令行参数是音乐文件时才加入列表
  bool inputIsMusic = ImageList::isMusicFile(utf8ToPath(pathArg));
  ImageList::setIncludeMusic(mpvPluginAvailable && inputIsMusic);
  // 音乐独占模式：不添加图片/视频到列表
  // 仅当MPV可用时才启用音乐独占模式，否则会导致音乐文件无法播放却卡死
  ImageList::setMusicOnly(inputIsMusic && mpvPluginAvailable);

  // 如果输入是媒体文件但MPV不可用，直接退出
  if (!mpvPluginAvailable && (ImageList::isVideoFile(utf8ToPath(pathArg)) ||
                              inputIsMusic)) {
    cliPrint("MPV插件不可用 (fcc_mpv_plugin.dll)，无法播放媒体: %s\n"
             "请在设置中启用MPV插件后重启程序。\n",
             pathArg.c_str());
    return 1;
  }

  // ---- 图像列表 ----
  double tDirStart = platformGetTime();
#ifdef _WIN32
  {
    // 直接用宽字符API构造path，确保中文路径正确
    int wlen = MultiByteToWideChar(CP_UTF8, 0, pathArg.c_str(), -1, nullptr, 0);
    std::wstring wpath(wlen, 0);
    MultiByteToWideChar(CP_UTF8, 0, pathArg.c_str(), -1, wpath.data(), wlen);
    if (wlen > 0 && wpath.back() == L'\0')
      wpath.pop_back();
    // 无参数启动（内嵌图片）只加载单文件，不扫描临时目录
    if (g_viewer.embeddedDisplay)
      g_viewer.images.buildSingle(fs::path(wpath));
    else
      g_viewer.images.build(fs::path(wpath));
  }
#else
  if (g_viewer.embeddedDisplay)
    g_viewer.images.buildSingle(fs::path(pathArg));
  else
    g_viewer.images.build(fs::path(pathArg));
#endif
  double tDirEnd = platformGetTime();
  if (g_viewer.images.empty()) {
    // 如果输入是视频文件且MPV不可用，给出明确提示
    if (!mpvPluginAvailable && (ImageList::isVideoFile(utf8ToPath(pathArg)) ||
                                ImageList::isMusicFile(utf8ToPath(pathArg))))
      cliPrint("MPV插件不可用 (fcc_mpv_plugin.dll)，无法播放媒体: %s\n",
               pathArg.c_str());
    else
      dbgPrint("未找到图片\n");
    return 1;
  }
  dbgPrint("[fcc] 输入=%s 索引=%d 来源=%s\n", pathArg.c_str(),
           g_viewer.images.currentIndex(),
           g_viewer.images.source(g_viewer.images.currentIndex()).c_str());
  dbgPrint("[启动] 目录扫描: %.0fms (%zu 张图片)\n",
           (tDirEnd - tDirStart) * 1000, g_viewer.images.size());

  g_overlay.rotations = &g_viewer.imageRotations;
  g_overlay.setCurrentImage(
      g_viewer.images.source(g_viewer.images.currentIndex()));

  // ---- 获取屏幕尺寸 ----
  int fbW = GetSystemMetrics(SM_CXSCREEN);
  int fbH = GetSystemMetrics(SM_CYSCREEN);
  g_viewer.screenW = (float)fbW;
  g_viewer.screenH = (float)fbH;

  // ---- 创建 Win32 窗口 ----
  double tWin32Start = platformGetTime();

  // 并行启动: 后台创建D3D11设备（与窗口创建同时进行）
  dx11CreateDeviceAsync();

  // 并行启动: 预加载器 + 后台解码首图（与窗口创建+DX11同时进行）
  startPreloader();
  std::string firstImageSource =
      g_viewer.images.source(g_viewer.images.currentIndex());
  bool firstIsVideo = ImageList::isVideoFile(
      g_viewer.images.entry(g_viewer.images.currentIndex()).path);
  bool firstIsMusic = ImageList::isMusicFile(
      g_viewer.images.entry(g_viewer.images.currentIndex()).path);
  if (!firstIsVideo && !firstIsMusic && !firstImageSource.empty()) {
    enqueuePreload(firstImageSource);
  }

  HICON hIcon =
      (HICON)LoadImageW(GetModuleHandle(nullptr), MAKEINTRESOURCEW(101),
                        IMAGE_ICON, 32, 32, LR_SHARED);
  if (!hIcon)
    hIcon = (HICON)LoadImageW(GetModuleHandle(nullptr), MAKEINTRESOURCEW(101),
                              IMAGE_ICON, 0, 0, LR_DEFAULTSIZE | LR_SHARED);

  // 注册窗口类（覆盖 WndProc 用于 ImGui）
  {
    // 设置 AppUserModelID
    HMODULE hShell = LoadLibraryW(L"shell32.dll");
    if (hShell) {
      typedef HRESULT(WINAPI * SetAppIDProc)(PCWSTR);
      auto pfn = (SetAppIDProc)GetProcAddress(
          hShell, "SetCurrentProcessExplicitAppUserModelID");
      if (pfn)
        pfn(L"Peng.fcc");
      FreeLibrary(hShell);
    }
    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = WndProc;
    wc.hInstance = GetModuleHandle(nullptr);
    wc.hIcon = hIcon;
    wc.hIconSm = hIcon;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.lpszClassName = L"fccWindow";
    RegisterClassExW(&wc);
  }

  if (!createLayeredWindow(fbW, fbH)) {
    dbgPrint("创建窗口失败\n");
    return 1;
  }
  ShowWindow(g_hwnd, SW_SHOWNORMAL);

  // 应用 always_on_top 配置
  SetWindowPos(g_hwnd, g_config.alwaysOnTop ? HWND_TOPMOST : HWND_NOTOPMOST, 0,
               0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);

  // 注册原始鼠标滚轮输入
  RAWINPUTDEVICE rid = {};
  rid.usUsagePage = 0x01;
  rid.usUsage = 0x02;
  rid.dwFlags = RIDEV_INPUTSINK;
  rid.hwndTarget = g_hwnd;
  if (!RegisterRawInputDevices(&rid, 1, sizeof(rid)))
    dbgPrint("[fcc] RegisterRawInputDevices 失败: %lu\n", GetLastError());

  // ---- DX11 初始化 ----
  double tDx11Start = platformGetTime();
  if (!dx11Init(g_hwnd, fbW, fbH)) {
    dbgPrint("DX11 初始化失败\n");
    return -1;
  }
  double tDx11End = platformGetTime();

  // ---- ImGui ----
  IMGUI_CHECKVERSION();
  ImGui::CreateContext();
  ImGuiIO &io = ImGui::GetIO();
  io.IniFilename = nullptr;
  // 像素点对点：关闭需要双线性过滤的特性，启用NoBakedLines支持Nearest采样
  ImGuiStyle &style = ImGui::GetStyle();
  style.AntiAliasedLinesUseTex = false;
  io.Fonts->Flags |= ImFontAtlasFlags_NoBakedLines;
  // 注意：不设全局 io.Fonts->FontLoaderFlags，
  // 因为全局flags会通过OR操作覆盖font_registry.cpp中per-font的flags设置。
  // bitmap/monochrome flags只在主字体(NSimSun)的per-font config中设置。
  // 主字体：加载第一个可用字体（作为全局默认）
  {
    struct FontEntry { const wchar_t* path; const char* name; int fontNo; };
    FontEntry primaryFonts[] = {
        { L"C:\\Windows\\Fonts\\simsun.ttc", "NSimSun", 1 },  // 新宋体
        { L"C:\\Windows\\Fonts\\msyh.ttc",   "YaHei",   0 },  // 微软雅黑
        { L"C:\\Windows\\Fonts\\simhei.ttf", "SimHei",  0 },  // 黑体
    };
    bool fontLoaded = false;
    for (auto& fe : primaryFonts) {
      if (GetFileAttributesW(fe.path) != INVALID_FILE_ATTRIBUTES) {
        char utf8Path[MAX_PATH];
        WideCharToMultiByte(CP_UTF8, 0, fe.path, -1, utf8Path, MAX_PATH, nullptr, nullptr);

        // 与Windows系统行为一致：始终允许FreeType使用内嵌位图strikes
        // Bitmap flag → 不设FT_LOAD_NO_BITMAP → FreeType自动在有匹配strike的字号使用位图（像素点对点）
        //               同时设 FT_SIZE_REQUEST_TYPE_NOMINAL → 位图strike正确匹配
        // LightHinting → 无位图strike的字号用轮廓渲染+AA
        ImFontConfig cfg;
        cfg.OversampleH = 1;
        cfg.OversampleV = 1;
        cfg.FontNo = fe.fontNo;
        cfg.FontLoaderFlags = ImGuiFreeTypeLoaderFlags_Bitmap |
                              ImGuiFreeTypeLoaderFlags_LightHinting;
        io.Fonts->AddFontFromFileTTF(
            utf8Path, 0.0f, &cfg,
            io.Fonts->GetGlyphRangesChineseSimplifiedCommon());
        fontLoaded = true;
        break;
      }
    }
    if (!fontLoaded)
      io.Fonts->AddFontDefault();
  }
  // 启动后台异步扫描系统字体（供歌词等功能选用）
  startFontScan();
  style.FontSizeBase = (float)g_config.uiFontSize;
  dbgPrint("[字体] FontLoaderName=%s FontLoaderFlags=0x%x\n",
           io.Fonts->FontLoaderName ? io.Fonts->FontLoaderName : "NULL",
           io.Fonts->FontLoaderFlags);
  ImGui_ImplWin32_Init(g_hwnd);
  ImGui_ImplDX11_Init(g_dx11.device, g_dx11.context);

  // ---- 3D 渲染后端 ----
  render::g_backend = render::createBackend();
  render::BackendConfig beCfg;
  beCfg.screenW = fbW;
  beCfg.screenH = fbH;
  beCfg.meshDivisions = g_config.meshDivisions;
  if (!render::g_backend->init(nullptr, beCfg)) {
    dbgPrint("3D 后端初始化失败\n");
    return -1;
  }
  g_mesh = render::g_backend->createMesh();
  dbgPrint("[fcc] DX11 后端初始化: %dx%d 网格=%d\n", fbW, fbH,
           beCfg.meshDivisions);

  // 预初始化布料GPU渲染（避免首帧117ms延迟）
  initSoftBodyRender();

  // ---- 粒子系统：创建隐藏 OpenGL 上下文（粒子系统使用 OpenGL Compute Shader） ----
  dbgPrint("[fcc] >>> 粒子系统初始化开始\n"); fflush(stderr);
  GLFWwindow* glParticleCtx = nullptr;
  {
    if (!glfwInit()) {
      dbgPrint("[fcc] GLFW初始化失败（粒子系统不可用）\n"); fflush(stderr);
    } else {
      dbgPrint("[fcc] GLFW OK, 创建隐藏窗口...\n"); fflush(stderr);
      glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
      glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 4);
      glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 3);
      glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);
      glParticleCtx = glfwCreateWindow(16, 16, "particle_gl", nullptr, nullptr);
      dbgPrint("[fcc] 隐藏窗口创建: %s\n", glParticleCtx ? "OK" : "FAIL"); fflush(stderr);
      if (glParticleCtx) {
        glfwMakeContextCurrent(glParticleCtx);
        dbgPrint("[fcc] GL ctx current, loading funcs...\n"); fflush(stderr);
        // 初始化OpenGL函数加载器 (imgl3wInit返回0=成功, 非0=失败)
        int glInitRet = imgl3wInit();
        dbgPrint("[fcc] imgl3wInit=%d\n", glInitRet); fflush(stderr);
        if (glInitRet == 0) {
          dbgPrint("[fcc] initParticleDemo(%d,%d)...\n", fbW, fbH); fflush(stderr);
          if (particles::initParticleDemo(fbW, fbH)) {
            dbgPrint("[fcc] 粒子系统初始化成功 (DX11+OpenGL interop)\n");
            setTestRunnerGLContext(glParticleCtx);
            if (openParticle) {
              particles::g_particleDemo->toggleUI();
              particles::g_particleDemo->setPreset(particles::PresetEffect::AutumnLeaves);
              particles::g_particleDemo->setActive(true);
              dbgPrint("[fcc] --particle: 粒子面板已自动打开, 秋日落叶预设已激活\n");
            }
          } else {
            dbgPrint("[fcc] 粒子系统初始化失败（不影响主功能）\n");
          }
        } else {
          dbgPrint("[fcc] OpenGL函数加载失败，粒子系统不可用\n");
        }
        glfwMakeContextCurrent(nullptr);
      } else {
        dbgPrint("[fcc] 无法创建粒子系统OpenGL上下文\n");
      }
      glfwDefaultWindowHints();
    }
  }

  // ---- SR 超分辨率引擎 ----
  double tBackendEnd = platformGetTime();

  // ---- 加载插件 DLL（此时 g_config 已从 fcc.json 加载完毕） ----
  double tPluginStart = platformGetTime();
  plugins().setCommandLine(argc, argv);
  plugins().load(g_config.mpvPluginEnabled);
  double tPluginEnd = platformGetTime();

  // 应用驻留模式（必须在 settingsInit 之后，确保已从 fcc.json 加载）
  // 音乐文件默认开启驻留模式；或用户配置了 default_resident_mode
  if (g_config.defaultResidentMode || inputIsMusic) {
    g_viewer.residentMode = true;
    setResidentMode(true);
  }

  // 音乐模式单实例：标记当前窗口为音乐模式，并终止其他音乐模式实例
  if (inputIsMusic) {
    SetPropW(g_hwnd, L"fcc_music_mode", (HANDLE)1);
    killMusicInstances();
    dbgPrint("[fcc] 音乐模式：已关闭其他音乐模式实例\n");
  }

  // ---- 输入回调 ----
  registerInputCallbacks();

  // ---- 加载第一张图片（预加载器可能已解码完成） ----
  double tLoadStart = platformGetTime();
  showImage(
      g_viewer.images
          .currentIndex()); // 首图从像素缓存直接上传（预加载器已并行解码）
  double tLoadEnd = platformGetTime();

  dbgPrint("[启动] 窗口: %.0fms  DX11: %.0fms  ImGui+后端: %.0fms  插件+SR: "
           "%.0fms  首图: %.0fms  总计: %.0fms\n",
           (tDx11Start - tWin32Start) * 1000, (tDx11End - tDx11Start) * 1000,
           (tPluginStart - tBackendEnd) * 1000,
           (tPluginEnd - tPluginStart) * 1000, (tLoadEnd - tLoadStart) * 1000,
           (tLoadEnd - tStart) * 1000);

  if (!g_viewer.dimsLoaded && g_viewer.pendingImagePath.empty() &&
      !g_viewer.isVideo && !g_viewer.isAnimatedGif && !g_viewer.isMusic) {
    dbgPrint("错误: 加载首张图片失败: %s\n", g_viewer.currentSource.c_str());
    stopPreloader();
    return 1;
  }

  g_viewer.startTime = platformGetTime();
  g_viewer.currentTime = g_viewer.startTime;
  if (!inputIsMusic)
    g_viewer.showInfoBar();

  // 无参数启动时默认打开设置窗口
  if (g_viewer.embeddedDisplay)
    openSettings();

  // ---- 文件关联注册（严格异步后台，绝不拖慢首图） ----
  // 首先清理旧版 icc.* 注册表残留（icc→fcc 改名兼容），然后注册新关联
  // auto 开关是主动方：只要 auto=true 就注册，成功后回写 associate=true
  {
    std::string fccExe = getFccExePath();
    if (!fccExe.empty()) {
      // 异步清理旧版 icc.* 残留 + 注册新关联
      std::thread([fccExe]() {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
        cleanupLegacyAssociations();
        if (g_config.autoAssociateImages) {
          registerImageFileAssociationsAsync(fccExe);
          if (!g_config.associateImages) {
            g_config.associateImages = true;
            settingsSave();
          }
        }
      }).detach();
    }
  }

  // 像素缓冲（测试截图用）
  g_pixelBuffer = new unsigned char[fbW * fbH * 4];
  g_fboW = fbW;
  g_fboH = fbH;

  // ============================================================================
  // 主循环
  // ============================================================================
  static double s_lastFrameTime = 0;
  static double s_physicsAccumulator = 0;
  double physicsFixedDt = 1.0 / g_config.physicsFps;
  bool running = true;

  while (running) {
    try {
      double frameStart = platformGetTime();

      // Win32 消息泵
      processRawInput();
      MSG msg;
      while (PeekMessage(&msg, nullptr, 0U, 0U, PM_REMOVE)) {
        TranslateMessage(&msg);
        DispatchMessage(&msg);
        if (msg.message == WM_QUIT) {
          dbgPrint("[窗口] 收到WM_QUIT\n");
          running = false;
          g_viewer.shouldExit = true;
        }
      }
      if (g_viewer.shouldExit)
        break;

      double curTime = platformGetTime();

      // 配置热重载
      if (g_config.hotReload(configPathStr)) {
        dbgPrint("[配置] fcc.ini 已热重载\n");
        // 热重载 debug 开关
        setDebugEnabled(g_config.debug, "");
        SetWindowPos(g_hwnd,
                     g_config.alwaysOnTop ? HWND_TOPMOST : HWND_NOTOPMOST, 0, 0,
                     0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        g_viewer.needsUpdate = true;
      }

      // 更新窗口交互区域(在processWin32Input之前,确保WindowFromPoint使用当前区域)
      updateWindowHitRegion();

      if (!autoTest)
        processWin32Input(curTime);
      runAutoTest(curTime);

      // 延迟视频初始化（等待MPV插件异步加载完成）
      tryCompletePendingVideo();

      // MPV加载状态检测：注册或取消视频关联（一次性）
      static int s_mpvAssocState = 0; // 0=未检测, 1=已注册, 2=已取消
      if (s_mpvAssocState == 0) {
        if (plugins().mpvAvailable()) {
          s_mpvAssocState = 1;
          // auto 开关是主动方：只要 auto=true 就注册，成功后回写 associate=true
          if (g_config.autoAssociateVideos) {
            std::string fccExe = getFccExePath();
            if (!fccExe.empty()) {
              registerVideoFileAssociationsAsync(fccExe);
              if (!g_config.associateVideos) {
                g_config.associateVideos = true;
                settingsSave();
              }
            }
          }
        } else if (plugins().mpvFailed()) {
          s_mpvAssocState = 2;
          // MPV加载失败：自动取消视频关联
          if (g_config.associateVideos) {
            g_config.associateVideos = false;
            unregisterVideoFileAssociationsAsync();
            settingsSave();
            dbgPrint("[关联] MPV插件加载失败，已自动取消视频关联\n");
          }
          if (g_config.associateMusic) {
            g_config.associateMusic = false;
            unregisterMusicFileAssociationsAsync();
            settingsSave();
            dbgPrint("[关联] MPV插件加载失败，已自动取消音乐关联\n");
          }
          // MPV加载失败且当前文件是媒体（视频/音乐）→ 无法播放，直接退出
          if (g_viewer.isVideo || g_viewer.isAnimatedGif || g_viewer.isMusic) {
            dbgPrint("[fcc] MPV插件加载失败，无法播放媒体文件，退出程序\n");
            g_viewer.shouldExit = true;
          }
        }
      }

      // 音乐关联注册（与视频共用MPV检测状态）
      static int s_musicAssocState = 0;
      if (s_musicAssocState == 0 && s_mpvAssocState == 1) {
        s_musicAssocState = 1;
        if (g_config.autoAssociateMusic) {
          std::string fccExe = getFccExePath();
          if (!fccExe.empty()) {
            registerMusicFileAssociationsAsync(fccExe);
            if (!g_config.associateMusic) {
              g_config.associateMusic = true;
              settingsSave();
            }
          }
        }
      }

      // v4: Plugin file format integration — after plugins finish loading,
      // scan directory for plugin-supported formats and add to image list
      static bool s_pluginFormatsChecked = false;
      if (!s_pluginFormatsChecked && plugins().pluginsScanned()) {
        s_pluginFormatsChecked = true;
        if (plugins().hasCustomFormats()) {
          auto &registeredExts = plugins().registeredExtensions();
          // Determine the directory to scan (same dir as the input file)
          fs::path inputPath(pathArg);
          fs::path scanDir;
          if (fs::is_directory(inputPath)) {
            scanDir = inputPath;
          } else {
            scanDir = inputPath.parent_path();
          }
          if (fs::is_directory(scanDir)) {
            int added = g_viewer.images.addPluginFiles(scanDir, registeredExts);
            if (added > 0) {
              dbgPrint("[fcc] Plugin formats: added %d files from %s\n", added,
                       scanDir.string().c_str());
            }
          }
        }
      }
      // 插件 update 回调
      plugins().update(curTime);

      // 挂起的异步图像加载
      if (!g_viewer.pendingImagePath.empty()) {
        GLTexture tex = loadTexture(g_viewer.pendingImagePath);
        if (tex.id) {
          g_viewer.isVideo = false;
          g_viewer.isAnimatedGif = false;
          g_viewer.isMusic = false;
          g_viewer.currentSource = g_viewer.pendingImagePath;
          g_viewer.pendingImagePath.clear();
          int idx = g_viewer.images.currentIndex();
          g_viewer.images.setDimensions(idx, tex.origW, tex.origH);
          g_viewer.images.entry(idx).loadFailed = false;
          g_viewer.calcBaseSize(tex.origW, tex.origH);
          g_viewer.dimsLoaded = true;
          // DX11: tex.id 是纹理池索引，直接存储供 3D 后端使用
          g_viewer.textureId = (ImTextureID)(intptr_t)tex.id;
          g_viewer.currentTexW = tex.w;
          g_viewer.currentTexH = tex.h;
          g_viewer.imageDownsampled = tex.downsampled;
          g_viewer.needsUpdate = true;
          g_viewer.showInfoBar();
          dbgPrint("[异步] 挂起加载完成: %s %dx%d\n",
                   g_viewer.currentSource.c_str(), tex.w, tex.h);
        }
      }

      // 增量加载后台扫描到的系统字体
      if (pollFontLoading()) {
          // 新字体加载成功，强制刷新
          g_viewer.needsUpdate = true;
      }

      // 脏标志优化
      {
        bool animating = g_viewer.zoomAnimating || g_viewer.rotAnimating ||
                         g_viewer.isDragging;
        bool overlayActive = g_overlay.isDrawing || g_overlay.isDraggingPoint ||
                             g_overlay.isDraggingCurve ||
                             g_overlay.hoverCurveIdx >= 0;
        bool hasVisibleCurves = !g_overlay.currentCurves().empty();
        bool softBodyActive = hasVisibleCurves || g_softbody.active;
        if (animating)
          g_viewer.showInfoBar();
        bool needsRefresh = g_viewer.infoBarVisible;
        bool pendingLoad = !g_viewer.pendingImagePath.empty();
        bool videoPlaying =
            g_viewer.isVideo || g_viewer.isAnimatedGif || g_viewer.isMusic;
        bool uiActive = isSettingsOpen() || isPhysicsParamsOpen() ||
                        isCurvePhysicsOpen() ||
                        (particles::g_particleDemo &&
                         (particles::g_particleDemo->isPanelOpen() ||
                          particles::g_particleDemo->isActive()));
        if (!testAll && !g_viewer.needsUpdate && !animating && !overlayActive &&
            !hasVisibleCurves && !needsRefresh && !pendingLoad &&
            !softBodyActive && !videoPlaying && !uiActive) {
          std::this_thread::sleep_for(std::chrono::microseconds(500));
          continue;
        }
        g_viewer.needsUpdate = false;
      }

      renderFrame();

      if (g_logPositions && g_viewer.dimsLoaded) {
        float cx, cy;
        g_viewer.imageCenter(cx, cy);
        dbgPrint("[POS] %.2f %.2f %.4f\n", cx, cy, platformGetTime());
      }

      // 布料物理更新 — 固定步长累加器(不受显示帧率影响)
      {
        float frameDt = (float)(curTime - (s_lastFrameTime > 0 ? s_lastFrameTime
                                                               : curTime));
        s_lastFrameTime = curTime;
        if (frameDt > 0 && frameDt < 0.25f) { // 限制最大步长防止卡顿后爆炸
          s_physicsAccumulator += frameDt;
          while (s_physicsAccumulator >= physicsFixedDt) {
            // v4: Physics plugin pre-update hook
            plugins().physicsPreUpdate(curTime, (float)physicsFixedDt);
            // v4: Allow plugin to completely replace physics step
            if (!plugins().customPhysicsStep(curTime, (float)physicsFixedDt)) {
              updateSoftBody((float)physicsFixedDt);
            }
            // v4: Physics plugin post-update hook
            plugins().physicsPostUpdate(curTime, (float)physicsFixedDt);
            s_physicsAccumulator -= physicsFixedDt;
          }
        }
        // 热重载后更新固定步长
        physicsFixedDt = 1.0 / g_config.physicsFps;
      }

      // ---- DX11 渲染 ----
      dx11BeginFrame();
      dx11Clear(0.0f, 0.0f, 0.0f, 0.0f); // 完全透明

      // v4: Display plugin pre-render hook (can override display)
      // Music cover override: only create texture when override version changes
      static uint64_t s_lastOvrVer = 0;
      static uint32_t s_ovrTexId = 0;
      static int s_ovrTexW = 0, s_ovrTexH = 0;

      bool displayOverridden = plugins().isDisplayOverridden();

      // 媒体（视频/GIF/音乐）：渲染到纹理
      // 音乐模式下即使display override也要调用renderVideoFrame处理mpv事件
      // （position/duration等属性更新依赖processMpvEvents，在renderToSW中调用）
      bool skipVideoRender = displayOverridden && !g_viewer.isMusic;
      if (!skipVideoRender && g_viewer.mediaInitialized &&
          (g_viewer.isVideo || g_viewer.isAnimatedGif || g_viewer.isMusic)) {
        renderVideoFrame();
      }

      // Display override（在renderVideoFrame之后，确保override纹理优先）
      if (displayOverridden) {
        uint64_t curVer = plugins().displayOverrideVersion();
        int ovW, ovH;
        const uint8_t *ovPixels = plugins().displayOverridePixels(&ovW, &ovH);
        if (ovPixels && ovW > 0 && ovH > 0) {
          if (curVer != s_lastOvrVer) {
            // Remember old texture size for proportional display resize
            int oldTexW = g_viewer.currentTexW;
            int oldTexH = g_viewer.currentTexH;
            if (s_ovrTexId)
              dx11DestroyTexture(s_ovrTexId);
            s_ovrTexId = dx11CreateTexture(ovPixels, ovW, ovH);
            s_ovrTexW = ovW;
            s_ovrTexH = ovH;
            s_lastOvrVer = curVer;
            // 新override纹理创建时，立即清除物理变形缓冲。
            // checkSoftBodyRebuild()在DX11渲染之前运行，无法检测到本帧
            // textureId的变化。如果不清除，renderImage3D_Dynamic会用旧
            // 物理变形数据渲染新纹理，导致前几帧mesh乱模。
            if (render::g_backend)
              render::g_backend->setDeformBuffer(nullptr, 0);
            // Non-music: adjust display size proportionally to texture size change
            // This makes upscaled images actually appear LARGER on screen
            if (!g_viewer.isMusic && oldTexW > 0 && oldTexH > 0) {
              float ratioW = (float)s_ovrTexW / (float)oldTexW;
              float ratioH = (float)s_ovrTexH / (float)oldTexH;
              if (ratioW > 0.01f && ratioH > 0.01f) {
                g_viewer.baseW *= ratioW;
                g_viewer.baseH *= ratioH;
              }
            }
          }
          if (s_ovrTexId) {
            g_viewer.textureId = (ImTextureID)(intptr_t)s_ovrTexId;
            g_viewer.imageDownsampled = false;
            // 音乐模式：保持宽度不变，高度跟随封面宽高比
            // 同时补偿offsetY使图片底部（面板位置）不随高度变化而移动
            if (g_viewer.baseW < 1.0f)
              g_viewer.baseW = std::min((float)g_config.musicCoverWidth,
                                        (float)g_viewer.screenW * 0.95f);
            float newBaseH =
                g_viewer.baseW * (float)s_ovrTexH / (float)s_ovrTexW;
            // 补偿offsetY：dOffsetY = -(newBaseH - oldBaseH)*scale/2
            if (g_viewer.baseH > 0 &&
                std::abs(newBaseH - g_viewer.baseH) > 0.01f) {
              float dY = -(newBaseH - g_viewer.baseH) * g_viewer.scale * 0.5f;
              g_viewer.offsetY += dY;
              g_viewer.targetOffsetY = g_viewer.offsetY;
            }
            g_viewer.baseH = newBaseH;
            g_viewer.currentTexW = s_ovrTexW;
            g_viewer.currentTexH = s_ovrTexH;
            g_viewer.currentNaturalW = s_ovrTexW;
            g_viewer.currentNaturalH = s_ovrTexH;
            g_viewer.dimsLoaded = true;
          }
        }
      } else if (s_ovrTexId) {
        dx11DestroyTexture(s_ovrTexId);
        s_ovrTexId = 0;
        s_ovrTexW = 0;
        s_ovrTexH = 0;
        s_lastOvrVer = 0;
        g_viewer.needsUpdate = true;
      }

      double t3DStart = platformGetTime();
      renderImage3D_Dynamic(0, 0, g_dx11.width, g_dx11.height);

      // 粒子系统渲染 (OpenGL FBO → 像素读回 → DX11纹理 → 全屏叠加)
      // 性能优化: 粒子FBO使用半分辨率(4K→1080p), 减少4倍数据传输(33MB→8MB)
      // 粒子是柔光效果, 半分辨率视觉差异极小
      static uint32_t s_particleTex = 0;
      static int s_particleTexW = 0, s_particleTexH = 0;
      static uint8_t* s_particleBuf = nullptr;
      static int s_particleBufSize = 0;
      // 碰撞背景上传: DX11模式下从backbuffer捕获图像内容
      static int s_collisionUploadCounter = 0;
      if (particles::g_particleDemo && glParticleCtx &&
          particles::g_particleDemo->isActive()) {
        // 粒子FBO使用半分辨率
        int particleW = g_dx11.width / 2;
        int particleH = g_dx11.height / 2;
        if (particleW < 1) particleW = 1;
        if (particleH < 1) particleH = 1;

        // 分配粒子像素缓冲区(半分辨率)
        int particleBufSize = particleW * particleH * 4;
        if (particleBufSize > s_particleBufSize) {
            delete[] s_particleBuf;
            s_particleBuf = new uint8_t[particleBufSize];
            s_particleBufSize = particleBufSize;
        }

        // 每隔~10帧上传碰撞背景 (低频更新, 避免每帧GPU stall)
        s_collisionUploadCounter++;
        if (particles::g_particleDemo->isPixelCollisionEnabled() && 
            g_viewer.dimsLoaded && s_collisionUploadCounter >= 10) {
          s_collisionUploadCounter = 0;
          static uint8_t* s_collisionBuf = nullptr;
          static int s_collisionBufSize = 0;
          int needSize = g_dx11.width * g_dx11.height * 4;
          if (needSize > s_collisionBufSize) {
            delete[] s_collisionBuf;
            s_collisionBuf = new uint8_t[needSize];
            s_collisionBufSize = needSize;
          }
          dx11CaptureBackground(s_collisionBuf, g_dx11.width, g_dx11.height);
          // BGRA格式 (DX11 backbuffer), setCollisionBackground会转RGBA
          particles::g_particleDemo->setCollisionBackground(s_collisionBuf, g_dx11.width, g_dx11.height, true);
        }

        glfwMakeContextCurrent(glParticleCtx);
        static bool s_fboFuncsInit = false;
        if (!s_fboFuncsInit) { initFBOFuncs(); s_fboFuncsInit = true; }

        static double s_lastParticleTime = 0;
        float particleDt = (float)(curTime - (s_lastParticleTime > 0 ? s_lastParticleTime : curTime - 0.016));
        if (particleDt <= 0.0f || particleDt > 0.25f) particleDt = 0.016f; // 首帧或卡顿后使用默认值
        s_lastParticleTime = curTime;
        // 仅在粒子激活时才做GL渲染+PBO回读; 面板打开但未激活时跳过
        bool rendered = false;
        if (particles::g_particleDemo->isActive()) {
            rendered = particles::g_particleDemo->renderToPixels(s_particleBuf, particleW, particleH, particleDt);
        }

        if (rendered) {
          if (s_particleTexW != particleW || s_particleTexH != particleH) {
            if (s_particleTex) dx11DestroyTexture(s_particleTex);
            s_particleTex = dx11CreateTexture(s_particleBuf, particleW, particleH);
            s_particleTexW = particleW;
            s_particleTexH = particleH;
          } else {
            dx11UpdateTexture(s_particleTex, s_particleBuf, particleW, particleH);
          }
        } else {
          // 粒子未激活：销毁旧纹理，避免残留最后一帧
          if (s_particleTex) { dx11DestroyTexture(s_particleTex); s_particleTex = 0; }
          s_particleTexW = 0; s_particleTexH = 0; // 重置尺寸，确保下次激活时重建纹理
        }
        // glFlush确保PBO异步读回命令提交到GPU队列, 避免下一帧glMapBuffer stall
        // DX11模式下glFlush不在静态链接中, 需动态获取
        typedef void (*PFN_GLFLUSH)(void);
        static PFN_GLFLUSH pFlush = (PFN_GLFLUSH)glfwGetProcAddress("glFlush");
        if (pFlush) pFlush();
        glfwMakeContextCurrent(nullptr);
      }

      // 粒子未激活时清理残留纹理
      if (particles::g_particleDemo && !particles::g_particleDemo->isActive() && s_particleTex) {
        dx11DestroyTexture(s_particleTex); s_particleTex = 0;
        s_particleTexW = 0; s_particleTexH = 0;
      }

      // 粒子纹理全屏叠加（在ImGui之前，粒子在图片上方但UI面板下方）
      if (s_particleTex) {
        dx11DrawFullscreen(s_particleTex, true);
      }

      // ImGui 渲染（最上层）
      ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());

      // 测试回读 — 必须在 Present 之前读取 backbuffer
      // （FLIP_DISCARD swap chain 在 Present 后 backbuffer 内容未定义）
      if ((shotMode || testAll || autoTest) && g_viewer.dimsLoaded) {
        dx11Readback(g_pixelBuffer, g_fboW, g_fboH);
      }

      dx11Present();

      // 截图模式
      if (shotMode && g_viewer.dimsLoaded && g_pixelBuffer) {
        if (runShotMode(shotOut))
          g_viewer.shouldExit = true;
      }

      // auto-test模式不等待vsync，最大化FPS
      if (g_config.vsync && !autoTest)
        dx11WaitForVBlank();

      // 最大帧率限制（vsync之后，确保实际帧率不超maxFps）
      // maxFps=0 或 200 表示不限帧率
      if (!autoTest && !testAll && g_config.maxFps > 0 &&
          g_config.maxFps < 200) {
        double targetFrameTime = 1.0 / (double)g_config.maxFps;
        double elapsed = platformGetTime() - frameStart;
        if (elapsed < targetFrameTime) {
          double sleepSec = targetFrameTime - elapsed;
          std::this_thread::sleep_for(
              std::chrono::microseconds((long long)(sleepSec * 1e6)));
        }
      }
    } // end try
    catch (const std::exception &e) {
      dbgPrint("[fcc] 主循环异常(已捕获): %s\n", e.what());
      g_viewer.needsUpdate = true; // 下一帧重试
    } catch (...) {
      dbgPrint("[fcc] 主循环未知异常(已捕获)\n");
      g_viewer.needsUpdate = true;
    }
  }

  // ============================================================================
  // 清理
  // ============================================================================
  dbgPrint("[fcc] 清理开始\n");
  // 先关闭媒体播放（需要调用mpv插件函数），再卸载插件
  if (g_viewer.mediaInitialized) {
    media::shutdown();
    g_viewer.mediaInitialized = false;
  }
  plugins().unload();
  stopPreloader();
  dbgPrint("[fcc] 预加载器已停止\n");

  if (render::g_backend) {
    if (g_mesh != render::INVALID_MESH)
      render::g_backend->destroyMesh(g_mesh);
    render::g_backend->shutdown();
    render::destroyBackend(render::g_backend);
    render::g_backend = nullptr;
  }

  for (auto &[k, t] : g_textureCache) {
    if (t.id)
      dx11DestroyTexture(t.id);
  }

  ImGui_ImplDX11_Shutdown();
  ImGui_ImplWin32_Shutdown();
  ImGui::DestroyContext();
  delete[] g_pixelBuffer;

  dx11Shutdown();
  cleanupPlatformWin32();
  return 0;
}
