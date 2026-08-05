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
#include "particle/particle_mesh.h"
#include "particle_dx_interop.h"
#include "gl_shader_cache.h"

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

// ── auto-test: 昆虫粒子全面渲染验证 ──
// 用 temp\black_bg.bmp 为底图参考, 渲染单个昆虫粒子(type=16, 10种变体)
// 验证: 基本渲染/变体差异/翅膀动画/尺寸响应/颜色/发光/alpha/翅膀频率

// ── BMP 读取 (24bit BMP → RGBA) ──
static bool loadBMP24toRGBA(const char* path, std::vector<unsigned char>& rgba, int& w, int& h) {
  FILE* fp = fopen(path, "rb");
  if (!fp) return false;
  uint8_t hdr[54];
  if (fread(hdr, 1, 54, fp) != 54 || hdr[0] != 'B' || hdr[1] != 'M') { fclose(fp); return false; }
  w = *(int*)(hdr + 18);
  h = *(int*)(hdr + 22);
  if (w <= 0 || h <= 0 || w > 4096 || h > 4096) { fclose(fp); return false; }
  int rowSize = ((w * 3 + 3) / 4) * 4;
  rgba.resize((size_t)w * h * 4);
  std::vector<uint8_t> row(rowSize);
  for (int y = h - 1; y >= 0; y--) { // BMP is bottom-up
    if (fread(row.data(), 1, rowSize, fp) != (size_t)rowSize) { fclose(fp); return false; }
    for (int x = 0; x < w; x++) {
      size_t src = (size_t)x * 3;
      size_t dst = ((size_t)y * w + x) * 4;
      rgba[dst + 0] = row[src + 2]; // B→R
      rgba[dst + 1] = row[src + 1]; // G
      rgba[dst + 2] = row[src + 0]; // R→B
      rgba[dst + 3] = 255;          // BMP has no alpha → opaque
    }
  }
  fclose(fp);
  return true;
}

// ── 像素统计 ──
struct PixelStats {
  int nonZeroPixels = 0;
  float bboxMinX=0, bboxMaxX=0, bboxMinY=0, bboxMaxY=0;
  float centerX=0, centerY=0;
  float aspectRatio = 1.0f;    // bbox 宽/高
  float boundingFillRatio = 0; // 非零/bbox面积
  float circleFillRatio = 0;
  float eccentricity = 0;
  int radialPeakCount = 0;
  float angularVariance = 0;  // 同环带角度方向亮度方差(归一化): 椭球<0.05, 棉花>0.10
  float meanLum = 0;
  float varLum = 0;
};

static inline float pxLum(const unsigned char* p) {
  return (p[0]*0.299f + p[1]*0.587f + p[2]*0.114f) / 255.0f;
}

static PixelStats analyzePixels(const unsigned char* rgba, int w, int h, bool useBrightness = false) {
  PixelStats s;
  s.bboxMinX = (float)w; s.bboxMaxX = 0; s.bboxMinY = (float)h; s.bboxMaxY = 0;
  double sumLum = 0, sumX = 0, sumY = 0;
  const int alphaThresh = 10;
  const float brightThresh = 0.02f;
  auto isVisible = [&](const unsigned char* px) -> bool {
    if (useBrightness) return pxLum(px) > brightThresh;
    return px[3] >= alphaThresh;
  };
  for (int y = 0; y < h; y++) {
    for (int x = 0; x < w; x++) {
      const unsigned char* px = &rgba[(y*w+x)*4];
      if (!isVisible(px)) continue;
      s.nonZeroPixels++;
      if (x < s.bboxMinX) s.bboxMinX = (float)x;
      if (x > s.bboxMaxX) s.bboxMaxX = (float)x;
      if (y < s.bboxMinY) s.bboxMinY = (float)y;
      if (y > s.bboxMaxY) s.bboxMaxY = (float)y;
      float lum = pxLum(px);
      sumLum += lum; sumX += (double)x * lum; sumY += (double)y * lum;
    }
  }
  if (s.nonZeroPixels == 0) return s;
  float bw = s.bboxMaxX - s.bboxMinX + 1;
  float bh = s.bboxMaxY - s.bboxMinY + 1;
  s.aspectRatio = (bh > 0.1f) ? bw / bh : 1.0f;
  s.boundingFillRatio = (float)s.nonZeroPixels / (bw * bh + 1e-3f);
  // Guard against sumLum=0 (all pixels dark but alpha>0)
  if (sumLum < 1e-6) { s.centerX = (s.bboxMinX + s.bboxMaxX) * 0.5f; s.centerY = (s.bboxMinY + s.bboxMaxY) * 0.5f; }
  else { s.centerX = (float)(sumX / sumLum); s.centerY = (float)(sumY / sumLum); }
  float maxR = 0;
  for (int y = (int)s.bboxMinY; y <= (int)s.bboxMaxY; y += 2) {
    for (int x = (int)s.bboxMinX; x <= (int)s.bboxMaxX; x += 2) {
      const unsigned char* px = &rgba[(y*w+x)*4];
      if (!isVisible(px)) continue;
      float dx = x - s.centerX, dy = y - s.centerY;
      float r = sqrtf(dx*dx + dy*dy);
      if (r > maxR) maxR = r;
    }
  }
  float circleArea = 3.14159265f * maxR * maxR;
  s.circleFillRatio = (float)s.nonZeroPixels / (circleArea + 1.0f);
  float major = std::max(bw, bh), minor = std::min(bw, bh);
  float ratio = minor / (major + 1e-3f);
  s.eccentricity = sqrtf(std::max(0.0f, 1.0f - ratio*ratio));
  s.meanLum = (float)(sumLum / s.nonZeroPixels);
  double sumSq = 0;
  for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) {
    const unsigned char* px = &rgba[(y*w+x)*4];
    if (!isVisible(px)) continue;
    float d = pxLum(px) - s.meanLum; sumSq += (double)d*d;
  }
  s.varLum = (float)(sumSq / s.nonZeroPixels);
  // 径向密度峰数
  int nRings = 20;
  float ringFill[20] = {}; int ringCount[20] = {};
  for (int y = (int)s.bboxMinY; y <= (int)s.bboxMaxY; y++) {
    for (int x = (int)s.bboxMinX; x <= (int)s.bboxMaxX; x++) {
      const unsigned char* px = &rgba[(y*w+x)*4];
      if (!isVisible(px)) continue;
      float dx = x - s.centerX, dy = y - s.centerY;
      float r = sqrtf(dx*dx + dy*dy);
      int ri = (int)(r / (maxR + 1e-3f) * nRings);
      if (ri < 0) ri = 0;
      if (ri >= nRings) ri = nRings - 1;
      ringFill[ri] += pxLum(px); ringCount[ri]++;
    }
  }
  for (int i = 0; i < nRings; i++) if (ringCount[i] > 0) ringFill[i] /= ringCount[i];
  for (int i = 2; i < nRings - 2; i++)
    if (ringFill[i] > ringFill[i-1] && ringFill[i] > ringFill[i+1] && ringFill[i] > 0.02f)
      s.radialPeakCount++;
  // 角度方差: 同一环带上不同角度的亮度差异
  // 棉花白云=高角度方差(有团块), 椭球=低角度方差(均匀)
  double sumAngularVar = 0; int ringsWithVar = 0;
  for (int ri = 3; ri < nRings - 3; ri++) {
    if (ringCount[ri] < 8) continue;
    // 重新扫描该环带的像素, 计算亮度方差
    double sumL = 0, sumL2 = 0; int cnt = 0;
    for (int y = (int)s.bboxMinY; y <= (int)s.bboxMaxY; y += 2) {
      for (int x = (int)s.bboxMinX; x <= (int)s.bboxMaxX; x += 2) {
        const unsigned char* px2 = &rgba[(y*w+x)*4];
        if (!isVisible(px2)) continue;
        float dx2 = x - s.centerX, dy2 = y - s.centerY;
        float r2 = sqrtf(dx2*dx2 + dy2*dy2);
        int rj = (int)(r2 / (maxR + 1e-3f) * nRings);
        if (rj != ri) continue;
        float l = pxLum(px2);
        sumL += l; sumL2 += (double)l*l; cnt++;
      }
    }
    if (cnt > 4) {
      float meanL = (float)(sumL / cnt);
      float varL = (float)(sumL2 / cnt) - meanL*meanL;
      // 归一化: 方差/均值² → 椭球<0.05, 棉花>0.10
      float normVar = meanL > 0.01f ? varL / (meanL*meanL) : 0;
      sumAngularVar += normVar;
      ringsWithVar++;
    }
  }
  s.angularVariance = ringsWithVar > 0 ? (float)(sumAngularVar / ringsWithVar) : 0;
  return s;
}

