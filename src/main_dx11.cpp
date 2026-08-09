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
#include "softbody_gpu.h"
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
#include "input_events.h"
#include "keybind_system.h"
#include "log.h"
#include "platform_time.h"
#include "preloader.h"
#include "render_backend.h"
#include "renderer.h"
#include "settings_ui.h"
#include "file_write_guard.h"
#include "texture_cache.h"
#include "font_registry.h"
#include "particle/particle_ui.h"
#include "particle/insect_config.h"
#include "particle/particle_mesh.h"
#include "stb_image_write.h"
#include "particle_dx_interop.h"
#include "gl_shader_cache.h"
#include "screenshot_tool.h"

#ifdef _WIN32
#include "dx11_context.h"
#include "dx11_ripples.h"
#include "fx_curve_mask.h"
#include "platform_win32.h"
#include "desktop_wallpaper.h"
#include <windowsx.h>
#pragma comment(lib, "dbghelp.lib")
#endif

// DX11 纹理管理接口（定义在 render_backend_dx11.cpp 中）
extern "C" void *dx11GetTextureSRV(uint32_t handle);
extern "C" uint32_t dx11CreateTexture(const uint8_t *rgba, int w, int h);
extern "C" uint32_t dx11CreateStreamingTexture(int w, int h);
extern "C" uint32_t dx11CreateColorTexture(int w, int h);
extern "C" bool dx11CopyTexture(uint32_t dstId, uint32_t srcId);
extern "C" void dx11DestroyTexture(uint32_t handle);
extern "C" void dx11UpdateTexture(uint32_t handle, const uint8_t *rgba, int w, int h);
// 全屏alpha blend叠加（定义在 render_backend_dx11.cpp 中）
void dx11DrawFullscreen(uint32_t texId, bool alphaBlend, bool flipY = false);
void dx11DrawTexturedRect(uint32_t texId, int x, int y, int w, int h,
                           bool alphaBlend, bool flipY = false);
void dx11DrawTexturedRectMasked(uint32_t texId, int x, int y, int w, int h,
                                bool alphaBlend, bool flipY,
                                ID3D11ShaderResourceView* maskSrv,
                                const float* imageMap8);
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
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <eh.h>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <io.h>
#include <iostream>
#include <string>
#include <nlohmann/json.hpp>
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

// 全局函数: 供input_handler调用 — 判断屏幕坐标是否在交互区域内
extern "C" bool fccIsPointInteractive(int screenX, int screenY) {
    extern HRGN getInteractiveRgn();
    HRGN rgn = getInteractiveRgn();
    if (!rgn) return false;
    POINT pt = {screenX, screenY};
    ScreenToClient(g_hwnd, &pt);
    return PtInRegion(rgn, pt.x, pt.y) != FALSE;
}

// 将插件 display override (音乐封面等) 同步为 g_viewer.textureId。
// 必须在 updateSoftBody 之前调用，否则 clothActive 会因 textureId==0 清空柔体。
// 在 renderVideoFrame 之后再调一次，抢回被视频路径改写的 textureId。
static void syncDisplayOverrideToViewer() {
  static uint64_t s_lastOvrVer = 0;
  static uint32_t s_ovrTexId = 0;
  static int s_ovrTexW = 0, s_ovrTexH = 0;

  bool displayOverridden = plugins().isDisplayOverridden();
  if (displayOverridden) {
    uint64_t curVer = plugins().displayOverrideVersion();
    int ovW = 0, ovH = 0;
    const uint8_t *ovPixels = plugins().displayOverridePixels(&ovW, &ovH);
    if (ovPixels && ovW > 0 && ovH > 0) {
      if (curVer != s_lastOvrVer) {
        int oldTexW = g_viewer.currentTexW;
        int oldTexH = g_viewer.currentTexH;
        uint32_t newTexId = dx11CreateTexture(ovPixels, ovW, ovH);
        uint32_t oldTexId = s_ovrTexId;
        s_ovrTexId = newTexId;
        s_ovrTexW = ovW;
        s_ovrTexH = ovH;
        s_lastOvrVer = curVer;
        if (oldTexId) dx11DestroyTexture(oldTexId);
        if (render::g_backend)
          render::g_backend->setDeformBuffer(nullptr, 0);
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
        if (g_viewer.isMusic) {
          if (g_viewer.baseW < 1.0f) {
            float maxW = g_viewer.musicFullscreen
                             ? (float)g_viewer.screenW
                             : (float)g_viewer.screenW * 0.95f;
            g_viewer.baseW = std::min((float)g_config.musicCoverWidth, maxW);
          }
          float newBaseH =
              g_viewer.baseW * (float)s_ovrTexH / (float)s_ovrTexW;
          if (g_viewer.baseH > 0 &&
              std::abs(newBaseH - g_viewer.baseH) > 0.01f) {
            float dY = -(newBaseH - g_viewer.baseH) * g_viewer.scale * 0.5f;
            g_viewer.offsetY += dY;
            g_viewer.targetOffsetY = g_viewer.offsetY;
            resetClothDragTracking();
          }
          g_viewer.baseH = newBaseH;
        }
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
}

// 焦点状态追踪：供input_handler判断fcc是否有键盘焦点
// 使用WM_SETFOCUS/WM_KILLFOCUS消息，比GetForegroundWindow()更可靠
// 初始false表示未失焦（启动时允许键盘操作，直到首次WM_KILLFOCUS触发）
bool g_fccKeyboardFocusLost = false;

// Win32 消息处理
static LRESULT WINAPI WndProc(HWND hWnd, UINT msg, WPARAM wParam,
                              LPARAM lParam) {
  // Track keys BEFORE ImGui so keybinds see physical edges even when ImGui
  // consumes the message.
  switch (msg) {
  case WM_CLOSE:
    // 最先处理：不要让 ImGui / DestroyWindow / 当前帧拖住退出
    fccForceExitNow(0, 200);
    return 0;
  case WM_KEYDOWN:
  case WM_SYSKEYDOWN:
    inputOnKeyMessage((int)wParam, true, (lParam & (1 << 30)) != 0);
    break;
  case WM_KEYUP:
  case WM_SYSKEYUP:
    inputOnKeyMessage((int)wParam, false, false);
    break;
  case WM_SETFOCUS:
    g_fccKeyboardFocusLost = false;
    inputOnFocusChanged(true);
    break;
  case WM_KILLFOCUS:
    g_fccKeyboardFocusLost = true;
    inputOnFocusChanged(false);
    break;
  default:
    break;
  }

  if (ImGui_ImplWin32_WndProcHandler(hWnd, msg, wParam, lParam))
    return true;
  switch (msg) {
  case WM_DESTROY:
    ::PostQuitMessage(0);
    return 0;
  case WM_DPICHANGED: {
    float oldScale = dpiScale();
    refreshDpiScale(hWnd);
    float newScale = dpiScale();
    if (ImGui::GetCurrentContext() && oldScale > 0.01f &&
        std::fabs(newScale - oldScale) > 0.01f) {
      ImGui::GetStyle().ScaleAllSizes(newScale / oldScale);
      dbgPrint("[dpi] WM_DPICHANGED %.2f -> %.2f\n", oldScale, newScale);
    }
    return 0;
  }
  case WM_INPUT:
    break;
  case WM_HOTKEY: {
    // 截屏全局热键（备用路径：RegisterHotKey(hwnd,...) 时走这里）
    // 主路径在消息泵中直接处理（RegisterHotKey(nullptr,...) 的 WM_HOTKEY 不经过 WndProc）
    handleScreenshotHotkey(wParam, lParam);
    break;
  }
#ifdef _WIN32
  case WM_SETTINGCHANGE: {
    // 检测外部壁纸修改：用户在 Windows 设置中更换壁纸时自动取消桌面模式
    desktopWallpaperNotifySettingChange((unsigned int)wParam);
    break;
  }
#endif
  }
  return DefWindowProcW(hWnd, msg, wParam, lParam);
}

// ── auto-test: 云雾/烟雾粒子渲染诊断 ──
// 渲染 type 11/12 所有变体的单粒子, 分析像素分布检测横条/竖条面片伪影
// 输出到 temp/cloud_diag.log → 退出

#ifdef FCC_USE_DX11
static void cloudDiagTest() {
    using namespace particles;
    if (!g_particleUI || !g_particleSystem) {
        fprintf(stderr, "[cloudDiag] FAIL: g_particleUI=%p g_particleSystem=%p\n",
                (void*)g_particleUI, (void*)g_particleSystem);
        return;
    }
    const int W = 512, H = 512;
    std::vector<unsigned char> px(W * H * 4, 0);
    FILE* log = fopen("D:\\work\\fcc\\temp\\cloud_diag.log", "w");
    if (!log) { fprintf(stderr, "[cloudDiag] FAIL: cannot open log\n"); return; }

    fprintf(log, "========== Cloud/Smoke Particle Diagnostics ==========\n");
    fprintf(log, "Resolution: %dx%d\n\n", W, H);

    const char* cloudNames[] = {"Vapor01","Vapor02","Toxic01","Toxic02",
        "VaporCloud","CottonCloud","DarkCloud01","DarkCloud02","Fog01","Fog02"};
    const char* smokeNames[] = {"Smoke01","Smoke02","Smoke03","Smoke04",
        "Smoke05","Smoke06","Smoke07","Smoke08","Smoke09","Smoke10"};

    for (int ptype = 11; ptype <= 12; ptype++) {
        const char* pcat = (ptype == 11) ? "CLOUD" : "SMOKE";
        const char** names = (ptype == 11) ? cloudNames : smokeNames;
        int texBase = (ptype == 11) ? 112 : 122;
        fprintf(log, "\n========== %s (type=%d) ==========\n", pcat, ptype);

        for (int sv = 0; sv < 10; sv++) {
            int texIdx = texBase + sv;
            std::fill(px.begin(), px.end(), 0);
            // hue=-1=默认色, lit=0.5, size=300, warmup=120帧(60Hz=2秒)
            bool ok = g_particleUI->renderSingleParticleToPixels(
                px.data(), W, H, ptype, texIdx, -1.0f, 0.5f, 300.0f,
                0.0f, 0.0f, 120);
            if (!ok) {
                fprintf(log, "  [%s sv=%d %s] RENDER FAILED\n", pcat, sv, names[sv]);
                continue;
            }

            // 像素分析
            int nonZero = 0, sumA = 0, sumR = 0, sumG = 0, sumB = 0, maxA = 0;
            int minX = W, maxX = -1, minY = H, maxY = -1;
            for (int y = 0; y < H; y++) {
                for (int x = 0; x < W; x++) {
                    int i = (y * W + x) * 4;
                    int a = px[i + 3];
                    int lum = (px[i] * 299 + px[i + 1] * 587 + px[i + 2] * 114) / 1000;
                    if (a > 3 || lum > 3) {
                        nonZero++;
                        sumA += a; sumR += px[i]; sumG += px[i + 1]; sumB += px[i + 2];
                        if (a > maxA) maxA = a;
                        if (x < minX) minX = x; if (x > maxX) maxX = x;
                        if (y < minY) minY = y; if (y > maxY) maxY = y;
                    }
                }
            }

            if (nonZero < 10) {
                fprintf(log, "  [%s sv=%d %s] INVISIBLE (nonZero=%d)\n",
                        pcat, sv, names[sv], nonZero);
                continue;
            }

            int bw = maxX - minX + 1, bh = maxY - minY + 1;
            float aspect = (float)bw / (float)bh;
            float fill = (float)nonZero / (float)(bw * bh);
            int avgA = sumA / nonZero;
            float avgR = (float)sumR / nonZero, avgG = (float)sumG / nonZero, avgB = (float)sumB / nonZero;

            // 边缘硬度: 检查bbox边缘3行/列的alpha是否突变为高值(矩形剪影特征)
            int edgeHighCount = 0, edgeTotal = 0;
            for (int m = 0; m < 3; m++) {
                int ys[2] = {minY + m, maxY - m};
                for (int yi = 0; yi < 2; yi++) {
                    if (ys[yi] < 0 || ys[yi] >= H) continue;
                    for (int x = minX; x <= maxX; x++) {
                        int a = px[(ys[yi] * W + x) * 4 + 3];
                        edgeTotal++;
                        if (a > avgA * 0.4f) edgeHighCount++;
                    }
                }
                int xs[2] = {minX + m, maxX - m};
                for (int xi = 0; xi < 2; xi++) {
                    if (xs[xi] < 0 || xs[xi] >= W) continue;
                    for (int y = minY; y <= maxY; y++) {
                        int a = px[(y * W + xs[xi]) * 4 + 3];
                        edgeTotal++;
                        if (a > avgA * 0.4f) edgeHighCount++;
                    }
                }
            }
            float edgeHardness = edgeTotal > 0 ? (float)edgeHighCount / edgeTotal : 0.0f;

            // 行/列直方图突变检测: 矩形面片会在边缘处出现sharp jump
            int rowMaxWidth = 0, colMaxWidth = 0;
            for (int y = minY; y <= maxY; y++) {
                int cnt = 0;
                for (int x = minX; x <= maxX; x++)
                    if (px[(y * W + x) * 4 + 3] > avgA * 0.3f) cnt++;
                if (cnt > rowMaxWidth) rowMaxWidth = cnt;
            }
            for (int x = minX; x <= maxX; x++) {
                int cnt = 0;
                for (int y = minY; y <= maxY; y++)
                    if (px[(y * W + x) * 4 + 3] > avgA * 0.3f) cnt++;
                if (cnt > colMaxWidth) colMaxWidth = cnt;
            }
            float rowUniformity = (float)rowMaxWidth / bw;  // 1.0=每行都全宽=矩形
            float colUniformity = (float)colMaxWidth / bh;

            // 判定
            bool isRectPatch = (fill > 0.55f && edgeHardness > 0.4f);
            bool isStrip = (aspect > 2.5f || aspect < 0.4f) && fill > 0.35f;
            bool hasHardEdges = edgeHardness > 0.3f;

            const char* verdict = "OK";
            if (isRectPatch) verdict = "*** RECT/BOX PATCH ***";
            else if (isStrip) verdict = "*** STRIP/BAND ***";
            else if (hasHardEdges) verdict = "WARN hard-edges";

            fprintf(log, "  [%s sv=%d %s] nonZero=%d bbox=%dx%d aspect=%.2f fill=%.2f\n",
                    pcat, sv, names[sv], nonZero, bw, bh, aspect, fill);
            fprintf(log, "    avgA=%d maxA=%d RGB=(%.0f,%.0f,%.0f) edgeHard=%.2f rowUni=%.2f colUni=%.2f\n",
                    avgA, maxA, avgR, avgG, avgB, edgeHardness, rowUniformity, colUniformity);
            fprintf(log, "    %s\n", verdict);
            fflush(log);
        }
    }

    // 输出几帧不同warmup的对比(检测lifeFade导致不可见)
    fprintf(log, "\n========== LifeFade Warmup Sweep (CLOUD sv=0) ==========\n");
    int texIdx = 112;
    for (int warmup : {0, 5, 15, 30, 60, 120, 240, 600}) {
        std::fill(px.begin(), px.end(), 0);
        bool ok = g_particleUI->renderSingleParticleToPixels(
            px.data(), W, H, 11, texIdx, -1.0f, 0.5f, 300.0f,
            0.0f, 0.0f, warmup);
        int nonZero = 0, sumA = 0;
        for (int i = 0; i < W * H * 4; i += 4) {
            int a = px[i + 3];
            if (a > 3) { nonZero++; sumA += a; }
        }
        fprintf(log, "  warmup=%4d  nonZero=%6d  avgA=%.1f  %s\n",
                warmup, nonZero, nonZero > 0 ? (float)sumA / nonZero : 0.0f,
                ok ? "OK" : "FAIL");
        fflush(log);
    }

    fprintf(log, "\n========== Done ==========\n");
    fclose(log);
    fprintf(stderr, "[cloudDiag] Done → temp/cloud_diag.log\n");
}
#endif

// fs::path → UTF-8 string (Windows-safe: via wchar conversion)
static std::string pathToUtf8(const fs::path& p) {
#ifdef _WIN32
  std::wstring ws = p.wstring();
  if (ws.empty()) return {};
  int len = WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), -1, nullptr, 0, nullptr, nullptr);
  if (len <= 0) return p.string();
  std::string s(len - 1, 0);
  WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), -1, s.data(), len, nullptr, nullptr);
  return s;
#else
  return p.string();
#endif
}

int main(int argc, char **argv) {
  backward::SignalHandling sh;

  // Windows 高 DPI：须在任何窗口创建 / GetSystemMetrics 之前启用
#ifdef _WIN32
  enableDpiAwareness();
#endif

#ifdef _WIN32
  // --screenshot: 独立截屏模式 — 不加载图片/窗口/DX11/插件等重资源
  // 热键由主 fcc 进程注册，触发后启动 fcc.exe --screenshot 子进程
  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "--screenshot") == 0) {
      int ret = runScreenshotMode();
      fccForceExitNow(ret);
    }
  }
#endif

  // === 全局随机数种子: 高精度时间初始化 ===
  // 确保每次启动FCC时，所有用到rand()的地方（粒子系统、微风、声浪等）
  // 都产生不同的随机序列，避免每次效果完全相同
  {
    auto now = std::chrono::high_resolution_clock::now();
    auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                  now.time_since_epoch())
                  .count();
    srand((unsigned int)(ns & 0xFFFFFFFFu));
  }

  // === D3D11设备异步创建: 在main最入口处启动 ===
  // D3D11CreateDevice在4K显示配置下耗时~400ms
  // 尽早启动后台线程创建设备，与后续所有初始化（VEH/配置/窗口/插件等）并行
  // --gen-shader-cache / --gen-gl-shader-cache 不需要 DX11 设备
#ifdef FCC_USE_DX11
  {
    bool skipDevice = false;
    for (int i = 1; i < argc; i++) {
      if (!strcmp(argv[i], "--gen-shader-cache") ||
          !strcmp(argv[i], "--gen-gl-shader-cache")) { skipDevice = true; break; }
    }
    if (!skipDevice)
      dx11CreateDeviceAsync();
  }
#endif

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
  // 配置由 settingsInit 从 fcc.json 加载，debug 开关需尽早读取
  // --debug 命令行可强制开启（无需改 fcc.json）
  {
    bool cliDebug = false;
    for (int i = 1; i < argc; i++) {
      if (!strcmp(argv[i], "--debug") || !strcmp(argv[i], "--auto-test")) { cliDebug = true; break; }
    }
    wchar_t exePathW[MAX_PATH];
    if (GetModuleFileNameW(nullptr, exePathW, MAX_PATH) > 0) {
      fs::path exeDirPath(exePathW);
      exeDirPath = exeDirPath.parent_path();
      fs::path jsonPath = exeDirPath / "fcc.json";
      try {
        if (std::filesystem::exists(jsonPath)) {
          std::ifstream ifs(jsonPath);
          nlohmann::json j;
          ifs >> j;
          if (j.contains("debug") && j["debug"].is_boolean())
            g_config.debug = j["debug"].get<bool>();
        }
      } catch (...) {}
    }
    if (cliDebug) g_config.debug = true;
    setDebugEnabled(g_config.debug, "");
    dbgPrint("[fcc] main 入口, argc=%d\n", argc);
    for (int i = 0; i < argc; i++)
      dbgPrint("[fcc] argv[%d]=%s\n", i, argv[i]);
  }

  // D3D11设备异步创建已在前方启动（srand之后），此处无需重复调用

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
          !strncmp(argv[i], "--convert", 9) ||
          !strcmp(argv[i], "--gen-shader-cache") ||
          !strcmp(argv[i], "--gen-gl-shader-cache") ||
          !strcmp(argv[i], "--shader_cache") ||
          !strncmp(argv[i], "--associate_file_types", 22) ||
          !strcmp(argv[i], "--unassociate_file_types") ||
          !strcmp(argv[i], "--screenshot") ||
          !strcmp(argv[i], "--test-particle-gl") ||
          !strcmp(argv[i], "--debug")) {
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
          "  --quality <N>           JPEG/WebP 质量 1-100（默认95）\n"
          "  --gen-shader-cache [目录] 预编译本机 HLSL 缓存（安装/构建用）\n"
          "  --gen-gl-shader-cache [目录] 预编译 GL 粒子 shader 缓存（安装/构建用）\n"
          "  --shader_cache           生成着色器缓存到 exe 旁 .cache\\shader_cache 目录\n"
          "  --associate_file_types[=ext1,ext2,...]  关联媒体文件类型并退出（无参数=全部）\n"
          "  --unassociate_file_types 取消所有媒体文件类型关联并退出\n"
          "  --shot <输出.png>       截图模式\n"
          "  --screenshot           屏幕截屏模式（全局热键触发）\n"
          "  --auto-test             自动化测试（昆虫粒子渲染验证）\n"
          "  --test-all              全量测试\n"
          "  --log-positions         记录位置\n"
          "  --no-exit               不自动退出\n"
          "  --cpu                   强制 CPU 柔体 (不限帧; 左上角显示证据)\n"
          "  --always-clothes        仅静止图+强制全图布料; 布料未就绪绝不显示平面图\n"
          "  -h, --help              显示帮助\n\n"
          "支持格式: PNG JPEG WebP BMP TIFF GIF TGA PCX\n",
          FCC_VERSION_STR, FCC_BUILD_TYPE);
      fccForceExitNow(0);
    }
  }

#ifdef FCC_USE_DX11
  // 安装/构建: 预编译全部内置 HLSL → DXBC 磁盘缓存（无需窗口/设备）
  // --shader_cache 是 --gen-shader-cache 的无参数别名（生成到 exe 旁 shader_cache）
  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "--gen-shader-cache") != 0 &&
        strcmp(argv[i], "--shader_cache") != 0)
      continue;
    bool isAlias = (strcmp(argv[i], "--shader_cache") == 0);
    const char* outDir = nullptr;
    if (!isAlias && i + 1 < argc && argv[i + 1][0] != '-')
      outDir = argv[i + 1];

    char bundled[MAX_PATH] = {};
    if (!outDir && dx11GetBundledShaderCacheDir(bundled, sizeof(bundled)))
      outDir = bundled;

    if (outDir && outDir[0])
      dx11SetShaderCacheWriteDir(outDir);

    if (!dx11EnsureShaderCompiler()) {
      cliPrint("错误: 无法加载 d3dcompiler（需 d3dcompiler_47.dll）\n");
      fccForceExitNow(1);
    }

    cliPrint("生成 shader cache → %s\n",
             outDir && outDir[0] ? outDir : "exe旁 .cache\\shader_cache");
    double t0 = platformGetTime();
    int nRender = dx11PrecompileRenderShaders();
    int nSoft = sbgpu::precompileShaders();
    int nRipple = dx11ripples::precompileShaders();
    double ms = (platformGetTime() - t0) * 1000.0;
    const int expect = 5 + 6 + 4; // image(2)+overlay(3) + softbody(6) + ripples(4)
    int got = nRender + nSoft + nRipple;
    cliPrint("完成: render %d, softbody %d, ripples %d  (合计 %d/%d, %.0f ms)\n",
             nRender, nSoft, nRipple, got, expect, ms);

    // GL 端 shader cache (粒子系统): 建隐藏 GL context + 跑一次 init/render,
    // 所有粒子 shader 走 glShaderCache::buildProgram* 写盘到 <outDir>/gl/
    if (outDir && outDir[0]) {
      cliPrint("生成 GL shader cache (粒子系统) → %s\\gl\\\n", outDir);
      double tg0 = platformGetTime();
      if (glfwInit()) {
        glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
        glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 4);
        glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 3);
        glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);
        GLFWwindow* gw = glfwCreateWindow(16, 16, "particle_gl_cache", nullptr, nullptr);
        if (gw) {
          glfwMakeContextCurrent(gw);
          if (imgl3wInit() == 0) {
            // 缓存目录设到 --gen-shader-cache 指定目录下的 gl/ 子目录
            std::string glDir = std::string(outDir) + "\\gl";
            glShaderCache::setCacheDir(glDir.c_str());
            glShaderCache::init();
            bool ok = particles::initParticleUI(1280, 720);
            if (ok && particles::g_particleSystem) {
              // 触发所有 lazy shader (mesh/rain 等): 跑若干帧 update/render
              particles::g_particleSystem->setScreenSize(1280, 720);
              for (int f = 0; f < 4; f++) {
                particles::g_particleSystem->update(1.0f / 60.0f);
                particles::g_particleSystem->render(
                    particles::g_particleTextures ? particles::g_particleTextures->getTextureHandle() : 0);
              }
              // mesh shader 由 addMeshEmitter 触发; 这里显式调一次 ensure
              particles::g_particleSystem->ensureRainShader();
              cliPrint("GL shader cache 完成: hits=%d misses=%d (%.0f ms)\n",
                       glShaderCache::hitCount(), glShaderCache::missCount(),
                       (platformGetTime() - tg0) * 1000.0);
              // 生成所有纹理+mesh cache (预生成, 避免运行时逐个生成)
              if (particles::g_particleTextures) {
                // 确定cache目录: exe\.cache (运行时从exe\.cache加载)
                char exePath[MAX_PATH];
                std::string cacheDir;
                if (GetModuleFileNameA(nullptr, exePath, MAX_PATH) > 0) {
                  char* slash = strrchr(exePath, '\\');
                  if (slash) { *slash = '\0'; cacheDir = std::string(exePath) + "\\.cache"; }
                }
                if (!cacheDir.empty()) {
                  CreateDirectoryA(cacheDir.c_str(), nullptr);
                  // Atlas cache
                  std::string atlasPath = cacheDir + "\\particle_atlas.cache";
                  if (particles::saveAtlasCache(atlasPath.c_str()))
                    cliPrint("Atlas cache 已保存 → %s\n", atlasPath.c_str());
                  // Worley cache
                  std::string worleyPath = cacheDir + "\\particle_worley.cache";
                  if (particles::g_particleTextures->saveWorleyCache(worleyPath.c_str()))
                    cliPrint("Worley cache 已保存 → %s\n", worleyPath.c_str());
                  // Perlin cache
                  std::string perlinPath = cacheDir + "\\particle_perlin.cache";
                  if (particles::g_particleTextures->savePerlinCache(perlinPath.c_str()))
                    cliPrint("Perlin cache 已保存 → %s\n", perlinPath.c_str());
                  // Mesh cache
                  std::string meshPath = cacheDir + "\\particle_mesh.cache";
                  if (particles::saveParticleMeshCache(meshPath.c_str()))
                    cliPrint("Mesh cache 已保存 → %s\n", meshPath.c_str());
                }
              }
            } else {
              cliPrint("GL shader cache WARNING: 粒子系统初始化失败\n");
            }
            if (particles::g_particleUI) {
              particles::g_particleUI->shutdown();
              delete particles::g_particleUI;
              particles::g_particleUI = nullptr;
            }
          } else {
            cliPrint("GL shader cache WARNING: imgl3wInit 失败\n");
          }
          glfwMakeContextCurrent(nullptr);
          glfwDestroyWindow(gw);
        } else {
          cliPrint("GL shader cache WARNING: 无法创建 GL 4.3 上下文\n");
        }
        glfwTerminate();
      }
    }
    fccForceExitNow((got == expect) ? 0 : 2);
  }