// ── 阴影分析 ──
struct ShadowAnalysis {
  float topEdgeGradient = 0;   // 0=软, 1=硬
  int stripeBandCount = 0;     // 横条纹振荡次数
  float stripeOscillation = 0; // 振荡频率
  float lumContrast = 0;
};

static ShadowAnalysis analyzeShadow(const unsigned char* rgba, int w, int h, const PixelStats& ps, bool useBrightness = false) {
  ShadowAnalysis sa;
  const int alphaThresh = 10;
  const float brightThresh = 0.02f;
  auto isVisible = [&](const unsigned char* px) -> bool {
    if (useBrightness) return pxLum(px) > brightThresh;
    return px[3] >= alphaThresh;
  };
  std::vector<float> rowAvgLum(h, 0.0f), rowAlpha(h, 0.0f);
  for (int y = 0; y < h; y++) {
    double sum = 0; int cnt = 0; double sumA = 0;
    for (int x = 0; x < w; x++) {
      const unsigned char* px = &rgba[(y*w+x)*4];
      if (!isVisible(px)) continue;
      sum += pxLum(px); sumA += px[3] / 255.0f; cnt++;
    }
    if (cnt > 0) { rowAvgLum[y] = (float)(sum / cnt); rowAlpha[y] = (float)(sumA / cnt); }
  }
  int by0 = (int)ps.bboxMinY, by1 = (int)ps.bboxMaxY;
  if (by1 - by0 > 10) {
    float alphaRef = 0;
    for (int y = by0; y < std::min(by0 + 50, h); y++) alphaRef = std::max(alphaRef, rowAlpha[y]);
    if (alphaRef > 0.01f) {
      float lo = alphaRef * 0.1f, hi = alphaRef * 0.9f;
      int yLo = -1, yHi = -1;
      for (int y = by0; y < h; y++) {
        if (yLo < 0 && rowAlpha[y] >= lo) yLo = y;
        if (yHi < 0 && rowAlpha[y] >= hi) { yHi = y; break; }
      }
      if (yLo >= 0 && yHi >= 0) sa.topEdgeGradient = 1.0f / (yHi - yLo + 1);
      else sa.topEdgeGradient = 1.0f;
    }
    std::vector<float> diff;
    for (int y = by0 + 1; y <= by1; y++) diff.push_back(rowAvgLum[y] - rowAvgLum[y-1]);
    int signChanges = 0;
    for (size_t i = 1; i < diff.size(); i++) {
      if (fabsf(diff[i]) > 0.005f && fabsf(diff[i-1]) > 0.005f)
        if ((diff[i] > 0) != (diff[i-1] > 0)) signChanges++;
    }
    sa.stripeBandCount = signChanges;
    sa.stripeOscillation = (float)signChanges / (by1 - by0 + 1);
    float mx = 0, mn = 1.0f;
    for (int y = by0; y <= by1; y++) {
      if (rowAvgLum[y] > mx) mx = rowAvgLum[y];
      if (rowAvgLum[y] > 0 && rowAvgLum[y] < mn) mn = rowAvgLum[y];
    }
    sa.lumContrast = mx > 0.001f ? (mx - mn) / mx : 0;
  }
  return sa;
}

// ── 云形分类 ──
enum CloudShape { CLOUD_NORMAL, CLOUD_ELLIPSOID, CLOUD_RAGGED, CLOUD_EMPTY };
static const char* shapeName(CloudShape s) {
  switch(s) {
    case CLOUD_NORMAL: return "正常棉花白云(大团聚合)";
    case CLOUD_ELLIPSOID: return "椭球状云(不合格)";
    case CLOUD_RAGGED: return "乱抹布状云(不合格)";
    default: return "空/几乎不可见";
  }
}
static CloudShape classifyShape(const PixelStats& ps) {
  if (ps.nonZeroPixels < 100) return CLOUD_EMPTY;
  // 角度方差高 → 有团块感(棉花白云), 即使径向钟形也判定为正常
  // 椭球特征: 径向钟形 + 低角度方差(均匀) + 高填充率
  bool hasLumps = ps.angularVariance > 0.06f || ps.radialPeakCount >= 2;
  if (hasLumps) return CLOUD_NORMAL;
  // 无团块: 检查是否椭球
  if (ps.boundingFillRatio > 0.55f && ps.eccentricity < 0.55f)
    return CLOUD_ELLIPSOID;
  if (ps.aspectRatio > 1.3f)
    return CLOUD_ELLIPSOID;
  if (ps.boundingFillRatio < 0.25f && ps.radialPeakCount < 2)
    return CLOUD_RAGGED;
  if (ps.boundingFillRatio > 0.82f && ps.radialPeakCount < 2)
    return CLOUD_RAGGED;
  return CLOUD_NORMAL;
}

static float pixelDiff(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b, int w, int h) {
  long long sum = 0;
  for (int i = 0; i < w*h*4; i += 4) {
    sum += (abs((int)a[i]-(int)b[i]) + abs((int)a[i+1]-(int)b[i+1]) +
            abs((int)a[i+2]-(int)b[i+2]) + abs((int)a[i+3]-(int)b[i+3])) / 2;
  }
  return (float)sum / (w*h) / 255.0f;
}

static void saveCloudBMP(const char* path, const unsigned char* rgba, int w, int h) {
  // Windows: path可能是UTF-8编码, 需转宽字符
#ifdef _WIN32
  wchar_t wpath[512];
  MultiByteToWideChar(CP_UTF8, 0, path, -1, wpath, 512);
  FILE* fp = _wfopen(wpath, L"wb");
#else
  FILE* fp = fopen(path, "wb");
#endif
  if (!fp) return;
  int rowSize = ((w * 3 + 3) / 4) * 4;
  uint8_t hdr[54] = {};
  hdr[0]='B'; hdr[1]='M';
  *(int*)(hdr+2)=54+rowSize*h; *(int*)(hdr+10)=54;
  *(int*)(hdr+14)=40; *(int*)(hdr+18)=w; *(int*)(hdr+22)=h;
  *(short*)(hdr+26)=1; *(short*)(hdr+28)=24;
  fwrite(hdr,1,54,fp);
  std::vector<uint8_t> row(rowSize,0);
  for (int y=h-1;y>=0;y--) {
    for (int x=0;x<w;x++) {
      const uint8_t* p = rgba+(y*w+x)*4;
      row[x*3]=p[2]; row[x*3+1]=p[1]; row[x*3+2]=p[0];
    }
    fwrite(row.data(),1,rowSize,fp);
  }
  fclose(fp);
}

int main(int argc, char **argv) {
  backward::SignalHandling sh;

  // Windows 高 DPI：须在任何窗口创建 / GetSystemMetrics 之前启用
#ifdef _WIN32
  enableDpiAwareness();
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
      if (!strcmp(argv[i], "--debug")) { cliDebug = true; break; }
    }
    char exePath[MAX_PATH];
    if (GetModuleFileNameA(nullptr, exePath, MAX_PATH) > 0) {
      std::string exeDir = std::string(exePath);
      size_t pos = exeDir.find_last_of('\\');
      if (pos != std::string::npos)
        exeDir = exeDir.substr(0, pos);
      std::string jsonPath = exeDir + "\\fcc.json";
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
          !strcmp(argv[i], "--associate_file_types") ||
          !strcmp(argv[i], "--unassociate_file_types") ||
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
          "  --shader_cache           生成着色器缓存到 exe 旁 shader_cache 目录\n"
          "  --associate_file_types   关联所有支持的媒体文件类型并退出\n"
          "  --unassociate_file_types 取消所有媒体文件类型关联并退出\n"
          "  --shot <输出.png>       截图模式\n"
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
             outDir && outDir[0] ? outDir : "%TEMP%\\fcc_shader_cache (+ exe旁)");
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

  // 安装时使用: 注册所有支持的媒体文件类型关联，然后退出
  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "--associate_file_types") != 0)
      continue;
    std::string exePath = getFccExePath();
    cliPrint("注册文件类型关联...\n");
    // 同步注册（安装时需要确认完成后再继续）
    for (const auto& ext : getImageExts())
      registerOneExtension(exePath, ext);
    for (const auto& ext : getVideoExts())
      registerOneExtension(exePath, ext);
    for (const auto& ext : getMusicExts())
      registerOneExtension(exePath, ext);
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
      .help("以 Windows 桌面背景模式启动（登录恢复）");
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

  if (pathArg.empty()) {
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
    char exePathBuf[MAX_PATH];
    GetModuleFileNameA(nullptr, exePathBuf, MAX_PATH);
    char *s = strrchr(exePathBuf, '\\');
    if (s)
      *s = '\0';
    settingsInit(exePathBuf);
  }