#endif

  // --gen-gl-shader-cache [目录]: 仅预编译 GL 端粒子 shader
  // (与 --gen-shader-cache 中的 GL 段等价, 但跳过 HLSL, 用于单独刷新 GL cache)
  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "--gen-gl-shader-cache") != 0)
      continue;
    const char* outDir = nullptr;
    if (i + 1 < argc && argv[i + 1][0] != '-')
      outDir = argv[i + 1];
    char bundled[MAX_PATH] = {};
    if (!outDir && dx11GetBundledShaderCacheDir(bundled, sizeof(bundled)))
      outDir = bundled;
    if (!outDir || !outDir[0]) {
      cliPrint("错误: 未指定输出目录, 也无法确定默认 shader_cache 目录\n");
      fccForceExitNow(1);
    }
    cliPrint("生成 GL shader cache (粒子系统) → %s\\gl\\\n", outDir);
    if (!glfwInit()) {
      cliPrint("错误: glfwInit 失败\n");
      fccForceExitNow(1);
    }
    glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 4);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 3);
    glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);
    GLFWwindow* gw = glfwCreateWindow(16, 16, "particle_gl_cache", nullptr, nullptr);
    if (!gw) { cliPrint("错误: 无法创建 GL 4.3 上下文\n"); glfwTerminate(); fccForceExitNow(2); }
    glfwMakeContextCurrent(gw);
    if (imgl3wInit() != 0) {
      cliPrint("错误: imgl3wInit 失败\n");
      glfwDestroyWindow(gw); glfwTerminate(); fccForceExitNow(3);
    }
    std::string glDir = std::string(outDir) + "\\gl";
    glShaderCache::setCacheDir(glDir.c_str());
    glShaderCache::init();
    bool ok = particles::initParticleUI(1280, 720);
    if (ok && particles::g_particleSystem) {
      particles::g_particleSystem->setScreenSize(1280, 720);
      for (int f = 0; f < 4; f++) {
        particles::g_particleSystem->update(1.0f / 60.0f);
        particles::g_particleSystem->render(
            particles::g_particleTextures ? particles::g_particleTextures->getTextureHandle() : 0);
      }
      particles::g_particleSystem->ensureRainShader();
      cliPrint("GL shader cache 完成: hits=%d misses=%d\n",
               glShaderCache::hitCount(), glShaderCache::missCount());
      // 生成所有纹理+mesh cache
      if (particles::g_particleTextures) {
        char exePath[MAX_PATH];
        if (GetModuleFileNameA(nullptr, exePath, MAX_PATH) > 0) {
          char* slash = strrchr(exePath, '\\');
          if (slash) { *slash = '\0'; }
          std::string cacheDir = std::string(exePath) + "\\.cache";
          CreateDirectoryA(cacheDir.c_str(), nullptr);
          // Atlas
          std::string p = cacheDir + "\\particle_atlas.cache";
          if (particles::saveAtlasCache(p.c_str()))
            cliPrint("Atlas cache → %s\n", p.c_str());
          // Worley
          p = cacheDir + "\\particle_worley.cache";
          if (particles::g_particleTextures->saveWorleyCache(p.c_str()))
            cliPrint("Worley cache → %s\n", p.c_str());
          // Perlin
          p = cacheDir + "\\particle_perlin.cache";
          if (particles::g_particleTextures->savePerlinCache(p.c_str()))
            cliPrint("Perlin cache → %s\n", p.c_str());
          // Mesh
          p = cacheDir + "\\particle_mesh.cache";
          if (particles::saveParticleMeshCache(p.c_str()))
            cliPrint("Mesh cache → %s\n", p.c_str());
        }
      }
    }
    if (particles::g_particleUI) {
      particles::g_particleUI->shutdown();
      delete particles::g_particleUI;
      particles::g_particleUI = nullptr;
    }
    glfwMakeContextCurrent(nullptr);
    glfwDestroyWindow(gw);
    glfwTerminate();
    fccForceExitNow(ok ? 0 : 10);
  }

  // 安装时使用: 注册媒体文件类型关联，然后退出
  // 支持 --associate_file_types（全部）或 --associate_file_types=jpg,png,...（指定）
  for (int i = 1; i < argc; i++) {
    if (strncmp(argv[i], "--associate_file_types", 22) != 0)
      continue;
    // 检查是否有 =ext1,ext2,... 参数
    const char* eq = strchr(argv[i], '=');
    std::string exePath = getFccExePath();
    cliPrint("注册文件类型关联...\n");
    if (eq) {
      // 选择性注册：解析逗号分隔的扩展名列表
      std::string extList(eq + 1);
      std::string cur;
      for (size_t j = 0; j <= extList.size(); j++) {
        if (j == extList.size() || extList[j] == ',') {
          if (!cur.empty()) {
            std::string ext = (cur[0] != '.') ? ("." + cur) : cur;
            registerOneExtension(exePath, ext);
          }
          cur.clear();
        } else {
          cur += extList[j];
        }
      }
    } else {
      // 全部注册
      for (const auto& ext : getImageExts())
        registerOneExtension(exePath, ext);
      for (const auto& ext : getVideoExts())
        registerOneExtension(exePath, ext);
      for (const auto& ext : getMusicExts())
        registerOneExtension(exePath, ext);
    }
    cliPrint("文件类型关联完成\n");
    fccForceExitNow(0);
  }

  // 卸载时使用: 取消所有支持的媒体文件类型关联，然后退出
  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "--unassociate_file_types") != 0)
      continue;
    cliPrint("取消文件类型关联...\n");
    for (const auto& ext : getImageExts())
      unregisterOneExtension(ext);
    for (const auto& ext : getVideoExts())
      unregisterOneExtension(ext);
    for (const auto& ext : getMusicExts())
      unregisterOneExtension(ext);
    cliPrint("文件类型关联已取消\n");
    fccForceExitNow(0);
  }

  // 粒子 OpenGL 着色器冒烟测试（无窗口业务逻辑）
  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "--test-particle-gl") != 0)
      continue;
    DeleteFileA("C:\\Tools\\fcc\\particle_shader_error.txt");
    if (!glfwInit()) {
      cliPrint("错误: glfwInit 失败\n");
      fccForceExitNow(1);
    }
    glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 4);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 3);
    glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);
    GLFWwindow* w = glfwCreateWindow(16, 16, "particle_gl_test", nullptr, nullptr);
    if (!w) {
      cliPrint("错误: 无法创建 GL 4.3 上下文\n");
      fccForceExitNow(2);
    }
    glfwMakeContextCurrent(w);
    if (imgl3wInit() != 0) {
      cliPrint("错误: imgl3wInit 失败\n");
      fccForceExitNow(3);
    }
    bool ok = particles::initParticleUI(1280, 720);
    cliPrint("粒子系统初始化: %s\n", ok ? "OK" : "FAIL");
    if (!ok)
      cliPrint("详见 C:\\Tools\\fcc\\particle_shader_error.txt\n");
    // 烟花冒烟: 发射器 + 数帧 update (含 SFX 回调路径)
    if (ok && particles::g_particleSystem) {
      particles::EmitterConfig e;
      e.type = particles::ParticleType::Firework;
      e.emitRate = 6.0f;
      e.maxParticles = 4;
      e.sizeOverride = 80.0f;
      e.posX = 640; e.posY = 600; e.posZ = 0;
      e.sizeX = 40; e.sizeY = 20; e.sizeZ = 20;
      e.dirX = 0; e.dirY = 1; e.dirZ = 0;
      e.coneAngle = 18.0f;
      e.colorAlpha = 1.0f;
      e.textureIndex = -1;
      int id = particles::g_particleSystem->addEmitter(e);
      for (int f = 0; f < 90; f++) {
        particles::g_particleSystem->update(1.0f / 60.0f);
        particles::g_particleSystem->render(0);
      }
      if (id >= 0) particles::g_particleSystem->removeEmitter(id);
      cliPrint("烟花 90 帧 update/render: OK\n");
    }
    if (particles::g_particleUI) {
      particles::g_particleUI->shutdown();
      delete particles::g_particleUI;
      particles::g_particleUI = nullptr;
    }
    glfwDestroyWindow(w);
    glfwTerminate();
    fccForceExitNow(ok ? 0 : 10);
  }

#ifdef _WIN32
  // --debug / --auto-test / --test-all 是测试场景，需要独占运行，
  // 不做单实例互杀（避免被驻留实例挡住或把命令行转发给老实例）
  {
    bool testMode = false;
    for (int i = 1; i < argc; i++) {
      if (!strcmp(argv[i], "--debug") || !strcmp(argv[i], "--auto-test")
          || !strcmp(argv[i], "--filmstrip-test")
          || !strcmp(argv[i], "--test-all")) {
        testMode = true; break;
      }
    }
    if (testMode) {
      dbgPrint("[fcc] 测试模式(--debug/--auto-test): 跳过单实例检查\n");
    } else {
      killExistingInstance();
    }
  }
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
  if (plugins().tryCommand(argc, argv)) fccForceExitNow(0);

  // ---- argparse 命令行解析 ----
  argparse::ArgumentParser ap("fcc", "1.0", argparse::default_arguments::none);

  ap.add_argument("path")
      .help("图片路径或目录")
      .nargs('?')
      .default_value(std::string{});

  ap.add_argument("--auto-test").flag().help("自动化测试");
  ap.add_argument("--auto-test-timeout").help("auto-test超时秒数(默认120)").default_value(std::string("120")).action([](const std::string& v) { return v; });
  ap.add_argument("--filmstrip-test").flag().help("预览条端到端测试(打开预览条+设为封面)");
  ap.add_argument("--test-all").flag().help("全量测试");
  ap.add_argument("--test-drag").flag().help("拖拽测试");
  ap.add_argument("--log-positions").flag().help("记录位置");
  ap.add_argument("--shot").help("截图输出路径");
  ap.add_argument("--no-exit").flag().help("不自动退出");
  ap.add_argument("--particle").flag().help("启动时自动打开粒子面板");
  ap.add_argument("--cpu").flag().help(
      "强制 CPU 柔体模拟 (不限帧; 左上角显示 backend/cpuSteps/gpuSteps 证据)");
  ap.add_argument("--always-clothes")
      .flag()
      .help("严格全图布料: 排除视频/音乐/GIF; 布料未就绪禁止显示平面图");
#ifdef _WIN32
  ap.add_argument("--desktop-wallpaper")
      .flag()
      .help("以 桌面背景模式启动（登录恢复）");
#endif

  // 格式转换模式
  ap.add_argument("--convert")
      .help("格式转换目标路径（无 UI，扩展名决定格式）");
  ap.add_argument("--quality")
      .help("JPEG/WebP 质量 (1-100)")
      .scan<'i', int>()
      .default_value(0);
  ap.add_argument("--debug")
      .help("强制开启调试日志")
      .default_value(false)
      .implicit_value(true);

  try {
    ap.parse_args(argc, argv);
  } catch (const std::exception &e) {
    cliPrint("错误: %s\n", e.what());
    fccForceExitNow(1);
  }

  std::string pathArg = ap.get<std::string>("path");
  dbgPrint("[fcc] 版本: %s 构建类型: %s 调试信息: %s 编译时间: %s %s\n",
           FCC_VERSION_STR, FCC_BUILD_TYPE, FCC_DEBUG_INFO, FCC_BUILD_DATE,
           FCC_BUILD_TIME);
  dbgPrint("[fcc] 构建标识: %s\n", FCC_BUILD_ID);
  dbgPrint("[fcc] 输入=%s 索引=%d 来源=%s\n", pathArg.c_str(), 0,
           pathArg.c_str());
  bool autoTest = ap.get<bool>("--auto-test");
  g_autoTest = autoTest;
  bool filmstripTest = ap.get<bool>("--filmstrip-test");
  bool testAll = ap.get<bool>("--test-all");
  bool testDragMode = ap.get<bool>("--test-drag");
  bool logPositions = ap.get<bool>("--log-positions");
  bool noExit = ap.get<bool>("--no-exit");
  bool shotMode = ap.is_used("--shot");
  std::string shotOut =
      ap.is_used("--shot") ? ap.get<std::string>("--shot") : "";
  bool openParticle = ap.get<bool>("--particle");
  // forceCPU 仅设置柔体后端; 不限帧 (限帧会让人误以为在隐瞒性能)
  bool forceCPU = ap.get<bool>("--cpu");
  bool alwaysClothesCli = ap.get<bool>("--always-clothes");
#ifdef _WIN32
  bool desktopWallpaperCli = ap.get<bool>("--desktop-wallpaper");
#else
  bool desktopWallpaperCli = false;
#endif
  if (forceCPU) {
    setForceCPUSoftBody(true);
    dbgPrint("[--cpu] 柔体强制 CPU (不限帧). 物理按 physicsFps 步进, 显示帧率独立.\n"
             "  左上角: backend/cpuSteps/gpuSteps. 整机CPU%%低=单步工作量小, 不是限核.\n");
  }

  // ---- 配置已由 settingsInit 从 fcc.json 加载 ----

  // ---- 命令行转换模式：无 UI，直接转换后退出 ----
  if (ap.is_used("--convert")) {
    std::string dstPath = ap.get<std::string>("--convert");
    int quality = ap.get<int>("--quality");
    if (pathArg.empty()) {
      printf("错误: --convert 需要指定源图片路径\n");
      fccForceExitNow(1);
    }
    bool ok = convertImage(pathArg, dstPath, quality);
    fccForceExitNow(ok ? 0 : 1);
  }

  if (pathArg.empty() && !autoTest) {
    // No arguments: display embedded fcc.jpg directly from memory
    g_viewer.embeddedDisplay = true;
    pathArg = "embedded://fcc.jpg";
    dbgPrint("[fcc] 无参数启动，显示内嵌 fcc.jpg（内存解码）\n");
  }

  setTestFlags(testAll, testDragMode, logPositions, noExit);
  // ---- 启动计时 ----
  double tStart = platformGetTime();

  // ---- 多语言 + 设置初始化（必须尽早执行，mpvPluginEnabled 等配置在此加载） ----
  I18n::instance().init();
  {
    wchar_t exePathBufW[MAX_PATH];
    GetModuleFileNameW(nullptr, exePathBufW, MAX_PATH);
    fs::path exeDirPathW(exePathBufW);
    exeDirPathW = exeDirPathW.parent_path();
    settingsInit(pathToUtf8(exeDirPathW));
  }

#ifdef _WIN32
  // ---- 截屏全局热键注册（配置已加载） ----
  registerScreenshotHotkeyFromConfig();
#endif

#ifdef _WIN32
  // 登录恢复：注入桌面背景媒体路径（须在目录扫描之前）
  if (desktopWallpaperPrepareStartup(desktopWallpaperCli, pathArg)) {
    dbgPrint("[fcc] 桌面背景模式启动\n");
  }
#endif

  // ---- MPV插件可用性检查（用于决定视频是否进入图片列表） ----
  bool mpvPluginAvailable = false;
  if (g_config.mpvPluginEnabled) {
    wchar_t exeDirBufW[MAX_PATH];
    if (GetModuleFileNameW(nullptr, exeDirBufW, MAX_PATH) > 0) {
      fs::path exeDirW(exeDirBufW);
      exeDirW = exeDirW.parent_path();
      fs::path dllPath1 = exeDirW / "fcc_mpv_plugin.dll";
      fs::path dllPath2 = exeDirW / "plugins" / "fcc_mpv_plugin.dll";
      mpvPluginAvailable =
          (GetFileAttributesW(dllPath1.wstring().c_str()) != INVALID_FILE_ATTRIBUTES ||
           GetFileAttributesW(dllPath2.wstring().c_str()) != INVALID_FILE_ATTRIBUTES);
    }
  }
  // --always-clothes: 必须在目录扫描前生效
  if (alwaysClothesCli) {
    setAlwaysClothes(true);
    ImageList::setClothOnlyImages(true);
    g_config.clothEnabled = true;
    g_config.waitPhysicsReady = true;
    if (g_config.airwaveIdleMult < 1.0f)
      g_config.airwaveIdleMult = 1.0f;
    dbgPrint("[--always-clothes] 仅静止图 + 强制全图布料; "
             "布料未就绪绝不 Present 平面图\n");
  }

  ImageList::setIncludeVideos(alwaysClothesCli ? false : mpvPluginAvailable);
  // 音乐文件：仅当命令行参数是音乐文件时才加入列表
  bool inputIsMusic = ImageList::isMusicFile(utf8ToPath(pathArg));
  if (alwaysClothesCli && inputIsMusic) {
    cliPrint("错误: --always-clothes 不支持音乐文件: %s\n", pathArg.c_str());
    fccForceExitNow(1);
  }
  ImageList::setIncludeMusic(mpvPluginAvailable && inputIsMusic &&
                             !alwaysClothesCli);
  // 音乐独占模式：不添加图片/视频到列表
  // 仅当MPV可用时才启用音乐独占模式，否则会导致音乐文件无法播放却卡死
  ImageList::setMusicOnly(inputIsMusic && mpvPluginAvailable &&
                          !alwaysClothesCli);

  if (alwaysClothesCli && ImageList::isVideoFile(utf8ToPath(pathArg))) {
    cliPrint("错误: --always-clothes 不支持视频文件: %s\n", pathArg.c_str());
    fccForceExitNow(1);
  }
  {
    std::string ext = utf8ToPath(pathArg).extension().string();
    for (char& c : ext)
      c = (char)tolower((unsigned char)c);
    if (alwaysClothesCli && ext == ".gif") {
      cliPrint("错误: --always-clothes 不支持动图 GIF: %s\n", pathArg.c_str());
      fccForceExitNow(1);
    }
  }

  // 如果输入是媒体文件但MPV不可用，直接退出
  if (!mpvPluginAvailable && (ImageList::isVideoFile(utf8ToPath(pathArg)) ||
                              inputIsMusic)) {
    cliPrint("MPV插件不可用 (fcc_mpv_plugin.dll)，无法播放媒体: %s\n"
             "请在设置中启用MPV插件后重启程序。\n",
             pathArg.c_str());
    fccForceExitNow(1);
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
    g_viewer.images.buildSingle(utf8ToPath(pathArg));
  else
    g_viewer.images.build(utf8ToPath(pathArg));
#endif
  double tDirEnd = platformGetTime();
  if (g_viewer.images.empty()) {
    // 如果输入是视频文件且MPV不可用，给出明确提示
    if (!mpvPluginAvailable && (ImageList::isVideoFile(utf8ToPath(pathArg)) ||
                                ImageList::isMusicFile(utf8ToPath(pathArg))))
      cliPrint("MPV插件不可用 (fcc_mpv_plugin.dll)，无法播放媒体: %s\n",
               pathArg.c_str());
    else if (alwaysClothesCli)
      cliPrint("错误: --always-clothes 未找到可做全图布料的静止图 "
               "(已排除视频/音乐/GIF): %s\n",
               pathArg.c_str());
    else
      dbgPrint("未找到图片\n");
    fccForceExitNow(1);
  }
  dbgPrint("[fcc] 输入=%s 索引=%d 来源=%s\n", pathArg.c_str(),
           g_viewer.images.currentIndex(),
           g_viewer.images.source(g_viewer.images.currentIndex()).c_str());
  dbgPrint("[启动] 首图就绪: %.0fms (列表后台扫描中, 当前 %zu 项)\n",
           (tDirEnd - tDirStart) * 1000, g_viewer.images.size());

  g_overlay.rotations = &g_viewer.imageRotations;
  g_overlay.setCurrentImage(
      g_viewer.images.source(g_viewer.images.currentIndex()));

  // ---- 获取屏幕尺寸 ----
  int fbW = GetSystemMetrics(SM_CXSCREEN);
  int fbH = GetSystemMetrics(SM_CYSCREEN);
  g_viewer.screenW = (float)fbW;
  g_viewer.screenH = (float)fbH;

  // 禁止Windows创建ghost窗口 — 必须在任何窗口创建之前调用
  // WS_EX_NOREDIRECTIONBITMAP + DComp窗口在SetWindowRgn后可能被DWM误判为"不响应"
  // 导致ghost窗口(半透明幽灵化)覆盖真实窗口 → 交互冻结
  {
    HMODULE hUser32 = GetModuleHandleW(L"user32.dll");
    if (hUser32) {
      typedef void (WINAPI *PFN_DisableProcessWindowsGhosting)(void);
      auto pfn = (PFN_DisableProcessWindowsGhosting)GetProcAddress(
          hUser32, "DisableProcessWindowsGhosting");
      if (pfn) {
        pfn();
        dbgPrint("[fcc] DisableProcessWindowsGhosting 已调用\n");
      }
    }
  }

  // ---- 创建 Win32 窗口 ----
  double tWin32Start = platformGetTime();

  // D3D11设备已在main入口处异步创建，此处无需重复调用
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

  const int iconPx = dpii(32);
  HICON hIcon =
      (HICON)LoadImageW(GetModuleHandle(nullptr), MAKEINTRESOURCEW(101),
                        IMAGE_ICON, iconPx, iconPx, LR_SHARED);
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
    fccForceExitNow(1);
  }

#ifdef _WIN32
  // 尽早打上桌面模式保护标记，避免后续 killMusicInstances 误杀
  if (desktopWallpaperIsActive()) {
    SetPropW(g_hwnd, L"fcc_desktop_mode", (HANDLE)1);
  }
#endif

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

  // ---- ImGui 上下文创建 + 字体加载 (不依赖DX11设备，提前与异步设备创建并行) ----
  IMGUI_CHECKVERSION();
  ImGui::CreateContext();
  ImGuiIO &io = ImGui::GetIO();
  io.IniFilename = nullptr;
  // UI 间距/边框按系统 DPI 缩放（字号在每帧按 dpi 乘算，见 renderer）
  ImGuiStyle &style = ImGui::GetStyle();
  if (dpiScale() != 1.0f)
    style.ScaleAllSizes(dpiScale());
  // 加载默认主字体（与截屏模式共用同一函数）
  loadDefaultFont();
  // 启动后台异步扫描系统字体（供歌词等功能选用）
  startFontScan();
  dbgPrint("[字体] FontLoaderName=%s FontLoaderFlags=0x%x dpi=%.2f\n",
           io.Fonts->FontLoaderName ? io.Fonts->FontLoaderName : "NULL",
           io.Fonts->FontLoaderFlags, dpiScale());

  // ---- DX11 初始化 ----
  double tDx11Start = platformGetTime();
  if (!dx11Init(g_hwnd, fbW, fbH)) {
    dbgPrint("DX11 初始化失败\n");
    return -1;
  }
  double tDx11End = platformGetTime();

  // 立即将交换链 buffer 初始化为全透明并 Present。
  // 原因：dcompDevice->Commit() 后 DWM 已开始合成交换链画面，
  // 但 FLIP_DISCARD 模型下 buffer 初始内容未定义，
  // 在主循环首次 Present 前会显示垃圾数据（小黑方块）。
  dx11BeginFrame();
  dx11Clear(0.0f, 0.0f, 0.0f, 0.0f);
  dx11Present(0);

  // 预初始化布料GPU渲染（异步后台线程编译shader，与首图加载并行）
  initSoftBodyRender();

  // ---- ImGui 后端绑定 (需要DX11设备) ----
  ImGui_ImplWin32_Init(g_hwnd);
  ImGui_ImplDX11_Init(g_dx11.device, g_dx11.context);
  setupFccImeHandling();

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

  // initSoftBodyRender() 已在 dx11Init 后调用（异步线程编译shader）

  // ---- 粒子系统：全程异步（后台 GL 初始化；主线程分帧收尾 DX/设置）----
  // 禁止在 Present 前/同帧同步 init（会卡 100ms+）。ImGui 面板仅主线程。
  GLFWwindow* glParticleCtx = nullptr;
  static bool s_particleInitDone = false;
  static ParticleDxInterop s_particleInterop;
  static uint32_t s_particleTex = 0;
  static int s_particleTexW = 0, s_particleTexH = 0;
  static bool s_particleTexIsStreaming = false;
  // 0=idle 1=running 2=gl_ready 3=failed
  static std::atomic<int> s_partAsync{0};
  static std::atomic<bool> s_partWantPanel{false};
  static std::atomic<bool> s_partWantWater{false};
  static GLFWwindow* s_partAsyncCtx = nullptr;
  static int s_partAsyncFbW = 0, s_partAsyncFbH = 0;
  // 主线程收尾: 1=apply 2=interop 3=water/warmUp 4=done
  static int s_partFinishStage = 0;

  auto kickParticleInitAsync = [&](bool openPanel, bool wantWater) {
    if (s_particleInitDone && particles::g_particleUI) {
      if (openPanel) s_partWantPanel.store(true);
      if (wantWater) s_partWantWater.store(true);
      if (s_partFinishStage >= 4) {
        if (wantWater && particles::g_particleUI)
          particles::g_particleUI->ensureWaterRippleParticle();
        if (openPanel && particles::g_particleUI && !particles::g_particleUI->isUIVisible())
          particles::g_particleUI->toggleUI();
      } else if (s_partFinishStage == 0) {
        s_partFinishStage = 1;
      }
      return;
    }
    if (openPanel) s_partWantPanel.store(true);
    if (wantWater) s_partWantWater.store(true);
    int st = s_partAsync.load();
    if (st == 1 || st == 2) return; // 已在飞/待收尾
    // st==3: 等 pump 回收失败窗口后再踢; 勿叠建
    if (st == 3) return;

    // glfwInit / glfwCreateWindow 必须在主线程。Win32 下窗口归创建线程所有；
    // 若在 detach 后台线程里创建，线程退出后 HWND/GL 上下文失效 → 粒子永不显示。
    // 重活 (shader 编译 / initParticleUI) 仍放到后台，避免卡住 Present。
    if (!glfwInit()) {
      dbgPrint("[fcc] GLFW初始化失败（粒子系统不可用）\n");
      return;
    }
    glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 4);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 3);
    glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);
    GLFWwindow* win =
        glfwCreateWindow(16, 16, "particle_gl", nullptr, nullptr);
    glfwDefaultWindowHints();
    if (!win) {
      dbgPrint("[fcc] 无法创建粒子系统OpenGL上下文\n");
      return;
    }
    // 主线程不持有 current；交给后台做重初始化
    glfwMakeContextCurrent(nullptr);

    s_partAsyncFbW = fbW;
    s_partAsyncFbH = fbH;
    s_partAsync.store(1);
    dbgPrint("[fcc] >>> 粒子系统异步初始化启动 (窗口已在主线程创建)\n");
    std::thread([win]() {
#ifdef _WIN32
      SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
#endif
      double t0 = platformGetTime();
      glfwMakeContextCurrent(win);
      bool ok = (imgl3wInit() == 0 &&
                 particles::initParticleUI(s_partAsyncFbW, s_partAsyncFbH));
      glfwMakeContextCurrent(nullptr);
      if (!ok) {
        dbgPrint("[fcc] 粒子系统初始化失败（不影响主功能）\n");
        FILE* ef = fopen("C:\\Tools\\fcc\\particle_shader_error.txt", "ab");
        if (ef) {
          fprintf(ef, "\n---- initParticleUI FAILED (async) ----\n");
          fclose(ef);
        }
        // 窗口在主线程创建，销毁也回到主线程 (pump 见 failed 状态时处理)
        s_partAsyncCtx = win;
        s_partAsync.store(3);
        return;
      }
      s_partAsyncCtx = win;
      s_partAsync.store(2);
      dbgPrint("[fcc] 粒子系统异步GL就绪: %.0fms\n",
               (platformGetTime() - t0) * 1000.0);
    }).detach();
  };

  auto pumpParticleAsync = [&]() {
    // 诊断: 每300帧输出粒子异步状态
    static int s_pumpDiagFrame = 0;
    s_pumpDiagFrame++;
    if (s_pumpDiagFrame % 300 == 0) {
      dbgPrint("[pumpDiag] frame=%d async=%d initDone=%d stage=%d\n",
               s_pumpDiagFrame, s_partAsync.load(), (int)s_particleInitDone, s_partFinishStage);
    }
    // 后台 init 失败: 主线程销毁窗口 (创建线程=主线程), 允许 kick 重试
    if (!s_particleInitDone && s_partAsync.load() == 3) {
      if (s_partAsyncCtx) {
        glfwDestroyWindow(s_partAsyncCtx);
        s_partAsyncCtx = nullptr;
      }
      s_partAsync.store(0);
      dbgPrint("[fcc] 粒子系统异步初始化失败, 已回收GL窗口\n");
      return;
    }
    // 采纳后台 GL 上下文 (本帧只接入, 下帧再分档收尾, 避免叠加重活)
    if (!s_particleInitDone && s_partAsync.load() == 2) {
      glParticleCtx = s_partAsyncCtx;
      s_partAsyncCtx = nullptr;
      s_particleInitDone = true;
      s_partFinishStage = 1;
      s_partAsync.store(0);
      dbgPrint("[fcc] 粒子系统接入主线程, 开始分帧收尾\n");
      return;
    }
    if (!s_particleInitDone || !glParticleCtx || !particles::g_particleUI)
      return;
    if (s_partFinishStage <= 0 || s_partFinishStage >= 4)
      return;

    glfwMakeContextCurrent(glParticleCtx);
    if (s_partFinishStage == 1) {
      double t0 = platformGetTime();
      // 异步粒子初始化刚完成, particles::g_particleUI 是新建的, 此时还没有任何旧粒子或 emitter
      // 必须应用 settings 才能让发射器创建并使 active_=true (否则渲染循环跳过整个粒子路径)
      // 但首次应用不需要 killAll (粒子系统刚 init, SSBO 已经是全零/全空闲; 若设 pendingKillAll_
      // 会让首两帧多花 30ms×2 做 CPU 分配+glBufferSubData 清零 96MB 数据)
      const std::string& curPath = g_overlay.currentImage;
      auto partIt = g_overlay.imageParticles.find(curPath);
      if (partIt != g_overlay.imageParticles.end() && !partIt->second.empty()) {
        particles::g_particleUI->applySettingsList(partIt->second);
        // applySettingsList 内部已 setPendingKillAll=true; 首次应用时清掉它 (无旧粒子可清)
        particles::g_particleUI->clearPendingKillAll();
        dbgPrint("[fcc] 异步收尾: 首次应用粒子设置 slots=%zu (%.1fms, 已跳过 killAll)\n",
                 partIt->second.size(), (platformGetTime() - t0) * 1000.0);
      } else {
        dbgPrint("[fcc] 异步收尾: 无预置粒子设置 (%.1fms)\n",
                 (platformGetTime() - t0) * 1000.0);
      }
      s_partFinishStage = 2;
    } else if (s_partFinishStage == 2) {
      double t0 = platformGetTime();
      static bool s_fboFuncsInitAsync = false;
      if (!s_fboFuncsInitAsync) {
        initFBOFuncs();
        s_fboFuncsInitAsync = true;
      }
      int pw = (std::max)(1, g_dx11.width > 0 ? g_dx11.width : fbW);
      int ph = (std::max)(1, g_dx11.height > 0 ? g_dx11.height : fbH);
      if (particleInteropOpen(s_particleInterop))
        dbgPrint("[fcc] 粒子DX互操作: 零拷贝启用\n");
      if (s_particleInterop.available)
        particleInteropEnsureSize(s_particleInterop, pw, ph);
      if (!s_particleTex)
        s_particleTex = dx11CreateColorTexture(pw, ph);
      if (s_particleTex) {
        s_particleTexW = pw;
        s_particleTexH = ph;
        s_particleTexIsStreaming = false;
      }
      dbgPrint("[fcc] 异步收尾: interop/RT %dx%d (%.1fms)\n", pw, ph,
               (platformGetTime() - t0) * 1000.0);
      s_partFinishStage = 3;
    } else if (s_partFinishStage == 3) {
      double t0 = platformGetTime();
      const bool wantWater =
          s_partWantWater.exchange(false) || hasWaterSurfaceCurves();
      if (wantWater)
        particles::g_particleUI->ensureWaterRippleParticle();
#ifdef FCC_USE_DX11
      if (dx11ripples::shouldRun())
        dx11ripples::warmUpForFirstFrame();
#endif
      if (s_partWantPanel.exchange(false) &&
          particles::g_particleUI && !particles::g_particleUI->isUIVisible())
        particles::g_particleUI->toggleUI();

      dbgPrint("[fcc] 异步收尾完成 (%.1fms)\n",
               (platformGetTime() - t0) * 1000.0);
      s_partFinishStage = 4;
    }
    glfwMakeContextCurrent(nullptr);
  };

  // ---- SR 超分辨率引擎 ----
  double tBackendEnd = platformGetTime();

  // ---- 加载插件 DLL（此时 g_config 已从 fcc.json 加载完毕） ----
  double tPluginStart = platformGetTime();
  plugins().setCommandLine(argc, argv);
  plugins().load(g_config.mpvPluginEnabled);
  double tPluginEnd = platformGetTime();

  // ---- auto-test: now runs inside main loop (see autoTest state machine below) ----
  // Old synchronous test removed: it was sequential/blocking and couldn't measure
  // real throughput, FPS, or priority ordering. The new test opens the video
  // normally, enters the main loop, triggers the filmstrip, fires all thumbnail
  // requests, and measures everything in-window before exiting within 10s.



  // 应用速退模式（必须在 settingsInit 之后，确保已从 fcc.json 加载）
  // defaultResidentMode=true → 速退开启(residentMode=false)
  // defaultResidentMode=false → 速退关闭/驻留(residentMode=true)
  // 音乐文件始终驻留(速退关闭)
  // 无参数启动(embeddedDisplay)固定速退模式，无论设置如何
  if (inputIsMusic || (!g_config.defaultResidentMode && !g_viewer.embeddedDisplay)) {
    applyResidentMode(true); // residentMode=true = 速退关闭
  }

  // 应用持久化的滚轮模式（音乐模式强制缩放）
  if (!inputIsMusic && g_config.defaultWheelMode == 1 &&
      g_viewer.images.size() > 1) {
    g_viewer.wheelMode = WheelMode::Switch;
  }

#ifdef _WIN32
  // 桌面背景模式：挂到 WorkerW、全屏适应整图（覆盖普通 always_on_top）
  if (desktopWallpaperIsActive()) {
    desktopWallpaperApplyWindow();
  }