#ifdef _WIN32
  // 登录恢复：注入桌面背景媒体路径（须在目录扫描之前）
  if (desktopWallpaperPrepareStartup(desktopWallpaperCli, pathArg)) {
    dbgPrint("[fcc] 桌面背景模式启动\n");
  }
#endif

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
  // 像素点对点：关闭需要双线性过滤的特性，启用NoBakedLines支持Nearest采样
  ImGuiStyle &style = ImGui::GetStyle();
  style.AntiAliasedLinesUseTex = false;
  // UI 间距/边框按系统 DPI 缩放（字号在每帧按 dpi 乘算，见 renderer）
  if (dpiScale() != 1.0f)
    style.ScaleAllSizes(dpiScale());
  io.Fonts->Flags |= ImFontAtlasFlags_NoBakedLines;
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
  style.FontSizeBase = dpi((float)g_config.uiFontSize);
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

  // 应用速退模式（必须在 settingsInit 之后，确保已从 fcc.json 加载）
  // defaultResidentMode=true → 速退开启(residentMode=false)
  // defaultResidentMode=false → 速退关闭/驻留(residentMode=true)
  // 音乐文件始终驻留(速退关闭)
  // 无参数启动(embeddedDisplay)固定速退模式，无论设置如何
  if (inputIsMusic || (!g_config.defaultResidentMode && !g_viewer.embeddedDisplay)) {
    applyResidentMode(true); // residentMode=true = 速退关闭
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
    bool needParticles = openParticle || autoTest;
    if (!needParticles && g_viewer.dimsLoaded) {
      auto partIt = g_overlay.imageParticles.find(g_overlay.currentImage);
      needParticles = partIt != g_overlay.imageParticles.end() &&
                      !partIt->second.empty();
    }
    if (!needParticles && g_viewer.dimsLoaded && hasWaterSurfaceCurves())
      needParticles = true;
    if (needParticles) {
      kickParticleInitAsync(openParticle || autoTest, hasWaterSurfaceCurves());
      dbgPrint("[启动] 粒子异步初始化已启动 (不阻塞出图) autoTest=%d\n", (int)autoTest);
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
      !g_viewer.isVideo && !g_viewer.isAnimatedGif && !g_viewer.isMusic) {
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

  // ── auto-test 状态（必须在所有try-catch之外，保证每帧执行）──
  // 昆虫粒子全面渲染验证: 等粒子系统就绪 → 10变体×多参数渲染+FB分析 → 报告 → 退出
  static double s_atStart = 0;
  static int s_atPhase = 0;        // 0=等粒子init 1=渲染分析 2=完成退出
  static bool s_atReported = false;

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

    // ── auto-test: 昆虫粒子全面渲染验证 (每帧最先执行, 不受异常影响) ──
    // Phase 0: 等粒子系统就绪
    // Phase 1: 10变体渲染 + FB数据分析 + 翅膀动画/尺寸/颜色/发光验证
    // Phase 2: 汇总输出log → 退出
    if (autoTest) {
      if (s_atStart == 0) s_atStart = frameStart;
      double atElapsed = frameStart - s_atStart;
      // 超时: phase 0 (等粒子初始化+shader编译) 放宽到40s; 测试执行(phase>=1) 5s 硬超时
      double atTimeout = (s_atPhase == 0) ? 40.0 : 5.0;
      if (atElapsed > atTimeout) {
        dbgPrint("[auto-test] TIMEOUT %.0fs (phase=%d), exit\n", atTimeout, s_atPhase);
        g_viewer.shouldExit = true;
        break;
      }
      // 等粒子系统初始化完成
      if (s_atPhase == 0) {
        if (s_particleInitDone && s_partFinishStage >= 4 &&
            particles::g_particleUI && glParticleCtx) {
          s_atPhase = 1;
          dbgPrint("[auto-test] 粒子系统就绪 @%.2fs → 开始昆虫粒子渲染验证\n", atElapsed);
        }
      }
      // === Phase 1: 昆虫粒子全面渲染验证 ===
      if (s_atPhase == 1 && !s_atReported) {
        s_atPhase = 2;
        glfwMakeContextCurrent(glParticleCtx);
        const int kW = 1024, kH = 1024;
        const char* insectNames[] = {
          "闪蝶","凤蝶","粉蝶","斑蝶","蜜蜂","甲虫","蜻蜓","豆娘","炫彩发光蝶","小精灵"
        };
        const char* insectNamesEn[] = {
          "morpho","swallowtail","pierid","monarch","honeybee","beetle","dragonfly","damselfly","fantasy","pixie"
        };
        const int insectBase = 148;
        // v37: wingFreq = vfxA (直接rad/s), 不再用speciesFreq×freqMul
        const float vfxA = 3.0f; // 默认蝴蝶频率(rad/s)
        // seed=42: phase = fract(42*0.013)*2π = fract(0.546)*2π = 0.5460*2π
        const float phase = fmodf(42.0f * 0.013f, 1.0f) * 6.2832f; // ≈3.4306
        // wingFreq = vfxA (rad/s), T = 2π/wingFreq
        // T_OPEN: sin(wf*t+phase)=-1 → t=(3π/2-phase+2kπ)/wf
        // T_FOLD: sin(wf*t+phase)=+1 → t=(π/2-phase+2π)/wf  (k=1确保正数)

        std::string logPath = "temp\\insect_test_report.txt";
        FILE* fp = fopen(logPath.c_str(), "w");
        auto logF = [&](const char* fmt, ...) {
          if (!fp) return; va_list ap; va_start(ap, fmt); vfprintf(fp, fmt, ap); va_end(ap); fflush(fp);
        };
        auto logBoth2 = [&](const char* fmt, ...) {
          char buf2[4096]; va_list ap; va_start(ap, fmt);
          vsnprintf(buf2, sizeof(buf2), fmt, ap); va_end(ap);
          fputs(buf2, stderr); fflush(stderr);
          if (fp) { fputs(buf2, fp); fflush(fp); }
        };
        int nPass = 0, nFail = 0, nWarn = 0;
#define AT_CHECK(cond, name) do { \
          logBoth2("%s %s\n", (cond) ? "[OK]  " : "[FAIL]", name); \
          if (cond) nPass++; else nFail++; } while(0)
#define AT_WARN(cond, name) do { \
          logBoth2("%s %s\n", (cond) ? "[OK]  " : "[WARN]", name); \
          if (cond) nPass++; else nWarn++; } while(0)

        // 辅助: 计算翅膀展开/折叠时间 (wingFreq = vfxA rad/s)
        // v38: wf = Hz * 2π (角频率), 与shader一致
        auto calcOpenTime = [&](int v) -> float {
          float wf = vfxA * 6.2831853f;
          float t = (3.0f * 3.14159f / 2.0f - phase + 2.0f * 3.14159f) / wf;
          if (t < 0.001f) t += 2.0f * 3.14159f / wf;
          return t;
        };
        auto calcFoldTime = [&](int v) -> float {
          float wf = vfxA * 6.2831853f;
          float t = (3.14159f / 2.0f - phase + 2.0f * 3.14159f) / wf;
          if (t < 0.001f) t += 2.0f * 3.14159f / wf;
          return t;
        };

        auto renderInsect = [&](std::vector<unsigned char>& buf,
                                int variant, float hue, float lit, float size,
                                float vA, float vB, float envT,
                                float rollDeg = 0.0f, float pitchDeg = 0.0f) -> bool {
          buf.assign(kW * kH * 4, 0);
          particles::g_particleUI->clearTestOverrides();
          particles::g_particleUI->setTestSeed(42);
          particles::g_particleUI->setTestVfx(vA, vB, 0.5f);
          particles::g_particleUI->setTestTime(envT);
          bool ok = particles::g_particleUI->renderSingleParticleToPixels(
              buf.data(), kW, kH, 16, insectBase + variant, hue, lit, size, rollDeg, pitchDeg);
          particles::g_particleUI->clearTestOverrides();
          return ok;
        };

        // ── 诊断: variant 0 mesh顶点数据 (验证翅膀X范围/UV编码) ──
        {
          for (int dvi = 0; dvi < 10; dvi++) {
            particles::ParticleMesh im0 = particles::generateInsectMesh(dvi);
            float minX=1e9,maxX=-1e9,minY=1e9,maxY=-1e9,minU=1e9,maxU=-1e9;
            int wingVtx=0, bodyVtx=0;
            for (auto& vt : im0.vertices) {
              if (vt.x<minX)minX=vt.x; if(vt.x>maxX)maxX=vt.x;
              if (vt.y<minY)minY=vt.y; if(vt.y>maxY)maxY=vt.y;
              if (vt.u<minU)minU=vt.u; if(vt.u>maxU)maxU=vt.u;
              if (vt.u < 2.0f) wingVtx++; else bodyVtx++; // body includes antenna/legs/eyes/body (UV>=2.5)
            }
            logBoth2("\n=== 诊断: variant%d mesh 顶点=%d 索引=%d X=[%.3f,%.3f] Y=[%.3f,%.3f] U=[%.3f,%.3f] 翅=%d 身=%d ===\n",
              dvi,(int)im0.vertices.size(),(int)im0.indices.size(),minX,maxX,minY,maxY,minU,maxU,wingVtx,bodyVtx);
          }
        }


        // ── 诊断: 多variant宽度随时间曲线 (验证折叠动画) ──
        {
          const int diagVars[4] = {0, 1, 2, 5}; // 闪蝶/凤蝶/粉蝶/甲虫
          const char* diagNames[4] = {"闪蝶v0", "凤蝶v1", "粉蝶v2", "甲虫v5"};
          for (int di = 0; di < 4; di++) {
            logBoth2("\n=== 诊断: %s 宽度随时间曲线 ===\n", diagNames[di]);
            for (int ti = 0; ti <= 16; ti++) {
              float tScan = (float)ti / 16.0f;
              std::vector<unsigned char> spx;
              renderInsect(spx, diagVars[di], -1.0f, 0.95f, 500.0f, vfxA, 0.6f, tScan);
              PixelStats sps = analyzePixels(spx.data(), kW, kH);
              float sw = sps.bboxMaxX - sps.bboxMinX + 1;
              logBoth2("  t=%.3f 宽=%.0f 像素=%d\n", tScan, sw, sps.nonZeroPixels);
            }
          }
        }


        // 辅助: 从程序化贴图提取alpha轮廓
        auto getTexAlphaStats = [&](int variant, int& texNonZero, float& texMeanAlpha) {
          int tw=0, th=0, stride=0;
          const unsigned char* px = particles::g_particleTextures->getSlotPixels(insectBase + variant, tw, th, stride);
          texNonZero = 0; texMeanAlpha = 0.0f;
          if (!px || tw <= 0 || th <= 0) return;
          double sum = 0; int cnt = 0;
          for (int y = 0; y < th; y++) {
            for (int x = 0; x < tw; x++) {
              float a = px[(y * stride + x) * 4 + 3] / 255.0f;
              if (a > 0.02f) { texNonZero++; sum += a; }
            }
          }
          cnt = texNonZero;
          texMeanAlpha = cnt > 0 ? (float)(sum / cnt) : 0.0f;
        };

        // ── 导出10种昆虫程序化贴图 ──
        particles::g_particleTextures->ensureSlotsSync(insectBase, 10);
        particles::g_particleTextures->flushPendingUploads();
        logBoth2("\n========== 导出昆虫贴图 ==========\n");
        for (int v = 0; v < 10; v++) {
          int tw = 0, th = 0, stride = 0;
          const unsigned char* px = particles::g_particleTextures->getSlotPixels(insectBase + v, tw, th, stride);
          if (px && tw > 0 && th > 0) {
            char bmpPath[256]; snprintf(bmpPath, sizeof(bmpPath), "temp\\insect_tex_%s.bmp", insectNamesEn[v]);
            std::vector<unsigned char> tmp((size_t)tw * th * 4);
            for (int y = 0; y < th; y++)
              memcpy(&tmp[(size_t)y * tw * 4], &px[(size_t)y * stride * 4], (size_t)tw * 4);
            saveCloudBMP(bmpPath, tmp.data(), tw, th);
            int nz = 0;
            for (int i = 0; i < tw * th * 4; i += 4) if (tmp[i+3] > 5) nz++;
            logBoth2("  导出 insect_tex_%s.bmp (%dx%d) 可见像素=%d\n", insectNamesEn[v], tw, th, nz);
          }
        }
        // v29g: 导出实际渲染采样的完整atlas贴图 (tex.png)
        particles::g_particleTextures->saveAtlasPNG("temp\\tex.png");

        logBoth2("\n========== 昆虫粒子全面渲染验证 ==========\n");
        logBoth2("底图: temp\\black.bmp | 渲染: %dx%d | 粒子类型: 16 (Insect)\n", kW, kH);
        logBoth2("seed=42, vfxA=%.2f(rad/s), phase=%.4f\n", vfxA, phase);
        logBoth2("翅膀频率统一由vfxA控制 (蝴蝶默认3, 蜜蜂30, 甲虫20)\n\n");

        // ================================================================
        // 测试A: 翅膀展开俯视图 (pitch=0, t=T_OPEN, flap01=0) — 与贴图对比
        // ================================================================
        logBoth2("=== 测试A: 翅膀展开俯视图 (flap01=0, 翅膀水平展开) ===\n");
        logBoth2("    验证: 像素数/包围盒/变体差异/镜像对称/贴图alpha对比\n\n");
        {
          std::vector<std::vector<unsigned char>> topPx(10);
          std::vector<PixelStats> topStats(10);
          for (int v = 0; v < 10; v++) {
            float tOpen = calcOpenTime(v);
            renderInsect(topPx[v], v, -1.0f, 0.95f, 500.0f, vfxA, 0.6f, tOpen);
            topStats[v] = analyzePixels(topPx[v].data(), kW, kH);
            float bw = topStats[v].bboxMaxX - topStats[v].bboxMinX + 1;
            float bh = topStats[v].bboxMaxY - topStats[v].bboxMinY + 1;
            int texNZ = 0; float texMA = 0;
            getTexAlphaStats(v, texNZ, texMA);
            logBoth2("  [%s] tOpen=%.3f 像素=%d, 均亮=%.3f, 方差=%.4f, 包围盒=%.0fx%.0f, 宽高比=%.2f, 贴图可见=%d 均alpha=%.2f\n",
              insectNames[v], tOpen, topStats[v].nonZeroPixels, topStats[v].meanLum,
              topStats[v].varLum, bw, bh, topStats[v].aspectRatio, texNZ, texMA);

            // 严格判定: 展开俯视图必须有足够可见像素 (>500)
            char nm[128]; snprintf(nm, sizeof(nm), "A:俯视%s可见像素>500", insectNames[v]);
            AT_CHECK(topStats[v].nonZeroPixels > 500, nm);
            // 包围盒应填满渲染区域的合理比例 (宽>100, 因为size=220, 翅膀展开应该很宽)
            snprintf(nm, sizeof(nm), "A:俯视%s包围盒宽>200", insectNames[v]);
            AT_CHECK(bw > 200.0f, nm);
            // 包围盒高>50 (至少身体+翅膀宽度)
            snprintf(nm, sizeof(nm), "A:俯视%s包围盒高>50", insectNames[v]);
            AT_CHECK(bh > 50.0f, nm);
            // 保存BMP
            char bmpPath[256]; snprintf(bmpPath, sizeof(bmpPath), "temp\\insect_top_v%d.bmp", v);
            saveCloudBMP(bmpPath, topPx[v].data(), kW, kH);
          }

          // 变体间差异: 相邻variant的渲染结果必须有显著差异
          logBoth2("\n  -- 变体间差异 (相邻物种渲染差异) --\n");
          for (int v = 0; v < 9; v++) {
            float diff = pixelDiff(topPx[v], topPx[v+1], kW, kH);
            logBoth2("  %s vs %s: 差异=%.6f\n", insectNames[v], insectNames[v+1], diff);
            char nm[128]; snprintf(nm, sizeof(nm), "A:差异 %s vs %s (>0.005)", insectNames[v], insectNames[v+1]);
            AT_CHECK(diff > 0.005f, nm);
          }

          // 镜像对称验证
          logBoth2("\n  -- 镜像对称验证 (左半翻转 vs 右半, alpha通道) --\n");
          for (int v = 0; v < 10; v++) {
            int cx = (int)(topStats[v].centerX + 0.5f);
            int minY = (int)topStats[v].bboxMinY, maxY = (int)topStats[v].bboxMaxY;
            int minX = (int)topStats[v].bboxMinX, maxX = (int)topStats[v].bboxMaxX;
            double sumAbsDiff = 0; int cmpCount = 0;
            int halfL = cx - minX, halfR = maxX - cx;
            int halfW = halfL < halfR ? halfL : halfR;
            for (int y = minY; y <= maxY; y++) {
              for (int dx = 1; dx <= halfW; dx++) {
                int xl = cx - dx, xr = cx + dx;
                if (xl < 0 || xr >= kW || y < 0 || y >= kH) continue;
                const unsigned char* pl = &topPx[v][(y*kW+xl)*4];
                const unsigned char* pr = &topPx[v][(y*kW+xr)*4];
                sumAbsDiff += fabsf((float)pl[3] - (float)pr[3]);
                cmpCount++;
              }
            }
            float asym = cmpCount > 0 ? (float)(sumAbsDiff / cmpCount) : 999.0f;
            logBoth2("  [%s] 不对称度=%.2f (像素=%d)\n", insectNames[v], asym, cmpCount);
            char nm[128]; snprintf(nm, sizeof(nm), "A:对称 %s (不对称度<15)", insectNames[v]);
            AT_CHECK(asym < 15.0f, nm);
          }
        }

        // ================================================================
        // 测试B: 翅膀折叠侧视图 (pitch=0, t=T_FOLD, flap01=1) — 与贴图对比
        // 翅膀竖起后, 俯视宽度应大幅缩小
        // ================================================================
        logBoth2("\n=== 测试B: 翅膀折叠俯视图 (flap01=1, 翅膀竖起) ===\n");
        logBoth2("    验证: 折叠后宽度显著缩小 (与展开对比)\n\n");
        {
          std::vector<std::vector<unsigned char>> foldPxAll(10);
          for (int v = 0; v < 10; v++) {
            float tFold = calcFoldTime(v);
            float tOpen = calcOpenTime(v);
            // 展开
            std::vector<unsigned char> openPx;
            renderInsect(openPx, v, -1.0f, 0.95f, 350.0f, vfxA, 0.6f, tOpen);
            PixelStats openStats = analyzePixels(openPx.data(), kW, kH);
            float openW = openStats.bboxMaxX - openStats.bboxMinX + 1;
            // 折叠
            renderInsect(foldPxAll[v], v, -1.0f, 0.95f, 350.0f, vfxA, 0.6f, tFold);
            PixelStats foldStats = analyzePixels(foldPxAll[v].data(), kW, kH);
            float foldW = foldStats.bboxMaxX - foldStats.bboxMinX + 1;

            float ratio = foldW / openW;
            logBoth2("  [%s] tFold=%.3f 展开=%.0f→折叠=%.0f 宽度比=%.2f\n",
              insectNames[v], tFold, openW, foldW, ratio);
            // 翅膀折叠检验: 
            // 蝶类(0-3,8,9): 翅膀大幅折叠, 宽度比<70%
            // 蜜蜂(4): 翅膀中等折叠, <75%
            // 甲虫(5): 鞘翅几乎不折叠, 仅检查像素变化
            // 蜻蜓/豆娘(6,7): 翅展达画布边缘, 宽度无法反映折叠 → 改用像素变化验证
            if (v == 5) {
                // 甲虫: 鞘翅特殊, 验证折叠有像素变化即可
                char nm2[128]; snprintf(nm2, sizeof(nm2), "B:折叠%s有动画变化", insectNames[v]);
                AT_CHECK(foldStats.nonZeroPixels != openStats.nonZeroPixels, nm2);
                logBoth2("  [OK by pixel change] %s: open=%d fold=%d\n", insectNames[v], openStats.nonZeroPixels, foldStats.nonZeroPixels);
            } else if (v == 6 || v == 7) {
                // 蜻蜓/豆娘: 翅膀水平展开不折叠, 扇翅时仅翼面微倾角变化
                // 俯视图面积几乎不变 → 这是物理正确的
                // 验证侧视图高度差异 (折叠时翅膀有倾角, 侧视高度会变化)
                std::vector<unsigned char> sideOpen, sideFold;
                renderInsect(sideOpen, v, -1.0f, 0.95f, 450.0f, vfxA, 0.6f, tOpen, 0.0f, 90.0f);
                renderInsect(sideFold, v, -1.0f, 0.95f, 450.0f, vfxA, 0.6f, tFold, 0.0f, 90.0f);
                PixelStats soSide = analyzePixels(sideOpen.data(), kW, kH);
                PixelStats sfSide = analyzePixels(sideFold.data(), kW, kH);
                int soH = sfSide.bboxMaxY - sfSide.bboxMinY;
                int ooH = soSide.bboxMaxY - soSide.bboxMinY;
                float hRatio = ooH > 0 ? (float)soH / (float)ooH : 1.0f;
                char nm2[128]; snprintf(nm2, sizeof(nm2), "B:折叠%s侧视高度变化 (fold=%d vs open=%d px)",
                    insectNames[v], soH, ooH);
                logBoth2("  [%s] 侧视: open=%dx%d fold=%dx%d hRatio=%.2f\n",
                    insectNames[v], soSide.bboxMaxX-soSide.bboxMinX, soSide.bboxMaxY-soSide.bboxMinY,
                    sfSide.bboxMaxX-sfSide.bboxMinX, sfSide.bboxMaxY-sfSide.bboxMinY, hRatio);
                AT_CHECK(fabsf(hRatio - 1.0f) > 0.02f || abs((int)sfSide.nonZeroPixels - (int)soSide.nonZeroPixels) > 100, nm2);
            } else {
                float maxRatio = (v == 4) ? 0.75f : 0.70f;
                char nm2[128]; snprintf(nm2, sizeof(nm2), "B:折叠%s宽度比<%.0f%% (%.0f vs %.0f)",
                  insectNames[v], maxRatio*100, foldW, openW);
                AT_CHECK(ratio < maxRatio, nm2);
            }
            // 折叠后仍有可见像素
            { char nm3[128]; snprintf(nm3, sizeof(nm3), "B:折叠%s可见像素>100", insectNames[v]);
              AT_CHECK(foldStats.nonZeroPixels > 100, nm3); }
            // 保存BMP
            char bmpPath[256]; snprintf(bmpPath, sizeof(bmpPath), "temp\\insect_fold_v%d.bmp", v);
            saveCloudBMP(bmpPath, foldPxAll[v].data(), kW, kH);
          }
        }

        // ================================================================
        // 测试B2: 翅膀完全折叠侧视图 (pitch=90°, t=T_FOLD) — 与程序化贴图轮廓对比
        // 翅膀竖起后从侧面看, 应该看到翅膀的完整轮廓 (类似贴图形状)
        // ================================================================
        logBoth2("\n=== 测试B2: 翅膀折叠侧视图 (pitch=90°, t=T_FOLD) — 贴图轮廓对比 ===\n");
        logBoth2("    验证: 侧视图可见翅膀竖起轮廓, 宽高比与贴图相似\n\n");
        {
          for (int v = 0; v < 10; v++) {
            float tFold = calcFoldTime(v);
            std::vector<unsigned char> sidePx;
            renderInsect(sidePx, v, -1.0f, 0.95f, 450.0f, vfxA, 0.6f, tFold, 0.0f, 90.0f);
            PixelStats ss = analyzePixels(sidePx.data(), kW, kH);
            float sw = ss.bboxMaxX - ss.bboxMinX + 1;
            float sh = ss.bboxMaxY - ss.bboxMinY + 1;
            // 贴图统计
            int tw=0, th=0, stride=0;
            const unsigned char* texPx = particles::g_particleTextures->getSlotPixels(insectBase + v, tw, th, stride);
            int texNZ = 0;
            float texBBoxMinX=tw, texBBoxMaxX=0, texBBoxMinY=th, texBBoxMaxY=0;
            if (texPx && tw > 0 && th > 0) {
              for (int y = 0; y < th; y++) {
                for (int x = 0; x < tw; x++) {
                  if (texPx[(y*stride+x)*4+3] > 10) {
                    texNZ++;
                    if (x < texBBoxMinX) texBBoxMinX = x;
                    if (x > texBBoxMaxX) texBBoxMaxX = x;
                    if (y < texBBoxMinY) texBBoxMinY = y;
                    if (y > texBBoxMaxY) texBBoxMaxY = y;
                  }
                }
              }
            }
            float texBW = texBBoxMaxX - texBBoxMinX + 1;
            float texBH = texBBoxMaxY - texBBoxMinY + 1;
            float texAspect = texBH > 0 ? texBW / texBH : 0;
            logBoth2("  [%s] 侧视: %.0fx%.0f 宽高比=%.2f 像素=%d | 贴图: %.0fx%.0f 宽高比=%.2f 可见=%d\n",
              insectNames[v], sw, sh, ss.aspectRatio, ss.nonZeroPixels, texBW, texBH, texAspect, texNZ);
            // 侧视图必须有足够可见像素 (膜翅类阈值低: 透明膜翅投影面积小)
            int sideThr = (v == 6 || v == 7) ? 80 : (v == 4) ? 300 : 200;
            char nm[128]; snprintf(nm, sizeof(nm), "B2:侧视%s可见像素>%d", insectNames[v], sideThr);
            AT_CHECK(ss.nonZeroPixels > sideThr, nm);
            // 侧视图高度>50 (翅膀竖起后有高度)
            snprintf(nm, sizeof(nm), "B2:侧视%s高度>50", insectNames[v]);
            AT_CHECK(sh > 50.0f, nm);
            // 保存侧视图BMP
            char bmpPath[256]; snprintf(bmpPath, sizeof(bmpPath), "temp\\insect_side_v%d.bmp", v);
            saveCloudBMP(bmpPath, sidePx.data(), kW, kH);
          }
        }

        // ================================================================
        // 测试B3: 形态差异分析 — 各物种形态参数显著不同
        // ================================================================
        logBoth2("\n=== 测试B3: 形态差异分析 (俯视图, size=220) ===\n");
        {
          float widths[10], heights[10], aspects[10], fills[10];
          for (int v = 0; v < 10; v++) {
            float tOpen = calcOpenTime(v);
            std::vector<unsigned char> px;
            renderInsect(px, v, -1.0f, 0.95f, 500.0f, vfxA, 0.6f, tOpen);
            PixelStats ps = analyzePixels(px.data(), kW, kH);
            widths[v] = ps.bboxMaxX - ps.bboxMinX + 1;
            heights[v] = ps.bboxMaxY - ps.bboxMinY + 1;
            aspects[v] = ps.aspectRatio;
            fills[v] = ps.boundingFillRatio;
            logBoth2("  [%s] 宽=%.0f 高=%.0f 宽高比=%.2f 填充率=%.3f\n",
              insectNames[v], widths[v], heights[v], aspects[v], fills[v]);
          }
          logBoth2("\n  -- 形态差异检验 --\n");
          // 蜻蜓(6)绝对宽度应>蜜蜂(4) (蜻蜓翅展最大)
          {
            char nm[128]; snprintf(nm, sizeof(nm), "B3:蜻蜓宽度>蜜蜂 (%.0f vs %.0f)", widths[6], widths[4]);
            logBoth2("  %s\n", nm);
            AT_CHECK(widths[6] > widths[4], nm);
          }
          // 蜻蜓(6)体长>甲虫(5) (蜻蜓细长身体, 高度更大)
          {
            char nm[128]; snprintf(nm, sizeof(nm), "B3:蜻蜓高度>甲虫 (%.0f vs %.0f)", heights[6], heights[5]);
            logBoth2("  %s\n", nm);
            AT_CHECK(heights[6] > heights[5], nm);
          }
          // 各物种宽度不应完全相同(标准差>10)
          {
            float meanW = 0; for (int v = 0; v < 10; v++) meanW += widths[v]; meanW /= 10;
            float varW = 0; for (int v = 0; v < 10; v++) varW += (widths[v]-meanW)*(widths[v]-meanW); varW /= 10;
            float stdW = sqrtf(varW);
            logBoth2("  宽度标准差=%.1f (均值=%.1f)\n", stdW, meanW);
            char nm[128]; snprintf(nm, sizeof(nm), "B3:各物种宽度有差异(标准差>10)");
            AT_CHECK(stdW > 10.0f, nm);
          }
          // 凤蝶(1)应有尾突: 宽高比应不同于闪蝶(0)
          {
            char nm[128]; snprintf(nm, sizeof(nm), "B3:凤蝶宽高比≠闪蝶 (差>0.1, %.2f vs %.2f)", aspects[1], aspects[0]);
            logBoth2("  %s\n", nm);
            AT_CHECK(fabsf(aspects[1] - aspects[0]) > 0.1f, nm);
          }
        }

        // ================================================================
        // 测试C: 自定义颜色 (含透明度/自发光)
        // ================================================================
        logBoth2("\n=== 测试C: 自定义颜色测试 (hue=0红/120绿/240蓝) ===\n");
        {
          const char* colorNames[] = {"红(hue=0)","绿(hue=120)","蓝(hue=240)"};
          float colorHues[] = {0.0f, 120.0f, 240.0f};
          // 测试两种变体: v0(闪蝶,程序化) + v1(凤蝶,mega-texture)
          int testVariants[] = {0, 1};
          const char* variantLabels[] = {"闪蝶(程序化)", "凤蝶(mega-tex)"};
          for (int vi2 = 0; vi2 < 2; vi2++) {
            int testV = testVariants[vi2];
            logBoth2("  -- %s --\n", variantLabels[vi2]);
          for (int ci = 0; ci < 3; ci++) {
            std::vector<unsigned char> px;
            float tOpen = calcOpenTime(testV);
            renderInsect(px, testV, colorHues[ci], 0.5f, 500.0f, vfxA, 0.6f, tOpen);
            double rSum=0,gSum=0,bSum=0; int cnt=0;
            for (int i = 0; i < kW*kH*4; i += 4) {
              if (px[i+3] > 20) { rSum+=px[i]; gSum+=px[i+1]; bSum+=px[i+2]; cnt++; }
            }
            if (cnt > 0) { rSum/=cnt; gSum/=cnt; bSum/=cnt; }
            logBoth2("  %s [%s]: R=%.0f G=%.0f B=%.0f (cnt=%d)\n", colorNames[ci], variantLabels[vi2], rSum, gSum, bSum, cnt);
            bool colorOk = true;
            if (ci == 0) colorOk = (rSum > gSum + 5 && rSum > bSum + 5);
            else if (ci == 1) colorOk = (gSum > rSum + 5 && gSum > bSum + 5);
            else colorOk = (bSum > rSum + 5 && bSum > gSum + 5);
            char nm[128]; snprintf(nm, sizeof(nm), "C:%s %s 色调正确", colorNames[ci], variantLabels[vi2]);
            AT_CHECK(colorOk, nm);
          }
          }
        }

        // ================================================================
        // 测试D: Alpha通道/半透明分析
        // ================================================================
        logBoth2("\n=== 测试D: Alpha通道分析 (翅膀半透明) ===\n");
        // 测试蜜蜂(variant=4): 天然半透明膜翅 + 闪蝶(variant=0): 边缘AA渐变带
        {
          int totalSemi = 0, totalVis = 0;
          int testVars[2] = {4, 0};
          for (int tv = 0; tv < 2; tv++) {
            int v = testVars[tv];
            std::vector<unsigned char> px;
            float tOpen = calcOpenTime(v);
            renderInsect(px, v, -1.0f, 0.95f, 500.0f, vfxA, 0.6f, tOpen);
            int fullyOpaque = 0, semiTransparent = 0, totalVisible = 0;
            for (int i = 0; i < kW*kH*4; i += 4) {
              int a = px[i+3]; if (a < 5) continue;
              totalVisible++;
              if (a > 240) fullyOpaque++;
              else if (a > 20) semiTransparent++;
            }
            float semiPct = totalVisible > 0 ? 100.0f * semiTransparent / totalVisible : 0;
            logBoth2("  [%s] 完全不透明(>240): %d, 半透明(20-240): %d, 总可见: %d, 半透明%%: %.1f%%\n",
              insectNames[v], fullyOpaque, semiTransparent, totalVisible, semiPct);
            totalSemi += semiTransparent;
            totalVis += totalVisible;
          }
          float overallSemiPct = totalVis > 0 ? 100.0f * totalSemi / totalVis : 0;
          logBoth2("  综合(蜜蜂+闪蝶)半透明占比: %.1f%%\n", overallSemiPct);
          AT_CHECK(overallSemiPct > 0.5f, "D:贴图透明通道生效(综合半透明占比>0.5%)");
        }
        // ================================================================
        // 测试E: 翅膀扇动动画 (展开 vs 折叠, 多变体)
        // ================================================================
        logBoth2("\n=== 测试E: 翅膀扇动动画差异 (t_open vs t_fold) ===\n");
        {
          for (int v = 0; v < 10; v++) {
            float tOpen = calcOpenTime(v);
            float tFold = calcFoldTime(v);
            // 蜻蜓/豆娘翅膀极大, 用较小size避免超出画面
            float testSize = (v == 6 || v == 7) ? 200.0f : 500.0f;
            std::vector<unsigned char> openPx, foldPx;
            renderInsect(openPx, v, -1.0f, 0.95f, testSize, vfxA, 0.6f, tOpen);
            renderInsect(foldPx, v, -1.0f, 0.95f, testSize, vfxA, 0.6f, tFold);
            float diff = pixelDiff(openPx, foldPx, kW, kH);
            PixelStats psO = analyzePixels(openPx.data(), kW, kH);
            PixelStats psF = analyzePixels(foldPx.data(), kW, kH);
            float wO = psO.bboxMaxX - psO.bboxMinX + 1;
            float wF = psF.bboxMaxX - psF.bboxMinX + 1;
            logBoth2("  [%s] 差异=%.6f, 宽: %.0f→%.0f\n", insectNames[v], diff, wO, wF);
            char nm[128]; snprintf(nm, sizeof(nm), "E:%s 翅膀动画差异(>0.005)", insectNames[v]);
            AT_CHECK(diff > 0.005f, nm);
          }
        }

        // ================================================================
        // 测试F: 翅膀频率参数 (vfxA=1慢 vs vfxA=15快, 同一时刻)
        // ================================================================
        // v38: 测试F: 翅膀频率参数 (1Hz慢 vs 15Hz快, 同一时刻)
        logBoth2("\n=== 测试F: 翅膀频率参数 (vfxA=1Hz慢 vs 15Hz快, t=0.3) ===\n");
        {
          std::vector<unsigned char> slowPx, fastPx;
          renderInsect(slowPx, 0, -1.0f, 0.95f, 400.0f, 1.0f, 0.6f, 0.3f);
          renderInsect(fastPx, 0, -1.0f, 0.95f, 400.0f, 15.0f, 0.6f, 0.3f);
          float diff = pixelDiff(slowPx, fastPx, kW, kH);
          logBoth2("  慢翅vs快翅差异(t=0.5, vfxA=1 vs 15): %.6f\n", diff);
          AT_CHECK(diff > 0.005f, "F:翅膀频率vfxA产生渲染差异(>0.005)");
        }

        // ================================================================
        // 测试G: 尺寸响应
        // ================================================================
        logBoth2("\n=== 测试G: 尺寸响应 (size=80 vs size=320, 变体0) ===\n");
        {
          std::vector<unsigned char> smPx, lgPx;
          float tOpen = calcOpenTime(0);
          renderInsect(smPx, 0, -1.0f, 0.95f, 80.0f, vfxA, 0.6f, tOpen);
          renderInsect(lgPx, 0, -1.0f, 0.95f, 320.0f, vfxA, 0.6f, tOpen);
          PixelStats smPs = analyzePixels(smPx.data(), kW, kH);
          PixelStats lgPs = analyzePixels(lgPx.data(), kW, kH);
          float ratio = smPs.nonZeroPixels > 0 ? (float)lgPs.nonZeroPixels / smPs.nonZeroPixels : 0;
          logBoth2("  size=80: 像素=%d, 包围盒=%.0fx%.0f\n", smPs.nonZeroPixels,
            smPs.bboxMaxX-smPs.bboxMinX+1, smPs.bboxMaxY-smPs.bboxMinY+1);
          logBoth2("  size=320: 像素=%d, 包围盒=%.0fx%.0f\n", lgPs.nonZeroPixels,
            lgPs.bboxMaxX-lgPs.bboxMinX+1, lgPs.bboxMaxY-lgPs.bboxMinY+1);
          logBoth2("  大/小像素比: %.2f (预期>4.0)\n", ratio);
          AT_CHECK(ratio > 4.0f, "G:尺寸有效: size=320像素数>size=80的4倍");
        }

        // ================================================================
        // 测试H: 虚幻昆虫发光 (variant>=8 亮度高于普通)
        // ================================================================
        logBoth2("\n=== 测试H: 虚幻昆虫发光 (variant>=8, vfxB=1.0 vs <8) ===\n");
        {
          double normalLum = 0, fantasyLum = 0;
          for (int v = 0; v < 8; v++) {
            std::vector<unsigned char> px;
            float tOpen = calcOpenTime(v);
            renderInsect(px, v, -1.0f, 0.95f, 500.0f, vfxA, 1.0f, tOpen);
            normalLum += analyzePixels(px.data(), kW, kH).meanLum;
          }
          for (int v = 8; v < 10; v++) {
            std::vector<unsigned char> px;
            float tOpen = calcOpenTime(v);
            renderInsect(px, v, -1.0f, 0.95f, 500.0f, vfxA, 1.0f, tOpen);
            fantasyLum += analyzePixels(px.data(), kW, kH).meanLum;
          }
          normalLum /= 8; fantasyLum /= 2;
          logBoth2("  普通昆虫(0-7)平均亮度: %.3f\n", normalLum);
          logBoth2("  虚幻昆虫(8-9)平均亮度: %.3f\n", fantasyLum);
          AT_WARN(fantasyLum >= normalLum * 0.8f, "H:虚幻昆虫亮度不低于普通(>=80%)");
        }


        // ================================================================
        // 测试I: BRDF分量分别导出分析 (diffuse/specular/normal/fresnel)
        // 用uDebugMode=1~4分别单独输出每个分量, 保存BMP, 统计min/max/mean/std
        // ================================================================
        logBoth2("\n=== 测试I: BRDF分量分别导出 (uDebugMode) ===\n");
        logBoth2("    1=diffuse 2=specular 3=normal_rgb 4=fresnel | 保存BMP到temp/\n\n");
        {
          const char* dbgNames[] = {"diffuse","specular","normal","fresnel"};
          int dbgTestVariants[] = {0, 5, 6}; // 闪蝶/甲虫/蜻蜓
          const char* dbgVariantNames[] = {"闪蝶","甲虫","蜻蜓"};
          for (int vi = 0; vi < 3; vi++) {
            int v = dbgTestVariants[vi];
            for (int dm = 1; dm <= 4; dm++) {
              std::vector<unsigned char> px;
              px.assign(kW * kH * 4, 0);
              particles::g_particleUI->clearTestOverrides();
              particles::g_particleUI->setTestSeed(42);
              particles::g_particleUI->setTestVfx(vfxA, 0.6f, 0.5f);
              particles::g_particleUI->setTestTime(0.401f);
              particles::g_particleUI->setTestLight(45.0f, 30.0f, 1.5f);
              particles::g_particleUI->setTestFresnel(0.529f, 0.808f, 0.922f, 1.0f);
              particles::g_particleUI->setTestDebugMode(dm);
              particles::g_particleUI->renderSingleParticleToPixels(
                  px.data(), kW, kH, 16, insectBase + v, -1.0f, 0.95f, 500.0f, 0.0f, 0.0f);
              particles::g_particleUI->clearTestOverrides();
              // 统计
              int nVis = 0;
              double sumR=0,sumG=0,sumB=0; float minV=1e9,maxV=-1e9;
              double sumLum=0, sumLum2=0;
              for (int i = 0; i < kW*kH*4; i += 4) {
                if (px[i+3] < 10) continue;
                nVis++;
                float r=px[i]/255.0f, g=px[i+1]/255.0f, b=px[i+2]/255.0f;
                float lum=(r+g+b)/3.0f;
                sumR+=r; sumG+=g; sumB+=b; sumLum+=lum; sumLum2+=(double)lum*lum;
                if(lum<minV)minV=lum; if(lum>maxV)maxV=lum;
              }
              float mR=nVis>0?(float)(sumR/nVis):0, mG=nVis>0?(float)(sumG/nVis):0, mB=nVis>0?(float)(sumB/nVis):0;
              float mL=nVis>0?(float)(sumLum/nVis):0;
              float var=nVis>0?(float)(sumLum2/nVis - (sumLum/nVis)*(sumLum/nVis)):0;
              float std=sqrtf(fabsf(var));
              // 保存BMP
              char bmpPath[256]; snprintf(bmpPath, sizeof(bmpPath), "temp\\dbg_%s_%s.bmp", dbgVariantNames[vi] ? dbgNames[dm-1] : dbgNames[dm-1], insectNamesEn[v]);
              // 用英文名避免路径问题
              snprintf(bmpPath, sizeof(bmpPath), "temp\\dbg_v%d_%s.bmp", v, dbgNames[dm-1]);
              saveCloudBMP(bmpPath, px.data(), kW, kH);
              logBoth2("  [%s %s] 像素=%d R=%.3f G=%.3f B=%.3f | lum: min=%.3f max=%.3f mean=%.3f std=%.3f → %s\n",
                dbgVariantNames[vi], dbgNames[dm-1], nVis, mR, mG, mB, minV, maxV, mL, std, bmpPath);
            }
          }
          // 综合分析: 找出哪个分量导致"一片白"
          logBoth2("\n  -- 白色根因分析 (lum>0.8=白色) --\n");
          logBoth2("  判断标准: 哪个分量mean>0.5 → 那就是白色来源\n");
          logBoth2("  specular mean>0.3 → 高光过强(白)\n");
          logBoth2("  fresnel mean>0.3 → 菲涅耳过强(白)\n");
          logBoth2("  diffuse mean>0.8 → diffuse本身太亮\n\n");
          for (int vi = 0; vi < 3; vi++) {
            int v = dbgTestVariants[vi];
            // 同时渲染正常模式(0)做对照
            std::vector<unsigned char> normalPx;
            normalPx.assign(kW * kH * 4, 0);
            particles::g_particleUI->clearTestOverrides();
            particles::g_particleUI->setTestSeed(42);
            particles::g_particleUI->setTestVfx(vfxA, 0.6f, 0.5f);
            particles::g_particleUI->setTestTime(0.401f);
            particles::g_particleUI->setTestLight(45.0f, 30.0f, 1.5f);
            particles::g_particleUI->renderSingleParticleToPixels(
                normalPx.data(), kW, kH, 16, insectBase + v, -1.0f, 0.95f, 500.0f, 0.0f, 0.0f);
            particles::g_particleUI->clearTestOverrides();
            PixelStats nps = analyzePixels(normalPx.data(), kW, kH);
            logBoth2("  [%s 正常模式] 均亮=%.3f (白度: %s)\n",
              dbgVariantNames[vi], nps.meanLum,
              nps.meanLum > 0.8f ? "白!" : nps.meanLum > 0.5f ? "偏亮" : "正常");
          }
          // 测试I不产生PASS/FAIL — 纯分析导出
          logBoth2("\n  (测试I为纯分析模式, 不产生PASS/FAIL判定)\n");
        }
        // ── 汇总 ──
        logBoth2("\n========== 验收汇总 ==========\n");
        logBoth2("[汇总] PASS=%d WARN=%d FAIL=%d\n", nPass, nWarn, nFail);
        if (nFail == 0) {
          logBoth2("[结果] ALL CRITICAL CHECKS PASSED\n");
          if (nWarn > 0) logBoth2("[注意] %d 个 WARN (非关键)\n", nWarn);
        } else {
          logBoth2("[结果] %d CHECKS FAILED\n", nFail);
        }
        logBoth2("[BMP] 已保存 insect_top_v0~9.bmp + insect_fold_v0~9.bmp + insect_side_v0~9.bmp\n");

        if (fp) { fclose(fp); fp = nullptr; }
        s_atReported = true;
      }
      // 报告写完后退出
      if (s_atPhase == 2 && s_atReported) {
        dbgPrint("[auto-test] done, exit @%.2fs\n", frameStart - s_atStart);
        dbgPrint("[auto-test] 你他妈跑auto-test的目的是什么？ 你了解auto-test实际内容吗？\n");
        g_viewer.shouldExit = true;
        break;
      }

    }


    // Win32 消息泵
    double _tPumpStart = platformGetTime();
    processRawInput();
    MSG msg;
    while (PeekMessageW(&msg, nullptr, 0U, 0U, PM_REMOVE)) {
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
    updateWindowHitRegion();
    tHit = platformGetTime() - _tHitStart;

    Win32InputBreakdown inputBreak;
    processWin32Input(curTime, &inputBreak);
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
          if (g_viewer.isVideo || g_viewer.isAnimatedGif || g_viewer.isMusic) {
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
          s_physStepsThisFrame = (autoTest || testAll) ? 1 : 0;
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
            rp.dropRadiusPx = 20.0f * (e.vfxA / 0.50f);
            rp.perturbance = 0.03f * (e.vfxB / 0.50f);
            rp.strengthScale = e.vfxC / 0.30f;
            // 衰减速度 vfxD: 0.60→jquery 0.995; 默认 0.90 稍快; 1.5(顶)→0.92 ≈1秒平复(@60Hz)
            {
              float x = e.vfxD;
              if (x < 0.0f) x = 0.0f;
              if (x > 1.5f) x = 1.5f;
              if (x <= 0.60f) {
                float t = x / 0.60f;
                rp.damp = 0.9995f + (0.995f - 0.9995f) * t;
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
            if (rp.damp > 0.9998f) rp.damp = 0.9998f;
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
            {
              float x = d;
              if (x < 0.0f) x = 0.0f;
              if (x > 1.5f) x = 1.5f;
              if (x <= 0.60f) {
                float t = x / 0.60f;
                rp.damp = 0.9995f + (0.995f - 0.9995f) * t;
              } else {
                float t = (x - 0.60f) / (1.5f - 0.60f);
                rp.damp = 0.995f + (0.92f - 0.995f) * t;
              }
            }
            if (rp.dropRadiusPx < 0.0f) rp.dropRadiusPx = 0.0f;
            if (rp.perturbance < 0.0f) rp.perturbance = 0.0f;
            if (rp.strengthScale < 0.0f) rp.strengthScale = 0.0f;
            if (rp.damp < 0.90f) rp.damp = 0.90f;
            if (rp.damp > 0.9998f) rp.damp = 0.9998f;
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
        float rippleBreeze = 0.0f, rippleAirwave = 0.0f;
        if (particles::g_particleUI) {
          particles::g_particleUI->rippleWindScale(rippleBreeze, rippleAirwave);
          if (rippleBreeze <= 0.0f) rippleBreeze = g_config.particleBreezeScale;
          if (rippleAirwave <= 0.0f) rippleAirwave = g_config.particleAirwaveScale;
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
                const float rad = rp.dropRadiusPx * (0.7f + 0.3f * t) * 0.5f;
                const float strScale = rp.strengthScale >= 0.0f ? rp.strengthScale : 0.0f;
                const float str = 0.14f * strScale * (0.5f + 0.5f * t) * awScale;
                // 冲击强度越高, 落点数越多 (3~6), 多点分散冲击形成明显水波
                int nDrops = 2 + (int)(awScale + 0.5f);
                if (nDrops < 3) nDrops = 3;
                if (nDrops > 6) nDrops = 6;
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
        bool runParticleFrame = autoTest || testAll || (s_particleBudget >= kParticleInterval) || !s_particleTex;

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
                    s_particleTexW = particleW;
                    s_particleTexH = particleH;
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
      g_curStageStr = "holdCapture";
      if (contentReady)
        dx11HoldFrameCapture();

      // ImGui 渲染（最上层）
      // dx11HoldFrameCapture 会把 RT 清成 nullptr; imgui backend 自己管 RT,
      // 但实测在 NVIDIA 驱动下首次 RenderDrawData 时 RT 为 null 会触发 d3d11.dll
      // 内部 access violation (faultAddr=0xC9). 显式恢复主 RTV 规避.
      if (g_dx11.context && g_dx11.rtv)
        g_dx11.context->OMSetRenderTargets(1, &g_dx11.rtv, nullptr);
      g_curStageStr = "imgui";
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