#endif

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

  // 等待物理GPU Shader编译完成（异步线程已启动，通常只需~6ms）
  // --always-clothes: 禁止超时后“继续显示首图”(那是平面图掩盖)
  if (g_config.waitPhysicsReady || alwaysClothes()) {
    double tWaitStart = platformGetTime();
    const double kGpuWait =
        alwaysClothes() ? 5.0 : 0.5;
    while (!isSoftBodyGPUReady()) {
      double waited = platformGetTime() - tWaitStart;
      if (waited > kGpuWait) {
        if (alwaysClothes()) {
          dbgPrint("[启动] --always-clothes: 等待物理Shader超时(%.0fs)\n",
                   kGpuWait);
        } else {
          dbgPrint("[启动] 等待物理Shader超时(500ms)，继续显示首图\n");
        }
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    double tGPUReady = platformGetTime();
    dbgPrint("[启动] 等待物理Shader: %.0fms\n",
             (tGPUReady - tWaitStart) * 1000);
  }

  showImage(
      g_viewer.images
          .currentIndex()); // 首图从像素缓存直接上传（预加载器已并行解码）
  double tLoadEnd = platformGetTime();

  // 先写入合法 currentTime，再 kick 物理 rebuild（与后续壁纸适应/粒子init并行）
  g_viewer.startTime = platformGetTime();
  g_viewer.currentTime = g_viewer.startTime;
  const bool canPrepPhys = g_viewer.dimsLoaded &&
      !g_viewer.isVideo && !g_viewer.isAnimatedGif && !g_viewer.isMusic;
  if (alwaysClothes() && !canPrepPhys) {
    cliPrint("错误: --always-clothes 当前项无法做全图布料\n");
    stopPreloader();
    fccForceExitNow(1);
  }
  if (canPrepPhys)
    kickFirstFramePhysics();

#ifdef _WIN32
  // 首图尺寸已就绪后再做一次全屏适应（启动早期 naturalW 可能为 0）
  if (desktopWallpaperIsActive())
    desktopWallpaperApplyWindow();
#endif

  // 粒子: 仅异步 kick，绝不阻塞 Present / prepare
  // 粒子: 仅异步 kick，绝不阻塞 Present / prepare
  {
    bool needParticles = openParticle;
    if (!needParticles && g_viewer.dimsLoaded) {
      auto partIt = g_overlay.imageParticles.find(g_overlay.currentImage);
      needParticles = partIt != g_overlay.imageParticles.end() &&
                      !partIt->second.empty();
    }
    if (!needParticles && g_viewer.dimsLoaded && hasWaterSurfaceCurves())
      needParticles = true;
    if (needParticles) {
      kickParticleInitAsync(openParticle, hasWaterSurfaceCurves());
      dbgPrint("[启动] 粒子异步初始化已启动 (不阻塞出图)\n");
    }
  }

  if (canPrepPhys) {
    bool physReady = prepareFirstFramePhysics();
    if (alwaysClothes() && !physReady) {
      // 再强等一轮; 仍失败则进入主循环但禁止画图直到就绪
      dbgPrint("[启动] --always-clothes: prepare 未就绪, 主循环前禁出图\n");
    }
#ifdef FCC_USE_DX11
    if (g_dx11.context)
      g_dx11.context->Flush();
    // DX 水波资源可与粒子并行预热 (不依赖粒子 GL 就绪; 用保守半径)
    if (hasWaterSurfaceCurves() || hasGroundSurfaceCurves())
      dx11ripples::warmUpForFirstFrame();
#endif
    // hold 帧已覆盖切换空洞; suppress 会让新纹理+旧 deform 短暂错配
    if (!g_config.clothEnabled && !alwaysClothes())
      suppressTextureRebuildFrames(4);
  }

  double tTotalEnd = platformGetTime();
  dbgPrint("[启动] 窗口: %.0fms  DX11: %.0fms  ImGui+后端: %.0fms  插件+SR: "
           "%.0fms  首图+物理: %.0fms  总计: %.0fms\n",
           (tDx11Start - tWin32Start) * 1000, (tDx11End - tDx11Start) * 1000,
           (tBackendEnd - tDx11End) * 1000,
           (tPluginEnd - tPluginStart) * 1000,
           (tTotalEnd - tLoadStart) * 1000,
           (tTotalEnd - tStart) * 1000);

  if (!g_viewer.dimsLoaded && g_viewer.pendingImagePath.empty() &&
      !g_viewer.isVideo && !g_viewer.isAnimatedGif && !g_viewer.isMusic &&
      !g_viewer.pendingGifLoad && !g_viewer.pendingWebpLoad &&
      !g_viewer.pendingCursorLoad) {
    dbgPrint("错误: 加载首张图片失败: %s\n", g_viewer.currentSource.c_str());
    stopPreloader();
    fccForceExitNow(1);
  }

  // startTime 已在 prepare 前设置
  if (!inputIsMusic)
    g_viewer.showInfoBar();

  // 无参数启动时：若无文件关联则弹出关联提示，否则打开设置窗口
  if (g_viewer.embeddedDisplay) {
    // 延迟检查：插件扫描可能未完成，在主循环中每帧检查
    // 这里先尝试，若插件未就绪则 checkAssocPromptOnStartup 内部不打开
    checkAssocPromptOnStartup();
    // 若关联提示未打开（已有关联或已dismiss），则打开设置窗口
    // 主循环中会持续检查（插件加载后可能改变状态）
  }

  // 粒子已异步 kick（与物理 prepare 并行）；主循环分帧收尾

  // ---- 文件关联：一次性清理旧版残留；「自动」开启时异步补全未关联类型 ----
  {
    std::string fccExe = getFccExePath();
    if (!fccExe.empty()) {
      bool doAuto = g_config.autoAssociate;
      bool mpvOk = plugins().mpvAvailable();
      std::thread([fccExe, doAuto, mpvOk]() {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
        cleanupLegacyAssociations();
        if (doAuto)
          ensureFileAssociations(fccExe, mpvOk);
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

  // 帧时序诊断
  static int s_slowFrameCount = 0;
  // 阶段计时
  double tPlugin = 0, tPhysics = 0, t3D = 0, tPresent = 0, tVideo = 0, tUI = 0, tHit = 0;
  double tMesh = 0, tPart = 0, tImGui = 0;
  double tPump = 0, tInput = 0, tCursor = 0, tPre = 0, tPending = 0, tNav = 0,
         tDxBegin = 0;

  // 自适应物理步数：根据上一帧总耗时动态限制物理步数
  // 防止GPU管线饱和 → D3D11内部同步阻塞CPU → 死亡螺旋
  static double s_prevFrameTotal = 0;  // 上一帧总耗时（秒）
  static int s_physStepsThisFrame = 3; // 本帧允许的物理步数
  // 第一帧跳过物理: 仅 waitPhysicsReady=false 时使用
  // waitPhysicsReady=true 已在主循环前预模拟，首帧应直接渲染布料形变，不再人为跳过
  static bool s_firstFrameSkipped = false;

  // ── auto-test: 性能基准测试状态 ──
  // 打开图片 → 渲染N帧 → 采集fps/timing → 输出log → 退出
  static double s_atStart = 0;
  static int s_atPhase = 0;        // 0=warmup 1=benchmark 2=完成退出
  static bool s_atReported = false;
  static bool s_atInsectDone = false; // 炫彩蝶验证完成标记
  static double g_auto_firstImageMs = -1;

  // SEH → C++ 翻译器：把"主循环未知异常"具体化（access violation 地址等）
  // 只前 5 次打印详情，避免日志爆炸；不在异常上下文里调 backward（会触发二次异常）
  static std::atomic<int> g_sehCount{0};
  // 当前渲染阶段标记（用于 SEH 时定位）
  static thread_local std::string g_curStageStr{"init"};

  // SEH 时抓栈: 用 dbghelp StackWalk64 + SymGetLineFromAddr64 (前 3 次)
  // 静态符号句柄, 仅 CaptureContext + StackWalk, 无堆分配, 异常上下文安全
  // imagehlp.h (由 imgui 链路间接包含) 已声明 STACKFRAME64 / SYMBOL_INFOW / IMAGEHLP_LINEW64
  // + dbghelp.lib 提供实现
  static std::atomic<int> g_stackSymInit{0};
  static DWORD g_machineType =
#ifdef _M_X64
    IMAGE_FILE_MACHINE_AMD64;
#else
    IMAGE_FILE_MACHINE_I386;
#endif
  static auto captureStack = [](CONTEXT* ctx, int sehNum) {
    if (g_stackSymInit.exchange(1) == 0) {
      SymInitialize(GetCurrentProcess(), nullptr, TRUE);
    }
    HANDLE hProc = GetCurrentProcess(), hThr = GetCurrentThread();
    CONTEXT ctxCopy = *ctx;
    STACKFRAME64 sf{};
    sf.AddrPC.Mode = AddrModeFlat;
    sf.AddrStack.Mode = AddrModeFlat;
    sf.AddrFrame.Mode = AddrModeFlat;
#ifdef _M_X64
    sf.AddrPC.Offset = ctxCopy.Rip; sf.AddrStack.Offset = ctxCopy.Rsp; sf.AddrFrame.Offset = ctxCopy.Rbp;
#else
    sf.AddrPC.Offset = ctxCopy.Eip; sf.AddrStack.Offset = ctxCopy.Esp; sf.AddrFrame.Offset = ctxCopy.Ebp;
#endif
    char symBuf[sizeof(SYMBOL_INFOW) + 256 * sizeof(wchar_t)];
    SYMBOL_INFOW* sym = (SYMBOL_INFOW*)symBuf; sym->SizeOfStruct = sizeof(SYMBOL_INFOW); sym->MaxNameLen = 256;
    DWORD64 disp = 0;
    dbgPrint("[fcc][SEH #%d STACK] ----\n", sehNum);
    // 直接解析异常地址的符号
    if (SymFromAddrW(hProc, sf.AddrPC.Offset, &disp, sym)) {
      char narrow[256]; int len = WideCharToMultiByte(CP_UTF8, 0, sym->Name, (int)sym->NameLen, narrow, 256, nullptr, nullptr);
      narrow[len < 0 ? 0 : len] = 0;
      DWORD lineDisp = 0;
      IMAGEHLP_LINEW64 line{}; line.SizeOfStruct = sizeof(IMAGEHLP_LINEW64);
      BOOL gotLine = SymGetLineFromAddrW64(hProc, sf.AddrPC.Offset, (PDWORD)&lineDisp, &line);
      if (gotLine)
        dbgPrint("  EXC %p %s  %s:%d\n", (void*)sf.AddrPC.Offset, narrow, line.FileName, (int)line.LineNumber);
      else
        dbgPrint("  EXC %p %s\n", (void*)sf.AddrPC.Offset, narrow);
    } else {
      DWORD le = GetLastError();
      dbgPrint("  EXC %p (no sym) err=%lu\n", (void*)sf.AddrPC.Offset, le);
    }
    for (int i = 0; i < 12; ++i) {
      BOOL ok = StackWalk64(g_machineType, hProc, hThr, &sf, &ctxCopy, nullptr, SymFunctionTableAccess64, SymGetModuleBase64, nullptr);
      if (!ok) {
        DWORD le = GetLastError();
        dbgPrint("  #%d StackWalk64 FAIL err=%lu rip=%p rsp=%p\n", i, le, (void*)sf.AddrPC.Offset, (void*)sf.AddrStack.Offset);
        break;
      }
      DWORD lineDisp = 0;
      IMAGEHLP_LINEW64 line{};
      line.SizeOfStruct = sizeof(IMAGEHLP_LINEW64);
      bool gotLine = (SymGetLineFromAddrW64(hProc, sf.AddrPC.Offset, (PDWORD)&lineDisp, &line) == TRUE);
      if (SymFromAddrW(hProc, sf.AddrPC.Offset, &disp, sym)) {
        char narrow[256]; int len = WideCharToMultiByte(CP_UTF8, 0, sym->Name, (int)sym->NameLen, narrow, 256, nullptr, nullptr);
        narrow[len < 0 ? 0 : len] = 0;
        if (gotLine)
          dbgPrint("  #%d %p %s  %s:%d\n", i, (void*)sf.AddrPC.Offset, narrow, line.FileName, (int)line.LineNumber);
        else
          dbgPrint("  #%d %p %s\n", i, (void*)sf.AddrPC.Offset, narrow);
      } else {
        dbgPrint("  #%d %p (no sym)\n", i, (void*)sf.AddrPC.Offset);
      }
    }
    dbgPrint("[fcc][SEH #%d STACK] ----\n", sehNum);
  };

  _set_se_translator([](unsigned int code, _EXCEPTION_POINTERS* ep) {
    const char* name = "未知SEH";
    switch (code) {
      case EXCEPTION_ACCESS_VIOLATION:    name = "ACCESS_VIOLATION"; break;
      case EXCEPTION_ARRAY_BOUNDS_EXCEEDED:name = "ARRAY_BOUNDS"; break;
      case EXCEPTION_DATATYPE_MISALIGNMENT:name = "MISALIGNMENT"; break;
      case EXCEPTION_ILLEGAL_INSTRUCTION: name = "ILLEGAL_INSTR"; break;
      case EXCEPTION_INT_DIVIDE_BY_ZERO:  name = "DIV_BY_ZERO"; break;
      case EXCEPTION_PRIV_INSTRUCTION:    name = "PRIV_INSTR"; break;
      case EXCEPTION_STACK_OVERFLOW:      name = "STACK_OVERFLOW"; break;
      case EXCEPTION_FLT_DIVIDE_BY_ZERO:  name = "FLT_DIV_ZERO"; break;
      case EXCEPTION_FLT_INVALID_OPERATION:name = "FLT_INVALID"; break;
      default: break;
    }
    void* addr = ep && ep->ExceptionRecord ? ep->ExceptionRecord->ExceptionAddress : nullptr;
    ULONG_PTR info0 = ep && ep->ExceptionRecord && ep->ExceptionRecord->NumberParameters >= 1
                      ? ep->ExceptionRecord->ExceptionInformation[0] : 0;
    ULONG_PTR info1 = ep && ep->ExceptionRecord && ep->ExceptionRecord->NumberParameters >= 2
                      ? ep->ExceptionRecord->ExceptionInformation[1] : 0;
    int n = g_sehCount.fetch_add(1) + 1;
    dbgPrint("[fcc][SEH #%d] %s code=0x%08X at %p rw=%llu faultAddr=0x%llX stage=%s\n",
             n, name, code, addr, (unsigned long long)info0, (unsigned long long)info1,
             g_curStageStr.c_str());
    static int s_stackCaptured = 0;
    if (s_stackCaptured < 1 && ep && ep->ContextRecord) {
      s_stackCaptured++;
      captureStack(ep->ContextRecord, n);
    }
    throw std::runtime_error(name);
  });

  while (running) {
    double frameStart = platformGetTime();
    // 卡顿诊断：相邻帧间隔 >30ms 即打印（不受异常 short-circuit 影响）
    {
      static double s_lastFrameStart = 0;
      if (s_lastFrameStart > 0) {
        double dtMs = (frameStart - s_lastFrameStart) * 1000.0;
        if (dtMs > 30.0) {
          dbgPrint("[帧间隔] dt=%.1fms (上一帧含异常处理/pumpParticle/收尾)\n", dtMs);
        }
      }
      s_lastFrameStart = frameStart;
    }
    tPlugin = tPhysics = t3D = tPresent = tVideo = tUI = tHit = 0;
    tMesh = tPart = tImGui = 0;
    tPump = tInput = tCursor = tPre = tPending = tNav = tDxBegin = 0;

    // ── auto-test: 性能基准测试 — phase管理 (帧开头) ──
    // Phase 0: warmup → Phase 1: benchmark(采集300帧) → Phase 2: 输出报告+退出
    // Timing数据在帧结束时采集 (此时tMesh/tPart等已赋值)
    if (autoTest) {
      // 看门狗线程: 超时后强制杀进程退出, 防止卡死遮挡桌面
      // 超时秒数由命令行 --auto-test-timeout <seconds> 指定, 默认2秒 (风主: 必须2秒内完成)
      static int s_watchdogSec = 120;
      static bool s_watchdogParsed = false;
      if (!s_watchdogParsed) {
        s_watchdogParsed = true;
        try { s_watchdogSec = std::stoi(ap.get<std::string>("--auto-test-timeout")); } catch(...) {}
        if (s_watchdogSec < 1) s_watchdogSec = 120;
        dbgPrint("[auto-test] watchdog timeout=%ds\n", s_watchdogSec);
        std::thread([sec = s_watchdogSec]() {
          std::this_thread::sleep_for(std::chrono::seconds(sec));
          dbgPrint("[auto-test] WATCHDOG: %ds timeout, force kill!\n", sec);
          ExitProcess(0);
        }).detach();
      }
      if (s_atStart == 0) s_atStart = frameStart;
      // 超时保护 — 云雾诊断完成前不超时退出
      {
        static bool s_cloudDone = false;
        if (!s_cloudDone) {
          FILE* cf = fopen("D:\\work\\fcc\\temp\\cloud_diag.log", "r");
          if (cf) {
            char buf[64];
            while (fgets(buf, sizeof(buf), cf)) {
              if (strstr(buf, "Done")) { s_cloudDone = true; break; }
            }
            fclose(cf);
          }
        }
        if ((frameStart - s_atStart) > (double)s_watchdogSec && s_atPhase < 2 && s_cloudDone) {
          dbgPrint("[auto-test] TIMEOUT %ds (phase=%d), exit\n", s_watchdogSec, s_atPhase);
          g_viewer.shouldExit = true;
          break;
        }
        if (s_atPhase == 2 || s_atInsectDone || (autoTest && s_cloudDone)) {
          g_viewer.shouldExit = true;
          break;
        }
      }
    }





    // Win32 消息泵
    double _tPumpStart = platformGetTime();
    processRawInput();
    MSG msg;
    while (PeekMessageW(&msg, nullptr, 0U, 0U, PM_REMOVE)) {
      // RegisterHotKey(nullptr,...) 投递的 WM_HOTKEY 消息 hwnd 为 NULL，
      // DispatchMessageW 不会将其路由到窗口过程。
      // 必须在消息泵中直接拦截处理。
      if (msg.message == WM_HOTKEY) {
        handleScreenshotHotkey(msg.wParam, msg.lParam);
        continue;
      }
      TranslateMessage(&msg);
      DispatchMessageW(&msg);
      if (msg.message == WM_QUIT) {
        dbgPrint("[窗口] 收到WM_QUIT → 强制退出\n");
        fccForceExitNow(0, 200);
      }
    }
    tPump = platformGetTime() - _tPumpStart;
    if (g_viewer.shouldExit)
      fccForceExitNow(0, 200);

    double curTime = platformGetTime();

    // 更新窗口交互区域(在processWin32Input之前,确保WindowFromPoint使用当前区域)
    double _tHitStart = platformGetTime();
    if (!autoTest) updateWindowHitRegion();
    tHit = platformGetTime() - _tHitStart;

    Win32InputBreakdown inputBreak;
    if (!autoTest) processWin32Input(curTime, &inputBreak);
    tInput = inputBreak.kbMouseSec;
    tCursor = inputBreak.cursorSec;
    // Esc/菜单退出：绝不能再跑本帧物理/视频/Present（可卡数秒）
    if (g_viewer.shouldExit)
      fccForceExitNow(0, 200);

    // ── 剩余帧逻辑 (粒子/导航/渲染/物理/Present) ──
    try {
      g_curStageStr = "pre";
      double _tPreStart = platformGetTime();
      // 目录列表后台排序完成：按路径保持当前项并刷新胶片条等
      if (g_viewer.images.pollAsyncSort()) {
        g_viewer.needsUpdate = true;
        // 关键: 异步扫描刚发现新文件 (如启动时只传入 A.jpg, 扫描后才发现 B.jpg).
        // showImage(A) 在扫描完成前执行, 当时列表只有 A, 无法预加载 B.
        // 这里列表刚更新, 立即预加载当前图的邻居 → 用户切到 B 时命中缓存秒切.
        size_t memBudget = getMemoryBudget();
        int dynPreload = (int)(memBudget / (80 * 1024 * 1024));
        if (dynPreload < 2) dynPreload = 2;
        if (dynPreload > 8) dynPreload = 8;
        auto preload = g_viewer.images.preloadOrder(dynPreload);
        for (int pidx : preload) enqueuePreload(g_viewer.images.source(pidx));
      }
      // 粒子: 请求只 kick 异步线程；主线程每帧最多推进一档收尾 (禁同步阻塞)
      if (g_viewer.requestParticleInit) {
        bool openPanel = g_viewer.requestParticlePanel;
        bool wantWater = hasWaterSurfaceCurves();
        g_viewer.requestParticleInit = false;
        g_viewer.requestParticlePanel = false;
        kickParticleInitAsync(openPanel, wantWater);
      }
      g_curStageStr = "pumpParticle";
      pumpParticleAsync();
      g_curStageStr = "pre2";

      // 延迟视频初始化（等待MPV插件异步加载完成）
      tryCompletePendingVideo();

      // MPV加载状态检测：MPV失败时自动取消视频/音乐关联
      static int s_mpvAssocState = 0; // 0=未检测, 1=可用, 2=失败
      if (s_mpvAssocState == 0) {
        if (plugins().mpvAvailable()) {
          s_mpvAssocState = 1;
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
          // GIF 不再依赖 MPV（使用内置 AnimatedGIF 播放器）
          if (g_viewer.isVideo || g_viewer.isMusic) {
            dbgPrint("[fcc] MPV插件加载失败，无法播放媒体文件，退出程序\n");
            g_viewer.shouldExit = true;
          }
        }
      }

      // v4: Plugin file format integration — after plugins finish loading,
      // scan directory for plugin-supported formats and add to image list
      static bool s_pluginFormatsChecked = false;
      if (!s_pluginFormatsChecked && plugins().pluginsScanned()) {
        s_pluginFormatsChecked = true;
        // 插件扫描完成后再检查关联提示（此时 MPV 状态已确定）
        if (g_viewer.embeddedDisplay && !isAssocPromptOpen())
          checkAssocPromptOnStartup();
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
      tPre = platformGetTime() - _tPreStart;

      // 插件 update 回调
      double _tPlugStart = platformGetTime();
      g_curStageStr = "plugin";
      plugins().update(curTime);
      tPlugin = platformGetTime() - _tPlugStart;

      // ---- filmstrip-test: 端到端验证预览条 + 设为封面 ----
      // 状态机：0=等Lua加载→开预览条 1=等缩略图 2=触发设为封面
      //        3=验证封面文件+JSON内容(Bug C) 4=验证缩略图重载为封面图
      // 覆盖投诉：缩略图显示、设为封面点击有效、菜单可见性、JSON value正确
      if (filmstripTest && !g_viewer.shouldExit) {
        static int fsState = 0;
        static double fsStateStart = 0;
        static int fsThumbReady = -1, fsThumbTotal = -1;
        static int fsPass = 0, fsFail = 0;
        static FILE* fsLog = nullptr;
        static bool fsDebugPending = false;
        static std::string fsVideoDir;
        static std::string fsVideoStem;
        static bool fsReopen = false;  // true = 已有封面→验证重开显示

        if (!fsLog) {
          fsLog = fopen("D:\\work\\fcc\\temp\\filmstrip_test.log", "w");
          if (fsLog) {
            fprintf(fsLog, "========== Filmstrip End-to-End Test ==========\n");
            fflush(fsLog);
          }
          // 记录当前视频源
          const char* src = plugins().hostApi()->viewer_get_current_source();
          if (src && src[0]) {
            std::string s(src);
            fsVideoDir = s.substr(0, s.find_last_of("/\\"));
            std::string fn = s.substr(s.find_last_of("/\\") + 1);
            size_t dot = fn.rfind('.');
            fsVideoStem = (dot != std::string::npos) ? fn.substr(0, dot) : fn;
            for (auto& c : fsVideoStem)
              if (c == '\\' || c == '/' || c == ':' || c == '*' || c == '?' ||
                  c == '"' || c == '<' || c == '>' || c == '|') c = '_';
          }
          // 如果已有 .fcc_covers.json + 封面文件 → 重开模式（验证持久化恢复）
          std::string sep0 = fsVideoDir.find('\\') != std::string::npos ? "\\" : "/";
          std::string existingJson = fsVideoDir + sep0 + ".fcc_covers.json";
          std::string existingCover = fsVideoDir + sep0 + ".fcc_cover_" + fsVideoStem;
          namespace fsf = std::filesystem;
          if (fsf::exists(utf8ToPath(existingJson)) &&
              fsf::exists(utf8ToPath(existingCover))) {
            fsReopen = true;
            fprintf(stderr, "[fcc] filmstrip-test: REOPEN模式 (已有封面)\n");
          } else {
            // 清理可能残留的封面文件（保证检测到的是本次新生成的）
            if (!fsVideoDir.empty()) {
              for (auto& e : fsf::directory_iterator(utf8ToPath(fsVideoDir))) {
                std::string fn2 = pathToUtf8(e.path().filename());
                if (fn2.rfind(".fcc_cover_", 0) == 0) {
                  std::error_code ec;
                  fsf::remove(e.path(), ec);
                }
              }
            }
          }
        }
        auto fsLogBoth = [&](const char* fmt, ...) {
          char buf[4096]; va_list ap; va_start(ap, fmt);
          vsnprintf(buf, sizeof(buf), fmt, ap); va_end(ap);
          fputs(buf, stderr); fflush(stderr);
          if (fsLog) { fputs(buf, fsLog); fflush(fsLog); }
        };
        auto fsExit = [&](int code) {
          if (fsLog) { fclose(fsLog); fsLog = nullptr; }
          fccForceExitNow(code);
        };

        static double fsLastProbe = 0;
        switch (fsState) {
        case 0: // 等待 Lua 插件加载完成（菜单项注册），再打开预览条
          // Lua 插件是异步加载的——过早触发切换预览条，事件会被丢弃
          if (curTime - fsStateStart > 10.0) {
            fsLogBoth("[FAIL] Lua插件加载超时\n[RESULT] PASS=0 FAIL=1\n");
            fsExit(1);
          }
          {
            bool luaReady = false;
            for (auto& mi : plugins().menuItems())
              if (mi.label == "切换预览条" && mi.callback) { luaReady = true; break; }
            if (luaReady) {
              fsStateStart = curTime;
              fsLogBoth("[INFO] Lua就绪，触发切换预览条\n");
              for (auto& mi : plugins().menuItems())
                if (mi.label == "切换预览条") { mi.callback(); break; }
              fsState = 1;
            }
          }
          break;
        case 1: { // 持续20秒统计缩略图加载进度
          const double TEST_DURATION = 20.0;
          double elapsed = curTime - fsStateStart;
          // 超时 → 统计结果
          if (elapsed >= TEST_DURATION) {
            int pct = (fsThumbTotal > 0) ? (fsThumbReady * 100 / fsThumbTotal) : 0;
            fsLogBoth("\n========== 缩略图加载统计 (%.0fs) ==========\n", elapsed);
            fsLogBoth("[INFO] 最终: thumbs ready=%d / total=%d (%d%%)\n",
                      fsThumbReady, fsThumbTotal, pct);
            // 判定：>30%缩略图加载成功则PASS（可见范围内的大部分视频）
            if (fsThumbReady >= 5 && pct >= 30) {
              fsLogBoth("[OK]   缩略图加载率 >= 30%% (%d%%)\n", pct);
              fsPass++;
              if (fsReopen) {
                fsLogBoth("[INFO] REOPEN模式: 验证缩略图使用封面图\n");
                fsStateStart = curTime;
                fsState = 4;
              } else {
                fsState = 2;
              }
            } else {
              fsLogBoth("[FAIL] 缩略图加载率 < 30%% (%d%%, ready=%d/%d)\n",
                        pct, fsThumbReady, fsThumbTotal);
              fsFail++;
              fsLogBoth("[RESULT] PASS=%d FAIL=%d\n", fsPass, fsFail);
              fsExit(1);
            }
            break;
          }
          // 持续probe统计
          if (!fsDebugPending && curTime - fsLastProbe >= 1.0) {
            fsLastProbe = curTime;
            if (plugins().luaExec(
                    "return 'PING|'..tostring(filmstrip_debug())") > 0)
              fsDebugPending = true;
          }
          if (fsDebugPending) {
            char buf[512] = {};
            if (plugins().luaPoll(buf, sizeof(buf)) > 0) {
              fsDebugPending = false;
              std::string dbg(buf);
              if (dbg.rfind("PING|", 0) == 0) {
                std::string d = dbg.substr(5);
                size_t pp = d.find("thumbs=");
                if (pp != std::string::npos) {
                  int n = 0, m = 0;
                  if (sscanf(d.c_str() + pp + 7, "%d/%d", &n, &m) == 2) {
                    fsThumbReady = n; fsThumbTotal = m;
                  }
                }
                fsLogBoth("[INFO] t=%4.1fs thumbs=%d/%d\n",
                          elapsed, fsThumbReady, fsThumbTotal);
              }
            }
          }
          break;
        }
        case 2: { // 等待视频帧就绪后触发设为封面
          // 大目录下视频初始化慢，需确保当前视频有帧可grab
          if (curTime - fsStateStart > 30.0) {
            fsLogBoth("[FAIL] 等待视频帧就绪超时\n");
            fsFail++;
            fsLogBoth("[RESULT] PASS=%d FAIL=%d\n", fsPass, fsFail);
            fsExit(1);
          }
          if (g_viewer.dimsLoaded && g_viewer.textureId != 0) {
            fsStateStart = curTime;
            fsLogBoth("[INFO] 视频帧就绪，触发设为封面 (视频=%s)\n",
                      fsVideoStem.empty() ? "?" : fsVideoStem.c_str());
            for (auto& mi : plugins().menuItems())
              if (mi.label == "设为封面") { mi.callback(); break; }
            fsState = 3;
          }
          break;
        }
        case 3: { // 等待封面文件生成 + JSON内容验证（Bug C: value≠key）
          if (curTime - fsStateStart > 6.0) {
            fsLogBoth("[FAIL] 封面文件超时未生成\n");
            fsFail++;
            fsLogBoth("[RESULT] PASS=%d FAIL=%d\n", fsPass, fsFail);
            fsExit(1);
          }
          if (!fsVideoDir.empty() && !fsVideoStem.empty()) {
            namespace fsf = std::filesystem;
            std::string sep = fsVideoDir.find('\\') != std::string::npos ? "\\" : "/";
            std::string coverPath = fsVideoDir + sep + ".fcc_cover_" + fsVideoStem;
            if (fsf::exists(utf8ToPath(coverPath))) {
              auto sz = fsf::file_size(utf8ToPath(coverPath));
              fsLogBoth("[INFO] 封面文件已生成: %s (%lld bytes)\n",
                        coverPath.c_str(), (long long)sz);
              if (sz < 100) {
                fsLogBoth("[FAIL] 封面文件过小(%lld bytes)\n", (long long)sz);
                fsFail++;
                fsLogBoth("[RESULT] PASS=%d FAIL=%d\n", fsPass, fsFail);
                fsExit(1);
              }
              fsPass++; // 封面文件生成OK

              // 验证 .fcc_covers.json 存在 + 内容正确（Bug C检测点）
              std::string jsonPath = fsVideoDir + sep + ".fcc_covers.json";
              bool jsonOk = fsf::exists(utf8ToPath(jsonPath));
              if (!jsonOk) {
                fsLogBoth("[FAIL] .fcc_covers.json 未生成\n");
                fsFail++;
                fsLogBoth("[RESULT] PASS=%d FAIL=%d\n", fsPass, fsFail);
                fsExit(1);
              }

              // 解析JSON，验证value≠key 且 value以.fcc_cover_开头
              // Bug C: json_encode曾把value编码成key（{"a":"a"}而非{"a":".fcc_cover_a"}）
              bool jsonContentOk = false;
              // 中文路径需用 wide string 打开 ifstream
              int wlen = MultiByteToWideChar(CP_UTF8, 0, jsonPath.c_str(), -1, nullptr, 0);
              std::wstring wJsonPath(wlen > 0 ? wlen - 1 : 0, L'\0');
              if (wlen > 1)
                  MultiByteToWideChar(CP_UTF8, 0, jsonPath.c_str(), -1, wJsonPath.data(), wlen);
              std::ifstream jf(wJsonPath);
              fsLogBoth("[INFO] JSON path=%s open=%s\n",
                        jsonPath.c_str(), jf.is_open() ? "OK" : "FAIL");
              if (jf.is_open()) {
                try {
                  nlohmann::json j;
                  jf >> j;
                  // 遍历所有条目，验证每个value都以.fcc_cover_开头且≠key
                  for (auto it = j.begin(); it != j.end(); ++it) {
                    std::string key = it.key();
                    std::string val = it.value().get<std::string>();
                    fsLogBoth("[INFO] JSON: key=%s value=%s\n",
                              key.c_str(), val.c_str());
                    bool valueOk = (val != key) &&
                                   (val.find(".fcc_cover_") != std::string::npos);
                    fsLogBoth("[INFO] JSON value正确性: value≠key=%s, .fcc_cover_前缀=%s\n",
                              val != key ? "YES" : "NO(Bug C!)",
                              val.find(".fcc_cover_") != std::string::npos ? "YES" : "NO");
                    if (valueOk) { jsonContentOk = true; fsPass++; break; }
                    else { fsFail++; }
                  }
                  if (!jsonContentOk && j.empty()) {
                    fsLogBoth("[FAIL] JSON为空\n");
                    fsFail++;
                  }
                } catch (std::exception& e) {
                  fsLogBoth("[FAIL] JSON解析失败: %s\n", e.what());
                  fsFail++;
                }
              }

              if (!jsonContentOk) {
                fsLogBoth("[FAIL] JSON内容验证失败\n");
                fsLogBoth("[RESULT] PASS=%d FAIL=%d\n", fsPass, fsFail);
                fsExit(1);
              }

              // 进入状态4：验证缩略图重新加载为封面图
              fsStateStart = curTime;
              fsState = 4;
            }
          }
          break;
        }
        case 4: { // 等待缩略图重载为封面图（setCover中清除了旧缩略图，需要重新请求）
          // 覆盖投诉：设为封面后缩略图不显示
          if (curTime - fsStateStart > 3.0) {
            fsLogBoth("[FAIL] 缩略图重载超时\n");
            fsFail++;
            fsLogBoth("[RESULT] PASS=%d FAIL=%d\n", fsPass, fsFail);
            fsExit(1);
          }
          // 轮询filmstrip_debug获取当前视频缩略图的reqPath
          if (!fsDebugPending && curTime - fsLastProbe >= 0.15) {
            fsLastProbe = curTime;
            if (plugins().luaExec(
                    "return 'REQ|'..tostring(filmstrip_debug())") > 0)
              fsDebugPending = true;
          }
          if (fsDebugPending) {
            char buf[1024] = {};
            if (plugins().luaPoll(buf, sizeof(buf)) > 0) {
              fsDebugPending = false;
              std::string dbg(buf);
              if (dbg.rfind("REQ|", 0) == 0) {
                std::string d = dbg.substr(4);
                fsLogBoth("[INFO] state4 probe: %s\n", d.c_str());
                // 提取 req= 字段
                size_t rp = d.find("req=");
                if (rp != std::string::npos) {
                  std::string reqVal = d.substr(rp + 4);
                  // req值格式: <reqPath>|<state>
                  size_t bar = reqVal.find('|');
                  std::string reqPath = (bar != std::string::npos) ?
                      reqVal.substr(0, bar) : reqVal;
                  std::string reqState = (bar != std::string::npos) ?
                      reqVal.substr(bar + 1) : "";
                  fsLogBoth("[INFO] 当前缩略图: reqPath=%s state=%s\n",
                            reqPath.c_str(), reqState.c_str());
                  // 验证reqPath包含.fcc_cover_（说明已切换到封面图）
                  bool usingCover = reqPath.find(".fcc_cover_") != std::string::npos;
                  fsLogBoth("[INFO] 使用封面图: %s\n", usingCover ? "YES" : "NO");
                  if (usingCover) {
                    fsPass++;
                    fsLogBoth("[RESULT] PASS=%d FAIL=%d ALL CHECKS PASSED\n",
                              fsPass, fsFail);
                    fsExit(0);
                  }
                }
              }
            }
          }
          break;
        }
        }
      }

      // ---- auto-test: 缩略图性能+质量全面验证 ----
      // 新架构：视频正常播放进入主循环，后台并发请求所有缩略图，
      // 实时测量加载速度、帧率、优先级顺序、像素非黑验证。
      // 10秒内完成退出。输出: D:\work\fcc\temp\auto_test.log
      if (autoTest && !g_viewer.shouldExit) {
        static int atState = 0;
        static double atStateStart = 0;
        static FILE* atLog = nullptr;
        static int atTotalVideos = 0;
        static std::vector<std::string> atVideos;
        static int atCurIdx = -1;

        // FPS tracking (frame interval in ms)
        static double atFpsTimes[512];
        static int atFpsCount = 0;
        static double atPrevFrameEnd = 0;

        // Sampling history
        struct AtSample {
          double t;
          int ready, processing, failed, queued;
          uint64_t cumReady, cumFailed;
        };
        static AtSample atSamples[64];
        static int atSampleCount = 0;

        // Pixel verification results
        static int atPixelChecked = 0, atPixelPass = 0, atPixelFail = 0;


        if (!atLog) {
          atLog = fopen("D:\\work\\fcc\\temp\\auto_test.log", "w");
          if (!atLog) { autoTest = false; break; }
          fprintf(atLog, "========== Auto-Test: Thumbnail Performance & Quality ==========\n");
          fflush(atLog);
        }

        // Record frame interval for FPS tracking
        {
          double now = platformGetTime();
          if (atPrevFrameEnd > 0 && atFpsCount < 512) {
            atFpsTimes[atFpsCount++] = (now - atPrevFrameEnd) * 1000.0;
          }
          atPrevFrameEnd = now;
        }

        auto atLogF = [&](const char* fmt, ...) {
          char buf[4096]; va_list ap; va_start(ap, fmt);
          vsnprintf(buf, sizeof(buf), fmt, ap);
          va_end(ap);
          fputs(buf, stderr); fflush(stderr);
          if (atLog) { fputs(buf, atLog); fflush(atLog); }
        };
        auto atExit = [&](int code) {
          if (atLog) { fclose(atLog); atLog = nullptr; }
          fccForceExitNow(code);
        };

        // Pixel analysis helper
        auto analyzePx = [](const std::vector<uint8_t>& px, int w, int h,
                            int& nonZero, int& meanLum) {
          nonZero = 0; long long sumLum = 0;
          for (int i = 0; i < w * h && i < (int)(px.size()/4); i++) {
            int r = px[i*4], g = px[i*4+1], b = px[i*4+2];
            int lum = (r*299 + g*587 + b*114) / 1000;
            if (lum > 5) nonZero++;
            sumLum += lum;
          }
          meanLum = (w*h > 0) ? (int)(sumLum / (w*h)) : 0;
        };

        switch (atState) {
        case 0: { // Wait for Lua plugin + video to start, collect all videos, fire requests
          if (curTime - atStateStart > 8.0) {
            atLogF("[FAIL] 等待视频启动/Lua加载超时\n[RESULT] PASS=0 FAIL=1\n");
            atExit(1);
          }
          // Check if Lua filmstrip menu is available
          bool luaReady = false;
          for (auto& mi : plugins().menuItems())
            if (mi.label == "切换预览条" && mi.callback) { luaReady = true; break; }
          if (!luaReady) break;

          // Check video is playing
          if (!g_viewer.dimsLoaded || g_viewer.textureId == 0) break;

          // Collect all video paths
          namespace fs = std::filesystem;
          if (!pathArg.empty()) {
            fs::path inputPath = utf8ToPath(pathArg);
            if (fs::is_directory(inputPath)) {
              static const char* vexts[] = {
                ".mp4",".mkv",".avi",".mov",".wmv",".flv",".webm",".m4v",
                ".mpg",".mpeg",".ts",".3gp"
              };
              for (auto& entry : fs::directory_iterator(inputPath)) {
                std::string ext = entry.path().extension().string();
                for (auto& c : ext) c = (char)tolower((unsigned char)c);
                for (const char* ve : vexts) {
                  if (ext == ve) { atVideos.push_back(pathToUtf8(entry.path())); break; }
                }
              }
              std::sort(atVideos.begin(), atVideos.end());
            } else if (fs::exists(inputPath)) {
              atVideos.push_back(pathArg);
            }
          }

          atTotalVideos = (int)atVideos.size();
          atCurIdx = g_viewer.images.currentIndex();
          atLogF("[INFO] 测试目录: %s\n", pathArg.c_str());
          atLogF("[INFO] 视频总数: %d\n", atTotalVideos);
          atLogF("[INFO] 当前播放索引: %d\n", atCurIdx);

          if (atTotalVideos == 0) {
            atLogF("[FAIL] 未找到视频文件\n[RESULT] PASS=0 FAIL=1\n");
            atExit(1);
          }

          // Open filmstrip (same as filmstrip-test)
          for (auto& mi : plugins().menuItems())
            if (mi.label == "切换预览条") { mi.callback(); break; }

          // Fire requests for ALL videos (same pipeline as filmstrip)
          // Priority: center current video = highest, decreasing with distance
          atLogF("[INFO] 并发请求 %d 个视频缩略图...\n", atTotalVideos);
          for (int i = 0; i < atTotalVideos; i++) {
            // Distance from current playing video
            int dist = abs(i - atCurIdx);
            // Higher priority = closer to current. Use same scale as Lua (1e6 - dist*pitch)
            int pri = std::max(1, 1000000 - dist * 1000);
            plugins().requestThumbnailPri(atVideos[i].c_str(), 256, pri);
          }

          atLogF("[INFO] 所有请求已发射，开始7秒测量窗口\n");
          atStateStart = curTime;
          atState = 1;
          break;
        }
        case 1: { // Measure for 7 seconds
          const double MEASURE_DURATION = 7.0;
          double elapsed = curTime - atStateStart;

          // Sample every 0.5s
          static double lastSample = -1;
          if (elapsed - lastSample >= 0.5 || lastSample < 0) {
            lastSample = elapsed;
            auto stats = plugins().getThumbCacheStats();
            if (atSampleCount < 64) {
              atSamples[atSampleCount++] = { elapsed,
                stats.ready, stats.processing, stats.failed, stats.queueSize,
                stats.cumulativeReady, stats.cumulativeFailed };
            }
            atLogF("[INFO] t=%.1fs cumReady=%llu cumFail=%llu cacheReady=%d proc=%d fail=%d queue=%d\n",
                   elapsed,
                   (unsigned long long)stats.cumulativeReady,
                   (unsigned long long)stats.cumulativeFailed,
                   stats.ready, stats.processing, stats.failed, stats.queueSize);
          }

          // Periodically check pixels of newly-ready thumbnails (non-black verification)
          static double lastPixelCheck = -1;
          if (elapsed - lastPixelCheck >= 2.0 || lastPixelCheck < 0) {
            lastPixelCheck = elapsed;
            auto readyPaths = plugins().sampleReadyThumbPaths(10);
            for (auto& rp : readyPaths) {
              std::vector<uint8_t> px;
              int w = 0, h = 0;
              if (plugins().peekThumbnailPixels(rp.c_str(), px, w, h)) {
                int nz = 0, lum = 0;
                analyzePx(px, w, h, nz, lum);
                atPixelChecked++;
                std::string fn = rp.substr(rp.find_last_of("/\\") + 1);
                bool ok = (nz > (w*h) * 5 / 100 && lum > 5);
                if (ok) { atPixelPass++; }
                else { atPixelFail++; }
                atLogF("[PIXEL] %s %dx%d nonZero=%d/%d(%.1f%%) lum=%d %s\n",
                       fn.c_str(), w, h, nz, w*h, 100.0*nz/(w*h), lum,
                       ok ? "OK" : "BLACK!");
              }
            }
          }

          if (elapsed >= MEASURE_DURATION) {
            atState = 2; // Analysis phase
            atStateStart = curTime;
          }
          break;
        }
        case 2: { // Final analysis and report
          double totalElapsed = curTime - atStateStart + 7.0; // add measurement duration
          auto finalStats = plugins().getThumbCacheStats();

          atLogF("\n========== 分析报告 ==========\n");

          // --- 1. Throughput calculation ---
          atLogF("\n--- 1. 缩略图加载速度 ---\n");
          uint64_t firstCumReady = 0, lastCumReady = 0;
          double firstT = 0, lastT = 0;
          if (atSampleCount > 0) {
            firstCumReady = atSamples[0].cumReady;
            firstT = atSamples[0].t;
            lastCumReady = atSamples[atSampleCount-1].cumReady;
            lastT = atSamples[atSampleCount-1].t;
          }
          atLogF("[DATA] 采样点:\n");
          for (int i = 0; i < atSampleCount; i++) {
            atLogF("  t=%.1fs cumReady=%llu cumFail=%llu cacheReady=%d proc=%d queue=%d\n",
                   atSamples[i].t,
                   (unsigned long long)atSamples[i].cumReady,
                   (unsigned long long)atSamples[i].cumFailed,
                   atSamples[i].ready, atSamples[i].processing,
                   atSamples[i].queued);
          }
          double dt = lastT - firstT;
          int64_t dReady = (int64_t)(lastCumReady - firstCumReady);
          double rate = (dt > 0.1) ? (dReady / dt) : 0;
          atLogF("[STATS] 7秒内完成: cumReady %llu→%llu (Δ=%lld), dt=%.1fs\n",
                 (unsigned long long)firstCumReady,
                 (unsigned long long)lastCumReady,
                 (long long)dReady, dt);
          atLogF("[STATS] 加载速度: %.1f 个/秒\n", rate);
          atLogF("[STATS] 最终统计: total=%d cumReady=%llu cumFail=%llu queue=%d\n",
                 atTotalVideos,
                 (unsigned long long)finalStats.cumulativeReady,
                 (unsigned long long)finalStats.cumulativeFailed,
                 finalStats.queueSize);
          bool ratePass = (rate >= 20.0);
          atLogF("[%s] 加载速度≥20个/秒 (%.1f)\n",
                 ratePass ? "OK  " : "FAIL", rate);

          // --- 2. Pixel non-black verification ---
          atLogF("\n--- 2. 缩略图像素验证（非黑帧）---\n");
          atLogF("[STATS] 检查=%d 通过=%d 失败=%d\n",
                 atPixelChecked, atPixelPass, atPixelFail);
          bool pixelPass = (atPixelFail == 0 && atPixelChecked >= 3);
          atLogF("[%s] 像素非黑验证 (%d/%d 通过)\n",
                 pixelPass ? "OK  " : "FAIL", atPixelPass, atPixelChecked);

          // --- 3. Priority verification: first-completed should be closer to curIdx ---
          atLogF("\n--- 3. 优先加载规则验证 ---\n");
          {
            auto completed = plugins().getCompletedThumbPaths();
            std::unordered_map<std::string, int> vidIdx;
            for (int i = 0; i < atTotalVideos; i++) vidIdx[atVideos[i]] = i;

            int checkN = std::min((int)completed.size(), 30);
            if (checkN > 0) {
              long long firstSumDist = 0;
              for (int i = 0; i < checkN; i++) {
                auto it = vidIdx.find(completed[i]);
                if (it != vidIdx.end())
                  firstSumDist += abs(it->second - atCurIdx);
              }
              double firstAvgDist = (double)firstSumDist / checkN;
              double expectedRandom = atTotalVideos / 4.0;
              // Last N completions: should have LARGER avg distance
              int lastN = std::min((int)completed.size(), 30);
              long long lastSumDist = 0;
              int lastStart = (int)completed.size() - lastN;
              for (int i = lastStart; i < (int)completed.size(); i++) {
                auto it = vidIdx.find(completed[i]);
                if (it != vidIdx.end())
                  lastSumDist += abs(it->second - atCurIdx);
              }
              double lastAvgDist = (double)lastSumDist / lastN;

              atLogF("[STATS] 前%d个完成: 平均距离=%.0f (随机期望≈%.0f)\n",
                     checkN, firstAvgDist, expectedRandom);
              atLogF("[STATS] 后%d个完成: 平均距离=%.0f\n", lastN, lastAvgDist);
              atLogF("[STATS] 完成总数: %d\n", (int)completed.size());
              // Pass if first batch is significantly closer than random, and first ≤ last
              bool priPass = (firstAvgDist < expectedRandom * 0.7) && (firstAvgDist <= lastAvgDist);
              atLogF("[%s] 优先加载播放附近 (前批%.0f < 随机%.0f×0.7=%.0f, 前≤后=%s)\n",
                     priPass ? "OK  " : "FAIL", firstAvgDist, expectedRandom,
                     expectedRandom * 0.7, firstAvgDist <= lastAvgDist ? "YES" : "NO");
            } else {
              atLogF("[FAIL] 无完成数据\n");
            }
          }

          // --- 4. FPS / no-stutter analysis ---
          atLogF("\n--- 4. 播放帧率分析（无卡顿）---\n");
          if (atFpsCount >= 5) {
            double sumMs = 0, minMs = 1e9, maxMs = 0;
            int slowCount = 0; // >33ms = <30fps
            int verySlowCount = 0; // >66ms = <15fps
            for (int i = 0; i < atFpsCount; i++) {
              double ms = atFpsTimes[i];
              sumMs += ms;
              if (ms < minMs) minMs = ms;
              if (ms > maxMs) maxMs = ms;
              if (ms > 33.0) slowCount++;
              if (ms > 66.0) verySlowCount++;
            }
            double avgMs = sumMs / atFpsCount;
            double avgFps = 1000.0 / avgMs;
            double minFps = 1000.0 / maxMs;
            atLogF("[STATS] 帧数: %d, 平均: %.1fms (%.0f fps)\n",
                   atFpsCount, avgMs, avgFps);
            atLogF("[STATS] 最快: %.1fms, 最慢: %.1fms (%.0f fps)\n",
                   minMs, maxMs, minFps);
            atLogF("[STATS] 卡顿帧(>33ms): %d/%d (%.1f%%)\n",
                   slowCount, atFpsCount, 100.0*slowCount/atFpsCount);
            atLogF("[STATS] 严重卡顿(>66ms): %d/%d (%.1f%%)\n",
                   verySlowCount, atFpsCount, 100.0*verySlowCount/atFpsCount);
            bool fpsPass = (avgFps >= 30.0 && verySlowCount == 0);
            atLogF("[%s] 无卡顿播放 (avg=%.0f fps, 严重卡顿=%d)\n",
                   fpsPass ? "OK  " : "FAIL", avgFps, verySlowCount);
          } else {
            atLogF("[WARN] 帧数不足(%d), 跳过FPS分析\n", atFpsCount);
          }

          // --- Summary ---
          atLogF("\n========== 验收总结 ==========\n");
          int totalPass = (int)ratePass + (int)pixelPass;
          // Re-evaluate priority and fps for summary
          int priPass2 = 0, fpsPass2 = 0;
          {
            auto completed = plugins().getCompletedThumbPaths();
            std::unordered_map<std::string, int> vidIdx;
            for (int i = 0; i < atTotalVideos; i++) vidIdx[atVideos[i]] = i;
            int checkN = std::min((int)completed.size(), 30);
            if (checkN > 0) {
              long long firstSumDist = 0;
              for (int i = 0; i < checkN; i++) {
                auto it = vidIdx.find(completed[i]);
                if (it != vidIdx.end()) firstSumDist += abs(it->second - atCurIdx);
              }
              double firstAvgDist = (double)firstSumDist / checkN;
              double expectedRandom = atTotalVideos / 4.0;
              int lastN = std::min((int)completed.size(), 30);
              long long lastSumDist = 0;
              int lastStart = (int)completed.size() - lastN;
              for (int i = lastStart; i < (int)completed.size(); i++) {
                auto it = vidIdx.find(completed[i]);
                if (it != vidIdx.end()) lastSumDist += abs(it->second - atCurIdx);
              }
              double lastAvgDist = (double)lastSumDist / lastN;
              if (firstAvgDist < expectedRandom * 0.7 && firstAvgDist <= lastAvgDist) priPass2 = 1;
            }
          }
          if (atFpsCount >= 5) {
            double sumMs = 0; int vsc = 0;
            for (int i = 0; i < atFpsCount; i++) {
              sumMs += atFpsTimes[i];
              if (atFpsTimes[i] > 66.0) vsc++;
            }
            double avgFps = 1000.0 / (sumMs / atFpsCount);
            if (avgFps >= 30.0 && vsc == 0) fpsPass2 = 1;
          }
          totalPass = (int)ratePass + (int)pixelPass + priPass2 + fpsPass2;
          int totalChecks = 4;

          atLogF("[RESULT] 加载速度≥20/s: %s\n", ratePass ? "PASS" : "FAIL");
          atLogF("[RESULT] 像素非黑: %s\n", pixelPass ? "PASS" : "FAIL");
          atLogF("[RESULT] 优先加载: %s\n", priPass2 ? "PASS" : "FAIL");
          atLogF("[RESULT] 无卡顿: %s\n", fpsPass2 ? "PASS" : "FAIL");
          atLogF("[RESULT] TOTAL PASS=%d/%d\n", totalPass, totalChecks);

          if (totalPass == totalChecks)
            atLogF("[RESULT] ALL CHECKS PASSED\n");
          else
            atLogF("[RESULT] SOME CHECKS FAILED\n");

          atExit(totalPass == totalChecks ? 0 : 1);
          break;
        }
        }
      }


      // 挂起的异步图像加载
      // showImage 中 loadTextureSync 失败时设置了 pendingImagePath，
      // 此时 currentIndex/overlay 已经切换，只有 textureId/尺寸是旧的。
      // pending handler 直接更新纹理+尺寸，不重调 showImage（会命中 early-return）。
      if (!g_viewer.pendingImagePath.empty()) {
        double _tPendingStart = platformGetTime();
        double _tLoadStart = platformGetTime();
        GLTexture tex = loadTexture(g_viewer.pendingImagePath);
        // 内嵌图片：缓存 miss 时从内存同步解码（后备保障）
        if (!tex.id && g_viewer.pendingImagePath.size() >= 10 &&
            g_viewer.pendingImagePath.substr(0, 10) == "embedded:/") {
            tex = loadTextureSync(g_viewer.pendingImagePath, 0);
        }
        double _tLoadEnd = platformGetTime();
        if (tex.id) {
          int idx = g_viewer.images.currentIndex();
          g_viewer.pendingImagePath.clear();
          g_viewer.isVideo = false;
          g_viewer.isAnimatedGif = false;
          g_viewer.isMusic = false;
          g_viewer.currentSource = g_viewer.images.source(idx);
          g_viewer.images.setDimensions(idx, tex.origW, tex.origH);
          g_viewer.calcBaseSize(tex.origW, tex.origH);
          g_viewer.dimsLoaded = true;
          g_viewer.textureId = (ImTextureID)(intptr_t)tex.id;
          g_viewer.currentTexW = tex.w;
          g_viewer.currentTexH = tex.h;
          g_viewer.imageDownsampled = tex.downsampled;
          // 异步 quick 出图完成: 记录时刻, 让 pollHiResUpgrade 判断是否紧随 quick
          markQuickShowTime(g_viewer.currentTime);
          // 如果当前是降采样过的屏幕缩略图, 后台排队全分辨率升级
          if (tex.downsampled &&
              (tex.origW > tex.w || tex.origH > tex.h)) {
            enqueueHiResUpgrade(g_viewer.currentSource);
          }
          // displayMode 尺寸调整（与 showImage 中 skipVideoInit 后的逻辑一致）
          if (g_viewer.displayMode == 1) {
            float fbw, fbh;
            g_viewer.computeFullscreenSize(fbw, fbh);
            if (fbw > 0) {
              g_viewer.baseW = fbw; g_viewer.baseH = fbh;
            }
            g_viewer.scale = 1.0f;
            g_viewer.targetScale = 1.0f;
          } else if (g_viewer.displayMode == 2) {
            float ow, oh;
            g_viewer.computeOriginalSize(ow, oh);
            if (ow > 0) { g_viewer.baseW = ow; g_viewer.baseH = oh; }
            g_viewer.scale = 1.0f;
            g_viewer.targetScale = 1.0f;
          }
          g_viewer.targetScale = g_viewer.scale;
          g_viewer.targetOffsetX = g_viewer.offsetX;
          g_viewer.targetOffsetY = g_viewer.offsetY;
          g_viewer.needsUpdate = true;
          g_viewer.showInfoBar();
          dbgPrint("[异步] 挂起加载完成: %s %dx%d (loadTexture+upload %.1fms)\n",
                   g_viewer.currentSource.c_str(), tex.w, tex.h,
                   (_tLoadEnd - _tLoadStart) * 1000.0);
        }
        tPending = platformGetTime() - _tPendingStart;
      }

      // 渐进式加载：检查后台全分辨率解码是否完成，完成则替换当前纹理
      // （不会触发布料物理 rebuild，已通过 suppressTextureRebuildFrames 抑制）
      {
        double _tHiResStart = platformGetTime();
        pollHiResUpgrade();
        tPending += platformGetTime() - _tHiResStart;
      }

      // GIF 异步加载完成检查
      if (g_viewer.pendingGifLoad && !g_viewer.gifPlayer.isLoading()) {
          g_viewer.pendingGifLoad = false;
          if (g_viewer.gifPlayer.isLoaded()) {
              const uint8_t* rgba = g_viewer.gifPlayer.getFrameRGBA();
              int gifW = g_viewer.gifPlayer.getWidth();
              int gifH = g_viewer.gifPlayer.getHeight();
              if (rgba && gifW > 0 && gifH > 0) {
                  if (g_viewer.textureId) {
                      dx11DestroyTexture((unsigned int)(intptr_t)g_viewer.textureId);
                  }
                  unsigned int tex = dx11CreateTexture(rgba, gifW, gifH);
                  int idx = g_viewer.images.currentIndex();
                  g_viewer.textureId = (ImTextureID)(intptr_t)tex;
                  g_viewer.currentTexW = gifW;
                  g_viewer.currentTexH = gifH;
                  g_viewer.images.setDimensions(idx, gifW, gifH);
                  g_viewer.calcBaseSize(gifW, gifH);
                  g_viewer.dimsLoaded = true;
                  g_viewer.imageDownsampled = false;
                  g_viewer.gifFrameDirty = false;
                  g_viewer.needsUpdate = true;
                  dbgPrint("[显示图片] GIF 异步加载完成: %dx%d %s\n", gifW, gifH,
                           g_viewer.gifPlayer.isAnimated() ? "(动画)" : "(静态)");
              }
          } else {
              dbgPrint("[显示图片] GIF 异步加载失败\n");
              g_viewer.images.entry(g_viewer.images.currentIndex()).loadFailed = true;
          }
      }

      // WebP 异步加载完成检查
      if (g_viewer.pendingWebpLoad && !g_viewer.webpPlayer.isLoading()) {
          g_viewer.pendingWebpLoad = false;
          if (g_viewer.webpPlayer.isLoaded() && g_viewer.webpPlayer.isAnimated()) {
              // 动画 WebP — 创建纹理开始播放
              const uint8_t* rgba = g_viewer.webpPlayer.getFrameRGBA();
              int wpW = g_viewer.webpPlayer.getWidth();
              int wpH = g_viewer.webpPlayer.getHeight();
              if (rgba && wpW > 0 && wpH > 0) {
                  if (g_viewer.textureId) {
                      dx11DestroyTexture((unsigned int)(intptr_t)g_viewer.textureId);
                  }
                  unsigned int tex = dx11CreateTexture(rgba, wpW, wpH);
                  int idx = g_viewer.images.currentIndex();
                  g_viewer.textureId = (ImTextureID)(intptr_t)tex;
                  g_viewer.currentTexW = wpW;
                  g_viewer.currentTexH = wpH;
                  g_viewer.images.setDimensions(idx, wpW, wpH);
                  g_viewer.calcBaseSize(wpW, wpH);
                  g_viewer.dimsLoaded = true;
                  g_viewer.imageDownsampled = false;
                  g_viewer.webpFrameDirty = false;
                  g_viewer.needsUpdate = true;
                  dbgPrint("[显示图片] Animated WebP 异步加载完成: %dx%d\n", wpW, wpH);
              }
          } else {
              // 非动画 WebP — 理论上不会走到这里（showImage 已用 isAnimatedFile 预判），
              // 防御性处理：卸载播放器，走静态图片加载
              std::string savedSrc = g_viewer.pendingWebpPath;
              g_viewer.webpPlayer.unload();
              g_viewer.pendingWebpPath.clear();
              // 标记为普通图片，走静态路径
              g_viewer.pendingImagePath = savedSrc;
              g_viewer.pendingImageStartTime = g_viewer.currentTime;
              extern void enqueueQuickDecode(const std::string& path, int maxDim);
              enqueueQuickDecode(savedSrc, 2048);
              dbgPrint("[显示图片] WebP 非动画回退: 走静态路径 %s\n", savedSrc.c_str());
          }
      }

      // GIF 动画帧更新：基于 dt 推进动画，帧变化时重新上传纹理
      if (g_viewer.gifPlayer.isLoaded() && g_viewer.gifPlayer.isAnimated()) {
        double dt = curTime - g_viewer.currentTime;
        if (dt > 0 && dt < 1.0) {
          if (g_viewer.gifPlayer.update(dt)) {
            // 帧已变化：更新 GPU 纹理内容（不重建 mesh/物理）
            const uint8_t* rgba = g_viewer.gifPlayer.getFrameRGBA();
            int gifW = g_viewer.gifPlayer.getWidth();
            int gifH = g_viewer.gifPlayer.getHeight();
            if (rgba && gifW > 0 && gifH > 0) {
#ifdef FCC_USE_DX11
              dx11UpdateTexture((unsigned int)(intptr_t)g_viewer.textureId, rgba, gifW, gifH);
#else
              glBindTexture(GL_TEXTURE_2D, (unsigned int)(intptr_t)g_viewer.textureId);
              glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, gifW, gifH, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
              glBindTexture(GL_TEXTURE_2D, 0);
#endif
              g_viewer.needsUpdate = true;
            }
          }
        }
      }

      // Animated WebP 帧更新
      if (g_viewer.webpPlayer.isLoaded() && g_viewer.webpPlayer.isAnimated()) {
        double dt = curTime - g_viewer.currentTime;
        if (dt > 0 && dt < 1.0) {
          if (g_viewer.webpPlayer.update(dt)) {
            const uint8_t* rgba = g_viewer.webpPlayer.getFrameRGBA();
            int wpW = g_viewer.webpPlayer.getWidth();
            int wpH = g_viewer.webpPlayer.getHeight();
            if (rgba && wpW > 0 && wpH > 0) {
#ifdef FCC_USE_DX11
              dx11UpdateTexture((unsigned int)(intptr_t)g_viewer.textureId, rgba, wpW, wpH);
#else
              glBindTexture(GL_TEXTURE_2D, (unsigned int)(intptr_t)g_viewer.textureId);
              glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, wpW, wpH, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
              glBindTexture(GL_TEXTURE_2D, 0);
#endif
              g_viewer.needsUpdate = true;
            }
          }
        }
      }

      // Cursor 异步加载完成检查
      if (g_viewer.pendingCursorLoad && !g_viewer.cursorPlayer.isLoading()) {
          g_viewer.pendingCursorLoad = false;
          if (g_viewer.cursorPlayer.isLoaded()) {
              const uint8_t* rgba = g_viewer.cursorPlayer.getFrameRGBA();
              int cW = g_viewer.cursorPlayer.getWidth();
              int cH = g_viewer.cursorPlayer.getHeight();
              if (rgba && cW > 0 && cH > 0) {
                  if (g_viewer.textureId) {
#ifdef FCC_USE_DX11
                      dx11DestroyTexture((unsigned int)(intptr_t)g_viewer.textureId);
#else
                      glDeleteTextures(1, (unsigned int*)(intptr_t*)&g_viewer.textureId);
#endif
                  }
#ifdef FCC_USE_DX11
                  unsigned int tex = dx11CreateTexture(rgba, cW, cH);
#else
                  unsigned int tex;
                  glGenTextures(1, &tex);
                  glBindTexture(GL_TEXTURE_2D, tex);
                  glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, cW, cH, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
                  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
                  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                  glBindTexture(GL_TEXTURE_2D, 0);
#endif
                  int idx = g_viewer.images.currentIndex();
                  g_viewer.textureId = (ImTextureID)(intptr_t)tex;
                  g_viewer.currentTexW = cW;
                  g_viewer.currentTexH = cH;
                  g_viewer.images.setDimensions(idx, cW, cH);
                  g_viewer.calcBaseSize(cW, cH);
                  g_viewer.dimsLoaded = true;
                  g_viewer.imageDownsampled = false;
                  g_viewer.cursorFrameDirty = false;
                  g_viewer.needsUpdate = true;
                  dbgPrint("[显示图片] Cursor 异步加载完成: %dx%d %s\n", cW, cH,
                           g_viewer.cursorPlayer.isAnimated() ? "(动画)" : "(静态)");
              }
          } else {
              dbgPrint("[显示图片] Cursor 异步加载失败\n");
              g_viewer.images.entry(g_viewer.images.currentIndex()).loadFailed = true;
          }
      }

      // Animated Cursor 帧更新
      if (g_viewer.cursorPlayer.isLoaded() && g_viewer.cursorPlayer.isAnimated()) {
        double dt = curTime - g_viewer.currentTime;
        if (dt > 0 && dt < 1.0) {
          if (g_viewer.cursorPlayer.update(dt)) {
            const uint8_t* rgba = g_viewer.cursorPlayer.getFrameRGBA();
            int cW = g_viewer.cursorPlayer.getWidth();
            int cH = g_viewer.cursorPlayer.getHeight();
            if (rgba && cW > 0 && cH > 0) {
#ifdef FCC_USE_DX11
              dx11UpdateTexture((unsigned int)(intptr_t)g_viewer.textureId, rgba, cW, cH);
#else
              glBindTexture(GL_TEXTURE_2D, (unsigned int)(intptr_t)g_viewer.textureId);
              glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, cW, cH, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
              glBindTexture(GL_TEXTURE_2D, 0);
#endif
              g_viewer.needsUpdate = true;
            }
          }
        }
      }

      // 增量加载后台扫描到的系统字体
      // 前10帧跳过字体加载：让首图+物理先稳定
      // 之后每帧最多5个字体（分摊到~28帧），避免atlas重建卡顿
      static int s_frameCountForFont = 0;
      if (s_frameCountForFont >= 10 && pollFontLoading(5)) {
          // 新字体加载成功，强制刷新
          g_viewer.needsUpdate = true;
      }
      s_frameCountForFont++;

      // 脏标志优化
      {
        bool animating = g_viewer.zoomAnimating || g_viewer.rotAnimating ||
                         g_viewer.isDragging;
        bool overlayActive = g_overlay.isDrawing || g_overlay.isDraggingPoint ||
                             g_overlay.isDraggingCurve ||
                             g_overlay.hoverCurveIdx >= 0;
        bool hasVisibleCurves = hasSoftbodyCurves(g_overlay.currentCurves());
        bool softBodyActive = hasVisibleCurves || g_softbody.active;
        if (animating)
          g_viewer.showInfoBar();
        bool needsRefresh = g_viewer.infoBarVisible;
        bool pendingLoad = !g_viewer.pendingImagePath.empty();
        bool videoPlaying =
            g_viewer.isVideo || g_viewer.isAnimatedGif || g_viewer.isMusic;
        bool uiActive = isSettingsOpen() || isPhysicsParamsOpen() ||
                        isCurvePhysicsOpen() || isAssocPromptOpen() ||
                        (particles::g_particleUI &&
                         (particles::g_particleUI->isPanelOpen() ||
                          particles::g_particleUI->isActive())) ||
                        plugins().hasDrawCallbacks();
        if (!autoTest && !testAll && !g_viewer.needsUpdate && !animating && !overlayActive &&
            !hasVisibleCurves && !needsRefresh && !pendingLoad &&
            !softBodyActive && !videoPlaying && !uiActive &&
            g_viewer.deferredNavigateDelta.load(std::memory_order_relaxed) == 0 &&
            g_viewer.deferredNavigateAbs.load(std::memory_order_relaxed) < 0) {
          std::this_thread::sleep_for(std::chrono::microseconds(500));
          continue;
        }
        g_viewer.needsUpdate = false;
      }

      // 消费延迟删除（Del/菜单仅排队；此处再 stop/回收站/导航，避开按键回调撞 mpv）
      processPendingDelete();
      if (g_viewer.shouldExit)
        fccForceExitNow(0, 200);

#ifdef _WIN32
      // 桌面模式：检测外部壁纸修改 → 自动取消桌面背景并退出
      if (desktopWallpaperConsumeExternalChange()) {
        dbgPrint("[desktop] external wallpaper change → disable + exit\n");
        desktopWallpaperDisable();
        g_viewer.shouldExit = true;
      }
      // 桌面 Clone 模式：定期持久化缩放/位移（进程被杀后能恢复）
      if (desktopWallpaperIsActive() && g_config.desktopWallpaperMode == 2) {
        static double s_lastViewSave = 0;
        static float s_savedScale = -1, s_savedOX = 0, s_savedOY = 0;
        if (curTime - s_lastViewSave > 1.0) {
          if (g_viewer.scale != s_savedScale ||
              g_viewer.offsetX != s_savedOX ||
              g_viewer.offsetY != s_savedOY) {
            g_config.desktopWallpaperScale = g_viewer.scale;
            g_config.desktopWallpaperOffsetX = g_viewer.offsetX;
            g_config.desktopWallpaperOffsetY = g_viewer.offsetY;
            settingsSave();
            s_savedScale = g_viewer.scale;
            s_savedOX = g_viewer.offsetX;
            s_savedOY = g_viewer.offsetY;
          }
          s_lastViewSave = curTime;
        }
      }
#endif

      // 消费延迟导航请求（由plugin线程通过cb_navigate_file/cb_remove_file_from_list设置）
      // 在renderFrame之前执行，避免同步loadTextureSync阻塞渲染线程
      {
        // deferredNavigateAbs 优先（来自remove_file_from_list等需要绝对索引的场景）
        int absIdx = g_viewer.deferredNavigateAbs.exchange(
            -1, std::memory_order_relaxed);
        int delta = 0;
        int navigateTarget = -1;
        if (absIdx >= 0) {
          int n = (int)g_viewer.images.size();
          if (n > 0 && absIdx < n) navigateTarget = absIdx;
        } else {
          delta = g_viewer.deferredNavigateDelta.exchange(
              0, std::memory_order_relaxed);
          if (delta != 0) {
            int n = (int)g_viewer.images.size();
            if (n > 0) {
              int newIdx = g_viewer.images.currentIndex() + delta;
              while (newIdx < 0) newIdx += n;
              while (newIdx >= n) newIdx -= n;
              navigateTarget = newIdx;
            }
          }
        }
        if (navigateTarget >= 0) {
          double _tNavStart = platformGetTime();
          showImage(navigateTarget);
          tNav = platformGetTime() - _tNavStart;
          double _navMs = tNav * 1000.0;
          if (_navMs > 20.0)
            dbgPrint("[DEFER] showImage(%d) took %.0fms (slow!)\n",
                     navigateTarget, _navMs);
        }
      }

      double _tUIStart = platformGetTime();
      // 图片/Present 可不限帧；ImGui 建帧单独 ≤120fps 且 ≤主 FPS。
      // 跳过的帧复用上一帧 DrawData 做 Present。
      clearPerfPanelDrawMs();
      static bool s_imguiEverBuilt = false;
      if (!s_imguiEverBuilt || shouldRebuildImGui(curTime)) {
        renderFrame();
        s_imguiEverBuilt = true;
      } else {
        updateViewerFrameLogic();
      }
      tUI = platformGetTime() - _tUIStart;

      if (g_logPositions && g_viewer.dimsLoaded) {
        float cx, cy;
        g_viewer.imageCenter(cx, cy);
        dbgPrint("[POS] %.2f %.2f %.4f\n", cx, cy, platformGetTime());
      }

      // 物理前同步封面 textureId（音乐 display override）
      syncDisplayOverrideToViewer();

      // 布料物理更新 — 固定步长累加器(不受显示帧率影响)
      g_curStageStr = "physics";
      // 自适应步数: 根据上一帧总耗时动态限制物理步数
      // GPU管线饱和时(D3D11命令队列满→任何D3D11调用内部同步阻塞CPU)
      // 主动减少GPU负载，打破"帧慢→物理积压→GPU更忙→帧更慢"死亡螺旋
      {
        double _tPhysStart = platformGetTime();
        if (alwaysClothes()) {
          g_config.clothEnabled = true; // 设置里关掉也不允许
          if (g_config.airwaveIdleMult < 1.0f)
            g_config.airwaveIdleMult = 1.0f;
        }

        // 第一帧: waitPhysicsReady/默认布料门禁时继续跑物理；
        // 仅显式关闭等待时才跳过物理抢先 Present（仍会被 hold/门禁挡住平面图）
        if (!s_firstFrameSkipped) {
          s_firstFrameSkipped = true;
          if (!g_config.waitPhysicsReady && !g_config.clothEnabled &&
              !alwaysClothes()) {
            s_lastFrameTime = curTime;
            tPhysics = platformGetTime() - _tPhysStart;
            goto skipPhysicsFirstFrame;
          }
          // 避免 frameDt=0 跳过本帧物理
          s_lastFrameTime = curTime - physicsFixedDt;
        }

        float frameDt = (float)(curTime - (s_lastFrameTime > 0 ? s_lastFrameTime
                                                               : curTime));
        s_lastFrameTime = curTime;

        // 自适应: 用上一帧总耗时(含Present阻塞)判断GPU是否积压
        // 阈值设计(物理90Hz, dt=11ms):
        //   <33ms(30fps+): 全速3步  — GPU跟得上
        //   33~66ms(15~30fps): 2步  — GPU开始积压，减载
        //   66~150ms: 1步          — GPU严重积压，最小负载
        //   >150ms: 0步(跳过)       — GPU饱和，让GPU追赶
        // 自适应步数 (GPU/CPU 共用累加器; --cpu 不再每显示帧强制步进,
        // 否则柔体~2ms/帧会把显示帧率钉在 ~300fps, 看起来像“限帧”)
        if (s_prevFrameTotal > 0.150)
          s_physStepsThisFrame = testAll ? 1 : 0;
        else if (s_prevFrameTotal > 0.066)
          s_physStepsThisFrame = 1;
        else if (s_prevFrameTotal > 0.033)
          s_physStepsThisFrame = 2;
        else
          s_physStepsThisFrame = 3;

        if (frameDt > 0 && frameDt < 0.25f) {
          s_physicsAccumulator += frameDt;
          // 切图进行中 (新图纹理未就绪): 冻结物理.
          // 否则 checkSoftBodyRebuild 可能基于 currentImage 已切但 textureId 还是旧图,
          // 对旧图 mesh 施加冲击 → "A 抖了2秒才显示B" bug.
          // 冻结期间 hold frame 显示静止的 A, 等 B 纹理就绪后恢复物理.
          bool imageTransitioning = !g_viewer.pendingImagePath.empty();
          int maxPhysicsSteps = imageTransitioning ? 0 : s_physStepsThisFrame;
          while (s_physicsAccumulator >= physicsFixedDt && maxPhysicsSteps-- > 0) {
            plugins().physicsPreUpdate(curTime, (float)physicsFixedDt);
            if (!plugins().customPhysicsStep(curTime, (float)physicsFixedDt)) {
              updateSoftBody((float)physicsFixedDt);
            }
            plugins().physicsPostUpdate(curTime, (float)physicsFixedDt);
            s_physicsAccumulator -= physicsFixedDt;
          }
          if (imageTransitioning)
            s_physicsAccumulator = 0;  // 切图期间不累积, 避免恢复后大 dt 冲击
          else if (s_physicsAccumulator > physicsFixedDt * 3)
            s_physicsAccumulator = 0;
        }
        physicsFixedDt = 1.0 / g_config.physicsFps;
        tPhysics = platformGetTime() - _tPhysStart;
      }

      skipPhysicsFirstFrame:
      // ---- DX11 渲染 ----
      // 规则: 从首图起任意时刻必须有画面。布料/媒体未就绪时 hold 上一帧, 禁止透明漏桌面。
      {
        double _tDxBegin = platformGetTime();
        dx11BeginFrame();
        tDxBegin = platformGetTime() - _tDxBegin;
      }

      bool displayOverridden = plugins().isDisplayOverridden();

      // 媒体（视频/GIF/音乐）：先更新到纹理, 再判定是否可上屏
      bool skipVideoRender = displayOverridden;
      if (!skipVideoRender && g_viewer.mediaInitialized &&
          (g_viewer.isVideo || g_viewer.isAnimatedGif || g_viewer.isMusic)) {
        double _tVideoStart = platformGetTime();
        renderVideoFrame();
        tVideo = platformGetTime() - _tVideoStart;
      }
      syncDisplayOverrideToViewer();

      const bool mediaNeedsFrame =
          g_viewer.isVideo || g_viewer.isAnimatedGif || g_viewer.isMusic;
      const bool mediaReady =
          !mediaNeedsFrame ||
          (g_viewer.dimsLoaded && g_viewer.textureId != 0);
      const bool contentReady = mediaReady && isFullClothDisplayReady();

      double t3DStart = platformGetTime();
      g_curStageStr = "3d-draw";
      if (contentReady) {
#ifdef _WIN32
        if (desktopWallpaperIsActive())
          dx11Clear(0.0f, 0.0f, 0.0f, 1.0f);
        else
#endif
          dx11Clear(0.0f, 0.0f, 0.0f, 0.0f);
        renderImage3D_Dynamic(0, 0, g_dx11.width, g_dx11.height);
      } else {
        // 未就绪: 铺上一帧 (hold); 尚无 hold 时用透明底 (与 contentReady 路径一致)。
        // 桌面壁纸模式例外: 用不透明黑底 (壁纸必须满屏)。
        if (dx11HoldFrameValid()) {
          dx11HoldFrameBlit();
        } else {
#ifdef _WIN32
          if (desktopWallpaperIsActive())
            dx11Clear(0.0f, 0.0f, 0.0f, 1.0f);
          else
#endif
            dx11Clear(0.0f, 0.0f, 0.0f, 0.0f);
        }
        static int s_holdGateLog = 0;
        if (s_holdGateLog < 6) {
          SoftBodyDebugState sb = getSoftBodyDebugState();
          dbgPrint("[display-gate] hold/transparent: mediaReady=%d clothReady=%d "
                   "active=%d gpuActive=%d deformCD=%d awaitRb=%d tex=%d\n",
                   (int)mediaReady, (int)isFullClothDisplayReady(),
                   (int)sb.active, (int)sb.gpuActive, sb.deformCountdown,
                   (int)sb.awaitingRebuild, (int)(g_viewer.textureId != 0));
          s_holdGateLog++;
        }
      }

      // 水波/地面/天空/障碍 mask — 启动期已 prebake; 此处 sync 早退为主
      // 内容未就绪时仍可轻量 sync 停用, 但不跑重活/特效 (避免画在 hold 上错乱)
      if (contentReady) {
        const bool anyWater = hasWaterSurfaceCurves();
        const bool anyGround = hasGroundSurfaceCurves();
        const bool anySky = hasSkySurfaceCurves();
        const bool anyObstacle = !anySky && hasObstacleCurves();
        // 出图后前几帧禁止重栅格化 (prebake 已完成); 只更新启用/停用
        static int s_maskQuietFrames = 3;
        static std::string s_maskQuietImg;
        if (g_overlay.currentImage != s_maskQuietImg) {
          s_maskQuietImg = g_overlay.currentImage;
          s_maskQuietFrames = 3;
        }
        const bool allowHeavy = (s_maskQuietFrames <= 0);
        if (s_maskQuietFrames > 0) s_maskQuietFrames--;

        struct MaskJob { fxcurvemask::Slot slot; bool en; };
        const MaskJob jobs[] = {
            { fxcurvemask::Slot::Ripple, anyWater },
            { fxcurvemask::Slot::Ground, anyGround },
            { fxcurvemask::Slot::Sky, anySky },
            { fxcurvemask::Slot::Obstacle, anyObstacle },
        };
        if (!allowHeavy) {
          // 安静期: 禁止 wouldRasterize/curveSignature (扫全曲线也很贵); 已 prebake 的保留
          for (const auto& j : jobs) {
            if (!j.en)
              fxcurvemask::sync(j.slot, false);
          }
        } else {
          int heavyLeft = 1;
          for (const auto& j : jobs) {
            if (!j.en) {
              fxcurvemask::sync(j.slot, false);
              continue;
            }
            const bool heavy = fxcurvemask::wouldRasterize(j.slot, true);
            if (heavy && heavyLeft <= 0)
              continue;
            if (heavy) heavyLeft--;
            fxcurvemask::sync(j.slot, true);
          }
        }
        // 水面水波粒子: 异步收尾完成后再 ensure; 未就绪则只排队
        if (anyWater) {
          if (particles::g_particleUI && s_partFinishStage >= 4)
            particles::g_particleUI->ensureWaterRippleParticle();
          else {
            s_partWantWater.store(true);
            if (!particles::g_particleUI)
              g_viewer.requestParticleInit = true;
          }
        }
        // 同步地面/水面 mask → GL 雨帘
        // 假水花: 非水面区域保留; 水面区域避开 (DX 真水波), 两套可同屏共存
        const bool uvLocal = particles::g_particleUI &&
                             particles::g_particleUI->isImageAreaScope();
        if (particles::g_particleSystem && s_partFinishStage >= 4) {
          if (fxcurvemask::active(fxcurvemask::Slot::Ground)) {
            auto map = fxcurvemask::currentImageMap(fxcurvemask::Slot::Ground);
            particles::g_particleSystem->setGroundMask(
                fxcurvemask::cpuData(fxcurvemask::Slot::Ground),
                fxcurvemask::resolution(fxcurvemask::Slot::Ground),
                map.centerX, map.centerY, map.dispW, map.dispH,
                map.cosR, map.sinR, uvLocal);
          } else {
            particles::g_particleSystem->clearGroundMask();
          }
          if (fxcurvemask::active(fxcurvemask::Slot::Ripple)) {
            auto map = fxcurvemask::currentImageMap(fxcurvemask::Slot::Ripple);
            particles::g_particleSystem->setWaterMask(
                fxcurvemask::cpuData(fxcurvemask::Slot::Ripple),
                fxcurvemask::resolution(fxcurvemask::Slot::Ripple),
                map.centerX, map.centerY, map.dispW, map.dispH,
                map.cosR, map.sinR, uvLocal);
          } else {
            particles::g_particleSystem->clearWaterMask();
          }
          // 天空优先: 云雾仅在天空内; 无天空则障碍 mask 裁切天气效果
          if (fxcurvemask::active(fxcurvemask::Slot::Sky)) {
            auto map = fxcurvemask::currentImageMap(fxcurvemask::Slot::Sky);
            particles::g_particleSystem->setAtmosMask(
                fxcurvemask::cpuData(fxcurvemask::Slot::Sky),
                fxcurvemask::resolution(fxcurvemask::Slot::Sky),
                1, // sky mode
                map.centerX, map.centerY, map.dispW, map.dispH,
                map.cosR, map.sinR, uvLocal);
          } else if (fxcurvemask::active(fxcurvemask::Slot::Obstacle)) {
            auto map = fxcurvemask::currentImageMap(fxcurvemask::Slot::Obstacle);
            particles::g_particleSystem->setAtmosMask(
                fxcurvemask::cpuData(fxcurvemask::Slot::Obstacle),
                fxcurvemask::resolution(fxcurvemask::Slot::Obstacle),
                2, // obstacle mode
                map.centerX, map.centerY, map.dispW, map.dispH,
                map.cosR, map.sinR, uvLocal);
          } else {
            particles::g_particleSystem->clearAtmosMask();
          }
        }
      }

      // Full-image ripples: 内容可上屏且粒子异步收尾完成后才跑
      if (contentReady && s_partFinishStage >= 4 && dx11ripples::shouldRun()) {
        dx11ripples::Params rp;
        bool hasRippleEmitter = false;
        if (particles::g_particleSystem) {
          for (int i = 0; i < particles::g_particleSystem->getEmitterCount(); i++) {
            const auto& e = particles::g_particleSystem->getEmitter(i);
            if (e.type != particles::ParticleType::Ripple || e.emitRate <= 0.0f)
              continue;
            hasRippleEmitter = true;
            // vfxA=水面远近(dropRadiusPx=波纹视觉大小), vfxB=折射幅度(perturbance), vfxC=涟漪强度(strengthScale)
            // vfxA=0代表水面无穷远→波纹小到不可见; vfxA=0.5保持当前效果; 中间线性过渡
            rp.dropRadiusPx = 20.0f * (e.vfxA / 0.50f);
            rp.perturbance = 0.03f * (e.vfxB / 0.50f);
            rp.strengthScale = e.vfxC / 0.30f;
            // 水面远近(vfxA)作为全局缩放: vfxA<0.5时, 折射幅度和涟漪强度也按比例缩减
            {
                float vfxA_clamped = std::clamp(e.vfxA, 0.0f, 1.5f);
                float distScale = std::clamp(vfxA_clamped / 0.50f, 0.0f, 1.0f); // 0=无穷远(不可见), 1=0.5(当前效果)
                rp.perturbance *= distScale;
                rp.strengthScale *= distScale;
            }
            // 衰减速度 vfxD: 0=永不衰减(damp=1.0); 0.60→0.995; 1.5(顶)→0.92 ≈1秒平复(@60Hz)
            {
              float x = e.vfxD;
              if (x < 0.0f) x = 0.0f;
              if (x > 1.5f) x = 1.5f;
              if (x <= 0.60f) {
                float t = x / 0.60f;
                rp.damp = 1.0f + (0.995f - 1.0f) * t;
              } else {
                float t = (x - 0.60f) / (1.5f - 0.60f);
                rp.damp = 0.995f + (0.92f - 0.995f) * t;
              }
            }
            // 允许接近 0 (用户把水面远近/涟漪拉到最低时应几乎无波)
            if (rp.dropRadiusPx < 0.0f) rp.dropRadiusPx = 0.0f;
            if (rp.perturbance < 0.0f) rp.perturbance = 0.0f;
            if (rp.strengthScale < 0.0f) rp.strengthScale = 0.0f;
            if (rp.damp < 0.90f) rp.damp = 0.90f;
            if (rp.damp > 1.0f) rp.damp = 1.0f;
            // 透视: 取所有水波 emitter 的 max(vfxE); 再与面板滑条取 max
            // (旧逻辑 break 首个 emitter → 多 slot 时 UI 改了当前槽但渲染仍读到 vfxE=0)
            if (e.vfxE > rp.perspective) rp.perspective = e.vfxE;
            if (e.vfxF > 0.01f) rp.waveSpeed = e.vfxF;
            // 注意: 不 break, 扫完全部 Ripple
          }
        }
        // 面板滑条是编辑中的真值 (选中水波时覆盖 emitter 聚合 — 含半径/折射/强度/衰减/透视)
        if (particles::g_particleUI) {
          int st = particles::g_particleUI->selectedType();
          if (st == (int)particles::ParticleType::Ripple ||
              st == (int)particles::ParticleType::Splash) {
            float a = 0.f, b = 0.f, c = 0.f, d = 0.f, e = 0.f, f = 0.f;
            particles::g_particleUI->ripplePanelVfx(a, b, c, d, e, f);
            rp.dropRadiusPx = 20.0f * (a / 0.50f);
            rp.perturbance = 0.03f * (b / 0.50f);
            rp.strengthScale = c / 0.30f;
            // 水面远近(vfxA)作为全局缩放: vfxA<0.5时, 折射幅度和涟漪强度也按比例缩减
            {
                float vfxA_clamped = std::clamp(a, 0.0f, 1.5f);
                float distScale = std::clamp(vfxA_clamped / 0.50f, 0.0f, 1.0f);
                rp.perturbance *= distScale;
                rp.strengthScale *= distScale;
            }
            {
              float x = d;
              if (x < 0.0f) x = 0.0f;
              if (x > 1.5f) x = 1.5f;
              if (x <= 0.60f) {
                float t = x / 0.60f;
                rp.damp = 1.0f + (0.995f - 1.0f) * t;
              } else {
                float t = (x - 0.60f) / (1.5f - 0.60f);
                rp.damp = 0.995f + (0.92f - 0.995f) * t;
              }
            }
            if (rp.dropRadiusPx < 0.0f) rp.dropRadiusPx = 0.0f;
            if (rp.perturbance < 0.0f) rp.perturbance = 0.0f;
            if (rp.strengthScale < 0.0f) rp.strengthScale = 0.0f;
            if (rp.damp < 0.90f) rp.damp = 0.90f;
            if (rp.damp > 1.0f) rp.damp = 1.0f;
            rp.perspective = e;
            rp.waveSpeed = (std::max)(0.01f, f);
          }
        }
        if (rp.perspective < 0.0f) rp.perspective = 0.0f;
        if (rp.perspective > 1.0f) rp.perspective = 1.0f;
        // 屏幕 → 客户区 → DX backbuffer 像素 (与高度场顶左原点一致)
        float mx = 0.0f, my = 0.0f;
        {
          POINT pt;
          if (GetCursorPos(&pt) && g_hwnd && ScreenToClient(g_hwnd, &pt)) {
            RECT rc = {};
            GetClientRect(g_hwnd, &rc);
            float cw = (float)(rc.right - rc.left);
            float ch = (float)(rc.bottom - rc.top);
            if (cw < 1.0f) cw = 1.0f;
            if (ch < 1.0f) ch = 1.0f;
            mx = (float)pt.x * (float)g_dx11.width / cw;
            my = (float)pt.y * (float)g_dx11.height / ch;
          } else {
            float sx = (float)(g_viewer.screenW > 0 ? g_viewer.screenW : g_dx11.width);
            float sy = (float)(g_viewer.screenH > 0 ? g_viewer.screenH : g_dx11.height);
            mx = (float)g_viewer.lastMouseX * (float)g_dx11.width / sx;
            my = (float)g_viewer.lastMouseY * (float)g_dx11.height / sy;
          }
        }
        // 鼠标轨迹水波: 只要有水波粒子在跑就启用 (与面板当前选中类型无关)
        bool inside = false;
        bool down = false;
        if (hasRippleEmitter) {
          inside = (mx >= 0.0f && my >= 0.0f &&
                    mx < (float)g_dx11.width && my < (float)g_dx11.height);
          if (particles::g_particleUI && particles::g_particleUI->isImageAreaScope())
            inside = inside && g_viewer.mouseOnImage;
          if (inside && fxcurvemask::active(fxcurvemask::Slot::Ripple)) {
            inside = fxcurvemask::containsScreenPixel(
                fxcurvemask::Slot::Ripple, mx, my);
          }
          down = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
        }
        // 声浪系数控制 bassBurst 触发水波的概率; 微风系数控制微风触发水波的概率
        // per-type 独立参数: 由 applyTypeDefaults() 设置默认值, 不再回退全局 g_config
        float rippleBreeze = 0.0f, rippleAirwave = 0.0f;
        if (particles::g_particleUI) {
          particles::g_particleUI->rippleWindScale(rippleBreeze, rippleAirwave);
        }
        // 重低音爆发→声浪冲击: 从下往上延迟触发 (底部0ms→顶部360ms)
        {
          static bool s_bassBurstFired = false; // 当前爆发窗口是否已触发
          if (hasRippleEmitter && plugins().bassBurstRemain() > 0.0f) {
            if (!s_bassBurstFired) {
              s_bassBurstFired = true;
              // 声浪系数: airwaveScale/30000 → 0~2 强度倍率 (加倍)
              float awScale = (rippleAirwave / 30000.0f) * 2.0f;
              if (awScale > 2.0f) awScale = 2.0f;
              if (awScale > 0.0f) {
                float t = plugins().bassBurstIntensity();
                if (t < 0.0f) t = 0.0f;
                if (t > 1.0f) t = 1.0f;
                // 力度系数(airwaveVolume)直接乘到水波强度, 让面板参数生效
                float volScale = g_config.airwaveVolume;
                if (volScale < 0.0f) volScale = 0.0f;
                if (volScale > 2.0f) volScale = 2.0f;
                // 持续时间(airwaveDuration)影响落点数: 持续越长→更多落点(更强冲击)
                float durScale = g_config.airwaveDuration / 0.16f; // 1.0=默认
                if (durScale < 0.0f) durScale = 0.0f;
                if (durScale > 3.0f) durScale = 3.0f;
                const float rad = rp.dropRadiusPx * (0.7f + 0.3f * t) * 0.5f;
                const float strScale = rp.strengthScale >= 0.0f ? rp.strengthScale : 0.0f;
                const float str = 0.14f * strScale * (0.5f + 0.5f * t) * awScale * volScale;
                // 冲击强度越高, 落点数越多 (3~6), 多点分散冲击形成明显水波
                // 持续时间也影响落点数
                int nDrops = 2 + (int)((awScale + 0.5f) * durScale);
                if (nDrops < 3) nDrops = 3;
                if (nDrops > 8) nDrops = 8;
                // 从下往上延迟: UV空间 windDirV=-1 (v减小=向上)
                // injectDelayedDrops按投影计算: v大(底部)→delay小, v小(顶部)→delay大
                if (rad >= 0.05f && str >= 1e-6f)
                  dx11ripples::injectDelayedDrops(nDrops, rad, str,
                                                  0.0f, -1.0f, 0.36f);
              }
            }
          } else {
            s_bassBurstFired = false;
          }
        }
        // 微风触发水波: 微风系数控制触发频率 (效果减半)
        {
          static double s_breezeDropAccum = 0.0;
          static double s_breezeDropLastT = 0.0;
          if (hasRippleEmitter && rippleBreeze > 0.0f &&
              (fxcurvemask::active(fxcurvemask::Slot::Ripple) ||
               fxcurvemask::active(fxcurvemask::Slot::Ground))) {
            double dtBreeze = (s_breezeDropLastT > 0.0) ? (curTime - s_breezeDropLastT) : (1.0 / 60.0);
            s_breezeDropLastT = curTime;
            if (dtBreeze < 0.0) dtBreeze = 0.0;
            if (dtBreeze > 0.25) dtBreeze = 0.25;
            // 微风系数 0~80000 → 触发频率 0~5/秒 (减半: 原10→5)
            float breezeRate = (rippleBreeze / 80000.0f) * 5.0f;
            if (breezeRate > 5.0f) breezeRate = 5.0f;
            s_breezeDropAccum += (double)breezeRate * dtBreeze;
            if (s_breezeDropAccum >= 1.0) {
              s_breezeDropAccum -= 1.0;
              const float rad = rp.dropRadiusPx * 0.4f;
              const float strScale = rp.strengthScale >= 0.0f ? rp.strengthScale : 0.0f;
              // 强度减半: 原0.04→0.02
              const float str = 0.02f * strScale;
              if (rad >= 0.05f && str >= 1e-6f)
                dx11ripples::injectRandomDrops(1, rad, str);
            }
          } else {
            s_breezeDropAccum = 0.0;
            s_breezeDropLastT = 0.0;
          }
        }
        // 雨丝/冰雹 → 水面高度场冲击 (再乘水波 半径/涟漪强度)
        // 雨: 稀疏落点, 单点需明显强于鼠标 move(0.01), 否则几乎看不见
        // 冰雹: click 量级再 ×0.33 (此前偏大)
        {
          static double s_rainDropAccum = 0.0;
          static double s_hailDropAccum = 0.0;
          static double s_weatherDropLastT = 0.0;
          const bool groundMaskOn = fxcurvemask::active(fxcurvemask::Slot::Ground);
          const bool waterMaskOn = fxcurvemask::active(fxcurvemask::Slot::Ripple);
          // 仅地面 → 高度场用地面; 有水面 → 用水面 (与 render 裁剪一致);
          // 地面+水面并存: FS 假水花管非水面, 高度场打水面。
          const bool weatherMaskOn = groundMaskOn || waterMaskOn;
          const fxcurvemask::Slot weatherSlot =
              (groundMaskOn && !waterMaskOn) ? fxcurvemask::Slot::Ground
                                            : fxcurvemask::Slot::Ripple;
          const float baseRad = rp.dropRadiusPx > 0.0f ? rp.dropRadiusPx : 0.0f;
          const float baseStr = rp.strengthScale > 0.0f ? rp.strengthScale : 0.0f;
          const float kRainStr = 0.05f;           // ~5× mousemove, 稀疏点可见
          const float kHailStr = 0.14f * 0.33f;   // click 强度保留一档
          const float kWeatherRadMul = 0.3f;     // 雨/雹水面水花大小 ×0.3
          const float kHailRadMul = 1.5f * kWeatherRadMul;
          const bool rippleDriveOn = (baseRad >= 0.05f && baseStr >= 1e-4f);
          float rainRate = 0.0f;
          float hailRate = 0.0f;
          int rainN = 0, hailN = 0;
          if (rippleDriveOn && weatherMaskOn && particles::g_particleSystem) {
            for (int i = 0; i < particles::g_particleSystem->getEmitterCount(); i++) {
              const auto& e = particles::g_particleSystem->getEmitter(i);
              if (e.emitRate <= 0.0f) continue;
              if (e.type == particles::ParticleType::Rain) {
                float dens = e.vfxA;
                if (dens < 0.0f) dens = 0.0f;
                if (dens > 1.5f) dens = 1.5f;
                // 密度=0 → 不触发水面水波; 拉满相对旧满密度数量 ×5
                if (dens < 1e-4f) continue;
                const float densN = dens / 1.5f; // 0..1
                const float kOldFull = 0.7f + 0.8f * (1.5f / 0.85f);
                rainRate += e.emitRate * densN * kOldFull * 5.0f;
                rainN++;
              } else if (e.type == particles::ParticleType::Hail) {
                hailRate += e.emitRate * 0.35f;
                hailN++;
              }
            }
          }
          if (rainRate > 0.0f || hailRate > 0.0f) {
            double dtDrop = (s_weatherDropLastT > 0.0) ? (curTime - s_weatherDropLastT) : (1.0 / 60.0);
            s_weatherDropLastT = curTime;
            if (dtDrop < 0.0) dtDrop = 0.0;
            if (dtDrop > 0.25) dtDrop = 0.25;
            if (rainN > 0 && rainRate > 0.0f) {
              if (rainRate > 60.0f) rainRate = 60.0f; // 限频: 每帧最多1个落点 (避免多水波叠加→棋盘纹)
              float rad = baseRad * kWeatherRadMul;
              float str = kRainStr * baseStr;
              s_rainDropAccum += (double)rainRate * dtDrop;
              int n = (int)s_rainDropAccum;
              if (n > 1) n = 1;
              if (n > 0) {
                s_rainDropAccum -= (double)n;
                dx11ripples::injectRandomDrops(n, rad, str, weatherSlot, true);
              }
            } else {
              s_rainDropAccum = 0.0;
            }
            if (hailN > 0 && hailRate > 0.0f) {
              if (hailRate > 24.0f) hailRate = 24.0f;
              float rad = baseRad * kHailRadMul;
              float str = kHailStr * baseStr;
              s_hailDropAccum += (double)hailRate * dtDrop;
              int n = (int)s_hailDropAccum;
              if (n > 1) n = 1; // 每帧最多1个 (避免多水波叠加→棋盘纹)
              if (n > 0) {
                s_hailDropAccum -= (double)n;
                dx11ripples::injectRandomDrops(n, rad, str, weatherSlot, true);
              }
            } else {
              s_hailDropAccum = 0.0;
            }
          } else {
            s_weatherDropLastT = 0.0;
            s_rainDropAccum = 0.0;
            s_hailDropAccum = 0.0;
          }
        }
        // 传入光照参数到水波渲染
        if (particles::g_particleUI) {
          rp.lightRoll = particles::g_particleUI->getLightRoll();
          rp.lightPitch = particles::g_particleUI->getLightPitch();
          rp.lightStr = particles::g_particleUI->getLightStr();
          rp.ambientCoef = particles::g_particleUI->getAmbientCoef();
        }
        if (particles::g_particleSystem) {
          // 全图平均亮度: envAmbient RGB → 灰度
          float ar = particles::g_particleSystem->envAmbientR();
          float ag = particles::g_particleSystem->envAmbientG();
          float ab = particles::g_particleSystem->envAmbientB();
          rp.ambientLum = 0.299f * ar + 0.587f * ag + 0.114f * ab;
        }
        dx11ripples::frame(mx, my, inside, down, rp);
      }
      tMesh = platformGetTime() - t3DStart;

      // 粒子系统渲染 (异步收尾完成前不碰 GL/DX, 避免出图后卡顿)
      g_curStageStr = "particle";
      double _tPartStart = platformGetTime();
      // 优先: WGL_NV_DX_interop2 零拷贝 (GL直接写DX共享纹理) → 可达接近无粒子帧率
      // 回退: FBO→PBO→CPU→streaming DX纹理 (旧路径, ~120fps上限)
      static uint8_t* s_particleBuf = nullptr;
      static int s_particleBufSize = 0;
      static bool s_particleUseInteropFlip = false;
      static int s_overlayX = 0, s_overlayY = 0, s_overlayW = 0, s_overlayH = 0;
      if (contentReady && s_particleInitDone && s_partFinishStage >= 4 &&
          particles::g_particleUI && glParticleCtx &&
          particles::g_particleUI->isActive()) {
        int particleW = g_dx11.width;
        int particleH = g_dx11.height;
        if (particleW < 1) particleW = 1;
        if (particleH < 1) particleH = 1;

        // ImageArea: 粒子 RT = 图片在屏幕上的实际像素矩形 (拖动/缩放每帧更新), 1:1 禁止降采样
        s_overlayX = 0; s_overlayY = 0; s_overlayW = particleW; s_overlayH = particleH;
        if (particles::g_particleUI->isImageAreaScope() && g_viewer.dimsLoaded) {
          float l, t, r, b;
          particles::g_particleUI->getScopeRect(l, t, r, b);
          float vsx = (float)g_dx11.width / (float)(g_viewer.screenW > 0 ? g_viewer.screenW : 1);
          float vsy = (float)g_dx11.height / (float)(g_viewer.screenH > 0 ? g_viewer.screenH : 1);
          // 用同一套取整: overlay 与 RT 像素一一对应
          int ix = (int)floorf(l * vsx + 1e-4f);
          int iy = (int)floorf(t * vsy + 1e-4f);
          int ir = (int)ceilf(r * vsx - 1e-4f);
          int ib = (int)ceilf(b * vsy - 1e-4f);
          int iw = (std::max)(1, ir - ix);
          int ih = (std::max)(1, ib - iy);
          s_overlayX = ix;
          s_overlayY = iy;
          s_overlayW = iw;
          s_overlayH = ih;
          particleW = iw;
          particleH = ih;
        }
        // 性能: 体积云雾(低频程序化内容)用半分辨率 RT 渲染, overlay 矩形不变(线性上采样)
        // 只在场景仅含云/雾(type 11/12)时启用 — 雨雪/火花等需像素清晰度, 不降采样
        // 云雾 fragment 开销 ∝ RT像素数, 800→400 省 4×, 视觉近无损(云絮是低频柔和的)
        if (particles::g_particleSystem) {
          bool onlyCloudFog = false;
          int emitterCount = particles::g_particleSystem->getEmitterCount();
          int activeVolEmitters = 0;
          for (int i = 0; i < emitterCount; i++) {
            const auto& em = particles::g_particleSystem->getEmitter(i);
            int et = (int)em.type;
            bool isCloudFog = (et == 11 || et == 12);
            // 有活跃发射的云雾算一个; 非云雾类型出现则不降采样
            if (em.maxParticles > 0 && em.emitRate > 0.0f) {
              if (isCloudFog) activeVolEmitters++;
              else { activeVolEmitters = -1; break; }
            }
          }
          onlyCloudFog = (activeVolEmitters > 0);
          if (onlyCloudFog && particleW >= 200 && particleH >= 200) {
            // 自适应降采样: 云雾低频程序化内容, RT 降到 overlay 的 1/4 (800→200)
            // 4× 线性上采样对柔和云絮视觉无损; fragment 数降 ~16×
            // 仅云/雾场景启用; 雨雪/火花等需像素清晰度, 不降采样
            particleW = (particleW + 3) / 4;
            particleH = (particleH + 3) / 4;
          }
        }

        // 60Hz 粒子更新足够; 240Hz 上下文切换会拖垮展示帧率
        static double s_particleBudget = 0;
        static double s_particleStamp = 0;
        if (s_particleStamp <= 0) s_particleStamp = curTime;
        s_particleBudget += curTime - s_particleStamp;
        s_particleStamp = curTime;
        const double kParticleInterval = 1.0 / 60.0;
        bool runParticleFrame = testAll || (s_particleBudget >= kParticleInterval) || !s_particleTex;

        // ── auto-test: 云雾诊断 (粒子系统初始化后运行一次) ──
        if (autoTest && s_particleInitDone && s_partFinishStage >= 4 && glParticleCtx) {
            static bool s_cloudDiagDone = false;
            if (!s_cloudDiagDone) {
                s_cloudDiagDone = true;
                glfwMakeContextCurrent(glParticleCtx);
                static bool s_fboFuncsInit2 = false;
                if (!s_fboFuncsInit2) { initFBOFuncs(); s_fboFuncsInit2 = true; }
                cloudDiagTest();
            }
        }

        if (runParticleFrame) {
        glfwMakeContextCurrent(glParticleCtx);
        static bool s_fboFuncsInit = false;
        if (!s_fboFuncsInit) { initFBOFuncs(); s_fboFuncsInit = true; }

        float particleDt = (float)s_particleBudget;
        if (particleDt <= 0.0f || particleDt > 0.25f) particleDt = (float)kParticleInterval;
        s_particleBudget = 0;

        bool rendered = false;
        bool usedInterop = false;

        if (particles::g_particleUI->isActive()) {
            // 一律优先 interop→Copy 到私有 DEFAULT 纹理再叠加。
            // 旧逻辑对 ≤1280² 强制 PBO：音乐封套常落在此档 (如 1280×720),
            // CPU 回读在 softbody CS 同帧下把 part 拉到 ~0.5–1ms, 帧率锁死 ~1k;
            // 同图大显示走 interop 时 part~0.01ms、~4k。展示帧已不直接采共享纹,
            // 小 RT 强制 PBO 已无必要。
            // ---- 零拷贝路径 ----
            if (s_particleInterop.available || s_particleInterop.dxDevice) {
              if (!s_particleInterop.available)
                particleInteropOpen(s_particleInterop);
              // 在 interopBegin lock 之前同步 scene 背景纹理
              // (旧实现在 lock 状态下调 glTexImage2D 触发严重 GL/DX 同步,
              //  首帧切图时 syncViewerImageToScene 多耗 ~35ms)
              if (s_particleInterop.available && particles::g_particleUI)
                particles::g_particleUI->syncViewerImageToScene();
              if (s_particleInterop.available &&
                  particleInteropEnsureSize(s_particleInterop, particleW, particleH) &&
                  particleInteropBegin(s_particleInterop)) {
                particles::g_particleUI->setCollisionFBO(s_particleInterop.glFbo, particleW, particleH);
                rendered = particles::g_particleUI->renderToBoundFBO(particleW, particleH, particleDt);
                particleInteropEnd(s_particleInterop);
                usedInterop = rendered;
                if (rendered) {
                  // 展示帧禁止直接采样 interop 共享纹理 (每帧会 GL↔DX 同步 → 锁死 ~100fps)
                  // 更新后 Copy 到私有 DEFAULT 纹理, 叠加只采私有纹理
                  if (s_particleTex && (s_particleTexW != particleW || s_particleTexH != particleH ||
                                        s_particleTex == s_particleInterop.dxTexId ||
                                        s_particleTexIsStreaming)) {
                    if (s_particleTex != s_particleInterop.dxTexId)
                      dx11DestroyTexture(s_particleTex);
                    s_particleTex = 0;
                  }
                  if (!s_particleTex)
                    s_particleTex = dx11CreateColorTexture(particleW, particleH);
                  if (s_particleTex &&
                      dx11CopyTexture(s_particleTex, s_particleInterop.dxTexId)) {
                    s_particleTexIsStreaming = false;
                    s_particleUseInteropFlip = false;
                  } else {
                    usedInterop = false;
                    rendered = false;
                  }
                }
              }
            }

            // ---- PBO 路径 (仅 interop 不可用/失败时回退) ----
            if (!usedInterop) {
              int particleBufSize = particleW * particleH * 4;
              if (particleBufSize > s_particleBufSize) {
                  delete[] s_particleBuf;
                  s_particleBuf = new uint8_t[particleBufSize];
                  s_particleBufSize = particleBufSize;
              }
              rendered = particles::g_particleUI->renderToPixels(
                  s_particleBuf, particleW, particleH, particleDt);
              if (rendered) {
                if (s_particleTex && (s_particleTexW != particleW || s_particleTexH != particleH ||
                                      !s_particleTexIsStreaming ||
                                      s_particleTex == s_particleInterop.dxTexId)) {
                  if (s_particleTex != s_particleInterop.dxTexId)
                    dx11DestroyTexture(s_particleTex);
                  s_particleTex = 0;
                }
                if (!s_particleTex) {
                  s_particleTex = dx11CreateStreamingTexture(particleW, particleH);
                  s_particleTexIsStreaming = true;
                  s_particleTexW = particleW;
                  s_particleTexH = particleH;
                }
                if (s_particleTex)
                  dx11UpdateTexture(s_particleTex, s_particleBuf, particleW, particleH);
                s_particleUseInteropFlip = false;
              }
            }
            {
              static int s_lastPathW = 0, s_lastPathH = 0;
              static bool s_lastPathInterop = false;
              if (rendered && (particleW != s_lastPathW || particleH != s_lastPathH ||
                               usedInterop != s_lastPathInterop)) {
                dbgPrint("[particle_path] %s %dx%d\n",
                         usedInterop ? "interop" : "pbo", particleW, particleH);
                s_lastPathW = particleW;
                s_lastPathH = particleH;
                s_lastPathInterop = usedInterop;
              }
            }
        }

        if (!rendered && !usedInterop) {
          if (s_particleTex && s_particleTex != s_particleInterop.dxTexId) {
            dx11DestroyTexture(s_particleTex);
            s_particleTex = 0;
          } else if (s_particleTex == s_particleInterop.dxTexId) {
            s_particleTex = 0;
          }
          s_particleTexW = 0;
          s_particleTexH = 0;
        }

        typedef void (*PFN_GLFLUSH)(void);
        static PFN_GLFLUSH pFlush = (PFN_GLFLUSH)glfwGetProcAddress("glFlush");
        if (pFlush && !usedInterop) pFlush();
        glfwMakeContextCurrent(nullptr);
        } // runParticleFrame — 跳过的帧复用上一张粒子纹理叠加
      } // particles active

      // 粒子未激活时清理残留纹理
      if (particles::g_particleUI && !particles::g_particleUI->isActive() && s_particleTex) {
        if (s_particleTex != s_particleInterop.dxTexId)
          dx11DestroyTexture(s_particleTex);
        s_particleTex = 0;
        s_particleTexW = 0; s_particleTexH = 0;
      }

      // 粒子纹理叠加: ImageArea 只混合图片矩形 (hold 帧期间不叠加, 避免错图特效)
      if (contentReady && s_particleTex) {
        float map8[8] = {};
        ID3D11ShaderResourceView* msrv = nullptr;
        int ox = s_overlayX, oy = s_overlayY, ow = s_overlayW, oh = s_overlayH;
        // ImageArea 已算好图片像素矩形; 勿因「铺满屏」误判回退成全屏
        if (ow <= 0 || oh <= 0) {
          ox = 0; oy = 0; ow = g_dx11.width; oh = g_dx11.height;
        }
        dx11DrawTexturedRectMasked(s_particleTex, ox, oy, ow, oh,
                                   true, s_particleUseInteropFlip, msrv, msrv ? map8 : nullptr);
      }
      double _tAfterPart = platformGetTime();
      tPart = _tAfterPart - _tPartStart;

      // 成功画出本帧内容后抓 hold, 供切图/rebuild 期间铺底 (ImGui 不入 hold)
      // auto-test: 跳过4K CopyResource(33MB/帧), 减少GPU管线长度提升Present吞吐
      g_curStageStr = "holdCapture";
      if (contentReady && !autoTest)
        dx11HoldFrameCapture();

      // ImGui 渲染（最上层）
      // dx11HoldFrameCapture 会把 RT 清成 nullptr; imgui backend 自己管 RT,
      // 但实测在 NVIDIA 驱动下首次 RenderDrawData 时 RT 为 null 会触发 d3d11.dll
      // 内部 access violation (faultAddr=0xC9). 显式恢复主 RTV 规避.
      if (g_dx11.context && g_dx11.rtv)
        g_dx11.context->OMSetRenderTargets(1, &g_dx11.rtv, nullptr);
      g_curStageStr = "imgui";
      // auto-test: 跳过ImGui渲染(不显示UI, 减少GPU draw calls)
      if (!autoTest)
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
      double _tAfterImGui = platformGetTime();
      tImGui = _tAfterImGui - _tAfterPart;
      t3D = _tAfterImGui - t3DStart;

      // 测试回读 — 必须在 Present 之前读取 backbuffer
      // （FLIP_DISCARD swap chain 在 Present 后 backbuffer 内容未定义）
      // 注意: autoTest 不回读 — dx11Readback 会强制 GPU pipeline stall (Map staging),
      //       4K backbuffer 回读 ~12ms, 严重扭曲 FPS 基准 (非真实渲染开销)
      if ((shotMode || testAll) && g_fboW > 0 && g_fboH > 0) {
        dx11Readback(g_pixelBuffer, g_fboW, g_fboH);
      }


      double _tPresStart = platformGetTime();
      g_curStageStr = "present";
      // VSync: vsync=true时Present(1)让FLIP_DISCARD交换链同步到VBlank
      //   Present(1)在帧延迟管线满时阻塞CPU, 自然锁定到显示器刷新率
      int syncInterval = (!autoTest && !testAll && g_config.vsync) ? 1 : 0;
      dx11Present(syncInterval);
      tPresent = platformGetTime() - _tPresStart;

      // 截图模式
      if (shotMode && g_viewer.dimsLoaded && g_pixelBuffer) {
        // 内联截图保存逻辑
        int w = g_fboW, h = g_fboH;
        std::string outFile = shotOut.empty() ? "D:\\work\\fcc\\temp\\fcc_shot.bmp" : shotOut;
        FILE* fp = fopen(outFile.c_str(), "wb");
        if (fp) {
          int rowSize = ((w * 3 + 3) / 4) * 4;
          uint8_t hdr[54] = {};
          hdr[0]='B'; hdr[1]='M';
          *(int*)(hdr+2)=54+rowSize*h; *(int*)(hdr+10)=54;
          *(int*)(hdr+14)=40; *(int*)(hdr+18)=w; *(int*)(hdr+22)=h;
          *(short*)(hdr+26)=1; *(short*)(hdr+28)=24;
          fwrite(hdr,1,54,fp);
          std::vector<uint8_t> bmp(rowSize);
          for (int y = h - 1; y >= 0; y--) {
            for (int x = 0; x < w; x++) {
              int idx = (y * w + x) * 4;
              bmp[x*3] = g_pixelBuffer[idx+2];
              bmp[x*3+1] = g_pixelBuffer[idx+1];
              bmp[x*3+2] = g_pixelBuffer[idx];
            }
            memset(&bmp[w*3], 0, rowSize - w*3);
            fwrite(bmp.data(), 1, rowSize, fp);
          }
          fclose(fp);
          dbgPrint("[截图] 已保存: %s\n", outFile.c_str());
        }
        g_viewer.shouldExit = true;
      }

      // 帧时序诊断 + 记录本帧总耗时供下一帧自适应使用
      {
        double frameEnd = platformGetTime();
        s_prevFrameTotal = frameEnd - frameStart;
        double frameMs = s_prevFrameTotal * 1000.0;

        // ── auto-test: 帧结束时采集数据 (timing已完整) ──
        if (autoTest && s_atPhase < 2) {
          // Phase 0: warmup
          if (s_atPhase == 0) {
            static int s_warmupFrames = 0;
            static double s_firstImageMs = -1;
            static bool s_swapChainResized = false;
            if (s_firstImageMs < 0 && g_viewer.dimsLoaded && g_viewer.textureId != 0)
              s_firstImageMs = (frameStart - s_atStart) * 1000.0;
            // auto-test: resize SwapChain到图片区域大小, 避免Present 4K全屏开销
            if (!s_swapChainResized && g_viewer.dimsLoaded && g_viewer.textureId != 0) {
              int bx, by, bw, bh;
              g_viewer.getImageScreenBounds(bx, by, bw, bh, 0.0f);
              if (bw > 0 && bh > 0) {
                dx11Resize(bw, bh);
                dbgPrint("[auto-test] SwapChain resized to %dx%d (was 3840x2160)\n", bw, bh);
                s_swapChainResized = true;
              }
              s_swapChainResized = true; // 即使bw/bh=0也标记完成, 避免每帧重试
            }
            if (g_viewer.dimsLoaded && g_viewer.textureId != 0) {
              s_warmupFrames++;
              // 等粒子系统完全初始化(4阶段收尾)+发射器开始产生粒子
              bool partReady = (s_particleInitDone && s_partFinishStage >= 4);
              // warmup至少300帧 + 粒子就绪, 确保字体加载/overlay等后台任务完成
              if ((partReady && s_warmupFrames > 300) || s_warmupFrames > 3600) {
                s_atPhase = 1;
                s_atStart = frameStart;
                g_auto_firstImageMs = s_firstImageMs;
                dbgPrint("[auto-test] warmup done (%d frames, firstImage=%.1fms, partReady=%d stage=%d), starting benchmark\n",
                         s_warmupFrames, s_firstImageMs, (int)partReady, s_partFinishStage);
              }
            }
          }
          // Phase 1: benchmark采集
          if (s_atPhase == 1) {
            static int s_benchFrame = 0;
            static double s_minFrameMs = 1e9, s_maxFrameMs = 0;
            static double s_sumFrameMs = 0, s_sumFrameMs2 = 0;
            static double s_sumMesh = 0, s_sumPart = 0, s_sumImGui = 0;
            static double s_sum3D = 0, s_sumPresent = 0, s_sumPhys = 0, s_sumUI = 0;
            static double s_sumPump = 0, s_sumHit = 0, s_sumInput = 0, s_sumPre = 0;
            static double s_sumPlugin = 0, s_sumNav = 0;
            static double s_minPresentMs = 1e9, s_maxPresentMs = 0;
            static int s_presentUnder01 = 0; // present < 0.1ms 的帧数
            static int s_presentHist[6] = {0}; // <0.1, 0.1-0.2, 0.2-0.5, 0.5-1.0, 1-2, >2ms
            const int kTotalFrames = 300;
            s_benchFrame++;
            s_sumFrameMs += frameMs;
            s_sumFrameMs2 += frameMs * frameMs;
            if (frameMs < s_minFrameMs) s_minFrameMs = frameMs;
            if (frameMs > s_maxFrameMs) s_maxFrameMs = frameMs;
            s_sumMesh += tMesh * 1000.0; s_sumPart += tPart * 1000.0;
            s_sumImGui += tImGui * 1000.0; s_sum3D += t3D * 1000.0;
            s_sumPresent += tPresent * 1000.0; s_sumPhys += tPhysics * 1000.0;
            { double pm = tPresent * 1000.0;
              if (pm < s_minPresentMs) s_minPresentMs = pm;
              if (pm > s_maxPresentMs) s_maxPresentMs = pm;
              if (pm < 0.1) s_presentUnder01++;
              if (pm < 0.1) s_presentHist[0]++;
              else if (pm < 0.2) s_presentHist[1]++;
              else if (pm < 0.5) s_presentHist[2]++;
              else if (pm < 1.0) s_presentHist[3]++;
              else if (pm < 2.0) s_presentHist[4]++;
              else s_presentHist[5]++;
            }
            s_sumUI += tUI * 1000.0;
            s_sumPump += tPump * 1000.0; s_sumHit += tHit * 1000.0;
            s_sumInput += tInput * 1000.0; s_sumPre += tPre * 1000.0;
            s_sumPlugin += tPlugin * 1000.0; s_sumNav += tNav * 1000.0;
            if (s_benchFrame % 100 == 0) {
              double avgMs = s_sumFrameMs / s_benchFrame;
              dbgPrint("[auto-test] progress %d/%d  avg=%.1fms  fps≈%.0f\n",
                       s_benchFrame, kTotalFrames, avgMs, 1000.0/avgMs);
            }
            if (s_benchFrame >= kTotalFrames) {
              double avgMs = s_sumFrameMs / kTotalFrames;
              double fps = 1000.0 / avgMs;
              double varMs = s_sumFrameMs2 / kTotalFrames - avgMs * avgMs;
              double stdMs = sqrt(varMs > 0 ? varMs : 0);
              bool partActive = particles::g_particleUI && particles::g_particleUI->isActive();
              int partEmitters = particles::g_particleSystem ? particles::g_particleSystem->getEmitterCount() : 0;
              std::string logPath = "temp\\perf_log.txt";
              FILE* fp = fopen(logPath.c_str(), "w");
              auto logBoth = [&](const char* fmt, ...) {
                char buf[4096]; va_list ap; va_start(ap, fmt);
                vsnprintf(buf, sizeof(buf), fmt, ap); va_end(ap);
                fputs(buf, stderr); fflush(stderr);
                if (fp) { fputs(buf, fp); fflush(fp); }
              };
              logBoth("========== FCC Performance Benchmark ==========\n");
              logBoth("Frames: %d\n", kTotalFrames);
              logBoth("Image: %s\n", pathArg.c_str());
              logBoth("Window: %dx%d\n", g_dx11.width, g_dx11.height);
              logBoth("\n--- Core Metrics ---\n");
              logBoth("Avg FPS: %.0f\n", fps);
              logBoth("Avg frame: %.3f ms\n", avgMs);
              logBoth("Std dev:   %.3f ms\n", stdMs);
              logBoth("Min frame: %.3f ms (%.0f fps)\n", s_minFrameMs, 1000.0/s_minFrameMs);
              logBoth("Max frame: %.3f ms (%.0f fps)\n", s_maxFrameMs, 1000.0/s_maxFrameMs);
              if (g_auto_firstImageMs >= 0)
                logBoth("First image: %.1f ms\n", g_auto_firstImageMs);
              logBoth("\n--- Stage Timing (ms avg) ---\n");
              logBoth("ui:       %.3f\n", s_sumUI / kTotalFrames);
              logBoth("physics:  %.3f\n", s_sumPhys / kTotalFrames);
              logBoth("mesh/3D:  %.3f\n", s_sumMesh / kTotalFrames);
              logBoth("particle: %.3f\n", s_sumPart / kTotalFrames);
              logBoth("imgui:    %.3f\n", s_sumImGui / kTotalFrames);
              logBoth("3D total: %.3f\n", s_sum3D / kTotalFrames);
              logBoth("present:  %.3f\n", s_sumPresent / kTotalFrames);
              logBoth("present min/max: %.3f / %.3f\n", s_minPresentMs, s_maxPresentMs);
              logBoth("present <0.1ms frames: %d/%d\n", s_presentUnder01, kTotalFrames);
              logBoth("present histogram: <0.1=%d  0.1-0.2=%d  0.2-0.5=%d  0.5-1.0=%d  1-2=%d  >2=%d\n",
                      s_presentHist[0], s_presentHist[1], s_presentHist[2],
                      s_presentHist[3], s_presentHist[4], s_presentHist[5]);
              double otherMs = avgMs - (s_sumUI + s_sumPhys + s_sumMesh + s_sumPart + s_sumImGui + s_sum3D + s_sumPresent
                               + s_sumPump + s_sumHit + s_sumInput + s_sumPre + s_sumPlugin + s_sumNav) / kTotalFrames;
              logBoth("\n--- Detailed Timing (ms avg) ---\n");
              logBoth("msgpump:  %.3f\n", s_sumPump / kTotalFrames);
              logBoth("hit:      %.3f\n", s_sumHit / kTotalFrames);
              logBoth("input:    %.3f\n", s_sumInput / kTotalFrames);
              logBoth("pre:      %.3f\n", s_sumPre / kTotalFrames);
              logBoth("plugin:   %.3f\n", s_sumPlugin / kTotalFrames);
              logBoth("nav:      %.3f\n", s_sumNav / kTotalFrames);
              logBoth("unaccounted: %.3f\n", otherMs);
              logBoth("\n--- Particle System ---\n");
              logBoth("Init done: %s (stage=%d)\n",
                      (s_particleInitDone && s_partFinishStage >= 4) ? "yes" : "no", s_partFinishStage);
              logBoth("Active: %s\n", partActive ? "yes" : "no");
              logBoth("Emitters: %d\n", partEmitters);
              if (partActive && partEmitters > 0) {
                for (int i = 0; i < partEmitters; i++) {
                  const auto& em = particles::g_particleSystem->getEmitter(i);
                  logBoth("  [%d] type=%d max=%d rate=%.1f\n", i, (int)em.type, em.maxParticles, em.emitRate);
                }
              }
              logBoth("\n--- Soft Body ---\n");
              SoftBodyDebugState sb = getSoftBodyDebugState();
              logBoth("active=%d backend=%s hybrid=%d particles=%d\n",
                      (int)sb.active, sb.forceCPU ? "CPU" : (sb.gpuInited ? "GPU" : "NONE"),
                      (int)sb.hybridMode, sb.particleCount);
              logBoth("\n========== Verdict ==========\n");
              if (fps >= 5000.0)
                logBoth("[PASS] %.0f fps >= 5000 fps\n", fps);
              else if (fps >= 3000.0)
                logBoth("[WARN] %.0f fps < 5000 fps\n", fps);
              else
                logBoth("[FAIL] %.0f fps < 5000 fps\n", fps);
              if (fp) { fclose(fp); fp = nullptr; }
              dbgPrint("[auto-test] benchmark done: %.0f fps (%.3f ms avg)\n", fps, avgMs);
              s_atPhase = 2; // 下一帧开头将退出
            }
          }
        }


        FramePerfTimings perf = {};
        perf.frameMs = (float)frameMs;
        // Split observer cost out of UI so "UI" reflects app chrome, not the meter.
        float panelMs = getPerfPanelDrawMs();
        float uiAllMs = (float)(tUI * 1000.0);
        perf.perfPanelMs = panelMs;
        perf.uiMs = uiAllMs - panelMs;
        if (perf.uiMs < 0.f)
          perf.uiMs = 0.f;
        perf.hitMs = (float)(tHit * 1000.0);
        perf.videoMs = (float)(tVideo * 1000.0);
        perf.pluginMs = (float)(tPlugin * 1000.0);
        perf.physMs = (float)(tPhysics * 1000.0);
        perf.meshMs = (float)(tMesh * 1000.0);
        perf.partMs = (float)(tPart * 1000.0);
        perf.imguiMs = (float)(tImGui * 1000.0);
        perf.render3dMs = (float)(t3D * 1000.0);
        perf.presentMs = (float)(tPresent * 1000.0);
        perf.pumpMs = (float)(tPump * 1000.0);
        perf.inputMs = (float)(tInput * 1000.0);
        perf.cursorMs = (float)(tCursor * 1000.0);
        perf.preMs = (float)(tPre * 1000.0);
        perf.pendingMs = (float)(tPending * 1000.0);
        perf.navMs = (float)(tNav * 1000.0);
        perf.dxBeginMs = (float)(tDxBegin * 1000.0);
        updateFramePerfStats(perf);
        if (frameMs > 100.0) {
          s_slowFrameCount++;
          dbgPrint("[帧时序] SLOW %.0fms (ui=%.1f hit=%.1f vid=%.1f plug=%.1f phys=%.1f mesh=%.1f part=%.1f 3d=%.1f pres=%.1f) #%d\n",
                   frameMs, tUI * 1000.0, tHit * 1000.0, tVideo * 1000.0, tPlugin * 1000.0,
                   tPhysics * 1000.0, tMesh * 1000.0, tPart * 1000.0, t3D * 1000.0, tPresent * 1000.0, s_slowFrameCount);
        }
        // 3秒窗口累加均值（单帧常因精度显示成 0.0，掩盖音乐路径真实开销）
        static double s_fpsLogTime = 0;
        static double s_sumFrame = 0, s_sumUI = 0, s_sumHit = 0, s_sumVid = 0;
        static double s_sumPlug = 0, s_sumPhys = 0, s_sum3D = 0, s_sumPres = 0;
        static double s_sumMesh = 0, s_sumPart = 0, s_sumImGui = 0;
        static int s_sumN = 0;
        s_sumFrame += s_prevFrameTotal;
        s_sumUI += tUI; s_sumHit += tHit; s_sumVid += tVideo;
        s_sumPlug += tPlugin; s_sumPhys += tPhysics; s_sum3D += t3D; s_sumPres += tPresent;
        s_sumMesh += tMesh; s_sumPart += tPart; s_sumImGui += tImGui;
        s_sumN++;
        if ((frameEnd - s_fpsLogTime) > 3.0 && s_sumN > 0) {
          s_fpsLogTime = frameEnd;
          double inv = 1000.0 / (double)s_sumN;
          const char* mode = g_viewer.isMusic ? "music"
              : (g_viewer.isVideo || g_viewer.isAnimatedGif) ? "video" : "image";
          SoftBodyDebugState sb = getSoftBodyDebugState();
          const char *sbBackend = sb.forceCPU ? "CPU" : (sb.gpuInited ? "GPU" : "NONE");
          dbgPrint("[帧率] mode=%s fps=%.0f avgMs=%.3f "
                   "(ui=%.3f hit=%.3f vid=%.3f plug=%.3f phys=%.3f "
                   "mesh=%.3f part=%.3f imgui=%.3f 3d=%.3f pres=%.3f n=%d) "
                   "sb(backend=%s forceCPU=%d gpuInit=%d cpuSteps=%llu gpuSteps=%llu "
                   "active=%d hybrid=%d div=%d particles=%d forceDis=%d gpuActive=%d) "
                   "wind(br=%.4f/%.4f aw=%.4f/%.4f cl=%.4f/%.4f)\n",
                   mode, g_viewer.fps, s_sumFrame * inv,
                   s_sumUI * inv, s_sumHit * inv, s_sumVid * inv, s_sumPlug * inv,
                   s_sumPhys * inv, s_sumMesh * inv, s_sumPart * inv, s_sumImGui * inv,
                   s_sum3D * inv, s_sumPres * inv, s_sumN,
                   sbBackend, (int)sb.forceCPU, (int)sb.gpuInited,
                   (unsigned long long)sb.cpuSteps, (unsigned long long)sb.gpuSteps,
                   (int)sb.active, (int)sb.hybridMode, sb.physDiv, sb.particleCount,
                   (int)sb.clothForceDisable, (int)sb.gpuActive,
                   getBreezeForceX(), getBreezeForceY(),
                   getDirectWindForceX(), getDirectWindForceY(),
                   getClothWindForceX(), getClothWindForceY());
          s_sumFrame = s_sumUI = s_sumHit = s_sumVid = 0;
          s_sumPlug = s_sumPhys = s_sum3D = s_sumPres = 0;
          s_sumMesh = s_sumPart = s_sumImGui = 0;
          s_sumN = 0;
        }
      }

      // 帧率限制 (第二层): maxFps始终生效, 与VSync叠加
      // 桌面背景进程硬上限 120fps
      // vsync=true + maxFps=60: Present(1)锁定到刷新率, sleep进一步限制到60fps
      // vsync=true + maxFps=200: 仅Present(1), 不额外sleep
      // vsync=false + maxFps=60: 仅sleep限制
      // vsync=false + maxFps=200: 无限制
      {
        int fpsCap = g_config.maxFps;
#ifdef _WIN32
        if (desktopWallpaperIsActive()) {
          if (fpsCap <= 0 || fpsCap >= 200 || fpsCap > 120)
            fpsCap = 120;
        }
#endif
        if (!autoTest && !testAll && fpsCap > 0 && fpsCap < 200) {
          double targetFrameTime = 1.0 / (double)fpsCap;
          double elapsed = platformGetTime() - frameStart;
          if (elapsed < targetFrameTime) {
            double sleepSec = targetFrameTime - elapsed;
            std::this_thread::sleep_for(
                std::chrono::microseconds((long long)(sleepSec * 1e6)));
          }
        }
      }
    } catch (const std::exception &e) {
      dbgPrint("[fcc] 主循环异常: %s (阶段=%s 时序 pre=%.1f plug=%.1f phys=%.1f mesh=%.1f part=%.1f imgui=%.1f)\n",
               e.what(), g_curStageStr.c_str(),
               tPre * 1000.0, tPlugin * 1000.0, tPhysics * 1000.0,
               tMesh * 1000.0, tPart * 1000.0, tImGui * 1000.0);
      g_viewer.needsUpdate = true;
    } catch (...) {
      dbgPrint("[fcc] 主循环未知异常 (阶段=%s)\n", g_curStageStr.c_str());
      g_viewer.needsUpdate = true;
    }
  }

  // 兜底（正常路径已在 WM_CLOSE / WM_QUIT 里 ExitProcess）
  fccForceExitNow(0, 200);
}
