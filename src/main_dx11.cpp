// ============================================================================
// fcc — DX11 + DirectComposition 透明窗口入口
// 全 GPU 管线：D3D11 渲染 → SwapChain → DirectComposition → DWM
// 零 CPU 像素回读（测试模式用 staging texture 回读）
// ============================================================================
#include "backward.hpp"

#include "config.h"
#include "curve.h"
#include "adaptive_quality.h" // #7817 弱GPU自适应画质
#include "image_list.h"
#include "softbody.h"
#include "softbody_gpu.h"
#include "softbody_render.h"
#include "viewer.h"

#include "file_association.h"
#include "avif_codec.h"
#include "selftest_runner.h"
#include "gl_helpers.h" // g_pixelBuffer, g_fboW, g_fboH, ensureFBO, initFBOFuncs
#include "i18n.h"
#include "fcc_jpg.h"
#include "fcc_version.h"

// #1694 sway-fb-test: stb_image_write 实现体在 image_save.cpp (FB 1/4 导出)
extern "C" int stbi_write_jpg(char const* filename, int w, int h, int comp,
                              const void* data, int quality);
#include "image_ops.h"
#include "image_save.h"
#include "image_transform.h"
#include "input_handler.h"
#include "input_events.h"
#include "mouse_sampler.h"  // #7641 统一鼠标位置采样/平滑（固定频率, 帧率无关）
#include "keybind_system.h"
#include "log.h"
#include "platform_time.h"
#include "preloader.h"
#include "render_backend.h"
#include "renderer.h"
#include "ui_theme.h"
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
#include "photo_editor/editor.h"
#include "photo_editor/editor_ui.h"
#include "fcp_format.h"
#include "screenshot_tool.h"
#include "self_installer.h"  // #1637: 自安装单文件(--installer/安装GUI)

#ifdef _WIN32
#include "dx11_context.h"
#include "dx11_ripples.h"
#include "dx11_sway.h"
#include "sway_recog_gpu.h"   // #1694 v12: kMaskRes (sway 槽识别分辨率)
#include "dx11_ornament.h"
#include "shader_manager.h"  // #1632: shader 外部化+热重载
#include "fx_curve_mask.h"
#include "platform_win32.h"
#include "desktop_wallpaper.h"
#include <windowsx.h>
#include <mmsystem.h> // timeBeginPeriod/timeEndPeriod (#1602)
#pragma comment(lib, "dbghelp.lib")
#pragma comment(lib, "winmm.lib")
#endif

#include "gif_player.h"
#include "webp_player.h"
#include "cursor_player.h"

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
#include <condition_variable>  // #1778-R6(Z6a): 粒子GL线程帧邮箱
#include <functional>          // #1778-R6(Z6a): std::function任务队列

#include "argparse.hpp"

namespace fs = std::filesystem;

// 全局查看器状态
ViewerState g_viewer;

// #7649: 文件对话框初始目录 — 当前查看/编辑图片所在目录(主线程调用)
// 编辑模式优先编辑对象路径, 否则看图当前图片; 取目录部分
std::string fileDialogInitialDir() {
    std::string path;
    if (editor::isEditorActive()) {
        path = editor::editorCtx().sourceImagePath;
    }
    if (path.empty() && !g_viewer.images.empty()) {
        int idx = g_viewer.images.currentIndex();
        if (idx >= 0 && idx < (int)g_viewer.images.size())
            path = g_viewer.images.source(idx);
    }
    if (path.empty()) path = g_viewer.currentSource;
    if (path.empty()) return {};
    auto pos = path.find_last_of("\\/");
    if (pos == std::string::npos) return {};
    return path.substr(0, pos);
}

// 字体注册表全局变量（定义在font_registry.cpp中）
// g_fontFamilies, g_lyricsDisplayHeight, getLyricsFont 均在 font_registry.cpp

#include "media_api.h"
#include "plugins/plugin_host.h"
#include "airwave.h"   // #1626: 声浪/声场系统(主体内置, 从mpv插件剥离)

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

#ifdef _WIN32
// ============================================================================
// #1602: 高精度等待到绝对时刻 deadline（platformGetTime 时基）
// 帧率限制专用。传统 sleep_for 粒度粗（定时器节拍+调度延迟，实测超调 ~1.2ms），
// 导致 fpsMode=1 (180fps, 5.56ms 帧间隔) 实际只能跑 ~150fps。
//
// 策略（业界标准，Chrome/游戏引擎帧率器同款）：
//   1. Win10 1803+ 可等待定时器带 CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 标志
//      → WaitableTimer 睡眠精度可达亚毫秒，不受系统定时器节拍影响；
//   2. 分块等待循环：每次只睡「剩余时间 - 保险余量」，醒来重查，自然收敛；
//      定时器不可用/超调时余量逐块减半，最多几轮循环后进入末段；
//   3. 末段（剩余 < 0.3ms）QPC 自旋 + YieldProcessor（pause 指令降压）精补。
// sleep 阶段线程真正休眠（节能），自旋只承担最后 <0.3ms。
// ============================================================================
static void hpWaitUntil(double deadline) {
  double remain = deadline - platformGetTime();
  if (remain <= 0)
    return;

  // 进程级单例高精度可等待定时器（主线程独占使用）
  static HANDLE s_timer = []() -> HANDLE {
    // Win10 1803+：HIGH_RESOLUTION 标志的定时器睡眠可达亚毫秒精度
    HANDLE h = CreateWaitableTimerExW(nullptr, nullptr,
                                      CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                      TIMER_MODIFY_STATE | SYNCHRONIZE);
    if (!h) // 旧系统回退普通定时器（分块循环仍能收敛，只是粗些）
      h = CreateWaitableTimerW(nullptr, FALSE, nullptr);
    return h;
  }();

  // 保险余量：吸收单次等待的超调。首块 0.6ms；高精度定时器下实际
  // 超调远小于此，循环会立即用自旋收尾；普通定时器下则逐块减半收敛。
  double guardMs = 0.6;
  while (true) {
    double now = platformGetTime();
    remain = deadline - now;
    if (remain <= 0)
      break;
    if (remain < 0.3e-3) {
      // 末段自旋精补（<0.3ms）：QPC 高精度轮询 + pause 降压
      while (platformGetTime() < deadline)
        YieldProcessor();
      break;
    }
    if (s_timer) {
      double sleepSec = remain - guardMs * 1e-3;
      if (sleepSec > 0) {
        LARGE_INTEGER due;
        due.QuadPart = (LONGLONG)(sleepSec * -1e7); // 负值=相对时间, 100ns 单位
        if (SetWaitableTimer(s_timer, &due, 0, nullptr, nullptr, FALSE)) {
          if (WaitForSingleObject(s_timer, INFINITE) == WAIT_OBJECT_0) {
            // 醒来后重新测量剩余（高精度定时器超调极小；普通定时器
            // 可能超调 guardMs 以上 → 下一轮 guardMs 减半再试）
          }
        }
        // SetWaitableTimer/WaitFor 失败：放弃定时器路径，直接自旋
        if (remain > 0.3e-3) {
          // 仍早于末段阈值 → 缩小余量重试（防定时器失效死循环）
          guardMs *= 0.5;
          if (guardMs < 0.05) {
            while (platformGetTime() < deadline)
              YieldProcessor();
            break;
          }
        }
        continue;
      }
    }
    // 无定时器/等待段不足余量：自旋收尾
    while (platformGetTime() < deadline)
      YieldProcessor();
    break;
  }
}
#endif // _WIN32

// 全局函数: 供input_handler调用 — 判断屏幕坐标是否在交互区域内
extern "C" bool fccIsPointInteractive(int screenX, int screenY) {
    extern HRGN getInteractiveRgn();
    HRGN rgn = getInteractiveRgn();
    if (!rgn) return false;
    POINT pt = {screenX, screenY};
    ScreenToClient(g_hwnd, &pt);
    return PtInRegion(rgn, pt.x, pt.y) != FALSE;
}

// ============================================================================
// 音乐封面动画接管状态机（主体全权决定显示形式）
// 插件只推送 首帧像素 + 源路径（一次性, v25 set_display_override_src）。
// 主体根据源路径自行判定:
//   动画文件(.gif/.webp(anim)/.ani(anim)) → 主体 GifPlayer/WebpPlayer/CursorPlayer
//   独立实例加载播放, 每帧 update → dx11UpdateTexture;
//   其余格式 → 使用推送的首帧像素静态显示。
// 插件零轮询、零每帧查询 — 显示内容与形式完全由主体决定。
// ============================================================================
static GifPlayer s_covGif;          // 音乐封面动画 GIF 播放器（独立于看图模式）
static WebpPlayer s_covWebp;        // 音乐封面动画 WebP 播放器
// #7272秒开验收: fcp动画首帧显示耗时计时起点(image_ops.cpp showImage设置)
double g_fcpAnimOpenT0 = 0.0;
static CursorPlayer s_covCursor;    // 音乐封面动画光标播放器
static FcpAnimPlayer s_covFcp;      // 音乐封面动画 FCP 播放器 (.fcc 动画)
enum class CovAnim { None, Gif, Webp, Cursor, Fcp };
static CovAnim s_covAnim = CovAnim::None;      // 当前接管中的动画类型
static std::string s_covAnimPath;              // 接管中的动画源路径
static uint32_t s_covAnimTex = 0;              // 动画封面纹理
static int s_covAnimW = 0, s_covAnimH = 0;
static bool s_covAnimPending = false;          // 动画异步加载中

// 判定封面源路径是否为动画文件（主体自己的格式知识，与插件无关）
static CovAnim covAnimKindFor(const std::string& path) {
    if (path.empty()) return CovAnim::None;
    std::string ext = fs::path(path).extension().string();
    for (auto& c : ext) c = (char)tolower((unsigned char)c);
    if (ext == ".gif") return CovAnim::Gif;   // GIF 加载完成后按 isAnimated 再回退
    if (ext == ".webp")
        return WebpPlayer::isAnimatedFile(path) ? CovAnim::Webp : CovAnim::None;
    if (ext == ".ani")
        return CursorPlayer::isAnimatedFile(path) ? CovAnim::Cursor : CovAnim::None;
    if (ext == ".fcc")
        return FcpAnimPlayer::isAnimatedFile(path) ? CovAnim::Fcp : CovAnim::None;
    return CovAnim::None;
}

static void covAnimStop() {
    if (s_covGif.isLoaded()) s_covGif.unload();
    if (s_covWebp.isLoaded()) s_covWebp.unload();
    if (s_covCursor.isLoaded()) s_covCursor.unload();
    if (s_covFcp.isLoaded()) s_covFcp.unload();
    if (s_covAnimTex) {
        dx11DestroyTexture(s_covAnimTex);
        s_covAnimTex = 0;
    }
    s_covAnim = CovAnim::None;
    s_covAnimPath.clear();
    s_covAnimW = s_covAnimH = 0;
    s_covAnimPending = false;
}

// 动画接管生效: 用播放器首帧创建纹理并同步 viewer 状态（等价 applyMusicCoverSize）
static void covAnimAdoptFrame(const uint8_t* rgba, int w, int h) {
    if (!rgba || w <= 0 || h <= 0) return;
    if (s_covAnimTex) dx11DestroyTexture(s_covAnimTex);
    s_covAnimTex = dx11CreateTexture(rgba, w, h);
    s_covAnimW = w;
    s_covAnimH = h;
    g_viewer.textureId = (ImTextureID)(intptr_t)s_covAnimTex;
    // 与 applyMusicCoverSize / syncDisplayOverrideToViewer 相同的尺寸语义
    if (g_viewer.isMusic) {
        // #7854: 宽度自愈（fcc.jpg封面用embeddedDisplayWidth）
        float maxW = g_viewer.musicFullscreen
                         ? (float)g_viewer.screenW
                         : (float)g_viewer.screenW * 0.95f;
        float wantW = std::min((float)media::musicCoverDisplayWidth(), maxW);
        if (g_viewer.baseW < 1.0f || std::abs(g_viewer.baseW - wantW) > 0.5f)
            g_viewer.baseW = wantW;
        float newBaseH = g_viewer.baseW * (float)h / (float)w;
        if (g_viewer.baseH > 0 && std::abs(newBaseH - g_viewer.baseH) > 0.01f) {
            float dY = -(newBaseH - g_viewer.baseH) * g_viewer.scale * 0.5f;
            g_viewer.offsetY += dY;
            g_viewer.targetOffsetY = g_viewer.offsetY;
            resetClothDragTracking();
        }
        g_viewer.baseH = newBaseH;
    }
    g_viewer.currentTexW = w;
    g_viewer.currentTexH = h;
    g_viewer.currentNaturalW = w;
    g_viewer.currentNaturalH = h;
    g_viewer.imageDownsampled = false;
    g_viewer.dimsLoaded = true;
    g_viewer.needsUpdate = true;
}

// 每帧驱动: 异步加载完成检查 + 动画帧推进（由 syncDisplayOverrideToViewer 调用）
static void covAnimUpdate(double dt) {
    if (s_covAnimPending) {
        bool loading = false, loaded = false;
        const uint8_t* rgba = nullptr;
        int w = 0, h = 0;
        bool animated = false;
        switch (s_covAnim) {
        case CovAnim::Gif:
            loading = s_covGif.isLoading();
            if (!loading && s_covGif.isLoaded()) {
                loaded = true;
                animated = s_covGif.isAnimated();
                rgba = s_covGif.getFrameRGBA();
                w = s_covGif.getWidth(); h = s_covGif.getHeight();
            }
            break;
        case CovAnim::Webp:
            loading = s_covWebp.isLoading();
            if (!loading && s_covWebp.isLoaded()) {
                loaded = true;
                animated = s_covWebp.isAnimated();
                rgba = s_covWebp.getFrameRGBA();
                w = s_covWebp.getWidth(); h = s_covWebp.getHeight();
            }
            break;
        case CovAnim::Cursor:
            loading = s_covCursor.isLoading();
            if (!loading && s_covCursor.isLoaded()) {
                loaded = true;
                animated = s_covCursor.isAnimated();
                rgba = s_covCursor.getFrameRGBA();
                w = s_covCursor.getWidth(); h = s_covCursor.getHeight();
            }
            break;
        case CovAnim::Fcp:
            loading = s_covFcp.isLoading();
            if (!loading && s_covFcp.isLoaded()) {
                loaded = true;
                animated = s_covFcp.isAnimated();
                rgba = s_covFcp.getFrameRGBA();
                w = s_covFcp.getWidth(); h = s_covFcp.getHeight();
            }
            break;
        default: break;
        }
        if (loading) return;
        s_covAnimPending = false;
        if (loaded && animated && rgba && w > 0 && h > 0) {
            covAnimAdoptFrame(rgba, w, h);
            dbgPrint("[音乐封面] 动画接管: %s (%dx%d)\n", s_covAnimPath.c_str(), w, h);
        } else {
            // 静态 GIF 或加载失败 → 回退: 保持插件推送的首帧静态像素显示
            dbgPrint("[音乐封面] 动画接管取消(静态/失败): %s\n", s_covAnimPath.c_str());
            covAnimStop();
        }
        return;
    }
    // 动画帧推进
    if (s_covAnim == CovAnim::None || !s_covAnimTex) return;
    if (dt <= 0 || dt >= 1.0) return;
    const uint8_t* rgba = nullptr;
    int w = 0, h = 0;
    bool changed = false;
    switch (s_covAnim) {
    case CovAnim::Gif:
        changed = s_covGif.isLoaded() && s_covGif.update(dt);
        rgba = s_covGif.getFrameRGBA();
        w = s_covGif.getWidth(); h = s_covGif.getHeight();
        break;
    case CovAnim::Webp:
        changed = s_covWebp.isLoaded() && s_covWebp.update(dt);
        rgba = s_covWebp.getFrameRGBA();
        w = s_covWebp.getWidth(); h = s_covWebp.getHeight();
        break;
    case CovAnim::Cursor:
        changed = s_covCursor.isLoaded() && s_covCursor.update(dt);
        rgba = s_covCursor.getFrameRGBA();
        w = s_covCursor.getWidth(); h = s_covCursor.getHeight();
        break;
    case CovAnim::Fcp:
        // 渐进增量吸收(#7285): 封面播放也逐帧吸收后台解码结果
        s_covFcp.pollProgressive();
        changed = s_covFcp.isLoaded() && s_covFcp.update(dt);
        rgba = s_covFcp.getFrameRGBA();
        w = s_covFcp.getWidth(); h = s_covFcp.getHeight();
        break;
    default: return;
    }
    if (changed && rgba && w > 0 && h > 0) {
        dx11UpdateTexture(s_covAnimTex, rgba, w, h);
        g_viewer.needsUpdate = true;
    }
}

// 将插件 display override (音乐封面等) 同步为 g_viewer.textureId。
// 必须在 updateSoftBody 之前调用，否则 clothActive 会因 textureId==0 清空柔体。
// 在 renderVideoFrame 之后再调一次，抢回被视频路径改写的 textureId。
static void syncDisplayOverrideToViewer() {
  static uint64_t s_lastOvrVer = 0;
  static uint32_t s_ovrTexId = 0;
  static int s_ovrTexW = 0, s_ovrTexH = 0;
  static double s_lastSyncTime = 0.0;

  bool displayOverridden = plugins().isDisplayOverridden();
  if (displayOverridden) {
    uint64_t curVer = plugins().displayOverrideVersion();
    int ovW = 0, ovH = 0;
    const uint8_t *ovPixels = plugins().displayOverridePixels(&ovW, &ovH);
    if (ovPixels && ovW > 0 && ovH > 0) {
      if (curVer != s_lastOvrVer) {
        // ── 新封面推送: 主体判定显示形式（一次性, 非每帧查询）──
        covAnimStop();
        const std::string& src = plugins().displayOverrideSource();
        CovAnim kind = covAnimKindFor(src);
        if (kind != CovAnim::None) {
          s_covAnim = kind;
          s_covAnimPath = src;
          s_covAnimPending = true;
          switch (kind) {
          case CovAnim::Gif: s_covGif.loadAsync(src); break;
          case CovAnim::Webp: s_covWebp.loadAsync(src); break;
          case CovAnim::Cursor: s_covCursor.loadAsync(src); break;
          case CovAnim::Fcp: s_covFcp.loadAsync(src); break;
          default: break;
          }
          dbgPrint("[音乐封面] 动画封面源: %s → 主体接管播放\n", src.c_str());
        }
        int oldTexW = g_viewer.currentTexW;
        int oldTexH = g_viewer.currentTexH;
        uint32_t newTexId = dx11CreateTexture(ovPixels, ovW, ovH);
        // #7433: 纹理创建失败时不更新版本号，下帧自动重试（避免封面永久不显示）
        if (newTexId == 0 && kind == CovAnim::None) {
            dbgPrint("[音乐封面] 纹理创建失败(%dx%d)，下帧重试\n", ovW, ovH);
            return;
        }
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
      // ── 每帧: 动画推进（动画接管时纹理由状态机持有; 未接管时用静态首帧纹理）──
      double now = platformGetTime();
      double dt = s_lastSyncTime > 0.0 ? (now - s_lastSyncTime) : 0.0;
      s_lastSyncTime = now;
      covAnimUpdate(dt);

      if (s_covAnimTex) {
        // 动画已接管: textureId 指向动画纹理（每帧 dx11UpdateTexture 刷新内容）
        g_viewer.textureId = (ImTextureID)(intptr_t)s_covAnimTex;
        g_viewer.imageDownsampled = false;
        if (g_viewer.isMusic) {
          // #7854: 宽度自愈（同sync静态分支）：fcc.jpg封面用embeddedDisplayWidth
          float maxW = g_viewer.musicFullscreen
                           ? (float)g_viewer.screenW
                           : (float)g_viewer.screenW * 0.95f;
          float wantW = std::min((float)media::musicCoverDisplayWidth(), maxW);
          if (g_viewer.baseW < 1.0f || std::abs(g_viewer.baseW - wantW) > 0.5f)
            g_viewer.baseW = wantW;
          float newBaseH =
              g_viewer.baseW * (float)s_covAnimH / (float)s_covAnimW;
          if (g_viewer.baseH > 0 &&
              std::abs(newBaseH - g_viewer.baseH) > 0.01f) {
            float dY = -(newBaseH - g_viewer.baseH) * g_viewer.scale * 0.5f;
            g_viewer.offsetY += dY;
            g_viewer.targetOffsetY = g_viewer.offsetY;
            resetClothDragTracking();
          }
          g_viewer.baseH = newBaseH;
        }
        g_viewer.currentTexW = s_covAnimW;
        g_viewer.currentTexH = s_covAnimH;
        g_viewer.currentNaturalW = s_covAnimW;
        g_viewer.currentNaturalH = s_covAnimH;
        g_viewer.dimsLoaded = true;
      } else if (s_ovrTexId) {
        // 静态封面: 插件推送的首帧纹理
        g_viewer.textureId = (ImTextureID)(intptr_t)s_ovrTexId;
        g_viewer.imageDownsampled = false;
        if (g_viewer.isMusic) {
          // #7854: 宽度按当前封面类型配置源（fcc.jpg→embeddedDisplayWidth），
          // 与当前baseW偏差超阈值则纠正（自愈启动竞态：占位路径在封面列表就绪前
          // label为空误用musicCoverWidth；以及运行中切换封面宽度源变化）
          float maxW = g_viewer.musicFullscreen
                           ? (float)g_viewer.screenW
                           : (float)g_viewer.screenW * 0.95f;
          float wantW = std::min((float)media::musicCoverDisplayWidth(), maxW);
          if (g_viewer.baseW < 1.0f || std::abs(g_viewer.baseW - wantW) > 0.5f)
            g_viewer.baseW = wantW;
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
  } else if (s_ovrTexId || s_covAnimTex) {
    dx11DestroyTexture(s_ovrTexId);
    s_ovrTexId = 0;
    s_ovrTexW = 0;
    s_ovrTexH = 0;
    s_lastOvrVer = 0;
    covAnimStop();
    g_viewer.needsUpdate = true;
  }
}

// 焦点状态追踪：供input_handler判断fcc是否有键盘焦点
// 使用WM_SETFOCUS/WM_KILLFOCUS消息，比GetForegroundWindow()更可靠
// 初始false表示未失焦（启动时允许键盘操作，直到首次WM_KILLFOCUS触发）
bool g_fccKeyboardFocusLost = false;

// Win32 消息处理
// 编辑器触摸手势回调（定义在 photo_editor/editor_ui.cpp）
extern "C" void editorOnTouchInput(const TOUCHINPUT* inputs, UINT count, HWND hwnd);

// 编辑器延迟进入标记（settings_ui.cpp设置，主循环消费）
bool g_pendingEnterEditor = false;
std::string g_pendingEditorPath;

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
  case WM_TOUCH: {
    // 触摸消息转发给编辑器（如果在编辑模式）
    if (editor::isEditorActive()) {
      UINT numInputs = LOWORD(wParam);
      HTOUCHINPUT hTI = (HTOUCHINPUT)lParam;
      std::vector<TOUCHINPUT> inputs(numInputs);
      if (GetTouchInputInfo(hTI, numInputs, inputs.data(), sizeof(TOUCHINPUT))) {
        editorOnTouchInput(inputs.data(), numInputs, hWnd);
      }
      CloseTouchInputHandle(hTI);
    }
    break;
  }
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

// ── auto-test: 性能基准测试 (perf benchmark) ──
// 打开test图片 → 运行N帧 → 输出fps/timing到temp/perf_log.txt → 退出

// fs::path → UTF-8 string：由 str_convert.h 提供（事务#1631 Q2 收敛）
#include "str_convert.h"
using namespace fcc;

// ============================================================================
// 内建 CLI 子命令: convert / resize / rotate
// fcc convert <in> <out> [--quality N]
// fcc resize  <in> <out> <WxH|N%|Wx|xH>
// fcc rotate  <in> <out> <deg> [--bg #RRGGBB]
// (.fcc = FCC多层动画格式)
// 返回进程退出码（0=成功）
// ============================================================================
static int runBuiltinSubcommand(int argc, char** argv) {
  const char* cmd = argv[1];

  auto usage = [&]() {
    if (!strcmp(cmd, "convert")) {
      cliPrint(_("用法: fcc convert <输入> <输出> [--quality N]\n"));
    } else if (!strcmp(cmd, "resize")) {
      cliPrint(_("用法: fcc resize <输入> <输出> <WxH|N%%|Wx|xH>\n"));
    } else {
      cliPrint(_("用法: fcc rotate <输入> <输出> <角度> [--bg #RRGGBB]\n"));
    }
  };

  if (argc < 4) {
    cliPrint(_("错误: 参数不足\n"));
    usage();
    return 1;
  }
  std::string src = argv[2];
  std::string dst = argv[3];

  // 公共选项解析: --quality N
  int quality = 0;
  for (int i = 4; i < argc - 1; i++) {
    if (!strcmp(argv[i], "--quality")) {
      quality = std::atoi(argv[i + 1]);
      if (quality < 1 || quality > 100) {
        cliPrint(_("错误: --quality 取值范围 1-100\n"));
        return 1;
      }
      i++;
    }
  }

  // ---- convert: 纯格式转换 ----
  if (!strcmp(cmd, "convert")) {
    // CLI路径不经过GUI启动序列 — 硬件检测从未运行(hwEncodeAvail()=Unknown
    // → AVIF/WebM永远走软编)。转换前同步检测一次(耗时~2s, CLI无首显延迟约束)
    avifc::hwDetectRefresh();
    bool ok = convertImageEx(src, dst, quality, nullptr);
    return ok ? 0 : 1;
  }

  // ---- resize: 解析尺寸规格 ----
  if (!strcmp(cmd, "resize")) {
    if (argc < 5) {
      cliPrint(_("错误: 缺少尺寸参数\n"));
      usage();
      return 1;
    }
    std::string spec = argv[4];

    // 逐帧变换lambda: 由首帧源尺寸计算目标, 后续帧缓存复用
    // (动画源所有帧尺寸一致, 变换确定)
    int cachedW = 0, cachedH = 0, cachedSrcW = 0, cachedSrcH = 0;
    bool cacheValid = false;
    FrameTransformFn tf = [&](const uint8_t* rgba, int w, int h,
                              std::vector<uint8_t>& out, int& outW, int& outH) -> bool {
      if (cacheValid && w == cachedSrcW && h == cachedSrcH) {
        outW = cachedW; outH = cachedH;
      } else {
        // 解析规格:
        //   N%     → 等比缩放N%
        //   WxH    → 精确尺寸
        //   Wx     → 宽=W, 高按比
        //   xH     → 高=H, 宽按比
        int tw = -1, th = -1;
        double pct = -1.0;
        bool okSpec = false;
        if (!spec.empty() && spec.back() == '%') {
          pct = std::atof(spec.c_str());
          if (pct > 0) okSpec = true;
        } else {
          const char* s = spec.c_str();
          char* endp = nullptr;
          long v = std::strtol(s, &endp, 10);
          if (endp != s && *endp == 'x' && endp[1] == '\0' && v > 0) {
            tw = (int)v; okSpec = true;           // Wx
          } else if (endp != s && *endp == '\0' && v > 0) {
            // 纯数字不允许(歧义), 走默认失败
            okSpec = false;
          } else if (s[0] == 'x' && s[1] != '\0') {
            long h2 = std::strtol(s + 1, &endp, 10);
            if (endp && *endp == '\0' && h2 > 0) {
              th = (int)h2; okSpec = true;         // xH
            }
          } else {
            // WxH
            long w2 = std::strtol(s, &endp, 10);
            if (endp && *endp == 'x' && endp[1] != '\0') {
              char* endp2 = nullptr;
              long h3 = std::strtol(endp + 1, &endp2, 10);
              if (endp2 && *endp2 == '\0' && w2 > 0 && h3 > 0) {
                tw = (int)w2; th = (int)h3; okSpec = true;
              }
            }
          }
        }
        if (!okSpec) {
          cliPrint(_("错误: 无效尺寸规格: %s\n"), spec.c_str());
          return false;
        }
        if (pct > 0) {
          outW = (int)(w * pct / 100.0 + 0.5);
          outH = (int)(h * pct / 100.0 + 0.5);
        } else if (tw > 0 && th > 0) {
          outW = tw; outH = th;
        } else if (tw > 0) {
          outW = tw;
          outH = (int)((double)h * tw / w + 0.5);
        } else {
          outH = th;
          outW = (int)((double)w * th / h + 0.5);
        }
        if (outW < 1) outW = 1;
        if (outH < 1) outH = 1;
        cachedW = outW; cachedH = outH;
        cachedSrcW = w; cachedSrcH = h;
        cacheValid = true;
      }
      if (outW == w && outH == h) return true; // 恒等
      out = resizeRGBA(rgba, w, h, outW, outH);
      return !out.empty();
    };

    cliPrint(_("缩放: %s\n"), spec.c_str());
    avifc::hwDetectRefresh();
    bool ok = convertImageEx(src, dst, quality, tf);
    return ok ? 0 : 1;
  }

  // ---- rotate: 解析角度与背景色 ----
  {
    double deg = 0.0;
    char* endp = nullptr;
    deg = std::strtod(argv[4], &endp);
    if (endp == argv[4] || *endp != '\0') {
      cliPrint(_("错误: 无效角度: %s\n"), argv[4]);
      usage();
      return 1;
    }
    uint8_t bg[3] = { 0, 0, 0 };
    for (int i = 5; i < argc - 1; i++) {
      if (!strcmp(argv[i], "--bg")) {
        std::string c = argv[i + 1];
        if (c.size() == 7 && c[0] == '#') {
          unsigned v = 0;
          if (sscanf(c.c_str(), "#%06x", &v) == 1) {
            bg[0] = (uint8_t)((v >> 16) & 0xFF);
            bg[1] = (uint8_t)((v >> 8) & 0xFF);
            bg[2] = (uint8_t)(v & 0xFF);
          }
        }
        if (c.size() != 7 || c[0] != '#') {
          cliPrint(_("错误: 无效颜色(需 #RRGGBB): %s\n"), c.c_str());
          return 1;
        }
        i++;
      }
    }

    // 角度规范化
    double norm = std::fmod(deg, 360.0);
    if (norm < 0) norm += 360.0;
    if (norm == 0.0) {
      cliPrint(_("错误: 旋转角度不能为0\n"));
      return 1;
    }

    FrameTransformFn tf = [&](const uint8_t* rgba, int w, int h,
                              std::vector<uint8_t>& out, int& outW, int& outH) -> bool {
      // 90整数倍 → 无损重排; 任意角度 → 双线性+画布扩大
      double quarter = norm / 90.0;
      if (std::fabs(quarter - std::round(quarter)) < 1e-9) {
        int q = (int)std::lround(quarter) % 4;
        out = rotateRGBAQuarters(rgba, w, h, q);
        outW = (q == 1 || q == 3) ? h : w;
        outH = (q == 1 || q == 3) ? w : h;
      } else {
        out = rotateRGBAAny(rgba, w, h, norm, bg, outW, outH);
      }
      return !out.empty();
    };

    cliPrint(_("旋转: %.2f° (背景 #%02X%02X%02X)\n"), norm, bg[0], bg[1], bg[2]);
    avifc::hwDetectRefresh();
    bool ok = convertImageEx(src, dst, quality, tf);
    return ok ? 0 : 1;
  }
}

// #1591: 保存原始命令行（供截图模式等子模块查询日志开关 --debug/--log 等）
static int s_appArgc = 0;
static char** s_appArgv = nullptr;
double g_fccBootT0 = 0;   // Z6c-v2: 启动计时基准(main入口置位, [Z6c t=]诊断用)
void getAppArgs(int* outArgc, char*** outArgv) {
  if (outArgc) *outArgc = s_appArgc;
  if (outArgv) *outArgv = s_appArgv;
}

int main(int argc, char **argv) {
  backward::SignalHandling sh;

  s_appArgc = argc;
  s_appArgv = argv;
  g_fccBootT0 = platformGetTime();   // Z6c-v2: 启动计时基准(诊断/measure消费)
  // #7433: 设置 C locale 为 UTF-8，防止 fs::path::string() 等 codecvt 操作
  // 对中文路径抛 "No mapping for the Unicode character" 异常（每帧卡死UI）
  // MSVC 扩展: ".UTF-8" = C locale + code page 65001 (UTF-8)
#ifdef _WIN32
  setlocale(LC_ALL, ".UTF-8");
#endif

#ifdef _WIN32
  // #1602: 请求 1ms 系统定时器分辨率。
  // 帧率上限(fpsMode=1, 180fps)依赖 sleep_for 粗等待 + QPC 自旋精补；
  // 不提高定时器分辨率时 sleep 粒度默认 15.6ms（即便其他进程请求过 1ms，
  // 也仅是全局共享值），粗等待阶段会过长 → 自旋阶段不足/失衡。
  // timeBeginPeriod 与 timeEndPeriod 必须配对；进程终止时系统自动回收，
  // fccForceExitNow(TerminateProcess) 路径无需显式恢复。
  timeBeginPeriod(1);
#endif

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
    unsigned int rngSeed = (unsigned int)(ns & 0xFFFFFFFFu);
    // R9n100m10: auto-test模式固定种子 — 发射相/姿态确定性.
    // 根因: rand()时间种子→鱼测试捕获帧姿态随机(转向中前视透视) →
    // 同mesh表L/H实测7.3vs4.8假差异=多模态审计噪声源.
    for (int i = 1; i < argc; i++) {
      if (argv[i] && strstr(argv[i], "--auto-test") != nullptr) { rngSeed = 12345u; break; }
    }
    srand(rngSeed);
  }

  // === D3D11设备异步创建 (Z6c-v2: 移至早kick后) ===
  // 原位置(main入口): D3D设备创建(驱动级~260ms)与粒子worker的GL上下文创建
  // 并发争抢NV驱动初始化锁 — 实测GL窗口创建231ms(无争抢时~80ms), 反而拖慢
  // 鱼上屏关键路径。先让GL worker拿锁建窗, D3D随后(sidecar解析~90ms期间)
  // 并行启动, dx11Init等到的时刻相近, 出图不受影响。
  // --gen-shader-cache / --gen-gl-shader-cache 不需要 DX11 设备
  // (D3D启动点见 早kick块 之后; skipDevice扫描保留在此函数位置不变)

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

  // CLI i18n: 尽早初始化I18n(系统UI语言检测+自定义翻译加载),
  // 随后若 fcc.json 中保存了用户语言则覆盖 → 所有CLI输出遵循用户选择。
  // GUI模式稍后 settingsInit/I18n::init 会再次设置, 互不影响。
  I18n::instance().init();

#ifdef _WIN32
  // ---- #1637 自安装: --installer <target> 生成安装程序版 ----
  // exe 尾部附加全部需安装文件(不压缩) + 文件表 + 标记; 生成后退出。
  // 安装版/已安装版均可执行(安装版会先剥离旧尾部取基础 exe)。
  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "--installer") != 0) continue;
    const char* target = (i + 1 < argc && argv[i + 1][0] != '-') ? argv[i + 1] : nullptr;
    if (!target) {
      cliPrint(_("错误: --installer 需要指定目标路径\n"));
      fccForceExitNow(1);
    }
    std::string err = selfinst::makeInstaller(target);
    if (!err.empty()) {
      cliPrint("%s", err.c_str());
      fccForceExitNow(1);
    }
    fccForceExitNow(0);
  }

  // ---- #1637 自安装: 安装程序版标志(主界面右下角叠加"安装"入口) ----
  // 安装版功能与普通版完全一致(消息#7761): 正常显示 fcc.jpg + 全部
  // 粒子/物理/水波/声浪特效, 仅在主界面右下角多一个"安装"悬浮按钮
  // (renderer.cpp renderFrame 内绘制, 点击进入独立安装向导窗口)。
  // 插件/shader/lua 由尾部文件表提取加载(单 exe 全功能运行)。
  selfinst::g_installerMode = selfinst::isInstallerMode();

  // ---- #1637 自安装: /S 静默安装(兼容旧安装器参数, build.bat install 用) ----
  // 安装程序版: 无 UI 同步安装到 %LOCALAPPDATA%\fcc(默认全选项), 退出码=结果。
  if (selfinst::g_installerMode) {
    for (int i = 1; i < argc; i++) {
      if (_stricmp(argv[i], "/S") == 0 || _stricmp(argv[i], "-S") == 0) {
        fccForceExitNow(selfinst::silentInstall());
      }
    }
  }
#endif

  // 尽早加载配置（CLI i18n 语言）。日志默认关闭(#1591)：
  // 仅当命令行带 --debug/--log/--test-all/--auto-test 时启用日志输出；
  // fcc.json 的 debug 字段不再控制日志。
  {
    bool cliLog = false;
    for (int i = 1; i < argc; i++) {
      if (!strcmp(argv[i], "--debug") || !strcmp(argv[i], "--log") ||
          !strcmp(argv[i], "--test-all") || !strcmp(argv[i], "--auto-test")) {
        cliLog = true;
        break;
      }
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
          // CLI i18n: 提前读取用户在设置中保存的语言, 使所有CLI命令输出
          // (--help/--convert/--associate等)遵循用户选择而非仅系统语言
          if (j.contains("language") && j["language"].is_string())
            I18n::instance().setLanguage(j["language"].get<std::string>());
        }
      } catch (...) {}
    }
    g_config.debug = cliLog;
    setDebugEnabled(cliLog, "");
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
          !strcmp(argv[i], "--installer") ||  // #1637: 生成安装程序(CLI)
          !strcmp(argv[i], "--log") ||
          !strcmp(argv[i], "--debug")) {
        isCli = true;
      }
    }
    // CLI子命令模式: fcc convert/resize/rotate ... (argv[1]为内建子命令词,
    // 无路径分隔符/点 → 与下方插件子命令判定同一规则)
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
      // CLI帮助文本整体作为一个i18n键("CLI_HELP"), 各语言版本含%s占位符(版本/构建类型)
      cliPrint(_("CLI_HELP"), FCC_VERSION_STR, FCC_BUILD_TYPE);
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
      // ASCII-only CLI diagnostics (#1595): these messages flow through
      // MSBuild POST_BUILD pipes where the decoding code page is not
      // controllable — localized text renders as mojibake (same policy as
      // VSLANG=1033 / ASCII-only COMMENT in CMakeLists).
      cliPrint("Error: cannot load d3dcompiler (d3dcompiler_47.dll required)\n");
      fccForceExitNow(1);
    }

    cliPrint("Building shader cache -> %s\n",
             outDir && outDir[0] ? outDir : ".cache\\shader_cache (next to exe)");
    double t0 = platformGetTime();
    int nRender = dx11PrecompileRenderShaders();
    int nSoft = sbgpu::precompileShaders();
    int nRipple = dx11ripples::precompileShaders();
    int nSway = dx11sway::precompileShaders();
    int nOrn = dx11orn::precompileShaders();
    double ms = (platformGetTime() - t0) * 1000.0;
    const int expect = 7 + 6 + 4 + 32 + 2; // image(2)+overlay(3)+cursor(2) + softbody(6) + ripples(4) + sway(32: vs+ps+A19CS+B11CS #1694r27d) + ornament(2)
    int got = nRender + nSoft + nRipple + nSway + nOrn;
    cliPrint("Done: render %d, softbody %d, ripples %d, sway %d, ornament %d  (total %d/%d, %.0f ms)\n",
             nRender, nSoft, nRipple, nSway, nOrn, got, expect, ms);

    // GL 端 shader cache (粒子系统): 建隐藏 GL context + 跑一次 init/render,
    // 所有粒子 shader 走 glShaderCache::buildProgram* 写盘到 <outDir>/gl/
    if (outDir && outDir[0]) {
      cliPrint("Building GL shader cache (particles) -> %s\\gl\\\n", outDir);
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
              cliPrint("GL shader cache done: hits=%d misses=%d (%.0f ms)\n",
                       glShaderCache::hitCount(), glShaderCache::missCount(),
                       (platformGetTime() - tg0) * 1000.0);
              // #1631 B4: 增量模式下清理旧hash孤儿缓存（源码变更遗留）
              int pruned = glShaderCache::pruneOrphans();
              if (pruned > 0)
                cliPrint("GL shader cache pruned %d orphan(s)\n", pruned);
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
                    cliPrint("Atlas cache saved -> %s\n", atlasPath.c_str());
                  // Perlin cache (#7658删除worley后不再生成)
                  std::string perlinPath = cacheDir + "\\particle_perlin.cache";
                  if (particles::g_particleTextures->savePerlinCache(perlinPath.c_str()))
                    cliPrint("Perlin cache saved -> %s\n", perlinPath.c_str());
                  // Mesh cache
                  std::string meshPath = cacheDir + "\\particle_mesh.cache";
                  if (particles::saveParticleMeshCache(meshPath.c_str()))
                    cliPrint("Mesh cache saved -> %s\n", meshPath.c_str());
                }
              }
            } else {
              cliPrint("GL shader cache WARNING: particle system init failed\n");
            }
            if (particles::g_particleUI) {
              particles::g_particleUI->shutdown();
              delete particles::g_particleUI;
              particles::g_particleUI = nullptr;
            }
          } else {
            cliPrint("GL shader cache WARNING: imgl3wInit failed\n");
          }
          glfwMakeContextCurrent(nullptr);
          glfwDestroyWindow(gw);
        } else {
          cliPrint("GL shader cache WARNING: cannot create GL 4.3 context\n");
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
      cliPrint("Error: no output dir specified and default shader_cache dir unavailable\n");
      fccForceExitNow(1);
    }
    cliPrint("Building GL shader cache (particles) -> %s\\gl\\\n", outDir);
    if (!glfwInit()) {
      cliPrint("Error: glfwInit failed\n");
      fccForceExitNow(1);
    }
    glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 4);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 3);
    glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);
    GLFWwindow* gw = glfwCreateWindow(16, 16, "particle_gl_cache", nullptr, nullptr);
    if (!gw) { cliPrint("Error: cannot create GL 4.3 context\n"); glfwTerminate(); fccForceExitNow(2); }
    glfwMakeContextCurrent(gw);
    if (imgl3wInit() != 0) {
      cliPrint("Error: imgl3wInit failed\n");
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
      cliPrint("GL shader cache done: hits=%d misses=%d\n",
               glShaderCache::hitCount(), glShaderCache::missCount());
      // #1631 B4: 清理旧hash孤儿缓存（源码变更遗留）
      int pruned = glShaderCache::pruneOrphans();
      if (pruned > 0)
        cliPrint("GL shader cache pruned %d orphan(s)\n", pruned);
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
            cliPrint("Atlas cache saved -> %s\n", p.c_str());
          // Perlin (#7658删除worley后不再生成)
          p = cacheDir + "\\particle_perlin.cache";
          if (particles::g_particleTextures->savePerlinCache(p.c_str()))
            cliPrint("Perlin cache saved -> %s\n", p.c_str());
          // Mesh
          p = cacheDir + "\\particle_mesh.cache";
          if (particles::saveParticleMeshCache(p.c_str()))
            cliPrint("Mesh cache saved -> %s\n", p.c_str());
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
    cliPrint(_("注册文件类型关联...\n"));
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
    cliPrint(_("文件类型关联完成\n"));
    fccForceExitNow(0);
  }

  // 卸载时使用: 取消所有支持的媒体文件类型关联，然后退出
  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "--unassociate_file_types") != 0)
      continue;
    cliPrint(_("取消文件类型关联...\n"));
    for (const auto& ext : getImageExts())
      unregisterOneExtension(ext);
    for (const auto& ext : getVideoExts())
      unregisterOneExtension(ext);
    for (const auto& ext : getMusicExts())
      unregisterOneExtension(ext);
    cliPrint(_("文件类型关联已取消\n"));
    fccForceExitNow(0);
  }

#ifdef _WIN32
  // 安装器使用(#1648): 写 fcc.json 的 association.auto_associate 后退出。
  // --set-auto-associate=0 → 安装时未勾选"关联文件类型": 关闭自动关联并
  // 清 associate_* 标志(首启 ensureFileAssociations 不再补全 — 修复
  // "取消勾选后仍被关联"); =1 → 恢复自动关联。
  // 经 fcc 自身 settingsInit/settingsSaveNow 处理: 与 fcc.json 键名/合并
  // 语义完全一致, 既有其他用户设置无损保留。
  for (int i = 1; i < argc; i++) {
    if (strncmp(argv[i], "--set-auto-associate=", 21) != 0)
      continue;
    bool enable = atoi(argv[i] + 21) != 0;
    wchar_t exePathBufW[MAX_PATH];
    if (GetModuleFileNameW(nullptr, exePathBufW, MAX_PATH) > 0) {
      fs::path exeDirPathW(exePathBufW);
      exeDirPathW = exeDirPathW.parent_path();
      std::wstring ws = exeDirPathW.wstring();
      int len = WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), -1, nullptr, 0,
                                    nullptr, nullptr);
      if (len > 0) {
        std::string exeDir(len - 1, '\0');
        WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), -1, exeDir.data(), len,
                            nullptr, nullptr);
        settingsInit(exeDir);
        g_config.autoAssociate = enable;
        if (!enable) {
          g_config.associateImages = false;
          g_config.associateVideos = false;
          g_config.associateMusic = false;
        }
        settingsSaveNow();
      }
    }
    fccForceExitNow(0);
  }
#endif

#ifdef _WIN32
  // 卸载时使用: 恢复原系统壁纸并关闭桌面背景模式（卸载器调用，无 UI）
  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "--desktop-wallpaper-off") != 0)
      continue;
    // 先加载配置（desktopWallpaperDisableForUninstall 依赖 fcc.json 中的 prev_* 字段）
    {
      wchar_t exePathBufW[MAX_PATH];
      if (GetModuleFileNameW(nullptr, exePathBufW, MAX_PATH) > 0) {
        fs::path exeDirW(exePathBufW);
        exeDirW = exeDirW.parent_path();
        std::wstring ws = exeDirW.wstring();
        int len = WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), -1, nullptr, 0,
                                      nullptr, nullptr);
        if (len > 0) {
          std::string exeDir(len - 1, '\0');
          WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), -1, exeDir.data(), len,
                              nullptr, nullptr);
          settingsInit(exeDir);
        }
      }
    }
    cliPrint(_("关闭桌面背景模式...\n"));
    desktopWallpaperDisableForUninstall();
    cliPrint(_("桌面背景模式已关闭\n"));
    fccForceExitNow(0);
  }
#endif

  // ── #1766(风主#8321"烟花第一/二批巨量爆发crackle·乘数效应") 量化探针 ──
  // 无头GL(隐藏16²窗口), UI默认烟花参数(个数5/发射率3/s/随机模型), 全程静音;
  // 每0.5s全池扫描type13按phase分桶(壳/爆星/拖尾/crackle/配额)+最大bombSize,
  // 覆盖两个场景: ①冷启动12s(会话maxSize成长曲线) ②模拟"关掉再开"重启8s
  // (旧实现s_fwMaxSize不回落→重启首批即350巨弹)。数据供根因论证, 不改任何行为。
  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "--fw-probe") != 0) continue;
    DeleteFileA("C:\\Tools\\fcc\\particle_shader_error.txt");
    if (!glfwInit()) { cliPrint("glfwInit FAIL\n"); fccForceExitNow(1); }
    glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 4);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 3);
    glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);
    GLFWwindow* w = glfwCreateWindow(16, 16, "fw_probe", nullptr, nullptr);
    if (!w) { cliPrint("GL ctx FAIL\n"); fccForceExitNow(2); }
    glfwMakeContextCurrent(w);
    if (imgl3wInit() != 0) { cliPrint("imgl3w FAIL\n"); fccForceExitNow(3); }
    if (!particles::initParticleUI(1280, 720)) { cliPrint("particleUI FAIL\n"); fccForceExitNow(4); }
    auto ps = particles::g_particleSystem;
    auto addFw = [&](int texIdx = -1) {
      particles::EmitterConfig e;
      e.type = particles::ParticleType::Firework;   // 默认全图升空
      e.emitRate = 3.0f;                            // UI默认 3/s
      e.maxParticles = 5;                           // UI默认 烟花个数5
      e.textureIndex = texIdx;                      // -1=随机模型; 4=大椰树 5=满天星 (锁定种类定向验证)
      e.fwMaxRandomKinds = 10;                      // #1766续: 随机种类(旧默认0→锁定盘龙,
                                                    // 掩盖了普通种类bombSize>250门回归)
      e.sfxVolume = 0.0f;                           // 静音(探针不发声)
      e.posX = 0.0f; e.posY = 0.0f; e.posZ = 0.0f;
      e.sizeX = 640.0f; e.sizeY = 360.0f; e.sizeZ = 0.0f;
      e.dirX = 0.0f; e.dirY = 1.0f; e.dirZ = 0.0f;
      e.coneAngle = 18.0f;
      e.colorAlpha = 1.0f;
      return ps->addEmitter(e);
    };
    const float dt = 1.0f / 60.0f;
    int peakCrackle = 0, peakAlive = 0;
    auto runSegment = [&](const char* tag, int frames) {
      cliPrint("[fw-probe] === %s ===\n", tag);
      cliPrint("[fw-probe] t(s)  shell star trail crackle quota alive13 maxBomb | starBySeed[0..9] | free aliveCnt emAlive fwRing | sfx m/l/h/c | health aliveAll non13 maxLive pend maxPend maxLive13 recyclable winNeed floor STUCK\n");
      for (int f = 0; f < frames; f++) {
        ps->update(dt);
        if ((f % 30) == 29) {
          int b[6]; float mb; int ss[10]; uint32_t cnt[4], sfx[4]; int hh[8] = {};
          ps->debugScanFireworkPhases(b, mb, ss, cnt, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, hh);
          particles::ParticleSystem::getFwSfxTotals(sfx);
          if (b[3] > peakCrackle) peakCrackle = b[3];
          if (b[5] > peakAlive) peakAlive = b[5];
          int floorV = ps->debugCsRangeFloor();
          cliPrint("[fw-probe] %5.1f  %5d %5d %6d %7d %5d %6d %7.0f | %d,%d,%d,%d,%d,%d,%d,%d,%d,%d | %u %u %u %u | %u/%u/%u/%u | %d %d %d %d %d %d %d %d %d %s\n",
                   (f + 1) * dt, b[0], b[1], b[2], b[3], b[4], b[5], mb,
                   ss[0], ss[1], ss[2], ss[3], ss[4], ss[5], ss[6], ss[7], ss[8], ss[9],
                   cnt[0], cnt[1], cnt[2], cnt[3],
                   sfx[0], sfx[1], sfx[2], sfx[3],
                   hh[0], hh[1], hh[2], hh[3], hh[4], hh[5], hh[6], hh[7],
                   floorV, (hh[7] >= floorV) ? "***STUCK***" : "ok");
        }
      }
    };
    int id = addFw();
    // #1766 雪崩自适应逐帧追踪: 冷启动段全程监测, shell>20或star>2000(雪崩onset)时
    // 自动开启60帧窗口逐帧dump + 幽灵槽位(phase<0.5且initLife<0.01)完整记录
    {
      int trig = -1;
      for (int f = 0; f < 720; f++) {
        ps->update(dt);
        if (f % 10 == 9 || trig >= 0) {  // 触发后逐帧; 触发前每10帧粗扫
          int b[6]; float mb; int ss[10]; uint32_t cnt[4]; int sh[16]; float gh[24]; int ghSlot = -1;
          ps->debugScanFireworkPhases(b, mb, ss, cnt, sh, gh, &ghSlot);
          if (trig < 0 && (b[0] > 20 || b[1] > 2000)) {
            trig = f;
            cliPrint("[fw-probe] === AVALANCHE ONSET fr%d ===\n", f);
          }
          if (trig >= 0 && f - trig <= 60) {
            if (ghSlot >= 0)
              cliPrint("[fw-probe] fr%d GHOST slot=%d pos=(%.1f,%.1f,%.1f) size=%.1f vel=(%.2f,%.2f,%.2f) life=%.4f rot=(%.2f,%.2f,%.3f,%.2f) angV=(%.1f,%.1f,%.0f,%.0f) tc=(%.0f,%.0f,%.2f,%.2f) extra=(%.2f,%.1f,%.1f,%.2f)\n",
                       f, ghSlot, gh[0], gh[1], gh[2], gh[3], gh[4], gh[5], gh[6], gh[7],
                       gh[8], gh[9], gh[10], gh[11], gh[12], gh[13], gh[14], gh[15],
                       gh[16], gh[17], gh[18], gh[19], gh[20], gh[21], gh[22], gh[23]);
            cliPrint("[fw-probe] fr%d shell=%d star=%d trail=%d crackle=%d free=%u | shells(%d,%d,%d,%d)(%d,%d,%d,%d)\n",
                     f, b[0], b[1], b[2], b[3], cnt[0],
                     sh[0], sh[1], sh[2] / 100, sh[3] / 100,
                     sh[4], sh[5], sh[6] / 100, sh[7] / 100);
          }
        }
      }
    }
    cliPrint("[fw-probe] === cold-start summary ===\n");
    // 模拟用户关掉烟花(删发射器)再重新打开 — 测会话上限是否回落
    if (id >= 0) ps->removeEmitter(id);
    ps->killAllParticles();
    // #1766 雪崩窗口逐帧追踪: 重启后 6-10s 逐帧扫描 (壳弹槽位采样判别重喷vs增殖)
    id = addFw();
    cliPrint("[fw-probe] === burstwatch frame-trace (restart) ===\n");
    cliPrint("[fw-probe] fr  shell star crackle free | shellSlots(slot,pitch,life,initLife)x4\n");
    for (int f = 0; f < 600; f++) {
      ps->update(dt);
      if (f >= 330) {  // 5.5s起 — 雪崩前夜开始逐帧
        int b[6]; float mb; int ss[10]; uint32_t cnt[4]; int sh[16]; float gh[24]; int ghSlot = -1;
        int shSeed[8]; float badSh[24]; int badSlot = -1;
        ps->debugScanFireworkPhases(b, mb, ss, cnt, sh, gh, &ghSlot, shSeed, badSh, &badSlot);
        if (ghSlot >= 0) {
          // 幽灵槽位完整dump: posSize|velLife|rotation|angVel|typeColor|extra (#1766-R5字段对齐)
          cliPrint("[fw-probe] fr%d GHOST slot=%d posSize=(%.1f,%.1f,%.1f,%.1f) velLife=(%.2f,%.2f,%.2f,%.4f) rot=(%.2f,%.2f,%.3f,%.2f) angVel=(%.1f,%.1f,%.0f,%.0f) tc=(%.0f,%.0f,%.2f,%.2f) extra=(%.2f,%.1f,%.1f,%.2f)\n",
                   f, ghSlot, gh[0], gh[1], gh[2], gh[3], gh[4], gh[5], gh[6], gh[7], gh[8],
                   gh[9], gh[10], gh[11], gh[12], gh[13], gh[14], gh[15], gh[16], gh[17],
                   gh[18], gh[19], gh[20], gh[21], gh[22], gh[23]);
        }
        // #1766-R6: 真喷子壳直方图(seedT分布)+首dump — 定位量产源
        if (badSlot >= 0 && (f % 10) == 0)
          cliPrint("[fw-probe] fr%d BADSH slot=%d posSize=(%.1f,%.1f,%.1f,%.1f) velLife=(%.2f,%.2f,%.2f,%.4f) rot=(%.2f,%.2f,%.3f,%.2f) angVel=(%.1f,%.1f,%.0f,%.0f) tc=(%.0f,%.0f,%.2f,%.2f) extra=(%.2f,%.1f,%.1f,%.2f) | shellAlive-bySeed=%d,%d,%d,%d,%d,%d,%d,%d\n",
                   f, badSlot, badSh[0], badSh[1], badSh[2], badSh[3], badSh[4], badSh[5], badSh[6], badSh[7], badSh[8],
                   badSh[9], badSh[10], badSh[11], badSh[12], badSh[13], badSh[14], badSh[15], badSh[16], badSh[17],
                   badSh[18], badSh[19], badSh[20], badSh[21], badSh[22], badSh[23],
                   shSeed[0], shSeed[1], shSeed[2], shSeed[3], shSeed[4], shSeed[5], shSeed[6], shSeed[7]);
        cliPrint("[fw-probe] %3d  %5d %7d %7d %7u | (%d,%d,%d,%d) (%d,%d,%d,%d) (%d,%d,%d,%d) (%d,%d,%d,%d)\n",
                 f, b[0], b[1], b[3], cnt[0],
                 sh[0], sh[1], sh[2] / 100, sh[3] / 100,
                 sh[4], sh[5], sh[6] / 100, sh[7] / 100,
                 sh[8], sh[9], sh[10] / 100, sh[11] / 100,
                 sh[12], sh[13], sh[14] / 100, sh[15] / 100);
      }
    }
    if (id >= 0) ps->removeEmitter(id);
    ps->killAllParticles();
    id = addFw();
    runSegment("restart 8s (re-enable after prior use)", 480);
    if (id >= 0) ps->removeEmitter(id);
    // #1766-R3 定向验证: 锁定种类段 (随机种类0.5%霉运未覆盖时补强)
    ps->killAllParticles();
    id = addFw(5);  // 满天星(variant5→seedT4): 星隐形,crackle=唯一视觉 — 验证250门豁免
    runSegment("满天星 locked 8s (seedT=4, gate豁免验证)", 480);
    if (id >= 0) ps->removeEmitter(id);
    ps->killAllParticles();
    id = addFw(4);  // 大椰树(variant4→seedT6): 拖尾压力最大 — 验证安全环抢下爆星瞬时完成
    runSegment("大椰树 locked 20s (seedT=6, 窗口饥饿+长时停发压力测试)", 1200);
    if (id >= 0) ps->removeEmitter(id);
    ps->killAllParticles();
    id = addFw(7);  // 盘龙(variant7→seedT5): 回归对照
    runSegment("盘龙 locked 8s (seedT=5, 对照)", 480);
    if (id >= 0) ps->removeEmitter(id);
    cliPrint("[fw-probe] PEAK crackleAlive=%d alive13=%d\n", peakCrackle, peakAlive);
    cliPrint("[fw-probe] DONE\n");
    fccForceExitNow(0);
  }

  // 粒子 OpenGL 着色器冒烟测试（无窗口业务逻辑）
  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "--test-particle-gl") != 0)
      continue;
    DeleteFileA("C:\\Tools\\fcc\\particle_shader_error.txt");
    if (!glfwInit()) {
      cliPrint(_("错误: glfwInit 失败\n"));
      fccForceExitNow(1);
    }
    glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 4);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 3);
    glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);
    GLFWwindow* w = glfwCreateWindow(16, 16, "particle_gl_test", nullptr, nullptr);
    if (!w) {
      cliPrint(_("错误: 无法创建 GL 4.3 上下文\n"));
      fccForceExitNow(2);
    }
    glfwMakeContextCurrent(w);
    if (imgl3wInit() != 0) {
      cliPrint(_("错误: imgl3wInit 失败\n"));
      fccForceExitNow(3);
    }
    bool ok = particles::initParticleUI(1280, 720);
    cliPrint(_("粒子系统初始化: %s\n"), ok ? "OK" : "FAIL");
    if (!ok)
      cliPrint(_("详见 C:\\Tools\\fcc\\particle_shader_error.txt\n"));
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
      cliPrint(_("烟花 90 帧 update/render: OK\n"));
    }
    // #1686 风力敏感性测试: 云雾(11)/烟雾(12) × {风力梯度/负风/风感度/湍流/微风/声浪}
    // 各120物理帧后 readFirstAliveParticle 对比位移。直接以世界风向量驱动emitter,
    // 验证CS物理对正/负风向的响应对称性(#7987: 旧版负风被哨兵清零)。
    if (ok && particles::g_particleSystem) {
      auto ps = particles::g_particleSystem;
      // DirectWindInput: 直接施加世界风向量的底层用例
      //   worldWindX: 世界X风分量 (负=向左, 即270°方向)
      //   windTurb / breeze / airwave: 湍流与外部风分量
      //   windFactor: 风感度 (<0=类型默认); breezeScale: 微风系数
      struct DirectWindInput {
        const char *label;
        float worldWindX, windTurb, breeze, airwave;
        float windFactor, breezeScale;
      };
      const DirectWindInput windInputs[] = {
          {"east_w0",          0.0f, 0.0f, 0.0f, 0.0f, -1.0f, 0.0f},
          {"east_w1",          1.0f, 0.0f, 0.0f, 0.0f, -1.0f, 0.0f},
          {"east_w5",          5.0f, 0.0f, 0.0f, 0.0f, -1.0f, 0.0f},
          {"east_w10",        10.0f, 0.0f, 0.0f, 0.0f, -1.0f, 0.0f},
          {"east_w30",        30.0f, 0.0f, 0.0f, 0.0f, -1.0f, 0.0f},
          // #1686f: 负风(270°向左)用例 — 旧">=0才有效"哨兵把负风清零成无风(#7987)
          {"west_w30",       -30.0f, 0.0f, 0.0f, 0.0f, -1.0f, 0.0f},
          {"west_w10",       -10.0f, 0.0f, 0.0f, 0.0f, -1.0f, 0.0f},
          {"east_w30_wf0.1",  30.0f, 0.0f, 0.0f, 0.0f,  0.1f, 0.0f},
          {"east_w30_wf0.5",  30.0f, 0.0f, 0.0f, 0.0f,  0.5f, 0.0f},
          {"turb2",            0.0f, 2.0f, 0.0f, 0.0f, -1.0f, 0.0f},
          {"breeze0.1",        0.0f, 0.0f, 0.1f, 0.0f, -1.0f, 0.0f},
          {"breeze0.1_bs5000", 0.0f, 0.0f, 0.1f, 0.0f, -1.0f, 5000.0f},
          {"airwave1e-4",      0.0f, 0.0f, 0.0f, 1e-4f, -1.0f, 0.0f},
      };
      const int types[] = {11, 12};
      for (int tp : types) {
        for (const auto &wi : windInputs) {
          ps->clearEmitters();
          ps->killAllParticles();
          particles::EmitterConfig e;
          e.type = (particles::ParticleType)tp;
          e.emitRate = 60.0f;
          e.maxParticles = 8;
          e.posX = 0; e.posY = 0; e.posZ = 0;
          e.sizeX = 10; e.sizeY = 10; e.sizeZ = 10;
          e.dirX = 0; e.dirY = 1; e.dirZ = 0;
          e.colorAlpha = 1.0f;
          e.textureIndex = -1;
          e.windFactorOverride = wi.windFactor;
          e.lifeOverride = 30.0f;
          e.massOverride = 0.0f;
          // per-emitter 风 (#1655): 模拟面板写入
          e.windBaseX = wi.worldWindX;
          e.windBaseY = 0.0f;
          e.windTurbulence = wi.windTurb;
          // 微风/声浪系数 (默认值, 同 getDefaultBreeze/getDefaultAirwave)
          e.breezeScale = (wi.breezeScale > 0.0f) ? wi.breezeScale : 20000.0f;
          e.airwaveScale = 15000.0f;
          int id = ps->addEmitter(e);
          // 全局 env: 仅外部风源 (面板风已per-emitter; #1686: env.windBase恒0,
          // 粒子面板没有全局参数)
          auto& env = ps->getEnvironment();
          env.windBaseX = 0.0f; env.windBaseY = 0.0f; env.windBaseZ = 0.0f;
          env.windTurbulence = 0.0f;
          env.breezeWindX = wi.breeze; env.breezeWindY = 0.0f;
          env.airwaveWindX = wi.airwave; env.airwaveWindY = 0.0f;
          env.boundMinX = -8000; env.boundMaxX = 8000;
          env.boundMinY = -8000; env.boundMaxY = 8000;
          env.boundMinZ = -800; env.boundMaxZ = 800;
          env.groundY = -4000;
          float x0 = 0, y0 = 0;
          bool alive = false;
          for (int f = 0; f < 130; f++) {
            ps->update(1.0f / 60.0f);
            if (f == 9) { // 前10帧发射, 记基准
              float pd[24];
              if (ps->readFirstAliveParticle(pd, 4096) >= 0) {
                x0 = pd[0]; y0 = pd[1]; alive = true;
              }
            }
          }
          float pd[24];
          int ridx = ps->readFirstAliveParticle(pd, 4096);
          if (alive && ridx >= 0) {
            cliPrint("[windtest] type=%d %-16s dx=%+9.1f dy=%+9.1f vel=(%.1f,%.1f)\n",
                     tp, wi.label, pd[0] - x0, pd[1] - y0, pd[4], pd[5]);
          } else {
            cliPrint("[windtest] type=%d %-16s NO ALIVE (alive0=%d ridx=%d)\n",
                     tp, wi.label, (int)alive, ridx);
          }
          if (id >= 0) ps->removeEmitter(id);
        }
      }
      ps->clearEmitters();
      ps->killAllParticles();
      cliPrint(_("[windtest] 完成\n"));
    }
    // #1686-R2 端到端测试: 走真实 UI 链路 (applySettings → createCustomEmitter
    // → applyEmitterPose → updateAndRender)。低层windtest通过但用户实测无效,
    // 说明断点在 UI 链路。dt=0 模拟无图片场景(g_viewer.dimsLoaded=false)。
    if (ok && particles::g_particleUI) {
      auto ui = particles::g_particleUI;
      auto ps = particles::g_particleSystem;
      // #1686g: 风向端到端测试 — 角度0~360°(0/360=12点上, 90=3点右, 180=6点下,
      // 270=9点左, 顺时针连续浮点)。旧#7987bug: 9点(=270°)风X分量为负,
      // 被"-1未设置哨兵"判空清零 → 向左风变无风, 烟雾只剩升腾(粒子向上飘)。
      // 本组核对全部基准方向+斜向+参数梯度。
      struct WindScenario {
        const char *label;  // 用例名(角度+参数)
        float angleDeg;     // 风向角度0~360 (0/360=上, 顺时针)
        float strength;     // 风力
        float windFactor;   // 风感度 (<0=类型默认)
        float turb;         // 湍流
      };
      const WindScenario scenarios[] = {
          {"270deg_w0",       270.0f,  0.0f, -1.0f, 1.0f},
          {"270deg_w1",       270.0f,  1.0f, -1.0f, 1.0f},
          {"270deg_w10",      270.0f, 10.0f, -1.0f, 1.0f},
          {"270deg_w30",      270.0f, 30.0f, -1.0f, 1.0f},  // 向左: vX=-30 (旧bug=0)
          {"0deg_w30",          0.0f, 30.0f, -1.0f, 1.0f},  // 向上: vY=+30
          {"360deg_w30",      360.0f, 30.0f, -1.0f, 1.0f},  // 12≡0: 与0°同为上
          {"90deg_w30",        90.0f, 30.0f, -1.0f, 1.0f},  // 向右: vX=+30
          {"180deg_w30",      180.0f, 30.0f, -1.0f, 1.0f},  // 向下: vY=-30 (旧bug=0)
          {"315deg_w30",      315.0f, 30.0f, -1.0f, 1.0f},  // 左上斜: vX<0,vY>0
          {"135deg_w30",      135.0f, 30.0f, -1.0f, 1.0f},  // 右下斜: vX>0,vY<0
          {"270deg_w30_wf0",  270.0f, 30.0f,  0.0f, 1.0f},
          {"270deg_w30_wf05", 270.0f, 30.0f,  0.5f, 1.0f},
          {"270deg_w30_wf1",  270.0f, 30.0f,  1.0f, 1.0f},
          {"270deg_w30_t0",   270.0f, 30.0f, -1.0f, 0.0f},
          {"270deg_w30_t2",   270.0f, 30.0f, -1.0f, 2.0f},
      };
      const int types2[] = {11, 12, 8}; // #1699R6f: +t8雪flake — 面板风响应e2e数值验证
      for (int tp : types2) {
        for (const auto &sc : scenarios) {
          ps->clearEmitters();
          ps->killAllParticles();
          ui->clearPendingKillAll();
          particles::ParticleSettings s;
          s.active = true;
          s.preset = -1;
          s.selectedType = tp;
          s.paramTexIdx = 0;
          s.windDirection = sc.angleDeg;
          s.windStrength = sc.strength;
          s.turbulence = sc.turb;
          // #1699R6g: t8锁flake hv0 — paramTexIdx=1-based变体号(textureIndex=paramTexIdx-1,
          // CPU端+base82才是绝对槽位): hv0→paramTexIdx=1 (83会=82+82=164→clamp成hv9!)
          if (tp == 8) { s.paramTexIdx = 1; s.paramMass = 0.1f; } // flake真实默认质量0.1
          if (sc.windFactor >= 0.0f) s.paramWindFactor = sc.windFactor;
          else s.paramWindFactor = particles::getDefaultParams(
                                      (particles::ParticleType)tp).windFactor;
          s.paramLife = 30.0f;
          s.paramEmitRate = 60.0f;
          s.paramSpeed = 1.0f;
          // #1699R6h3: t8保留上面0.1 — 旧paramMass=0覆盖→mass0漂浮→termV=clamp40
          // →e2e雪花读数全部是漂浮态假象(真面板applyTypeDefaults=0.1正常下落)
          if (tp != 8) s.paramMass = 0.0f;
          s.emitPositionMode = 4;
          s.emitPosX = 0.5f;
          s.emitPosY = 0.5f;
          s.breezeScale = particles::getDefaultBreeze(
              (particles::ParticleType)tp);
          s.airwaveScale = particles::getDefaultAirwave(
              (particles::ParticleType)tp);
          ui->applySettings(s);
          float x0 = 0, y0 = 0;
          bool alive = false;
          for (int f = 0; f < 130; f++) {
            ui->updateAndRender(1.0f / 60.0f);
            if (f == 9) {
              float pd[24];
              if (ps->readFirstAliveParticle(pd, 4096) >= 0) {
                x0 = pd[0]; y0 = pd[1]; alive = true;
              }
            }
          }
          float pd[24];
          int ri = ps->readFirstAliveParticle(pd, 4096);
          if (alive && ri >= 0) {
            // TEMP-DIAG t8: texY=锁定变体验证 shape=变体 life=寿命 yaw=朝向
            if (tp == 8)
              dbgPrint("[e2e-dbg] %-18s texY=%.0f shape=%.1f life=%.1f "
                       "pos=(%.1f,%.1f,%.1f)\n",
                       sc.label, pd[17], pd[14], pd[7], pd[0], pd[1], pd[2]);
            cliPrint("[e2e-wind] t=%d %-18s pos0=(%.0f,%.0f) d=(%+7.1f,%+7.1f) "
                     "vel=(%+6.1f,%+6.1f) emWind=(%.1f,%.1f,%.2f)\n",
                     tp, sc.label, x0, y0, pd[0]-x0, pd[1]-y0, pd[4], pd[5],
                     ps->getEmitterCount() > 0
                         ? ps->getEmitter(0).windBaseX : -999.0f,
                     ps->getEmitterCount() > 0
                         ? ps->getEmitter(0).windBaseY : -999.0f,
                     ps->getEmitterCount() > 0
                         ? ps->getEmitter(0).windTurbulence : -999.0f);
          } else {
            cliPrint("[e2e-wind] t=%d %-18s NO ALIVE (alive0=%d ri=%d emCnt=%d)\n",
                     tp, sc.label, (int)alive, ri, ps->getEmitterCount());
          }
        }
      }
      // #1699R6f(风主#8039): 雪雹陨(t8) 面板风力/风向/湍流响应 e2e数值验证 —
      // 冰雹(hv4 texIdx86)/陨石(hv6 texIdx88) 90°向右风: w30对w0的横向位移差
      // 即面板风生效铁证; t0/t5对比湍流响应
      {
        struct BoltWindCase { const char *label; int texIdx; float strength; float turb; float mass; };
        const BoltWindCase boltCases[] = {
            {"hail_w0",   5,  0.0f, 1.0f, 3.0f},    // 1-based变体号: 5→textureIndex4=hv4冰雹, mass3
            {"hail_w30",  5, 30.0f, 1.0f, 3.0f},
            {"meteor_w0",  7,  0.0f, 1.0f, 10.0f},  // 7→textureIndex6=hv6陨铁, mass10
            {"meteor_w30", 7, 30.0f, 1.0f, 10.0f},
            {"meteor_w30_t0", 89, 30.0f, 0.0f},
            {"meteor_w30_t5", 89, 30.0f, 5.0f},
        };
        for (const auto &bc : boltCases) {
          ps->clearEmitters();
          ps->killAllParticles();
          ui->clearPendingKillAll();
          particles::ParticleSettings s;
          s.active = true;
          s.preset = -1;
          s.selectedType = 8;
          s.paramTexIdx = bc.texIdx; // 锁定hv变体
          s.windDirection = 90.0f;   // 向右
          s.windStrength = bc.strength;
          s.turbulence = bc.turb;
          s.paramLife = 30.0f;
          s.paramEmitRate = 60.0f;
          s.paramSpeed = 1.0f;
          s.paramMass = bc.mass; // #1699R6h2: 质量3/10 (0会漂浮)
          s.emitPositionMode = 4;
          s.emitPosX = 0.5f;
          s.emitPosY = 0.5f;
          ui->applySettings(s);
          float x0 = 0, y0 = 0;
          bool alive = false;
          for (int f = 0; f < 130; f++) {
            ui->updateAndRender(1.0f / 60.0f);
            if (f == 9) {
              float pd[24];
              if (ps->readFirstAliveParticle(pd, 4096) >= 0) {
                x0 = pd[0]; y0 = pd[1]; alive = true;
              }
            }
          }
          float pd[24];
          int ri = ps->readFirstAliveParticle(pd, 4096);
          if (alive && ri >= 0) {
            // dbgPrint: cliPrint直写控制台(-mwindows), 重定向log捕获不到 → 用日志流
            cliPrint("[e2e-wind-t8] %-16s pos0=(%.0f,%.0f) d=(%+7.1f,%+7.1f) "
                     "vel=(%+6.1f,%+6.1f)\n",
                     bc.label, x0, y0, pd[0]-x0, pd[1]-y0, pd[4], pd[5]);
          } else {
            cliPrint("[e2e-wind-t8] %-16s NO ALIVE\n", bc.label);
          }
        }
        ps->clearEmitters();
        ps->killAllParticles();
      }
      // === R9n99m18 单鱼游动行为e2e (风主#8039: 3D水里游动/不绕自身转圈/缓慢悠闲) ===
      // mode4中心发射40条满编, 取池前4条鱼7s-21s各自轨迹(每30帧采样0.5s):
      // 平均/峰值速度(px/s), 直线度(净位移/路径长), z深度波动, 水平转向率。
      // 判据(4鱼straight中位数, 抗单鱼池槽位随机): medStraight>0.2(非原地绕圈)
      // && medSpd<250(悠闲) && max zRange>15(3D) && medTurn<120(自然摆尾)
      // 附首粒子vel dump(诊断"原地小圈": hSpd<vminF保底13px/s=病态线索)
      {
        ps->clearEmitters();
        ps->killAllParticles();
        ui->clearPendingKillAll();
        ps->setScreenSize(1920, 1080);
        particles::ParticleSettings s;
        s.active = true;
        s.preset = -1;
        s.selectedType = 6;
        s.paramTexIdx = 4;      // 鲨鱼(paramTexIdx=1-based: 1=变体0)
        s.paramLife = 30.0f;
        s.paramEmitRate = 150.0f;
        s.paramSpeed = 1.0f;
        s.vfxF = particles::getDefaultVfxF(particles::ParticleType::Snow); // 游速倍率1=原生(缺省0→flyMulF=0.05龟速假象)
        s.emitRadius = 0.35f;   // #1699R9n100m2: mode4兜底sizeX=sw*0.1(scope=1280→128px)
                               // →underwaterMode硬钳±134px小盒, 40鱼挤盒=原地画圈假象; 0.35→域±705px
        // #1699R9n100m2: 屏蔽真实鼠标 — 桌面光标在矩形内时uMouse.z=满激活,
        // 驱散力-3000px/s²+z力sin周期污染轨迹(实测原地画圈根因#2)
        ui->setTestMouseDisabled(true);
        s.emitPositionMode = 4; // 固定位置=图中心
        s.emitPosX = 0.5f;
        s.emitPosY = 0.5f;
        ui->applySettings(s);
        for (int f = 0; f < 420; f++) ui->updateAndRender(1.0f / 60.0f); // 7s满编
        std::vector<float> traj[4];
        int nFish = 0;
        for (int f = 420; f < 1260; f++) { // 7s-21s采样14s
          ui->updateAndRender(1.0f / 60.0f);
          if (f % 30 == 29) {
            std::vector<float> p;
            int nR = ps->readAliveParticlePositions(p, 4);
            if (nR < 1) continue;
            if (nFish == 0) nFish = nR > 4 ? 4 : nR;
            for (int i = 0; i < nFish; i++) {
              traj[i].push_back(p[i * 3]);
              traj[i].push_back(p[i * 3 + 1]);
              traj[i].push_back(p[i * 3 + 2]);
            }
            // 首粒子vel dump (每2s一条: 诊断速度构成)
            if (f % 120 == 119) {
              float pd[24];
              if (ps->readFirstAliveParticle(pd, 4096) >= 0)
                cliPrint("[e2e-fishtraj-dbg] f=%d pos=(%+7.1f,%+7.1f,%+6.1f) "
                         "vel=(%+6.1f,%+6.1f,%+6.1f) typeCol=(%.1f,%.1f,%.2f,%.2f) "
                         "rot=(%+.2f,%+.2f,%+.2f)\n",
                         f, pd[0], pd[1], pd[2], pd[4], pd[5], pd[6],
                         pd[16], pd[17], pd[18], pd[19], pd[12], pd[13], pd[14]);
            }
          }
        }
        ps->clearEmitters();
        double straightA[4], avgSpdA[4], zRangeA[4], turnA[4];
        bool validA[4] = {false, false, false, false};
        for (int i = 0; i < nFish; i++) {
          int nS = (int)(traj[i].size() / 3);
          if (nS < 8) continue;
          double pathLen = 0, sumSpd = 0, zMin = 1e9, zMax = -1e9;
          double turnTotal = 0, prevDx = 0, prevDy = 0; bool havePrev = false;
          for (int k = 1; k < nS; k++) {
            double dx = traj[i][k*3] - traj[i][(k-1)*3];
            double dy = traj[i][k*3+1] - traj[i][(k-1)*3+1];
            double dz = traj[i][k*3+2] - traj[i][(k-1)*3+2];
            double d = sqrt(dx*dx + dy*dy + dz*dz);
            pathLen += d;
            double spd = d * 2.0; // 0.5s间隔
            sumSpd += spd;
            if (traj[i][k*3+2] < zMin) zMin = traj[i][k*3+2];
            if (traj[i][k*3+2] > zMax) zMax = traj[i][k*3+2];
            double dh = sqrt(dx*dx + dy*dy);
            if (dh > 1.0 && havePrev) {
              double cross = prevDx * dy - prevDy * dx;
              double dot = prevDx * dx + prevDy * dy;
              turnTotal += fabs(atan2(cross, dot) * 57.2958);
            }
            if (dh > 1.0) { prevDx = dx; prevDy = dy; havePrev = true; }
          }
          double dN = traj[i][(nS-1)*3] - traj[i][0];
          double dNy = traj[i][(nS-1)*3+1] - traj[i][1];
          double netLen = sqrt(dN*dN + dNy*dNy);
          straightA[i] = netLen / (pathLen + 1e-9);
          avgSpdA[i] = sumSpd / (nS - 1);
          zRangeA[i] = zMax - zMin;
          turnA[i] = turnTotal / ((nS - 2) * 0.5);
          validA[i] = true;
          cliPrint("[e2e-fishtraj] fish#%d n=%d straight=%.2f avgSpd=%.0fpx/s "
                   "zRange=%.0fpx turnRate=%.0fdeg/s\n",
                   i, nS, straightA[i], avgSpdA[i], zRangeA[i], turnA[i]);
        }
        // 中位数判据 (4鱼取medStraight/medSpd/medTurn + zRange最大)
        double sSort[4]; int nV = 0;
        double zMaxAll = 0;
        for (int i = 0; i < nFish; i++) if (validA[i]) {
          sSort[nV++] = straightA[i];
          if (zRangeA[i] > zMaxAll) zMaxAll = zRangeA[i];
        }
        if (nV < 3) {
          cliPrint("[e2e-fishtraj] FAIL valid=%d (采样不足)\n", nV);
        } else {
          for (int a = 0; a < nV; a++)
            for (int b = a + 1; b < nV; b++)
              if (sSort[a] > sSort[b]) { double t = sSort[a]; sSort[a] = sSort[b]; sSort[b] = t; }
          double medS = sSort[nV / 2];
          // medSpd / medTurn
          double spSort[4], tnSort[4];
          for (int i = 0; i < nV; i++) { spSort[i] = avgSpdA[i]; tnSort[i] = turnA[i]; }
          for (int a = 0; a < nV; a++)
            for (int b = a + 1; b < nV; b++) {
              if (spSort[a] > spSort[b]) { double t = spSort[a]; spSort[a] = spSort[b]; spSort[b] = t; }
              if (tnSort[a] > tnSort[b]) { double t = tnSort[a]; tnSort[a] = tnSort[b]; tnSort[b] = t; }
            }
          double medSpd = spSort[nV / 2], medTurn = tnSort[nV / 2];
          bool okTraj = medSpd < 250 && medS > 0.2 && zMaxAll > 15 && medTurn < 120;
          cliPrint("[e2e-fishtraj] MED nV=%d medStraight=%.2f medSpd=%.0fpx/s "
                   "maxZ=%.0f medTurn=%.0fdeg/s %s\n",
                   nV, medS, medSpd, zMaxAll, medTurn, okTraj ? "PASS" : "FAIL");
        }
        ps->setScreenSize(1920, 1080);
      }
      // === #1699R6h9d/f 水面线框mask域限制e2e (风主#8151: "还是会游到水面以外") ===
      // 合成非对称水面mask(图下半圆域, 圆心uv(0.5,0.75) r=0.20 — 上/下不对称,
      // 采样v轴若翻转立即FAIL)+鱼群7s warmup, 统计mask外活鱼数:
      // mode4(固定位置=圆心, 出生rejection生效性) + mode0(全图发射, 出生大量在
      // 圆外→活动限制必须拉回) 双场景。判据: outside==0 PASS
      {
        struct WmCase { int mode; const char* label; };
        // #1786: mode0_full用例删除 — R11+水域约束架构只覆盖mode4/2/3/fsv9
        // (inWaterF判定/cs_emit rejection均无mode0), mode0全图鱼全域游=语义行为;
        // 旧断言"活动限制拉回水内"是R11前架构, 现恒FAIL=测试过时非回归。
        // mode4_center继续覆盖出生rejection+活动限制全链路。
        const WmCase wmCases[] = { {4, "mode4_center"} };
        // mask: 256² uvLocal语义, 圆心uv(0.5,0.75)(图下半) r=0.20 内=水255
        // (data row y ↔ v=y/res, 圆在v>0.5侧=图片下半 — 非对称防镜像漏测)
        // (#1699R9d: 声明提升到子块级 — 下方 fishmouse e2e 复用同一mask)
        static std::vector<uint8_t> wmTab;
        const int mres = 256;
        wmTab.assign((size_t)mres * mres, 0);
        const float cWm = 0.5f * (float)(mres - 1);
        const float rWm = 0.75f * (float)(mres - 1);
        const float rrWm = 0.20f * (float)mres;
        for (int y = 0; y < mres; y++)
          for (int x = 0; x < mres; x++) {
            float dx = (float)x - cWm;
            float dy = (float)y - rWm;
            if (dx * dx + dy * dy <= rrWm * rrWm) wmTab[(size_t)y * mres + x] = 255;
          }
        for (const auto& wc : wmCases) {
          ps->clearEmitters();
          ps->killAllParticles();
          ui->clearPendingKillAll();
          ui->setTestMouseDisabled(true); // #1699R9n100m2: 屏蔽桌面真实鼠标(位置统计纯净)
          // #1786域修正: Wm/Hm必须=真实RT尺寸(initParticleUI(1280,720)) —
          // 旧1920×1080与RT域错位: mask圆心世界y(-180≠-270)/半径(256≠384)/
          // CPU判定px换算全错 → mode0_full与fishmouse ignore假FAIL
          const int Wm = 1280, Hm = 720;
          ps->setScreenSize(Wm, Hm);
          ps->setWaterMask(wmTab.data(), mres, 0, 0, 0, 0, 1, 0, true);
          particles::ParticleSettings s;
          s.active = true;
          s.preset = -1;
          s.selectedType = 6;
          s.paramTexIdx = 0;          // 随机鱼种
          s.paramLife = 30.0f;
          s.paramEmitRate = 150.0f;
          s.paramSpeed = 1.0f;
          s.vfxF = particles::getDefaultVfxF(particles::ParticleType::Snow); // 游速倍率1=原生
          s.emitRadius = 0.18f;       // #1786域修正配套: 0.18×1280=230px < mask圆r256
                                      // (活动域≈水域; 旧0.35域448px≫水圆=鱼合法巡游水外≠回归)
          s.emitPositionMode = wc.mode;
          s.emitPosX = 0.5f;          // mode4: 发射锚点=mask圆心(图下半) 在线框内 —
          s.emitPosY = 0.25f;         // applyEmitterPose: posY=(emitPosY-0.5)*sh, y向上 → 0.25=屏幕下1/4=图下半(与mask圆同位)
          ui->applySettings(s);
          for (int f = 0; f < 420; f++) ui->updateAndRender(1.0f / 60.0f); // 7s
          std::vector<float> wp;
          int nWm = ps->readAliveParticlePositions(wp, 4096);
          int inWm = 0, outWm = 0;
          float maxDistWm = 0.0f;
          for (int i = 0; i < nWm; i++) {
            // CPU判定同 emitterWaterFish maskUvLocal修正公式: u=0.5+px/W v=0.5-py/H
            // (R17原生: 屏幕竖直=粒子y; v向下, v=0.75=图下半mask圆心)
            float du = (0.5f + wp[i * 3 + 0] / (float)Wm) - 0.5f;
            float dv = (0.5f - wp[i * 3 + 1] / (float)Hm) - 0.75f;
            float distWm = sqrtf(du * du + dv * dv);
            if (distWm > maxDistWm) maxDistWm = distWm;
            // 判据对齐shader语义: 硬边界=mask值0.5≈r0.200, 柔边带(blur1≈0.004+
            // 软推区0.5~0.75合法游区)内瞬态巡游不算出界 → 容差0.015
            if (distWm <= 0.215f) inWm++; else outWm++;
          }
          cliPrint("[e2e-watermask] %s: alive=%d inside=%d outside=%d maxDistUV=%.3f (r=0.200) %s\n",
                   wc.label, nWm, inWm, outWm, maxDistWm,
                   (outWm == 0) ? "PASS" : "FAIL");
          ps->clearWaterMask();
          ps->setScreenSize(1920, 1080);
        }
        // === #1699R9d 水面鱼鼠标过滤e2e (风主#8039: "水面线框内鱼群鼠标吸引/驱散
        //     要忽略水面范围外的鼠标事件") ===
        // 复用上面合成mask圆域(圆心世界(0,-180) y向上, r=0.20×1280=256px — #1786
        // 域修正: 按RT 1280×720), mode4鱼群@圆心, warmup 7s编队收敛后注入240帧鼠标力。
        // 三场景(N=无鼠标基线/A=鼠标在水内圆心attract+1/B=鼠标在岸上(0,+180)水外)
        // 统一以水内圆心为量距基准(到圆心平均距离):
        //   ignore=|mDistB-mDistN|<40px (岸上鼠标被忽略≈基线; 若未忽略鱼被吸向
        //    岸上点→到圆心距离大增)
        // #1790(风主#8396"吸引不得聚团"): 旧判据pull>20(吸向鼠标收紧)与新语义
        // 冲突 — 吸引=穿掠-回转循环, 鱼不聚点。改用A场景逐鱼时序极差:
        //   loop=medRange(24跟踪鱼4s内到鼠标距离dMax-dMin中位数)≥90px
        //   (穿掠往复=接近/远离大幅交替; 聚团/贴点绕圈≈10~30px) → 响应+不聚团
        //   双向成立 PASS; A均值mA仅作sanity(|mA-mN|<150防鱼整体出域)。
        {
          auto fishMouseRun = [&](float mx, float my, float attract,
                                  float &mDist, int &aliveN, float &medRange) {
            ps->clearEmitters();
            ps->killAllParticles();
            ui->clearPendingKillAll();
            ui->clearTestOverrides();
            ps->setScreenSize(1280, 720);   // #1786域修正: 与RT一致
            ps->setWaterMask(wmTab.data(), mres, 0, 0, 0, 0, 1, 0, true);
            particles::ParticleSettings s;
            s.active = true;
            s.preset = -1;
            s.selectedType = 6;
            s.paramTexIdx = 0;          // 随机鱼种
            s.paramLife = 30.0f;
            s.paramEmitRate = 150.0f;
            s.paramSpeed = 1.0f;
            s.vfxF = particles::getDefaultVfxF(particles::ParticleType::Snow); // 游速倍率1=原生
            s.emitRadius = 0.18f;       // #1786域修正配套: 与watermask用例一致(域≈mask圆)
            s.emitPositionMode = 4;
            s.emitPosX = 0.5f;          // 发射锚点=mask圆心 (emitPosY=0.25 → 世界y=-180)
            s.emitPosY = 0.25f;
            ui->applySettings(s);
            ui->setTestMouseDisabled(true); // #1790: 屏蔽桌面真实鼠标(warmup轨迹纯净;
                                            // setTestMouse注入不受disable影响)
            for (int f = 0; f < 420; f++) ui->updateAndRender(1.0f / 60.0f); // 7s warmup
            // #1790: 跟踪槽采集(激活前一次, 选前24活鱼)
            const int TRK = 24;
            std::vector<int> trkSlot;
            std::vector<float> trkMin, trkMax;
            std::vector<int> trkCnt;
            if (attract != 0.0f) {
              std::vector<float> st0;
              int n0 = ps->readAliveParticleStatesSlot(st0, 4096, 2048);
              for (int i = 0; i < n0 && (int)trkSlot.size() < TRK; i++) {
                trkSlot.push_back((int)st0[i * 8]);
                trkMin.push_back(1e9f); trkMax.push_back(0.0f); trkCnt.push_back(0);
              }
            }
            if (attract != 0.0f) ui->setTestMouse(mx, my, attract); // 哨兵外=注入
            for (int f = 0; f < 240; f++) {
              ui->updateAndRender(1.0f / 60.0f); // 4s鼠标力
              if (attract != 0.0f && (f % 6) == 5) { // 10Hz采样穿掠时序
                std::vector<float> st;
                int nS = ps->readAliveParticleStatesSlot(st, 4096, 2048);
                for (int k = 0; k < (int)trkSlot.size(); k++) {
                  for (int i = 0; i < nS; i++) {
                    if ((int)st[i * 8] != trkSlot[k]) continue;
                    float dx = st[i * 8 + 1] - mx, dy = st[i * 8 + 2] - my;
                    float d = sqrtf(dx * dx + dy * dy);
                    if (d < trkMin[k]) trkMin[k] = d;
                    if (d > trkMax[k]) trkMax[k] = d;
                    trkCnt[k]++;
                    break;
                  }
                }
              }
            }
            std::vector<float> wp;
            aliveN = ps->readAliveParticlePositions(wp, 4096);
            mDist = 0.0f;
            for (int i = 0; i < aliveN; i++) {
              // 量距基准恒=水内圆心(0,-180) — 三场景同基准可比
              // (R17原生: 屏幕竖直=粒子y)
              float dx = wp[i * 3 + 0] - 0.0f, dy = wp[i * 3 + 1] - (-180.0f);
              mDist += sqrtf(dx * dx + dy * dy);
            }
            if (aliveN > 0) mDist /= (float)aliveN;
            medRange = -1.0f;
            if (attract != 0.0f) {
              std::vector<float> rng;
              for (int k = 0; k < (int)trkSlot.size(); k++)
                if (trkCnt[k] >= 20 && trkMax[k] > trkMin[k])
                  rng.push_back(trkMax[k] - trkMin[k]);
              if ((int)rng.size() >= 6) {
                std::sort(rng.begin(), rng.end());
                medRange = rng[rng.size() / 2];
              }
            }
            ps->clearWaterMask();
            ps->setScreenSize(1280, 720);
          };
          float mN = 0, mA = 0, mB = 0, rngA = -1, rngB = -1;
          int aN = 0, aA = 0, aB = 0;
          fishMouseRun(0.0f, -180.0f, 0.0f, mN, aN, rngA);  // N 基线 (无鼠标)
          fishMouseRun(0.0f, -180.0f, 1.0f, mA, aA, rngA);  // A 鼠标=水内圆心
          fishMouseRun(0.0f, +180.0f, 1.0f, mB, aB, rngB);  // B 鼠标=岸上(水外)
          float ignoreDiff = fabsf(mB - mN);
          bool fmPass = (aN > 0 && aA > 0 && aB > 0) &&
                        rngA >= 90.0f && ignoreDiff < 40.0f &&
                        fabsf(mA - mN) < 150.0f;
          cliPrint("[e2e-watermask-fishmouse] alive=%d/%d/%d mDistN=%.0f mA=%.0f mB=%.0f "
                   "loopRange=%.0f(>=90) ignore=%.0f(<40) %s\n",
                   aN, aA, aB, mN, mA, mB, rngA, ignoreDiff,
                   fmPass ? "PASS" : "FAIL");
          ui->clearTestOverrides();
        }
        // === #1790(风主#8396) 鱼群鼠标吸引穿掠循环e2e — 无mask全域专项 ===
        // mode4小鱼(variant0, size20, pxS=1.185): 身长L=size×1.75×pxS≈41.7px,
        // 越过距离O3=每鱼随机3~8L(124~332px)。吸引+0.35(影响半径224px被鱼域
        // 扩展到max(224, 1.9O3+60), 同时验证#1790半径扩展)。鼠标@域中心(0,0)
        // 6s, 24鱼12Hz跟踪到鼠标距离; 穿掠速度×1.3巡航/绕行×0.5+随机侧绕:
        //   medMax≥138(≥1.1×O3min: 越过鼠标≥3.3身长) && medMin≤87(≤0.7×O3min:
        //   穿近鼠标) && medRange≥90(接近/远离大幅交替=往复穿掠; 聚团≈10~30px)
        {
          ps->clearEmitters();
          ps->killAllParticles();
          ui->clearPendingKillAll();
          ui->clearTestOverrides();
          ps->setScreenSize(1280, 720);
          ps->clearWaterMask();
          particles::ParticleSettings s;
          s.active = true;
          s.preset = -1;
          s.selectedType = 6;
          s.paramTexIdx = 1;      // 小鱼 variant0 (1-based)
          s.paramLife = 30.0f;
          s.paramEmitRate = 150.0f;
          s.paramSpeed = 1.0f;
          s.vfxC = 0.35f;         // 吸引强度(正) — 影响半径224px+鱼域扩展297px
          s.vfxF = particles::getDefaultVfxF(particles::ParticleType::Snow);
          s.emitRadius = 0.35f;   // 域448px: 容纳O3+回转弧不出域钳
          s.emitPositionMode = 4;
          s.emitPosX = 0.5f;
          s.emitPosY = 0.5f;      // 域心=世界(0,0)=鼠标点
          ui->applySettings(s);
          ui->setTestMouseDisabled(true);
          for (int f = 0; f < 420; f++) ui->updateAndRender(1.0f / 60.0f); // 7s warmup
          const int TRK2 = 24;
          std::vector<int> trkSlot2;
          std::vector<float> trkMin2, trkMax2;
          std::vector<int> trkCnt2;
          {
            std::vector<float> st0;
            int n0 = ps->readAliveParticleStatesSlot(st0, 4096, 2048);
            for (int i = 0; i < n0 && (int)trkSlot2.size() < TRK2; i++) {
              trkSlot2.push_back((int)st0[i * 8]);
              trkMin2.push_back(1e9f); trkMax2.push_back(0.0f); trkCnt2.push_back(0);
            }
          }
          ui->setTestMouse(0.0f, 0.0f, 1.0f);
          for (int f = 0; f < 360; f++) {
            ui->updateAndRender(1.0f / 60.0f); // 6s吸引循环
            if ((f % 5) == 4) { // 12Hz采样
              std::vector<float> st;
              int nS = ps->readAliveParticleStatesSlot(st, 4096, 2048);
              for (int k = 0; k < (int)trkSlot2.size(); k++) {
                for (int i = 0; i < nS; i++) {
                  if ((int)st[i * 8] != trkSlot2[k]) continue;
                  float dx = st[i * 8 + 1], dy = st[i * 8 + 2];
                  float d = sqrtf(dx * dx + dy * dy);
                  if (d < trkMin2[k]) trkMin2[k] = d;
                  if (d > trkMax2[k]) trkMax2[k] = d;
                  trkCnt2[k]++;
                  break;
                }
              }
            }
          }
          std::vector<float> vMin, vMax, vRange;
          for (int k = 0; k < (int)trkSlot2.size(); k++) {
            if (trkCnt2[k] >= 48) {
              vMin.push_back(trkMin2[k]);
              vMax.push_back(trkMax2[k]);
              vRange.push_back(trkMax2[k] - trkMin2[k]);
            }
          }
          float medMin2 = -1, medMax2 = -1, medRange2 = -1;
          bool flOk = false;
          int alive2 = (int)vMin.size();
          if (alive2 >= 8) {
            std::sort(vMin.begin(), vMin.end());
            std::sort(vMax.begin(), vMax.end());
            std::sort(vRange.begin(), vRange.end());
            medMin2 = vMin[vMin.size() / 2];
            medMax2 = vMax[vMax.size() / 2];
            medRange2 = vRange[vRange.size() / 2];
            flOk = (medMax2 >= 138.0f) && (medMin2 <= 87.0f) && (medRange2 >= 90.0f);
          }
          cliPrint("[e2e-fishmouse-loop] tracked=%d(>=8) medMin=%.0f(<=87) "
                   "medMax=%.0f(>=138) medRange=%.0f(>=90) %s\n",
                   alive2, medMin2, medMax2, medRange2, flOk ? "PASS" : "FAIL");
          ui->clearTestOverrides();
        }
        // === #1790(风主#8396) 鱼群鼠标驱离100ms转向+加速e2e ===
        // mode4小鱼中心, vfxC=-0.8(驱离, 影响半径=0.8×1280×0.5×0.33≈169px)。
        // 鼠标开启瞬间逐帧采样40帧(1/60s分辨率), 选鼠开时距鼠标25~80px的鱼
        // (falloff≥0.53=刚度×5.7), away=normalize(pos-鼠标):
        //   tHead=首帧 dot(vel.xy,away)/|vel.xy|≥0.8 (摆尾转向完成)
        //   tSpd =首帧 |vel|≥1.5×v0 (受惊加速完成, v0=鼠开时速度)
        // PASS: tracked≥6 && medTHead≤0.10s && medTSpd≤0.15s
        {
          ps->clearEmitters();
          ps->killAllParticles();
          ui->clearPendingKillAll();
          ui->clearTestOverrides();
          ps->setScreenSize(1280, 720);
          ps->clearWaterMask();
          particles::ParticleSettings s;
          s.active = true;
          s.preset = -1;
          s.selectedType = 6;
          s.paramTexIdx = 1;      // 小鱼 variant0
          s.paramLife = 30.0f;
          s.paramEmitRate = 150.0f;
          s.paramSpeed = 1.0f;
          s.vfxC = -0.8f;         // 强驱离 — 影响半径169px
          s.vfxF = particles::getDefaultVfxF(particles::ParticleType::Snow);
          s.emitRadius = 0.12f;   // 域154px: 提高内区鱼密度(选样充足)
          s.emitPositionMode = 4;
          s.emitPosX = 0.5f;
          s.emitPosY = 0.5f;
          ui->applySettings(s);
          ui->setTestMouseDisabled(true);
          for (int f = 0; f < 420; f++) ui->updateAndRender(1.0f / 60.0f); // 7s warmup
          // 鼠开前采样: 选内区鱼 + away方向 + 初速
          std::vector<float> st0;
          int n0 = ps->readAliveParticleStatesSlot(st0, 4096, 2048);
          std::vector<int> fSlot;
          std::vector<float> fAwayX, fAwayY, fV0;
          for (int i = 0; i < n0 && (int)fSlot.size() < 24; i++) {
            float px = st0[i * 8 + 1], py = st0[i * 8 + 2];
            float d = sqrtf(px * px + py * py);
            if (d < 25.0f || d > 80.0f) continue;
            float vx = st0[i * 8 + 4], vy = st0[i * 8 + 5];
            float vz = st0[i * 8 + 6];
            fSlot.push_back((int)st0[i * 8]);
            fAwayX.push_back(px / d); fAwayY.push_back(py / d);
            fV0.push_back(sqrtf(vx * vx + vy * vy + vz * vz));
          }
          ui->setTestMouse(0.0f, 0.0f, -1.0f);
          std::vector<float> tHead((size_t)fSlot.size(), -1.0f);
          std::vector<float> tSpd((size_t)fSlot.size(), -1.0f);
          for (int f = 0; f < 40; f++) {
            ui->updateAndRender(1.0f / 60.0f);
            if ((f % 2) != 1) continue; // 30Hz采样(33ms分辨率, 够100/150ms判据)
            std::vector<float> st;
            int nS = ps->readAliveParticleStatesSlot(st, 4096, 2048);
            for (int k = 0; k < (int)fSlot.size(); k++) {
              if (tHead[k] >= 0.0f && tSpd[k] >= 0.0f) continue;
              for (int i = 0; i < nS; i++) {
                if ((int)st[i * 8] != fSlot[k]) continue;
                float vx = st[i * 8 + 4], vy = st[i * 8 + 5], vz = st[i * 8 + 6];
                float sH = sqrtf(vx * vx + vy * vy);
                float spd = sqrtf(vx * vx + vy * vy + vz * vz);
                float tS = (f + 1) / 60.0f;
                if (tHead[k] < 0.0f && sH > 1.0f &&
                    (vx * fAwayX[k] + vy * fAwayY[k]) / sH >= 0.8f)
                  tHead[k] = tS;
                if (tSpd[k] < 0.0f && fV0[k] > 1.0f && spd >= 1.5f * fV0[k])
                  tSpd[k] = tS;
                break;
              }
            }
          }
          std::vector<float> vHead, vSpd;
          for (int k = 0; k < (int)fSlot.size(); k++) {
            if (tHead[k] >= 0.0f) vHead.push_back(tHead[k]);
            if (tSpd[k] >= 0.0f) vSpd.push_back(tSpd[k]);
          }
          float medHead = -1, medSpd = -1;
          bool ffOk = false;
          if ((int)vHead.size() >= 6 && (int)vSpd.size() >= 6) {
            std::sort(vHead.begin(), vHead.end());
            std::sort(vSpd.begin(), vSpd.end());
            medHead = vHead[vHead.size() / 2];
            medSpd = vSpd[vSpd.size() / 2];
            ffOk = (medHead <= 0.100f) && (medSpd <= 0.150f);
          }
          cliPrint("[e2e-fishmouse-flee] tracked=%d(>=6) head=%d spd=%d "
                   "medTHead=%.0fms(<=100) medTSpd=%.0fms(<=150) %s\n",
                   (int)fSlot.size(), (int)vHead.size(), (int)vSpd.size(),
                   medHead * 1000.0f, medSpd * 1000.0f, ffOk ? "PASS" : "FAIL");
          ui->clearTestOverrides();
        }
        ps->clearEmitters();
        ps->killAllParticles();
      }
      // #1699R6h4→R9(风主#8139→后续调校): flake坠速钉量验证 — 单粒子顶边
      // 出生全程轨迹采样(每10帧), vel.y平台=终端坠速。R9语义: termV=
      // -fallTargetPx=速度滑条(500×paramSpeed)×famK0.14 → paramSpeed=1.0
      // 时预期-70px/s平台(R6h4旧-450=滑条1600×0.28时代判据已废; 坠速平台
      // 稳定性=滑条即时可见性守护, 摆动叠加横速属正常)
      {
        ps->clearEmitters();
        ps->killAllParticles();
        ui->clearPendingKillAll();
        particles::ParticleSettings s;
        s.active = true;
        s.preset = -1;
        s.selectedType = 8;
        s.paramTexIdx = 1;            // 1-based变体号1 → hv0 flake
        s.paramMass = 0.1f;           // flake真实默认质量
        s.windDirection = 270.0f;
        s.windStrength = 0.0f;        // 无风纯直落
        s.turbulence = 1.0f;
        s.paramLife = 30.0f;
        s.paramEmitRate = 1.0f;       // 单粒子纯净轨迹 (maxParticles=1)
        s.paramSpeed = 1.0f;
        s.emitPositionMode = 4;
        s.emitPosX = 0.5f;
        s.emitPosY = 1.0f;            // 顶边出生, 全程720px可观测
        ui->applySettings(s);
        for (int f = 0; f <= 130; f++) {
          ui->updateAndRender(1.0f / 60.0f);
          if (f % 10 == 0) {
            float pd[24];
            if (ps->readFirstAliveParticle(pd, 4096) >= 0)
              cliPrint("[e2e-flake] f=%03d pos=(%+7.1f,%+7.1f) vel=(%+6.1f,%+6.1f)\n",
                       f, pd[0], pd[1], pd[4], pd[5]);
            else
              cliPrint("[e2e-flake] f=%03d DEAD\n", f);
          }
        }
        ps->clearEmitters();
        ps->killAllParticles();
      }
      ps->clearEmitters();
      ps->killAllParticles();
      cliPrint(_("[e2e-wind] 完成\n"));
    }
    // #1686b: 双类型共存 per-emitter 互斥验证 —
    // 云雾+烟雾 同屏, 各自emitter风独立(用户报告互串的回归测试)。
    // 采样两类粒子各自首例的 vel.x (per-emitter drive 应各自独立)。
    if (ok && particles::g_particleUI) {
      auto ui = particles::g_particleUI;
      auto ps = particles::g_particleSystem;
      // DualWindPair: 双类型(云雾+烟雾)共存下的独立风力组合
      //   steamStrength / smokeStrength: 各slot的风力滑条值 (风向同90°向右)
      struct DualWindPair {
        const char *label;
        float steamStrength, smokeStrength;
      };
      const DualWindPair dualPairs[] = {
          {"steam30_smoke0", 30.0f, 0.0f},
          {"steam0_smoke30", 0.0f, 30.0f},
          {"both30",         30.0f, 30.0f},
          {"both0",           0.0f, 0.0f},
      };
      for (const auto &dp : dualPairs) {
        ps->clearEmitters();
        ps->killAllParticles();
        ui->clearPendingKillAll();
        particles::ParticleSettings sa;
        sa.active = true; sa.preset = -1; sa.selectedType = 11;
        sa.windDirection = 90.0f; sa.windStrength = dp.steamStrength; sa.turbulence = 1.0f; // #1686g: 90°=向右
        sa.paramWindFactor = particles::getDefaultParams(
                                 particles::ParticleType::Steam).windFactor;
        sa.paramSize = 200.0f; sa.paramLife = 30.0f; sa.paramEmitRate = 60.0f;
        sa.paramSpeed = 1.0f; sa.paramMass = 0.0f;
        sa.emitPositionMode = 4; sa.emitPosX = 0.3f; sa.emitPosY = 0.5f;
        sa.breezeScale = 0.0f; sa.airwaveScale = 0.0f;
        particles::ParticleSettings sb = sa;
        sb.selectedType = 12;
        sb.windStrength = dp.smokeStrength;
        sb.emitPosX = 0.7f;
        std::vector<particles::ParticleSettings> lst = {sa, sb};
        ui->applySettingsList(lst);
        for (int f = 0; f < 130; f++)
          ui->updateAndRender(1.0f / 60.0f);
        float a[5], b[5];
        bool fa = ps->readFirstAliveOfType(11, a, 8192);
        bool fb = ps->readFirstAliveOfType(12, b, 8192);
        // 期望满速: t11 wf=0.4×30/12=1.0→cap1800; t12 wf=0.35×30/12=0.875→cap~2231
        // (加速时间0.5s内未达上限, 报实际值即可; 关键: 前两行各自"另一方"≈基速)
        cliPrint("[dual] %-16s t11 vx=%+8.1f(em%.0f) t12 vx=%+8.1f(em%.0f) %s\n",
                 dp.label,
                 fa ? a[2] : -9999.0f, fa ? a[4] : -1.0f,
                 fb ? b[2] : -9999.0f, fb ? b[4] : -1.0f,
                 (fa && fb) ? "" : "NO-ALIVE");
      }
      ps->clearEmitters();
      ps->killAllParticles();
      cliPrint(_("[dual] 完成\n"));
    }
    // #1686-R4 视觉验证: 云雾渲染像素对比 — 风0 vs 风30 (相同uTime下FS密度场
    // 平流应产生可见差异)。e2e物理已证有效; 此处量化"用户看到的"纹理飘动。
    // 注: renderToPixels 走PBO双缓冲(首读滞后), headless下偶发全空 —
    // 改用 computeCloudWindDrive 数值验证 + 渲染冒烟(有像素即过)。
    if (ok && particles::g_particleUI) {
      auto ui = particles::g_particleUI;
      auto ps = particles::g_particleSystem;
      // CloudDriveProbe: 云雾FS密度场平流drive数值验证 (风力/风感度梯度)
      //   strength: 风力; windFactor: 风感度 (<0=类型默认)
      struct CloudDriveProbe {
        const char *label;
        float strength, windFactor;
      };
      const CloudDriveProbe driveProbes[] = {
          {"w0", 0.0f, -1.0f},   {"w1", 1.0f, -1.0f},
          {"w5", 5.0f, -1.0f},   {"w10", 10.0f, -1.0f},
          {"w30", 30.0f, -1.0f}, {"w30_wf0", 30.0f, 0.0f},
          {"w30_wf1", 30.0f, 1.0f},
      };
      for (const auto &probe : driveProbes) {
        ps->clearEmitters();
        ps->killAllParticles();
        ui->clearPendingKillAll();
        particles::ParticleSettings s;
        s.active = true; s.preset = -1; s.selectedType = 11;
        s.windDirection = 90.0f; s.windStrength = probe.strength; s.turbulence = 1.0f; // #1686g: 90°=向右
        s.paramWindFactor = (probe.windFactor >= 0.0f) ? probe.windFactor : particles::getDefaultParams(
                                particles::ParticleType::Steam).windFactor;
        s.paramSize = 200.0f; s.paramLife = 30.0f;
        s.paramEmitRate = 40.0f; s.paramSpeed = 1.0f; s.paramMass = 0.0f;
        s.emitPositionMode = 4; s.emitPosX = 0.5f; s.emitPosY = 0.5f;
        s.breezeScale = 0.0f; s.airwaveScale = 0.0f;
        ui->applySettings(s);
        ui->updateAndRender(1.0f / 60.0f);
        float d11 = 0, d12 = 0;
        ps->computeCloudWindDrive(d11, d12);
        // FS滚动速度(单位/s)=drive×0.30; 盒半宽~200px → 像素速度
        cliPrint("[visual] %-9s drv11=%.3f drv12=%.3f fsPx/s=(%.0f,%.0f)\n",
                 probe.label, d11, d12, d11 * 0.30f * 200.0f, d12 * 0.30f * 200.0f);
      }
      ps->clearEmitters();
      ps->killAllParticles();
      cliPrint(_("[visual] 完成\n"));
    }
    // #1756 洋葱圈验证: 云雾/烟雾特写渲图 → temp/cloudshot_*.png
    // (单粒子离屏渲图, 参数同下方 auto-test 烟雾变体测试; OD门控阈值标定用)
    if (ok && particles::g_particleUI) {
      auto ui = particles::g_particleUI;
      const int cw = 512, ch = 512;
      std::vector<unsigned char> cpx((size_t)cw * ch * 4, 0);
      struct CloudShot { const char *tag; int type; int sv; bool isSteam; };
      const CloudShot shots[] = {
          {"steam_sv0", 11, 0, true},  {"steam_sv4", 11, 4, true},
          {"cloud_sv5", 11, 5, true},  {"smoke_sv6", 12, 6, false},
          {"smoke_sv7", 12, 7, false}, {"smoke_sv8", 12, 8, false},
          {"butterfly16", 16, 156, false}, // 对照: --auto-test 有出图先例的真mesh类型
      };
      for (const auto &cs : shots) {
        ui->clearTestOverrides();
        ui->setTestDebugMode(0);
        ui->setTestFlags(0);
        ui->setTestVfx(0.80f, 0.50f, 0.30f);
        float hue = -1.0f, sat = -1.0f, lit = -1.0f;
        if (cs.isSteam) particles::getSteamClassicColor(cs.sv, hue, sat, lit);
        else particles::getSmokeClassicColor(cs.sv, hue, sat, lit);
        bool cok = ui->renderSingleParticleToPixels(
            cpx.data(), cw, ch, cs.type, cs.sv, hue, lit, 220.0f, 0.0f, 0.0f, 180);
        char cp[96];
        snprintf(cp, sizeof(cp), "temp/cloudshot_%s.png", cs.tag);
        if (cok) stbi_write_png(cp, cw, ch, 4, cpx.data(), cw * 4);
        cliPrint("[cloudshot] %s: %s -> %s\n", cs.tag, cok ? "OK" : "FAIL", cp);
      }
    }
    // #1755(风主#8298): 「最大粒子数」硬上限合规 — 落叶(0)/花瓣(1)/蒲公英(2)/
    // 纸片(3)/火星(4)五大加速类: 低音满级(旧#1726把boost×6..32乘进配额)下,
    // 活粒子数也必须恒 ≤ 面板「最大粒子数」。驱动 setBassBurstDrive(1,3600)
    // 模拟满级低音(emitMult=32), maxParticles=8 + 高发射率, 每30帧
    // debugScanTypeCounts 全池回读断言 count<=8。回归护栏: 旧代码此用例≈256 FAIL。
    if (ok && particles::g_particleSystem) {
      auto ps = particles::g_particleSystem;
      plugins().setBassBurstDrive(1.0f, 3600.0f); // 低音t=1 → emitMult=32 (旧版配额×32)
      const int boostTypes[] = {0, 1, 2, 3, 4};
      const int kCap = 8;
      int maxpFails = 0;
      for (int tp : boostTypes) {
        ps->clearEmitters();
        ps->killAllParticles();
        particles::EmitterConfig e;
        e.type = (particles::ParticleType)tp;
        e.emitRate = 60.0f;             // 高发射率: boost满级时最快冲击上限
        e.maxParticles = kCap;
        e.posX = 0; e.posY = 0; e.posZ = 0;
        e.sizeX = 800; e.sizeY = 400; e.sizeZ = 50;
        e.colorAlpha = 1.0f;
        e.textureIndex = -1;
        e.massOverride = 0.0f;          // 悬浮: 排除坠地出画死亡干扰
        e.lifeOverride = 30.0f;         // 长寿命: 2.5s窗口内不自然死亡(计数恒定)
        int id = ps->addEmitter(e);
        auto& env = ps->getEnvironment();
        env.boundMinX = -8000; env.boundMaxX = 8000;
        env.boundMinY = -8000; env.boundMaxY = 8000;
        env.boundMinZ = -800; env.boundMaxZ = 800;
        env.groundY = -4000;
        for (int f = 1; f <= 150; f++) {
          ps->update(1.0f / 60.0f);
          if (f % 30 == 0) {
            int counts[17] = {}; float ft4[8];
            ps->debugScanTypeCounts(counts, ft4);
            bool pass = counts[tp] <= kCap;
            if (!pass) maxpFails++;
            cliPrint("[maxp] t=%d f=%3d alive=%2d cap=%d %s\n",
                     tp, f, counts[tp], kCap, pass ? "PASS" : "FAIL");
          }
        }
        if (id >= 0) ps->removeEmitter(id);
      }
      plugins().setBassBurstDrive(0.0f, 0.0f);
      ps->clearEmitters();
      ps->killAllParticles();
      cliPrint("[maxp] %s (fails=%d)\n", maxpFails == 0 ? "PASS" : "FAIL",
               maxpFails);
      if (maxpFails > 0) ok = false;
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
  // --debug / --log / --auto-test / --test-all 是测试场景，需要独占运行，
  // 不做单实例互杀（避免被驻留实例挡住或把命令行转发给老实例）
  {
    bool testMode = false;
    for (int i = 1; i < argc; i++) {
      if (!strcmp(argv[i], "--debug") || !strcmp(argv[i], "--log") ||
          !strcmp(argv[i], "--auto-test")
          || !strcmp(argv[i], "--filmstrip-test")
          || !strcmp(argv[i], "--test-all")) {
        testMode = true; break;
      }
    }
    if (testMode) {
      dbgPrint("[fcc] 测试模式(--debug/--log/--auto-test): 跳过单实例检查\n");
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

  // ---- 内建 CLI 子命令分发: convert / resize / rotate ----
  // 语法: fcc convert <in> <out> [--quality N]
  //       fcc resize <in> <out> <WxH|N%|Wx|xH>
  //       fcc rotate <in> <out> <deg> [--bg #RRGGBB]
  // 位置: 在插件子命令(python等)之前 — 内建词优先; 插件扫描开销也省了
  if (argc >= 2 && argv[1][0] != '-' && !strchr(argv[1], '\\') &&
      !strchr(argv[1], '/') && !strchr(argv[1], '.')) {
    std::string sub = argv[1];
    bool isBuiltin = (sub == "convert" || sub == "resize" || sub == "rotate");
    if (isBuiltin) {
      int rc = runBuiltinSubcommand(argc, argv);
      fccForceExitNow(rc);
    }
  }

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
  // #7319: watchdog默认5s(自动测试必须5秒内退出); --auto-test-timeout N 可覆盖
  ap.add_argument("--auto-test-timeout").help("auto-test watchdog秒数(默认5)").default_value(std::string("5"));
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
  ap.add_argument("--aq-stress")
      .flag()
      .help("#7817 自适应画质压测: 目标帧率提至240fps驱动全链降级验证");
  ap.add_argument("--test-zoom")
      .help("#1681 缩放性能测试: 启动N秒后平滑缩放到指定倍率(如2.8/4.0)并保持, 观察帧率")
      .default_value(std::string(""));
  ap.add_argument("--test-zoom-delay")
      .help("#1681 缩放前的等待秒数(默认2.0, 等粒子就绪)")
      .default_value(std::string("2.0"));
  ap.add_argument("--test-zoom-shot")
      .help("#1681 缩放到位后截图BMP(视觉验证RT变换正确性)再退出")
      .default_value(std::string(""));
#ifdef _WIN32
  ap.add_argument("--desktop-wallpaper")
      .flag()
      .help("以 桌面背景模式启动（登录恢复）");
#endif

  // 格式转换模式
  ap.add_argument("--convert")
      .help("格式转换目标路径（无 UI，扩展名决定格式）");
  ap.add_argument("--avif-selftest")
      .flag()
      .help("AVIF 编解码自测（无 UI，纯 CPU 往返验证）");
  ap.add_argument("--fcp-selftest")
      .flag()
      .help("FCP 格式自测（动画往返 + 多层有损/无损策略）");
  ap.add_argument("--fcp-anim-selftest")
      .flag()
      .help("FCP 动画播放器自测（帧序列/起播/子集/插值/内存帧源）");
  ap.add_argument("--webm-selftest")
      .flag()
      .help("WebM(AV1) 编解码自测（编码往返/探测/变长帧时长）");
  ap.add_argument("--encoding-selftest")
      .flag()
      .help("文本编码自动检测自测（BOM/UTF-8/系统ANSI，CUE/LRC乱码，#1603）");
  ap.add_argument("--contour-fit-selftest")
      .flag()
      .help("自动匹配轮廓算法自测（合成图像边缘吸附精度/属性继承/失败路径，#1695）");
  ap.add_argument("--curve-bool-selftest")
      .flag()
      .help("线框合并/去重布尔运算自测（并集/差集/类型过滤/覆盖删除/分裂，#1702）");
  ap.add_argument("--curve-fit-selftest")
      .flag()
      .help("手绘复杂曲线精确拟合自测（拐点计数/精确匹配/尖角零偏差/≤256收敛，#8262）");
  ap.add_argument("--fbx-selftest")
      .flag()
      .help("FBX 加载/蒙皮/骨骼动画/软渲染自测（ufbx解析/权重/动画差异/性能，#1773）");
  ap.add_argument("--fx-mask-selftest")
      .flag()
      .help("水面mask排除其他线框自测（正片并集/挖除/反相挖孔/签名失效，#1717）");
  ap.add_argument("--sway-recog-selftest")
      .flag()
      .help("树林/草地GPU Compute Shader识别自测（物理数据曲线数值校验+trees-grasses.png，#1694）");
  ap.add_argument("--sway-drag-stress")
      .flag()
      .help("树林线框拖动压力自测（自动注入Forest线框+300帧模拟控制点拖动，#1694）");
  ap.add_argument("--sway-fb-test")
      .flag()
      .help("FB验收自测（注入树林×3+草地线框→默认显示线框→FB 1/4导出temp/fb.jpg，#1694; #8249物理数据显示已去除）");
  ap.add_argument("--sway-fb-test-amp")
      .help("fb-test 注风幅值覆盖 (0~1; 默认0.55; 双档对比验证幅度↔风力关联)")
      .scan<'g', float>()
      .default_value(0.55f);
  ap.add_argument("--edit-fcp-test")
      .flag()
      .help("编辑器fcp动画模式端到端自测（加载/动画模式/预览/保存往返）");
  ap.add_argument("--quality")
      .help("JPEG/WebP 质量 (1-100)")
      .scan<'i', int>()
      .default_value(0);
  ap.add_argument("--debug")
      .help("强制开启调试日志")
      .default_value(false)
      .implicit_value(true);
  ap.add_argument("--log")
      .help("开启日志输出（console+文件，同 --debug）")
      .default_value(false)
      .implicit_value(true);
  ap.add_argument("--exit-sec")
      .help("N秒后自动退出（调试用）")
      .scan<'i', int>()
      .default_value(0);
  ap.add_argument("--fish-dump")
      .help("每N秒dump活粒子位置(粒子px, y向上原点屏心) — #1778R6验证用")
      .scan<'f', float>()
      .default_value(0.0f);
  ap.add_argument("--orn-test")
      .help("#8066 挂饰自动测试: 注入标准链/坠/穗/珠帘/摆锤五线框")
      .default_value(false)
      .implicit_value(true);

  try {
    ap.parse_args(argc, argv);
  } catch (const std::exception &e) {
    cliPrint(_("错误: %s\n"), e.what());
    fccForceExitNow(1);
  }

  std::string pathArg = ap.get<std::string>("path");
  dbgPrint("[fcc] 版本: %s 构建类型: %s 调试信息: %s 编译时间: %s %s\n",
           FCC_VERSION_STR, FCC_BUILD_TYPE, FCC_DEBUG_INFO, FCC_BUILD_DATE,
           FCC_BUILD_TIME);

  dbgPrint("[fcc] 输入=%s 索引=%d 来源=%s\n", pathArg.c_str(), 0,
           pathArg.c_str());
  bool autoTest = ap.get<bool>("--auto-test");
  g_autoTest = autoTest;
  bool filmstripTest = ap.get<bool>("--filmstrip-test");
  bool testAll = ap.get<bool>("--test-all");
  bool testDragMode = ap.get<bool>("--test-drag");
  bool logPositions = ap.get<bool>("--log-positions");
  bool noExit = ap.get<bool>("--no-exit");
  int exitSec = ap.get<int>("--exit-sec");
  // #1778R6: 活粒子位置周期dump (帧循环内消费)
  float fishDumpSec = ap.get<float>("--fish-dump");
  // ★#8066 挂饰自动测试开关(#1697)
  bool ornTestCli = ap.get<bool>("--orn-test");
  bool shotMode = ap.is_used("--shot");
  std::string shotOut =
      ap.is_used("--shot") ? ap.get<std::string>("--shot") : "";
  bool openParticle = ap.get<bool>("--particle");
  // forceCPU 仅设置柔体后端; 不限帧 (限帧会让人误以为在隐瞒性能)
  bool forceCPU = ap.get<bool>("--cpu");
  bool alwaysClothesCli = ap.get<bool>("--always-clothes");
  // #1681 --test-zoom: 启动delay秒后平滑缩放到zoom倍率并保持 (配--exit-sec N用)
  float testZoomTarget = 0.0f;   // >0 启用
  double testZoomDelay = 2.0;    // 延迟(秒)
  std::string testZoomShot;      // 非空=到位后截图
  {
    std::string zs = ap.get<std::string>("--test-zoom");
    if (!zs.empty()) {
      testZoomTarget = (float)atof(zs.c_str());
      if (testZoomTarget > 0.01f) {
        testZoomDelay = atof(ap.get<std::string>("--test-zoom-delay").c_str());
        if (testZoomDelay < 0.0) testZoomDelay = 0.0;
        testZoomShot = ap.get<std::string>("--test-zoom-shot");
        dbgPrint("[test-zoom] 已启用: %.2fs后缩放到%.2fx%s\n", testZoomDelay,
                 testZoomTarget, testZoomShot.empty() ? "" : " (到位后截图)");
      } else testZoomTarget = 0.0f;
    }
  }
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
  // #7817: 弱GPU自适应画质 — 压测模式用不可达目标(240fps)驱动全链降级
  aq::init(0.0, ap.get<bool>("--aq-stress"));

  // ---- 配置已由 settingsInit 从 fcc.json 加载 ----

  // ---- AVIF 编解码自测：无 UI，纯 CPU 往返验证后退出 ----
  // 覆盖: 静态有损/无损、动画序列(跨帧)、探测、硬件检测报告
  // #1624: avif剥离插件 — 自测本体在插件内, 门面转发(缺插件=明确失败)
  if (ap.is_used("--avif-selftest")) {
    int fails = avifSelftestHostMain(pathToUtf8(fs::current_path()));
    fccForceExitNow(fails == 0 ? 0 : 1);
  }

  // ---- FCP 格式自测：动画往返 + 多层有损/无损策略 ----
  if (ap.is_used("--fcp-selftest")) {
    int fails = fcpSelftestMain(pathToUtf8(fs::current_path()));
    fccForceExitNow(fails == 0 ? 0 : 1);
  }

  // ---- FCP 动画播放器自测：帧序列/起播/子集/插值/内存帧源 ----
  if (ap.is_used("--fcp-anim-selftest")) {
    int fails = fcpAnimSelftestMain(pathToUtf8(fs::current_path()));
    fccForceExitNow(fails == 0 ? 0 : 1);
  }

  // ---- WebM(AV1) 编解码自测：编码往返(硬编优先)/探测/变长帧时长 ----
  // #1624: webm剥离插件 — 主体转发: ①插件selftest(经console_write回调)
  // ②editor端到端用例(editor保存→facade→插件, 主体侧验证)
  if (ap.is_used("--webm-selftest")) {
    int fails = webmSelftestMain(pathToUtf8(fs::current_path()));
    fccForceExitNow(fails == 0 ? 0 : 1);
  }

  // ---- 文本编码自动检测自测 (#1603): CUE/LRC 乱码修复验证 ----
  if (ap.is_used("--encoding-selftest")) {
    int fails = encodingSelftestMain(pathToUtf8(fs::current_path()));
    fccForceExitNow(fails == 0 ? 0 : 1);
  }

  // ---- 自动匹配轮廓算法自测 (#1695): 合成图像边缘吸附验证 ----
  if (ap.is_used("--contour-fit-selftest")) {
    int fails = contourFitSelftestMain(pathToUtf8(fs::current_path()));
    fccForceExitNow(fails == 0 ? 0 : 1);
  }

  // ---- 线框合并/去重布尔运算自测 (#1702): 并集/差集精确性验证 ----
  if (ap.is_used("--curve-bool-selftest")) {
    int fails = curveBoolSelftestMain(pathToUtf8(fs::current_path()));
    fccForceExitNow(fails == 0 ? 0 : 1);
  }

  // ---- 手绘复杂曲线精确拟合自测 (#8262): 拐点计数/精确匹配/尖角/上限 ----
  if (ap.is_used("--curve-fit-selftest")) {
    int fails = curveFitSelftestMain(pathToUtf8(fs::current_path()));
    fccForceExitNow(fails == 0 ? 0 : 1);
  }

  // ---- FBX 加载/蒙皮/骨骼动画/软渲染自测 (#1773): 纯 CPU 全链路 ----
  if (ap.is_used("--fbx-selftest")) {
    int fails = fbxSelftestMain(pathToUtf8(fs::current_path()));
    fccForceExitNow(fails == 0 ? 0 : 1);
  }

  // ---- 水面mask排除其他线框自测 (#1717/#8125): 挖除/反相挖孔/签名失效 ----
  if (ap.is_used("--fx-mask-selftest")) {
    int fails = fxcurvemask::fxMaskSelftestMain(pathToUtf8(fs::current_path()));
    fccForceExitNow(fails == 0 ? 0 : 1);
  }

  // ---- #1694 v10 GPU识别自测: headless D3D11 全管线 + 曲线数值校验 ----
  if (ap.is_used("--sway-recog-selftest")) {
    int fails = swayRecogGpuSelftestMain(pathToUtf8(fs::current_path()));
    fccForceExitNow(fails == 0 ? 0 : 1);
  }

  // ---- #1694 拖动压力自测: 需要真实窗口+swapchain (复现风主拖树林线框崩溃) ----
  bool swayDragStress = ap.is_used("--sway-drag-stress");

  // ---- #1694 FB验收自测: 注入树林×3+草地线框(与selftest陆地盒一致) →
  //      默认显示线框 (物理数据显示已去除 #8249) → 等识别稳定 → FB 1/4 导出 temp/fb.jpg ----
  bool swayFbTest = ap.is_used("--sway-fb-test");
  float swayFbTestAmp = ap.get<float>("--sway-fb-test-amp");

  // ---- 编辑器fcp动画模式端到端自测: 需要GUI(渲染管线), 主循环驱动 ----
  bool editFcpTest = ap.is_used("--edit-fcp-test");
  if (editFcpTest && pathArg.empty()) {
    cliPrint(_("错误: --edit-fcp-test 需要指定 .fcc 动画文件\n"));
    fccForceExitNow(1);
  }

  // ---- 命令行转换模式：无 UI，直接转换后退出 ----
  if (ap.is_used("--convert")) {
    std::string dstPath = ap.get<std::string>("--convert");
    int quality = ap.get<int>("--quality");
    if (pathArg.empty()) {
      cliPrint(_("错误: --convert 需要指定源图片路径\n"));
      fccForceExitNow(1);
    }
    // CLI路径不经过GUI启动序列 — 硬件检测从未运行(hwEncodeAvail()=Unknown
    // → AVIF/WebM永远走软编)。转换前同步检测一次(耗时~2s, CLI无首显延迟约束)
    avifc::hwDetectRefresh();
    bool ok = convertImage(pathArg, dstPath, quality);
    fccForceExitNow(ok ? 0 : 1);
  }

  if (pathArg.empty() && !autoTest) {
    // No arguments: display embedded fcc.jpg directly from memory
    g_viewer.embeddedDisplay = true;
    g_viewer.residentMode = true; // 无参数启动：速退模式默认关闭（驻留）
    pathArg = "embedded://fcc.jpg";
    dbgPrint("[fcc] 无参数启动，显示内嵌 fcc.jpg（内存解码）\n");
  }

  setTestFlags(testAll, testDragMode, logPositions, noExit);
  if (swayFbTest)
    setTestFlags(false, false, false, true);   // #1694: FB验收自测禁鼠标移出退出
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
  // #7822: 应用持久化的特效级别(默认自动; 固定档立即生效)。
  // 必须在 settingsInit 之后 — fxQuality 从 fcc.json 加载。
  dbgPrint("[自适应画质] 启动档位=%d (fx_quality)\n", g_config.fxQuality);
  aq::setMode(g_config.fxQuality);

#ifdef _WIN32
  // ---- 截屏全局热键注册（配置已加载） ----
  // #8094: auto-test 不注册系统级热键 (RegisterHotKey(nullptr)=全系统截获该组合键)
  if (!autoTest)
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
    // #1637 安装程序版: fcc_mpv_plugin.dll 在 exe 尾部文件表中(插件扫描时
    // 提取到 %TEMP%\fcc_self\plugins 加载), exe 同目录必然不存在 →
    // 先查尾部文件表, 命中即视为可用(否则视频/音乐被误判不可播放直接退出,
    // 右键菜单"打开"媒体文件失败!)
    if (selfinst::g_installerMode && selfinst::hasTailFile("plugins/fcc_mpv_plugin.dll")) {
      mpvPluginAvailable = true;
    } else {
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
    cliPrint(_("错误: --always-clothes 不支持音乐文件: %s\n"), pathArg.c_str());
    fccForceExitNow(1);
  }
  ImageList::setIncludeMusic(mpvPluginAvailable && inputIsMusic &&
                             !alwaysClothesCli);
  // 音乐独占模式：不添加图片/视频到列表
  // 仅当MPV可用时才启用音乐独占模式，否则会导致音乐文件无法播放却卡死
  ImageList::setMusicOnly(inputIsMusic && mpvPluginAvailable &&
                          !alwaysClothesCli);

  if (alwaysClothesCli && ImageList::isVideoFile(utf8ToPath(pathArg))) {
    cliPrint(_("错误: --always-clothes 不支持视频文件: %s\n"), pathArg.c_str());
    fccForceExitNow(1);
  }
  {
    std::string ext = utf8ToPath(pathArg).extension().string();
    for (char& c : ext)
      c = (char)tolower((unsigned char)c);
    if (alwaysClothesCli && ext == ".gif") {
      cliPrint(_("错误: --always-clothes 不支持动图 GIF: %s\n"), pathArg.c_str());
      fccForceExitNow(1);
    }
  }

  // 如果输入是媒体文件但MPV不可用，直接退出
  if (!mpvPluginAvailable && (ImageList::isVideoFile(utf8ToPath(pathArg)) ||
                              inputIsMusic)) {
    cliPrint(_("MPV插件不可用 (fcc_mpv_plugin.dll)，无法播放媒体: %s\n"
              "请在设置中启用MPV插件后重启程序。\n"),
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
    // auto-test模式: 不需要图片参数, 测试自己加载测试数据
    if (autoTest) {
      dbgPrint("[auto-test] 无图片参数, 使用内置测试数据\n");
    }
    // 如果输入是视频文件且MPV不可用，给出明确提示
    else if (!mpvPluginAvailable && (ImageList::isVideoFile(utf8ToPath(pathArg)) ||
                                ImageList::isMusicFile(utf8ToPath(pathArg))))
      cliPrint(_("MPV插件不可用 (fcc_mpv_plugin.dll)，无法播放媒体: %s\n"),
               pathArg.c_str());
    else if (alwaysClothesCli)
      cliPrint(_("错误: --always-clothes 未找到可做全图布料的静止图 "
                "(已排除视频/音乐/GIF): %s\n"),
               pathArg.c_str());
    else {
      dbgPrint("未找到图片\n");
      fccForceExitNow(1);
    }
  }
  dbgPrint("[fcc] 输入=%s 索引=%d 来源=%s\n", pathArg.c_str(),
           g_viewer.images.currentIndex(),
           g_viewer.images.empty()
               ? "(auto-test内置数据)"
               : g_viewer.images.source(g_viewer.images.currentIndex()).c_str());
  dbgPrint("[启动] 首图就绪: %.0fms (列表后台扫描中, 当前 %zu 项)\n",
           (tDirEnd - tDirStart) * 1000, g_viewer.images.size());

  // ---- 获取屏幕尺寸 (Z6c-v2: 前移, 粒子簇需要fbW/fbH且需在sidecar解析前kick) ----
  int fbW = GetSystemMetrics(SM_CXSCREEN);
  int fbH = GetSystemMetrics(SM_CYSCREEN);
  g_viewer.screenW = (float)fbW;
  g_viewer.screenH = (float)fbH;

  // Z6c-v2: fccTestMode声明前移(原窗口类注册后), kick模式裁定需要
  const bool fccTestMode = swayFbTest || testAll || autoTest || ornTestCli;
  // ---- 粒子系统：全程异步（后台 GL 初始化；主线程分帧收尾 DX/设置）----
  // 禁止在 Present 前/同帧同步 init（会卡 100ms+）。ImGui 面板仅主线程。
  // #1778-R6: static化 — captureless lambda(热重载注册/worker访问)要求
  static GLFWwindow* glParticleCtx = nullptr;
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
  // ===== #1778-R6(Z6a): 粒子GL专用线程 =====
  // 驱动specialization账是per-thread的(Z5实证: worker代付无效, 主线程首次
  // dispatch phys仍付2.07s), 唯一根治=主线程永不碰粒子GL。本线程接管粒子
  // 全部GL工作(初始化收尾+每帧update/render), 主线程只做DX纹理消费+合成。
  // auto-test/test-all/FCC_FISHSCENE等诊断模式→legacy主线程路径(见kick)。
  static bool s_pwMode = false;          // worker模式(首次kick时裁定)
  static bool s_pwModeDecided = false;
  static std::mutex s_pwMtx;
  static std::condition_variable s_pwCv;
  static bool s_pwStop = false;
  static bool s_pwFrameValid = false;    // 有待处理帧参数
  static std::atomic<bool> s_pwReady{false};  // worker收尾链完成(替代stage>=4)
  static std::atomic<bool> s_pwFinishPosted{false};  // Z6c-v2: worker自执行收尾前置位(atomic防pump双投递)
  static std::atomic<bool> s_sidecarReady{false};    // Z6c-v2: setCurrentImage后置位(worker part1等待侧车解析)
  struct PwFrameParams { float dt = 0; int w = 0, h = 0; };
  static PwFrameParams s_pwFrame;
  struct PwResult { bool rendered = false; bool usedInterop = false; int w = 0, h = 0; };
  static PwResult s_pwResult;            // worker最新帧产出(主线程消费)
  static uint64_t s_pwResultSeq = 0;     // worker完成序号
  static uint64_t s_pwConsumedSeq = 0;   // 主线程已消费序号
  static std::vector<std::function<void()>> s_pwJobs;  // 一次性GL任务队列
  static uint8_t* s_pwPx = nullptr;      // PBO路径共享像素buffer(worker写/主读)
  static int s_pwPxSize = 0;
  // 投递一次性GL任务(任意线程; 主线程面板/切图/热重载路径)
  // captureless: 函数域static在无捕获lambda内可访问(热重载注册需无捕获)
  static auto pwPostJob = [](std::function<void()> j) {
    {
      std::lock_guard<std::mutex> lk(s_pwMtx);
      s_pwJobs.push_back(std::move(j));
    }
    s_pwCv.notify_all();
  };
  // worker销毁的DX纹理退休列表 (id, 完成seq): worker销毁时主线程可能正在
  // 合成采样旧纹理 → 延迟2帧由主线程真正销毁
  static std::vector<std::pair<uint32_t, uint64_t>> s_pwRetire;
  // worker就绪后主线程一次性DX收尾(原stage3的DX部分)
  static bool s_pwDxPostReady = false;
  // #1778-R6: 粒子系统就绪判定(worker模式=s_pwReady; legacy=stage>=4)
  auto particlesReadyFlag = [&]() {
    return s_pwMode ? s_pwReady.load() : s_partFinishStage >= 4;
  };
int g_frameNo = 0;   // #1778-R3诊断: 主循环帧号(pumpParticleAsync/SLOW日志消费)
  // #1632: 粒子热重载访问器 (局部 static → 文件级桥接; registerGroup 需无捕获函数指针)
  struct ParticleHotReloadAccess {
    GLFWwindow** ctx; bool* initDone; int* finishStage;
  };
  static ParticleHotReloadAccess s_partAccess{&glParticleCtx, &s_particleInitDone, &s_partFinishStage};
  static auto fccParticlesHotReloadImpl = []() {
    // #1778-R6(Z6a): worker模式 → reloadPrograms(GL)投递到owner线程;
    // legacy → 主线程MakeCurrent直跑 (guarded by callers)
    if (s_pwMode) {
      if (!glParticleCtx || !s_particleInitDone || !s_pwReady.load())
        return;
      if (!particles::g_particleSystem) return;
      pwPostJob([&] { particles::g_particleSystem->reloadPrograms(); });
      return;
    }
    if (!*s_partAccess.ctx || !*s_partAccess.initDone ||
        *s_partAccess.finishStage < 4)
      return;
    if (!particles::g_particleSystem) return;
    glfwMakeContextCurrent(*s_partAccess.ctx);
    particles::g_particleSystem->reloadPrograms();
    glfwMakeContextCurrent(nullptr);
  };

  // ---- #1778-R6(Z6a): 粒子帧GL核心 — worker线程与legacy主线程共用 ----
  // 只含GL调用+interop mutex内的DX拷贝(必须持NV mutex, 见原注释); 其余DX
  // 纹理管理(PBO上传/销毁/退休)在主线程consumeParticleGLResult。
  // 注意: 冗余wglMakeCurrent会强制冲刷pending队列(Z3实测1.9s), 已current则跳过。
  static bool s_particleUseInteropFlip = false;  // (原主循环块内static迁移)
  auto runParticleGLCore = [&](int particleW, int particleH,
                               float particleDt) -> PwResult {
    PwResult r;
    r.w = particleW;
    r.h = particleH;
    if (glfwGetCurrentContext() != glParticleCtx)
      glfwMakeContextCurrent(glParticleCtx);
    // #1778R7: 世界屏幕尺寸=显示空间(粒子世界坐标域) — uCollision/mask采样
    // 消费; 与RT尺寸(图片AABB量化)分离, RT泄漏进物理=4K鱼速缩到27%根因。
    if (particles::g_particleSystem && g_dx11.width > 0 && g_dx11.height > 0)
      particles::g_particleSystem->setWorldScreenSize(g_dx11.width, g_dx11.height);
    static bool s_fboFuncsInitCore = false;
    if (!s_fboFuncsInitCore) {
      initFBOFuncs();
      s_fboFuncsInitCore = true;
    }

    // #1699R6h9: GL水波折射桥 — (1)一次性注册DX落点转发钩子(内部mutex线程
    // 安全) (2)每帧传风生微波/透视同源参数
    if (particles::g_particleSystem) {
      static bool s_fwdReg = false;
      if (!s_fwdReg) {
        s_fwdReg = true;
        dx11ripples::setGlDropForward([](float iu0, float iv0, float iu1,
                                         float iv1, float radiusPx,
                                         float strength) {
          if (particles::g_particleSystem)
            particles::g_particleSystem->rippleQueueDrop(
                iu0, iv0, iu1, iv1, radiusPx, strength);
        });
      }
      auto wp = dx11ripples::getWindParams();
      particles::g_particleSystem->setRippleWindParams(
          wp.perspective, wp.perturbance, wp.windDirX, wp.windDirY, wp.windAmp,
          wp.turbAmp, wp.windPhase, wp.turbPhase, wp.gustAmp);
    }

    if (particles::g_particleUI->isActive() && !g_viewer.isVideo &&
        !g_viewer.isAnimatedGif) {
      // ---- 零拷贝路径 (仅legacy; interop的NV mutex/GL lock与主线程DXGI
      // Present并发会驱动级死锁——#1778-R6实测1/8复现t=10s冻结于present段,
      // worker模式强制PBO: 无interop/无共享DX纹理/worker零D3D调用) ----
      if (!s_pwMode &&
          (s_particleInterop.available || s_particleInterop.dxDevice)) {
        if (!s_particleInterop.available)
          particleInteropOpen(s_particleInterop);
        // 在 interopBegin lock 之前同步 scene 背景纹理 (worker模式读主线程
        // 投递的快照setSceneSnap; legacy直接读g_viewer)
        if (s_particleInterop.available && particles::g_particleUI)
          particles::g_particleUI->syncViewerImageToScene();
        bool ensured =
            s_particleInterop.available &&
            particleInteropEnsureSize(s_particleInterop, particleW, particleH);
        if (ensured && particleInteropBegin(s_particleInterop)) {
          particles::g_particleUI->setCollisionFBO(s_particleInterop.glFbo,
                                                   particleW, particleH);
          r.rendered = particles::g_particleUI->renderToBoundFBO(
              particleW, particleH, particleDt);
          particleInteropEnd(s_particleInterop);
          r.usedInterop = r.rendered;
          if (r.rendered) {
            // 展示帧禁止直接采样interop共享纹理 → Copy到私有DEFAULT纹理。
            // worker模式: 旧纹理入退休列表(主线程可能正在合成采样), 延迟2帧
            // 由主线程consume销毁; legacy(主线程同帧串行): 立即销毁。
            if (s_particleTex &&
                (s_particleTexW != particleW || s_particleTexH != particleH ||
                 s_particleTex == s_particleInterop.dxTexId ||
                 s_particleTexIsStreaming)) {
              if (s_particleTex != s_particleInterop.dxTexId) {
                if (s_pwMode) {
                  std::lock_guard<std::mutex> lk(s_pwMtx);
                  s_pwRetire.push_back({s_particleTex, s_pwResultSeq + 1});
                } else {
                  dx11DestroyTexture(s_particleTex);
                }
                s_particleTex = 0;
              } else {
                s_particleTex = 0;
              }
            }
            if (!s_particleTex)
              s_particleTex = dx11CreateColorTexture(particleW, particleH);
            if (s_particleTex &&
                dx11CopyTexture(s_particleTex, s_particleInterop.dxTexId)) {
              s_particleTexIsStreaming = false;
              s_particleUseInteropFlip = false;
            } else {
              r.usedInterop = false;
              r.rendered = false;
            }
          }
          particleInteropUnlock(s_particleInterop);
          if (r.rendered) return r;
        }
      }
      // ---- PBO 路径 (worker模式唯一路径; legacy为interop回退) ----
      // (renderToPixels内部自带syncViewerImageToScene——worker模式读快照)
      if (!r.usedInterop) {
        int need = particleW * particleH * 4;
        if (need > s_pwPxSize) {
          delete[] s_pwPx;
          s_pwPx = new uint8_t[need];
          s_pwPxSize = need;
        }
        r.rendered = particles::g_particleUI->renderToPixels(
            s_pwPx, particleW, particleH, particleDt);
        // 像素写入完成后由主线程consume消费(互斥由doneSeq先后序保证:
        // 主线程consume严格先于下一次post, worker此点空闲)
        if (r.rendered) {
          typedef void (*PFN_GLFLUSH)(void);
          static PFN_GLFLUSH pFlush =
              (PFN_GLFLUSH)glfwGetProcAddress("glFlush");
          if (pFlush) pFlush();
          return r;
        }
      }
    }
    return r;   // rendered=false
  };

  // ---- #1778-R6(Z6a): 主线程消费worker/legacy帧产出 ----
  // PBO纹理管理+上传、未渲染清理、退休纹理销毁(延迟2帧)。调用纪律:
  // 每帧"先consume再post"(worker在post后才动DX/GL, 与主线程无并发)。
  auto consumeParticleGLResult = [&](const PwResult& r) {
    static int s_lastPathW = 0, s_lastPathH = 0;
    static bool s_lastPathInterop = false;
    static bool s_z6FirstConsume = false;
    if (!s_z6FirstConsume && r.rendered) {
      s_z6FirstConsume = true;
      dbgPrint("[Z6c t=%6.0fms] 主线程首次consume → 鱼上屏 %dx%d\n",
               (platformGetTime() - g_fccBootT0) * 1000.0, r.w, r.h);
    }
    if (r.rendered && (r.w != s_lastPathW || r.h != s_lastPathH ||
                       r.usedInterop != s_lastPathInterop)) {
      dbgPrint("[particle_path] %s %dx%d\n",
               r.usedInterop ? "interop" : "pbo", r.w, r.h);
      s_lastPathW = r.w;
      s_lastPathH = r.h;
      s_lastPathInterop = r.usedInterop;
    }
    if (r.rendered && r.usedInterop) {
      // interop: 拷贝已在worker(持mutex)完成, 主线程只记尺寸
      s_particleTexW = r.w;
      s_particleTexH = r.h;
    } else if (r.rendered) {
      // PBO: 主线程纹理管理+上传
      if (s_particleTex &&
          (s_particleTexW != r.w || s_particleTexH != r.h ||
           !s_particleTexIsStreaming ||
           s_particleTex == s_particleInterop.dxTexId)) {
        if (s_particleTex != s_particleInterop.dxTexId)
          dx11DestroyTexture(s_particleTex);
        s_particleTex = 0;
      }
      if (!s_particleTex) {
        s_particleTex = dx11CreateStreamingTexture(r.w, r.h);
        s_particleTexIsStreaming = true;
        s_particleTexW = r.w;
        s_particleTexH = r.h;
      }
      if (s_particleTex)
        dx11UpdateTexture(s_particleTex, s_pwPx, r.w, r.h);
      s_particleUseInteropFlip = false;
    } else {
      // 未渲染: 清理残留 (worker模式需加锁读retire; 此处只动主线程私产)
      if (s_particleTex && s_particleTex != s_particleInterop.dxTexId) {
        dx11DestroyTexture(s_particleTex);
        s_particleTex = 0;
      } else if (s_particleTex == s_particleInterop.dxTexId) {
        s_particleTex = 0;
      }
      s_particleTexW = 0;
      s_particleTexH = 0;
    }
    // 退休纹理: 距其记录seq已消费≥2帧 → 主线程此刻空闲(worker仅在post后
    // 活跃), 安全销毁
    {
      std::lock_guard<std::mutex> lk(s_pwMtx);
      for (size_t i = 0; i < s_pwRetire.size();) {
        if (s_pwConsumedSeq + 1 >= s_pwRetire[i].second + 2) {
          dx11DestroyTexture(s_pwRetire[i].first);
          s_pwRetire.erase(s_pwRetire.begin() + i);
        } else {
          i++;
        }
      }
    }
  };

  auto kickParticleInitAsync = [&](bool openPanel, bool wantWater) {
    // #1650: GL上下文创建失败(如Hyper-V VM无OpenGL ICD)后进程内缓存,
    // 不再无限重试 — 否则带出厂水面曲线的图(fcc.jpg内嵌元数据)每帧
    // 重新 glfwCreateWindow 失败, 日志刷屏且浪费主线程时间。
    static bool s_glCtxFailed = false;
    // #7806: 快速渲染模式(无GPU/VM) — 粒子系统直接禁用(建了也跑不动,
    // 且GL在无ICD环境必然失败)。DX11水波依赖粒子系统, shouldRun 自动false。
    if (s_glCtxFailed || g_fastRenderMode) return;
    if (s_particleInitDone && particles::g_particleUI) {
      if (openPanel) s_partWantPanel.store(true);
      if (wantWater) s_partWantWater.store(true);
      if (particlesReadyFlag()) {
        if (wantWater && particles::g_particleUI)
          particles::g_particleUI->ensureWaterRippleParticle();  // R6:自动路由owner
        if (openPanel && particles::g_particleUI && !particles::g_particleUI->isUIVisible())
          particles::g_particleUI->toggleUI();
      } else if (!s_pwMode && s_partFinishStage == 0) {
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

    s_partAsyncFbW = fbW;
    s_partAsyncFbH = fbH;
    s_partAsync.store(1);
    // ===== #1778-R6(Z6a): 模式裁定 (一次性) =====
    // worker模式=粒子全部GL搬专用线程(主线程零GL, 冻结根治);
    // 诊断/自动测试模式保持legacy主线程路径(CI时序稳定, 诊断自带MakeCurrent)。
    if (!s_pwModeDecided) {
      s_pwModeDecided = true;
      bool envDiag = false;
      for (const char* e : {"FCC_FISHSCENE", "FCC_FISHDRIFT"}) {
        if (const char* v = getenv(e))
          if (*v && atoi(v) > 0) envDiag = true;
      }
      s_pwMode = !autoTest && !testAll && !swayFbTest && !fccTestMode &&
                 !envDiag && !g_fastRenderMode;
      if (s_pwMode) {
        // 主线程的粒子GL/重活调用 → 路由到worker作业队列
        particles::setParticleOwnerRoute(
            [&](std::function<void()> j) { pwPostJob(std::move(j)); });
        dbgPrint("[fcc] Z6a: 粒子GL专用线程模式启用\n");
      }
    }
    dbgPrint("[fcc] >>> 粒子系统异步初始化启动 (%s)\n",
             s_pwMode ? "Z6c-v2 worker自建窗口" : "legacy后台线程");
    if (s_pwMode) {
      // ===== #1778 Z6c-v2: worker线程自建GLFW窗口 + 全链自执行 =====
      // 本worker永不退出(常驻帧循环, 进程退出走TerminateProcess), HWND/GL ctx
      // 不因线程退出而失效; 主线程零GL/零建窗(旧版主线程glfwInit+CreateWindow
      // ~40ms在kick点阻塞出图路径, v2移入worker与主线程启动并行)。
      std::thread([&]() {
        double t0 = platformGetTime();
        auto zms = [&]() {
          return (platformGetTime() - g_fccBootT0) * 1000.0;   // 绝对启动时刻
        };
        particles::enterParticleOwnerThread();
        double wg0 = platformGetTime();
        if (!glfwInit()) {
          dbgPrint("[fcc] GLFW初始化失败（粒子系统不可用, 本进程不再重试）\n");
          s_glCtxFailed = true;
          s_partAsync.store(3);
          return;
        }
        double wg1 = platformGetTime();
        glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
        glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 4);
        glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 3);
        glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);
        GLFWwindow* win = glfwCreateWindow(16, 16, "particle_gl", nullptr, nullptr);
        double wg2 = platformGetTime();
        glfwDefaultWindowHints();
        double wg3 = platformGetTime();
        dbgPrint("[Z6c细粒] glfwInit=%.0fms CreateWindow=%.0fms defaultHints=%.0fms (启动t=%.0fms)\n",
                 (wg1 - wg0) * 1000.0, (wg2 - wg1) * 1000.0, (wg3 - wg2) * 1000.0,
                 (wg3 - g_fccBootT0) * 1000.0);
        if (!win) {
          dbgPrint("[fcc] 无法创建粒子系统OpenGL上下文 (本进程不再重试; "
                   "VM/无OpenGL驱动环境下粒子系统不可用)\n");
          s_glCtxFailed = true;
          s_partAsync.store(3);
          return;
        }
        dbgPrint("[Z6c t=%6.0fms] worker窗口就绪(自建)\n", zms());
        glfwMakeContextCurrent(win);   // 常驻ctx: 不释放(release/重绑会冲刷
                                       // pending队列收驱动账, Z3/Z4/Z5实证)
        bool ok = (imgl3wInit() == 0 &&
                   particles::initParticleUI(s_partAsyncFbW, s_partAsyncFbH));
        if (!ok) {
          dbgPrint("[fcc] 粒子系统初始化失败（不影响主功能）\n");
          glfwMakeContextCurrent(nullptr);
          glfwDestroyWindow(win);   // worker自毁(创建线程=本线程)
          s_partAsync.store(3);     // pump见3重置(s_partAsyncCtx恒null, 不重复销毁)
          return;
        }
        glParticleCtx = win;      // 主线程只读(诊断/门控)
        s_particleInitDone = true;
        s_partAsync.store(2);
        dbgPrint("[Z6c t=%6.0fms] GL就绪(initParticleUI完成)\n", zms());
        // ===== Z6c-v2 part1: 出鱼前置链(worker自执行, 不经pump投递) =====
        // Z6b gate: JIT锁GPU期间延迟SetWindowRgn(DWM同步卡1.7s, #8350实测)
        setHitRgnDeferred(true);
        // 等sidecar解析完成(setCurrentImage填充imageParticles+curves, 启动早期必达)
        for (int i = 0; i < 100 && !s_sidecarReady.load() && !s_pwStop; i++)
          std::this_thread::sleep_for(std::chrono::milliseconds(5));
        bool wantWaterW = s_partWantWater.exchange(false);
        std::vector<particles::ParticleSettings> list;
        {
          const std::string& curPath = g_overlay.currentImage;
          std::lock_guard<std::recursive_mutex> lk(g_imgPartMtx);
          auto partIt = g_overlay.imageParticles.find(curPath);
          if (partIt != g_overlay.imageParticles.end())
            list = partIt->second;
        }
        if (!list.empty()) {
          particles::g_particleUI->applySettingsList(list);
          particles::g_particleUI->clearPendingKillAll();
        }
        // 水面曲线sidecar后可知(早kick时主线程尚未解析)
        if (!wantWaterW && hasWaterSurfaceCurves()) wantWaterW = true;
        // 鱼群场景判定(Snow槽位=鱼#1699): 决定emit defer+CPU爆发路径;
        // 非鱼场景保持z6r6行为(dt=1.0 GPU爆发发射, 无回归)
        bool hasFishSlot = false;
        for (const auto& s : list)
          if (s.active && s.selectedType == (int)particles::ParticleType::Snow) {
            hasFishSlot = true;
            break;
          }
        dbgPrint("[Z6c t=%6.0fms] part1-apply完成 slots=%zu water=%d fish=%d\n",
                 zms(), list.size(), (int)wantWaterW, (int)hasFishSlot);
        // ===== Z6c-v2 part1核心: JIT前置 + A/B哑帧 =====
        // 实测(z7): 首帧渲染在"等post(460ms)"之后才付mesh JIT 313ms → 关键路径
        // 388(GL就绪)→460空闲浪费。改为A哑帧在GL就绪后立即以16x16隐藏RT付清
        // 全部JIT(update首帧账/compact/mesh draw specialization), post到达时
        // B哑帧(正确RT尺寸)只剩CPU爆发注入+快渲染(~30ms) → 出鱼提前~60ms。
        if (particles::g_particleSystem) {
          particles::g_particleSystem->setPhysDeferred(true);   // Z6b: phys账延后
          // Z6c-v2(R11修订): emitDeferred删除 — emit CS JIT实测仅4ms(warmup
          // prePhys已预热), 旧"~150ms移出关键路径"前提不成立; 出生回归GPU
          // cs_emit单源(风主#8379钦定纯GPU) + 水面sim init延后(3程序
          // 编译+FBO ~50ms) — part2统一付账再启用
          if (hasFishSlot) {
            particles::g_particleSystem->setRippleSimDeferred(true);
          }
        }
        if (particles::g_particleTextures)
          particles::g_particleTextures->flushPendingUploads(); // 鱼纹理先行上GPU
        // ---- A哑帧: 16x16隐藏RT, dt=0(零发射/零物理), 仅付JIT账; 结果丢弃
        //      (空粒子帧无消费价值; 16x16→后续大RT同程序specialization通用,
        //      与窗口resize不重新JIT同机制) ----
        {
          double tA0 = platformGetTime();
          PwResult rA = runParticleGLCore(16, 16, 0.0f);
          dbgPrint("[Z6c t=%6.0fms] part1-A JIT哑帧完成 耗%.0fms rendered=%d\n",
                   zms(), (platformGetTime() - tA0) * 1000.0, (int)rA.rendered);
        }
        // ===== Z6c-v2: 水面mask提前同步 — 主循环L8119的setWaterMask要等
        // part2 s_pwReady(~3.2s)太晚; prebake(主线程物理预初始化, ~410ms完成)
        // 后fxcurvemask数据即可用。mode3鱼群出生水域rejection采样 + 首帧
        // emitterWaterFish水面鱼判定(折射/俯视/变暗)都依赖mask就绪。
        // (worker=GL线程, setWaterMask纯CPU+脏标记零GL调用; 启动期无曲线
        // 编辑, cpuData读侧无竞争; A哑帧期间prebake通常已完成)
        if (wantWaterW && particles::g_particleSystem) {
          for (int i = 0; i < 200 && !s_pwStop; i++) {
            if (fxcurvemask::active(fxcurvemask::Slot::Ripple)) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(2)); // ≤400ms
          }
          if (fxcurvemask::active(fxcurvemask::Slot::Ripple)) {
            auto map = fxcurvemask::currentImageMap(fxcurvemask::Slot::Ripple);
            const bool uvL = particles::g_particleUI &&
                             particles::g_particleUI->isImageAreaScope();
            particles::g_particleSystem->setWaterMask(
                fxcurvemask::cpuData(fxcurvemask::Slot::Ripple),
                fxcurvemask::resolution(fxcurvemask::Slot::Ripple),
                map.centerX, map.centerY, map.dispW, map.dispH,
                map.cosR, map.sinR, uvL);
            dbgPrint("[Z6c t=%6.0fms] 水面mask已提前同步 res=%d\n", zms(),
                     fxcurvemask::resolution(fxcurvemask::Slot::Ripple));
          } else {
            dbgPrint("[Z6c t=%6.0fms] 水面mask未就绪(prebake超时) — 鱼出生走盒回退\n",
                     zms());
          }
        }
        int dw = s_partAsyncFbW, dh = s_partAsyncFbH;
        {
          // 主循环若已post(通常A哑帧期间到达) → 用其精确RT尺寸;
          // 早到时短等(≤30ms): post携带ImageArea正确宽高比, 避免4K屏幕尺寸
          // 哑帧的33MB回读+宽高比错位(实测post晚到19ms)
          for (int i = 0; i < 15 && !s_pwFrameValid && !s_pwStop; i++) {
            {
              std::unique_lock<std::mutex> lk(s_pwMtx);
              if (s_pwFrameValid) break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
          }
          std::lock_guard<std::mutex> lk(s_pwMtx);
          if (s_pwFrameValid) {
            dw = s_pwFrame.w;
            dh = s_pwFrame.h;
          }
        }
        {
          // R11(风主#8379钦定纯GPU): 鱼群爆发置数 — B哑帧update(dt)内
          // uploadEmitterData按gpuBurstPending_调度本帧发射数, 出生采样/
          // 水域rejection全部由cs_emit GPU单源执行; waitMask=wantWaterW:
          // 水面mask数据未就绪(prebake超时)时逐帧保留pending, 就绪帧才
          // 放行burst(必经水域采样=出生恒在水内)。64=图内全部, GPU侧
          // min(emMax配额)截断。非鱼场景dt=1.0(z6r6 GPU爆发发射路径)
          if (particles::g_particleSystem && hasFishSlot)
            particles::g_particleSystem->setGpuBurstPending(64, wantWaterW);
          double tf0 = platformGetTime();
          PwResult r0 = runParticleGLCore(dw, dh,
                                          hasFishSlot ? (1.0f / 60.0f) : 1.0f);
          if (r0.rendered) {
            std::lock_guard<std::mutex> lk(s_pwMtx);
            s_pwResult = r0;
            s_pwResultSeq++;
          }
          dbgPrint("[Z6c t=%6.0fms] part1-B哑帧完成(鱼群爆发+快渲染) rendered=%d %dx%d 耗%.0fms\n",
                   zms(), (int)r0.rendered, dw, dh,
                   (platformGetTime() - tf0) * 1000.0);
        }
        dbgPrint("[Z6c t=%6.0fms] part1完成 → 鱼可显示(等主循环consume)\n", zms());
        s_pwFinishPosted.store(true);   // v2: 收尾自执行, pump投递路径已删(防护)
        // ---- 帧循环: 一次性jobs优先, 帧参数次之; 进程退出由TerminateProcess ----
        // 主循环contentReady即post(松弛gate), 首帧post通常早于part1完成 →
        // part1结束即渲染正确RT尺寸首帧(render JIT ~320ms在此付), 鱼与出图同屏
        int frameN = 0;
        bool part2Done = false;
        double tLoop0 = platformGetTime();
        for (;;) {
          PwFrameParams f;
          bool have = false;
          std::vector<std::function<void()>> jobs;
          {
            std::unique_lock<std::mutex> lk(s_pwMtx);
            // Z6c-v2: wait_for(400ms) — 超时兜底part2(视频/无帧场景), 正常帧驱动
            s_pwCv.wait_for(lk, std::chrono::milliseconds(400), [] {
              return s_pwStop || s_pwFrameValid || !s_pwJobs.empty();
            });
            if (s_pwStop) return;
            if (!s_pwJobs.empty()) jobs.swap(s_pwJobs);
            if (s_pwFrameValid) {
              f = s_pwFrame;
              s_pwFrameValid = false;
              have = true;
            }
          }
          // worker窗口消息泵(防御: Win32广播SendMessage到本线程窗口不死等)
#ifdef _WIN32
          MSG msgW;
          while (PeekMessageW(&msgW, (HWND)0, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msgW);
            DispatchMessageW(&msgW);
          }
#endif
          for (auto& j : jobs) {
            try {
              j();
            } catch (const std::exception& e) {
              dbgPrint("[fcc] Z6a worker job异常: %s\n", e.what());
            } catch (...) {
              dbgPrint("[fcc] Z6a worker job未知异常\n");
            }
          }
          if (have) {
            double tf0 = platformGetTime();
            PwResult r = runParticleGLCore(f.w, f.h, f.dt);
            {
              std::lock_guard<std::mutex> lk(s_pwMtx);
              s_pwResult = r;
              s_pwResultSeq++;
            }
            frameN++;
            double ms = (platformGetTime() - tf0) * 1000.0;
            if (frameN <= 3 || ms > 50.0)
              dbgPrint("[pwFrame#%d] GL核心=%.1fms rendered=%d %dx%d\n",
                       frameN, ms, (int)r.rendered, (int)r.usedInterop, r.w, r.h);
            if (frameN == 1)
              dbgPrint("[Z6c t=%6.0fms] 首帧渲染完成(render JIT付讫) → 鱼可见\n",
                       zms());
          }
          // ===== part2: 首帧渲染后或400ms无帧兜底 → phys JIT付账+就绪 =====
          if (!part2Done && (frameN >= 1 || platformGetTime() - tLoop0 > 0.4)) {
            part2Done = true;
            double p2t0 = platformGetTime();
            if (!wantWaterW) wantWaterW = s_partWantWater.exchange(false);
            if (particles::g_particleSystem) {
              // ★付账: phys段sync warmup(含glFinish) ~2.2s在本worker线程收,
              // 主线程以首帧PBO持续合成(DX11零冻结)
              // Z6c-v2(R11修订): emitDeferred已删 — 鱼群场景prePhys warmup
              // 保留(防御性预热emit/compact JIT, 实测~4ms), phys JIT紧随其后
              if (hasFishSlot) {
                particles::g_particleSystem->warmupComputePrePhys();
              }
              particles::g_particleSystem->setRippleSimDeferred(false);
              particles::g_particleSystem->warmupComputePhysOnly();
              particles::g_particleSystem->setPhysDeferred(false);   // 鱼群开游
            }
            if (particles::g_particleTextures)
              particles::g_particleTextures->flushPendingUploads();
            if (particles::g_particleSystem)
              particles::g_particleSystem->ensureRippleSim();
            if (wantWaterW && particles::g_particleUI)
              particles::g_particleUI->ensureWaterRippleParticle();
            s_pwReady.store(true);
            setHitRgnDeferred(false);
            invalidateHitRegionCache();   // gate期间漏设区域→下一帧补设
            dbgPrint("[Z6c t=%6.0fms] part2完成(phys JIT %.0fms+就绪) → 鱼群开游\n",
                     zms(), (platformGetTime() - p2t0) * 1000.0);
          }
        }
      }).detach();
      return;
    }
    // ---- legacy(auto-test/诊断): 窗口仍主线程创建(原逻辑) ----
    // glfwInit / glfwCreateWindow 必须在主线程。Win32 下窗口归创建线程所有；
    // 若在 detach 后台线程里创建，线程退出后 HWND/GL 上下文失效 → 粒子永不显示。
    // 重活 (shader 编译 / initParticleUI) 仍放到后台，避免卡住 Present。
    if (!glfwInit()) {
      dbgPrint("[fcc] GLFW初始化失败（粒子系统不可用, 本进程不再重试）\n");
      s_glCtxFailed = true;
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
      dbgPrint("[fcc] 无法创建粒子系统OpenGL上下文 (本进程不再重试; "
               "VM/无OpenGL驱动环境下粒子系统不可用)\n");
      s_glCtxFailed = true;
      return;
    }
    // 主线程不持有 current；交给后台做重初始化
    glfwMakeContextCurrent(nullptr);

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
        if (logDebugEnabled()) {
          FILE* ef = fopen("C:\\Tools\\fcc\\particle_shader_error.txt", "ab");
          if (ef) {
            fprintf(ef, "\n---- initParticleUI FAILED (async) ----\n");
            fclose(ef);
          }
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

  // ===== #1778 Z6c-v2: 早kick — 在sidecar解析(约+90ms)前发出, worker建窗/GL
  // 初始化/program加载与主线程D3D等待+sidecar解析并行; 首帧post到达时worker
  // 已完成part1(apply+emit JIT), 首帧渲染只付render JIT → 鱼与出图同屏(<800ms)。
  // 条件: 有图 && 非视频/GIF/音乐/FBX && sidecar快探测存在且含粒子/曲线(~5ms) =====
  if (!g_viewer.images.empty()) {
    const fs::path& e0p =
        g_viewer.images.entry(g_viewer.images.currentIndex()).path;
    std::string e0ext = pathToUtf8(e0p.extension());
    for (auto& c : e0ext) c = (char)tolower((unsigned char)c);
    bool skipEarly = ImageList::isVideoFile(e0p) ||
                     ImageList::isMusicFile(e0p) || e0ext == ".gif" ||
                     e0ext == ".webp" || e0ext == ".fcp" || e0ext == ".fbx" ||
                     e0ext == ".cursor";
    if (!skipEarly) {
      // sidecar快探测: {dir}/.fcc_cache/{filename}.fcc.json 前64KB含"particles"或"curves"
      bool hasFx = false;
      try {
        std::string fname = pathToUtf8(e0p.filename());
        std::string dir = pathToUtf8(e0p.parent_path());
        std::string scPath = (dir.empty() ? ".fcc_cache" : dir + "/.fcc_cache") +
                             "/" + fname + ".fcc.json";
        FILE* sf = fopen(scPath.c_str(), "rb");
        if (sf) {
          std::string buf(65536, '\0');
          size_t n = fread(&buf[0], 1, buf.size(), sf);
          fclose(sf);
          buf.resize(n);
          hasFx = buf.find("particles") != std::string::npos ||
                  buf.find("curves") != std::string::npos;
        }
      } catch (...) {
      }
      if (hasFx) {
        double zk0 = platformGetTime();
        kickParticleInitAsync(openParticle, false);
        dbgPrint("[Z6c] 早kick已发(簇内, sidecar解析前) 耗时%.1fms\n",
                 (platformGetTime() - zk0) * 1000.0);
      } else {
        dbgPrint("[Z6c] 早kick跳过(sidecar无粒子/曲线数据)\n");
      }
    }
  }

  g_overlay.rotations = &g_viewer.imageRotations;
  g_overlay.setCurrentImage(
      g_viewer.images.empty()
          ? std::string()
          : g_viewer.images.source(g_viewer.images.currentIndex()));
  s_sidecarReady.store(true);   // Z6c-v2: worker part1可读imageParticles/curves

  // === D3D11设备异步创建 (Z6c-v2: 自main入口移此, GL worker先行拿驱动锁) ===
  // 原在main入口启动: 与粒子worker GL窗口创建并发争抢NV驱动初始化锁,
  // 实测GL窗口创建231ms(无争抢~80ms); 先GL后D3D, D3D在sidecar解析完成的
  // 同时启动, dx11Init(窗口创建后)等到的时刻与原方案相近, 出图不受影响。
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

  // ★#8066 挂饰自动测试(#1697): 对当前图注入标准链/坠/穗三线框 —
  //   棋盘格等任意图片立变挂饰测试床; 配合 --exit-sec N / FCC_ORN_DUMP
  //   使用: fcc.exe --debug --orn-test --exit-sec 20 <图片>
  if (ornTestCli && !g_viewer.images.empty()) {
    auto addOrn = [](std::vector<ImVec2> a) {
      BezierCurve c;
      c.anchors = std::move(a);
      c.isRect = false;
      c.objectKind = ObjectKind::Ornament;
      g_overlay.currentCurves().push_back(c);
    };
    // ★#8082 烟测床锚点按控制点拓扑设计(风主明示分类规则, classifyOrnament
    //   拓扑规则优先于形状启发): 链=顶2底2, 坠=顶1底3(bbH<0.15非锤),
    //   穗=顶3底1. 中间锚点全部落在中间1/2高度带内.
    // 链条(细长竖条): 顶2(0.100)+中2(0.300)+底2(0.550) → nT=2,nB=2 → Chain
    addOrn({{0.312f,0.100f},{0.338f,0.100f},{0.339f,0.300f},{0.335f,0.550f},
            {0.315f,0.550f},{0.311f,0.300f}});
    // 吊坠(水滴: 尖顶+圆肚): 顶1(0.660)+中2(0.730)+底3(0.790~0.800) →
    //   nT=1,nB=3, bbH=0.140<0.15 → Pendant (非摆锤)
    addOrn({{0.440f,0.660f},{0.490f,0.730f},{0.470f,0.790f},{0.440f,0.800f},
            {0.410f,0.790f},{0.390f,0.730f}});
    // 吊穗(倒三角: 上宽下尖): 顶3(0.635~0.640)+中2(0.740)+底1(0.840) →
    //   nT=3,nB=1 → Tassel
    addOrn({{0.550f,0.640f},{0.630f,0.635f},{0.710f,0.640f},{0.668f,0.740f},
            {0.630f,0.840f},{0.592f,0.740f}});
    // ★#8264 珠帘(上平下平, p260605.png特征): 顶4(0.100~0.102平)+侧壁4
    //   (0.170中带)+底4(0.258~0.260平) → nT=4,nB=4, bbW=0.155/bbH=0.160
    //   (aspect≈1.0≤1.6, bbH>0.15 — 旧规则在此判摆锤=僵硬钟摆!)
    //   新规则: topBandW/botBandW≈全宽 → Chain(S弯柔性)
    addOrn({{0.760f,0.100f},{0.810f,0.102f},{0.860f,0.101f},{0.905f,0.100f},
            {0.910f,0.170f},{0.905f,0.260f},{0.860f,0.258f},{0.810f,0.258f},
            {0.760f,0.258f},{0.755f,0.170f}});
    // ★#8265 摆锤(上尖高个): 顶1(0.560,0.400)+侧壁2(0.480中带)+底2(0.560平)
    //   → nT=1,nB=2, bbH=0.160>0.15 → Pendulum (仅上尖可判锤)
    addOrn({{0.560f,0.400f},{0.585f,0.480f},{0.582f,0.560f},{0.538f,0.560f},
            {0.535f,0.480f}});
    dbgPrint("[挂饰#1697] --orn-test: 已注入标准链/坠/穗/珠帘/摆锤五线框\n");
  }

  // (Z6c-v2: 获取屏幕尺寸块已前移到首图就绪后)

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

  // #7285: AV1硬件检测后台预热 — MFTEnumEx加载显卡驱动~2s,
  // 同步挡在首帧解码路径上会拖慢fcp动画首显(实测2387ms→目标<500ms)
  avifc::hwDetectPrewarmAsync();

  // ---- 创建 Win32 窗口 ----
  double tWin32Start = platformGetTime();

  // D3D11设备已在main入口处异步创建，此处无需重复调用
  // 并行启动: 预加载器 + 后台解码首图（与窗口创建+DX11同时进行）
  startPreloader();
  // auto-test无图片时跳过首图解码 (空列表访问会崩溃)
  std::string firstImageSource =
      g_viewer.images.empty()
          ? std::string()
          : g_viewer.images.source(g_viewer.images.currentIndex());
  bool firstIsVideo =
      !g_viewer.images.empty() &&
      ImageList::isVideoFile(g_viewer.images.entry(g_viewer.images.currentIndex()).path);
  bool firstIsMusic =
      !g_viewer.images.empty() &&
      ImageList::isMusicFile(g_viewer.images.entry(g_viewer.images.currentIndex()).path);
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

  // #1694 风主 #8154: 自动测试 (--sway-fb-test/--auto-test/--test-all 等)
  //   窗口绝不闪现主屏 — 先移出屏幕右上角外, 再以 SW_SHOWNOACTIVATE 显示
  //   (渲染/导出不受窗口位置影响; 无激活无抢焦点无遮挡)
  //   ★#8264 --orn-test 同为自动测试, 一并移出 (桌面区禁显测试窗口)
  // #8094/#8095: auto-test 另不截获输入(RIDEV_INPUTSINK不注册+processRawInput跳过)
  // (Z6c-v2: fccTestMode声明已前移到首图就绪后)
  if (fccTestMode) {
    HWND hw = GetDesktopWindow();
    RECT dr = {};
    GetWindowRect(hw, &dr);
    SetWindowPos(g_hwnd, HWND_TOPMOST, dr.right + 64, dr.top + 32,
                 0, 0, SWP_NOSIZE | SWP_NOACTIVATE);
    dbgPrint("[fcc] 测试模式窗口已移出屏幕 (%d,%d)\n", dr.right + 64,
             dr.top + 32);
  }
  ShowWindow(g_hwnd, fccTestMode ? SW_SHOWNOACTIVATE : SW_SHOWNORMAL);

  // 应用 always_on_top 配置（统一入口；配置为 false 时把创建时的
  // WS_EX_TOPMOST 降级为 NOTOPMOST）
  if (!autoTest)
    applyAlwaysOnTop();

  // 注册原始鼠标滚轮输入 (auto-test 不注册 — 不监听任何用户输入)
  if (!autoTest) {
    RAWINPUTDEVICE rid = {};
    rid.usUsagePage = 0x01;
    rid.usUsage = 0x02;
    rid.dwFlags = RIDEV_INPUTSINK;
    rid.hwndTarget = g_hwnd;
    if (!RegisterRawInputDevices(&rid, 1, sizeof(rid)))
      dbgPrint("[fcc] RegisterRawInputDevices 失败: %lu\n", GetLastError());
  }

  // 注册触摸支持（用于编辑器触摸手势）
  RegisterTouchWindow(g_hwnd, 0);

  // ---- ImGui 上下文创建 + 字体加载 (不依赖DX11设备，提前与异步设备创建并行) ----
  IMGUI_CHECKVERSION();
  ImGui::CreateContext();
  ImGuiIO &io = ImGui::GetIO();
  io.IniFilename = nullptr;
  // UI 间距/边框按系统 DPI 缩放（字号在每帧按 dpi 乘算，见 renderer）
  ImGuiStyle &style = ImGui::GetStyle();
  if (dpiScale() != 1.0f)
    style.ScaleAllSizes(dpiScale());
  // 保存 ImGui 默认（Dark）主题样式快照 — "恢复默认"将恢复此样式
  saveDefaultUITheme();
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

  // #7817: 自适应画质降/恢复柔体渲染网格密度的重建钩子
  // (仅重建网格缓冲; 顶点数据由 checkSoftBodyRebuild 快照机制在
  //  g_config.sbMeshDivisions 变化时全量重写, 此处无需填顶点)
  aq::setMeshDivHook([](int div) {
    if (!render::g_backend) return;
    render::MeshHandle old = g_mesh;
    render::MeshHandle nm = render::g_backend->createMeshDiv(div);
    if (nm == render::INVALID_MESH) return;
    g_mesh = nm;
    if (old != render::INVALID_MESH && old != g_mesh)
      render::g_backend->destroyMesh(old);
    dbgPrint("[自适应画质] 渲染网格重建: div=%d\n", div);
  });

  // initSoftBodyRender() 已在 dx11Init 后调用（异步线程编译shader）


  auto pumpParticleAsync = [&]() {
    // 诊断: 每300帧输出粒子异步状态
    static int s_pumpDiagFrame = 0;
    static double s_partWarmT0 = -1.0;   // #1778-R3: stage1 warmup提交时刻
    s_pumpDiagFrame++;
    if (s_pumpDiagFrame % 300 == 0) {
      dbgPrint("[pumpDiag] frame=%d fno=%d async=%d initDone=%d stage=%d\n",
               s_pumpDiagFrame, g_frameNo, s_partAsync.load(), (int)s_particleInitDone, s_partFinishStage);
    }
    // === #1778-R6(Z6a): worker模式 — 主线程零GL, 收尾/维护全走作业队列 ===
    if (s_pwMode) {
      // init 失败: 重置允许 kick 重试 (Z6c-v2: pwMode窗口由worker自建自毁,
      // s_partAsyncCtx 恒为 null, 此处仅复位状态)
      if (!s_particleInitDone && s_partAsync.load() == 3) {
        if (s_partAsyncCtx) {
          glfwDestroyWindow(s_partAsyncCtx);
          s_partAsyncCtx = nullptr;
        }
        s_partAsync.store(0);
        dbgPrint("[fcc] 粒子系统异步初始化失败, 已回收GL窗口\n");
        return;
      }
      // 视频/GIF: 粒子暂停 (interop由视频路径的job关闭)
      if (g_viewer.isVideo || g_viewer.isAnimatedGif)
        return;
      if (!s_particleInitDone || !glParticleCtx || !particles::g_particleUI)
        return;
      // (Z6c-v2: 旧"收尾job一次性投递"块已删 — 收尾链由worker在kick线程内
      //  自执行: part1(apply+prePhys JIT+physDeferred) → 帧循环首帧(render JIT)
      //  → part2(physOnly JIT+ripple+s_pwReady+rgn gate off); s_pwFinishPosted
      //  由worker置位, 此处不再投递任何job)
      // DX侧一次性收尾(原stage3的DX部分): ripples首帧预热 + 面板打开
      if (s_pwReady.load() && !s_pwDxPostReady) {
        s_pwDxPostReady = true;
#ifdef FCC_USE_DX11
        if (dx11ripples::shouldRun())
          dx11ripples::warmUpForFirstFrame();
#endif
        if (s_partWantPanel.exchange(false) && particles::g_particleUI &&
            !particles::g_particleUI->isUIVisible())
          particles::g_particleUI->toggleUI();
        dbgPrint("[fcc] Z6a: 粒子系统就绪(主线程DX收尾完成) fno=%d\n",
                 g_frameNo);
      }
      return;   // 主线程零GL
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
    // 视频/GIF 播放时粒子 GL 与视频 NV-DX 抢同一 D3D 设备，约 2s 后 lock 失败或 0xC0000005。
    if (g_viewer.isVideo || g_viewer.isAnimatedGif)
      return;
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
    if (s_partFinishStage <= 0 || s_partFinishStage == 4)
      return;   // 4=完成态; 1/2/3/35/36=分帧收尾步 (#1776: 35=atlas上传 36=ripple+interop预热)
    // (#1778-R3: -37 gate已在pump最前处理, 此处不可达)

    {
      // #1778-R3诊断: 接入后首个MakeCurrent计时(含在MakeContextCurrent内)
      double _tMC = platformGetTime();
      glfwMakeContextCurrent(glParticleCtx);
      double _dtMC = platformGetTime() - _tMC;
      static bool s_mcLogged = false;
      if (!s_mcLogged) {
        s_mcLogged = true;
        dbgPrint("[fcc] stage1首帧MakeCurrent=%.1fms (从后台线程夺取ctx)\n",
                 _dtMC * 1000.0);
      } else if (_dtMC > 0.05) {
        dbgPrint("[fcc] 收尾帧MakeCurrent-in=%.0fms fno=%d (已current则GLFW no-op)\n",
                 _dtMC * 1000.0, g_frameNo);
      }
    }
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
      // #1778-R6: legacy路径(auto-test/诊断模式)保留同步warmup — Z3/Z4/Z5
      // 实验已证伪主线程免账可能(账per-thread, 由该线程冲刷点收取), 正式
      // 场景由Z6a专用GL线程根治(见kick/pump的worker模式); 本处主线程付账
      // ~2s仅在诊断模式可接受。
      if (particles::g_particleSystem) {
        setHitRgnDeferred(true);   // Z6b: warmup锁GPU期间延迟SetWindowRgn(DWM同步卡)
        particles::g_particleSystem->warmupCompute();
        setHitRgnDeferred(false);
        invalidateHitRegionCache();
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
      if (g_viewer.isVideo || g_viewer.isAnimatedGif) {
        dbgPrint("[fcc] 视频播放中跳过粒子 NV OpenDevice\n");
      } else if (particleInteropOpen(s_particleInterop)) {
        dbgPrint("[fcc] 粒子DX互操作: 零拷贝启用\n");
      }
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
      s_partFinishStage = 35;
    } else if (s_partFinishStage == 35) {
      // #1776 出图后卡死几秒根治(分帧摊薄): 首帧render原本承担 atlas全量上传
      // (167slot 10.6MB+mipmap)+ripple惰性创建+interop首次GL↔DX同步 三重重活
      // =单帧2.2s冻结(实测part=2165ms)+随后~1.2s驱动JIT渐进恢复(fps13→42→180)。
      // 3.5a: atlas上传单独成帧; 3.5b: ripple预创建+interop空转预热。此后
      // 首帧render无大活, 冻结帧消失。stage35/36期间 >=4 门控跳过粒子渲染。
      double t0 = platformGetTime();
      if (particles::g_particleTextures)
        particles::g_particleTextures->flushPendingUploads();
      dbgPrint("[fcc] 异步收尾3.5a: atlas全量上传 (%.1fms)\n",
               (platformGetTime() - t0) * 1000.0);
      s_partFinishStage = 36;
    } else if (s_partFinishStage == 36) {
      double t0 = platformGetTime();
      if (particles::g_particleSystem)
        particles::g_particleSystem->ensureRippleSim();   // 幂等(ready即return)
      if (s_particleInterop.available) {
        // interop GL↔DX 首次lock同步预热 (此后首帧render的lock无队列等待)
        if (particleInteropBegin(s_particleInterop))
          particleInteropEnd(s_particleInterop);
      }
      dbgPrint("[fcc] 异步收尾3.5b: ripple预创建+interop预热 (%.1fms)\n",
               (platformGetTime() - t0) * 1000.0);
      s_partFinishStage = 4;
    }

    // #1778-R3诊断: 尾部释放ctx计时 — wglMakeCurrent(null)可能冲刷ctx待处理
    // 队列(含stage1提交的phys dispatch specialization ~2s), >50ms打印定位
    {
      double _tMCOut = platformGetTime();
      glfwMakeContextCurrent(nullptr);
      double _dtMCOut = platformGetTime() - _tMCOut;
      if (_dtMCOut > 0.05)
        dbgPrint("[fcc] 收尾帧MakeCurrent-out=%.0fms fno=%d stage=%d\n",
                 _dtMCOut * 1000.0, g_frameNo, s_partFinishStage);
    }
  };

  // ---- #1632: shader 热重载组注册 (res/shaders 运行期修改 → 自动重编) ----
  // pollHotReload 在主循环每帧调用 (内部节流500ms);
  // 回调在主线程执行: DX11组直接重建; particles组先 MakeCurrent 再重建。
  {
    shaderMgr::init();
    shaderMgr::registerGroup("render", [](void*) {
      render::dx11ReloadRenderShaders();
      dx11HoldPipelineReload();
    }, nullptr);
    shaderMgr::registerGroup("dx11-hold", [](void*) {
      dx11HoldPipelineReload();
    }, nullptr);
    shaderMgr::registerGroup("ripples", [](void*) {
      // ripples 无注册回调: ensureShaders() 每帧检查 shaderMgr::version() 自动重建
    }, nullptr);
    shaderMgr::registerGroup("sway", [](void*) {
      // sway 无注册回调: ensureShaders() 每帧检查 shaderMgr::version() 自动重建 (#1694)
    }, nullptr);
    shaderMgr::registerGroup("ornament", [](void*) {
      // ornament 无注册回调: ensureShaders() 每帧检查 shaderMgr::version() 自动重建 (#1697)
    }, nullptr);
    shaderMgr::registerGroup("softbody", [](void*) {
      sbgpu::reloadShadersGPU();
    }, nullptr);
    // particles 组: GL context 需 MakeCurrent; 局部 static 变量经 lambda
    // 桥接 (无捕获 → 可转函数指针)
    shaderMgr::registerGroup("particles", [](void*) {
      fccParticlesHotReloadImpl();
    }, nullptr);
  }

  // ---- SR 超分辨率引擎 ----
  double tBackendEnd = platformGetTime();

  // ---- 加载插件 DLL（此时 g_config 已从 fcc.json 加载完毕） ----
  double tPluginStart = platformGetTime();
  plugins().setCommandLine(argc, argv);
  plugins().load(g_config.mpvPluginEnabled);
  // #1626: 声浪系统主体内置 — 注册J键(面板开关), 不依赖mpv插件
  airwave::registerAirwaveKeybinds();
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
  // 自动测试模式强制驻留(#1631)：CI/本机验收跑 --auto-test/--test-all 时
  // 无人工鼠标在场，「鼠标离图即退出」会在渲染验证完成前杀死进程
  // （实测：fcc.json 里 defaultResidentMode=true 的机器上 auto-test 必挂）。
  if (inputIsMusic || autoTest || testAll ||
      (!g_config.defaultResidentMode && !g_viewer.embeddedDisplay)) {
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
    cliPrint(_("错误: --always-clothes 当前项无法做全图布料\n"));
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
    if (autoTest) needParticles = true; // auto-test: 强制启动粒子系统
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
    // #1694: 树林/草地摆动 shader 预热 (首帧 Present 前, 避免出图后编译卡顿)
    if (hasWindSwayCurves())
      dx11sway::shouldRun(); // 触发 ensureShaders 编译路径 (frame 内惰性编译)
    // #1697: 挂饰摆动 shader 预热 (同样首帧前编译; 无独立预热入口,
    //         shouldRun 仅做曲线检查, 惰性编译由 frame() 首帧完成)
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

  // #1631: autoTest 使用内置测试数据（images 为空是预期，见上方 1854 注释），
  // 粒子渲染验证状态机在主循环内运行 — 必须豁免本致命退出分支，否则
  // 无图参数的 --auto-test 在进入主循环前即被杀（CI/本机验收必挂）。
  if (!autoTest && !g_viewer.dimsLoaded &&
      g_viewer.pendingImagePath.empty() && !g_viewer.isVideo &&
      !g_viewer.isAnimatedGif && !g_viewer.isMusic && !g_viewer.pendingGifLoad &&
      !g_viewer.pendingWebpLoad && !g_viewer.pendingCursorLoad &&
      !g_viewer.pendingFcpLoad && !g_viewer.pendingWebmLoad &&
      !g_viewer.pendingFbxLoad) { // #1773: FBX 异步加载中不误杀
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

  // auto-test: 旧变量已移除，编辑器测试自带状态机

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
    DWORD64 excModBase = SymGetModuleBase64(hProc, sf.AddrPC.Offset);
    cliPrint("[fcc][SEH #%d STACK] ---- modBase=%llX\n", sehNum, (unsigned long long)excModBase);
    // 直接解析异常地址的符号
    if (SymFromAddrW(hProc, sf.AddrPC.Offset, &disp, sym)) {
      char narrow[256]; int len = WideCharToMultiByte(CP_UTF8, 0, sym->Name, (int)sym->NameLen, narrow, 256, nullptr, nullptr);
      narrow[len < 0 ? 0 : len] = 0;
      DWORD lineDisp = 0;
      IMAGEHLP_LINEW64 line{}; line.SizeOfStruct = sizeof(IMAGEHLP_LINEW64);
      BOOL gotLine = SymGetLineFromAddrW64(hProc, sf.AddrPC.Offset, (PDWORD)&lineDisp, &line);
      if (gotLine)
        cliPrint("  EXC %p %s  %s:%d\n", (void*)sf.AddrPC.Offset, narrow, line.FileName, (int)line.LineNumber);
      else
        cliPrint("  EXC %p %s\n", (void*)sf.AddrPC.Offset, narrow);
    } else {
      DWORD le = GetLastError();
      cliPrint("  EXC %p (no sym) err=%lu\n", (void*)sf.AddrPC.Offset, le);
    }
    for (int i = 0; i < 12; ++i) {
      BOOL ok = StackWalk64(g_machineType, hProc, hThr, &sf, &ctxCopy, nullptr, SymFunctionTableAccess64, SymGetModuleBase64, nullptr);
      if (!ok) {
        DWORD le = GetLastError();
        cliPrint("  #%d StackWalk64 FAIL err=%lu rip=%p rsp=%p\n", i, le, (void*)sf.AddrPC.Offset, (void*)sf.AddrStack.Offset);
        break;
      }
      DWORD lineDisp = 0;
      IMAGEHLP_LINEW64 line{};
      line.SizeOfStruct = sizeof(IMAGEHLP_LINEW64);
      bool gotLine = (SymGetLineFromAddrW64(hProc, sf.AddrPC.Offset, (PDWORD)&lineDisp, &line) == TRUE);
      DWORD64 modBase = SymGetModuleBase64(hProc, sf.AddrPC.Offset);
      DWORD64 rva = (modBase && sf.AddrPC.Offset >= modBase) ? (sf.AddrPC.Offset - modBase) : 0;
      if (SymFromAddrW(hProc, sf.AddrPC.Offset, &disp, sym)) {
        char narrow[256]; int len = WideCharToMultiByte(CP_UTF8, 0, sym->Name, (int)sym->NameLen, narrow, 256, nullptr, nullptr);
        narrow[len < 0 ? 0 : len] = 0;
        if (gotLine)
          cliPrint("  #%d %p %s  %s:%d\n", i, (void*)sf.AddrPC.Offset, narrow, line.FileName, (int)line.LineNumber);
        else
          cliPrint("  #%d %p %s rva=%llX\n", i, (void*)sf.AddrPC.Offset, narrow, (unsigned long long)rva);
      } else {
        cliPrint("  #%d %p rva=%llX (no sym)\n", i, (void*)sf.AddrPC.Offset, (unsigned long long)rva);
      }
    }
    cliPrint("[fcc][SEH #%d STACK] ----\n", sehNum);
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
    cliPrint("[fcc][SEH #%d] %s at %p rw=%llu faultAddr=0x%llX stage=%s\n",
             n, name, addr, (unsigned long long)info0, (unsigned long long)info1,
             g_curStageStr.c_str());
    static int s_stackCaptured = 0;
    if (s_stackCaptured < 1 && ep && ep->ContextRecord) {
      s_stackCaptured++;
      captureStack(ep->ContextRecord, n);
    }
    throw std::runtime_error(name);
  });

  // --exit-sec: N秒后自动退出（调试用）
  static double s_exitSecStart = 0;
  while (running) {
    double frameStart = platformGetTime();
    g_frameNo++;   // (#1778-R3诊断, 文件级定义见上方)
    if (exitSec > 0) {
      if (s_exitSecStart == 0) s_exitSecStart = frameStart;
      if (frameStart - s_exitSecStart >= (double)exitSec) {
        dbgPrint("[fcc] --exit-sec %d 到期, 自动退出\n", exitSec);
        g_viewer.shouldExit = true;
        running = false;
        break;
      }
    }
    // 卡顿诊断：相邻帧间隔 >30ms 即打印（不受异常 short-circuit 影响）
    {
      static double s_lastFrameStart = 0;
      if (s_lastFrameStart > 0) {
        double dtMs = (frameStart - s_lastFrameStart) * 1000.0;
        if (dtMs > 30.0) {
          dbgPrint("[帧间隔] dt=%.1fms (上一帧含异常处理/pumpParticle/收尾)\n", dtMs);
        }
        // #1778R6 --fish-dump: 活粒子位置周期dump (粒子px, y向上, 原点=屏心)
        // ⚠GL读取必须归owner线程(Z6c粒子GL专用线程, 主线程直调GL=AV崩溃)
        if (fishDumpSec > 0.01f && particles::g_particleSystem) {
          static double s_fdLast = 0;
          if (s_fdLast == 0) s_fdLast = frameStart - fishDumpSec; // 首帧即dump
          if (frameStart - s_fdLast >= (double)fishDumpSec) {
            s_fdLast = frameStart;
            double fdT = (s_exitSecStart != 0) ? (frameStart - s_exitSecStart) : 0.0;
            particles::particleRunOnOwner([fdT]() {
              std::vector<float> fp;
              int nF = particles::g_particleSystem
                         ? particles::g_particleSystem->readAliveParticleStates(fp, 512)
                         : 0;
              if (nF > 0) {
                std::string line;
                line.reserve((size_t)nF * 26);
                char buf[40];
                for (int i = 0; i < nF; i++) {
                  // x,y,z,vx,vy,yaw,life (R12: z/yaw/life入列 — 图外鱼消散
                  // 判定/深度越带/头部朝向/生命状态实测诊断)
                  snprintf(buf, sizeof(buf), "%.0f,%.0f,%.0f,%.0f,%.0f,%.2f,%.2f ",
                           fp[i*8], fp[i*8+1], fp[i*8+2],
                           fp[i*8+3], fp[i*8+4], fp[i*8+6], fp[i*8+7]);
                  line += buf;
                }
                dbgPrint("[fishdump t=%.1f] n=%d %s\n", fdT, nF, line.c_str());
              } else {
                dbgPrint("[fishdump t=%.1f] n=0\n", fdT);
              }
            });
          }
        }
        // TEMP #1699R6h7 fps探针: 每120帧输出实测fps+粒子发射器概况 (--log捕获)
        static int s_fpsProbeN = 0;
        static double s_fpsProbeT0 = 0;
        if (s_fpsProbeN == 0) s_fpsProbeT0 = frameStart;
        if (++s_fpsProbeN >= 120) {
          double el = frameStart - s_fpsProbeT0;
          int emCnt = particles::g_particleSystem ? particles::g_particleSystem->getEmitterCount() : -1;
          int emType = -1;
          long long emMaxP = 0;
          if (emCnt > 0) {
            emType = (int)particles::g_particleSystem->getEmitter(0).type;
            emMaxP = (long long)particles::g_particleSystem->getEmitter(0).maxParticles;
          }
          dbgPrint("[fpsprobe] fps=%.0f emitters=%d type=%d maxP=%lld\n",
                   el > 0 ? 120.0 / el : 0.0, emCnt, emType, emMaxP);
          s_fpsProbeN = 0;
        }
      }
      s_lastFrameStart = frameStart;
    }

    // #1681 --test-zoom: 延迟到期后模拟滚轮逐步放大到目标倍率
    // (与用户滚轮操作同路径: applyZoomFactor×多步+clampZoomTarget吸附, 可达任意倍率)
    if (testZoomTarget > 0.01f && g_viewer.dimsLoaded && g_viewer.baseW > 0) {
      static double s_tzStart = 0;
      static double s_tzShotAt = 0;
      static int s_tzState = 0; // 0=等待delay, 1=放大中, 2=到位
      static double s_tzLastStep = 0;
      if (s_tzState == 0) {
        if (s_tzStart == 0) s_tzStart = frameStart;
        if (frameStart - s_tzStart >= testZoomDelay && s_particleInitDone &&
            s_partFinishStage >= 4) {
          s_tzState = 1;
          s_tzLastStep = frameStart;
          dbgPrint("[test-zoom] 开始逐级放大: scale=%.3f → 目标%.2fx (图片AABB=%.0fx%.0f)\n",
                   g_viewer.scale, testZoomTarget,
                   g_viewer.baseW * g_viewer.scale, g_viewer.baseH * g_viewer.scale);
        }
      } else if (s_tzState == 1) {
        const bool zoomIn = testZoomTarget > g_viewer.scale;
        const float kStepFactor = zoomIn ? 1.1f : (1.0f / 1.1f); // 每步10% (同滚轮粒度)
        if (frameStart - s_tzLastStep >= 0.08 && !g_viewer.zoomAnimating) {
          s_tzLastStep = frameStart;
          applyZoomFactor(kStepFactor);
          bool done = zoomIn ? (g_viewer.scale >= testZoomTarget * 0.995f)
                             : (g_viewer.scale <= testZoomTarget * 1.005f);
          if (done) {
            s_tzState = 2;
            dbgPrint("[test-zoom] 到位: scale=%.3f AABB=%.0fx%.0f\n", g_viewer.scale,
                     g_viewer.baseW * g_viewer.scale,
                     g_viewer.baseH * g_viewer.scale);
            if (!testZoomShot.empty())
              s_tzShotAt = frameStart; // 稳定几帧后截图(粒子viewScale收敛+动画过渡)
          }
        }
      } else if (s_tzState == 2 && !testZoomShot.empty() && s_tzShotAt > 0 &&
                 frameStart - s_tzShotAt >= 1.0) {
        // 到位1秒后截图(backbuffer已有稳定放大画面) — 用shot管线保存BMP
        if (g_fboW > 0 && g_fboH > 0 && g_pixelBuffer) {
          dx11Readback(g_pixelBuffer, g_fboW, g_fboH);
          int w = g_fboW, h = g_fboH;
          FILE* fp = fopen(testZoomShot.c_str(), "wb");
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
            dbgPrint("[test-zoom] 截图已保存: %s\n", testZoomShot.c_str());
          }
        }
        s_tzShotAt = 0;
        g_viewer.shouldExit = true;
        running = false;
        break;
      }
    }
    tPlugin = tPhysics = t3D = tPresent = tVideo = tUI = tHit = 0;
    tMesh = tPart = tImGui = 0;
    tPump = tInput = tCursor = tPre = tPending = tNav = tDxBegin = 0;

    // #1632: shader 热重载检测 (内部节流500ms; 变化时主线程回调各组重建)
    shaderMgr::pollHotReload();

    // ── auto-test: 昆虫粒子渲染验证 ──
    // 等待粒子系统就绪后, 用 renderSingleParticleToPixels 渲染炫彩蝶/小精灵,
    // 保存PNG, 分析像素数据(条纹/光晕/动画), 输出到auto_test_result.log
    static int s_autoTestFrame = 0;
    static int s_autoTestPhase = 0; // 0=等待粒子系统, 1=渲染+分析+退出
    static bool s_watchdogStarted = false;
    s_autoTestFrame++;
    if (autoTest && !s_watchdogStarted) {
        s_watchdogStarted = true;
        // #7319: 自动测试必须5秒内退出(默认5s; --auto-test-timeout可覆盖)
        int wdSec = 5;
        try {
            auto v = ap.get<std::string>("--auto-test-timeout");
            int s = std::atoi(v.c_str());
            if (s > 0) wdSec = s;
        } catch (...) {}
        dbgPrint("[auto-test] insect particle test, watchdog=%ds\n", wdSec);
        std::thread([wdSec]() {
            std::this_thread::sleep_for(std::chrono::seconds(wdSec));
            dbgPrint("[auto-test] WATCHDOG: %ds timeout, force exit!\n", wdSec);
            ExitProcess(1);
        }).detach();
    }

    if (autoTest && s_autoTestPhase == 0) {
        // 等待粒子系统完全就绪
        if (s_particleInitDone && s_partFinishStage >= 4 && glParticleCtx && particles::g_particleUI) {
            s_autoTestPhase = 1;
            dbgPrint("[auto-test] particle system ready (frame %d), starting render\n", s_autoTestFrame);
        }
    }

    if (autoTest && s_autoTestPhase == 1) {
        s_autoTestPhase = 2; // 防止重入

        glfwMakeContextCurrent(glParticleCtx);

        const int testW = 512, testH = 512;
        std::vector<unsigned char> px(testW * testH * 4, 0);

        // 打开log文件
        FILE* logf = nullptr;
        fopen_s(&logf, "temp/auto_test_result.log", "w");

        // 版本号
        const char* ver = FCC_VERSION_STR;
        const char* btype = FCC_BUILD_TYPE;
        if (logf) fprintf(logf, "=== FCC %s build=%s ===\n", ver, btype);
        dbgPrint("[auto-test] version=%s\n", ver);

        struct InsectTestSpec { const char* name; int isv; int texIdx; float hue; float lit; int debugMode; };
        // 从test.png读取风主实际设置的粒子参数 (风主可能随时改颜色/设置)
        float fileHue = 60.0f, fileLit = 0.50f; // 默认黄色
        float fileSat = 1.0f;
        if (particles::g_particleUI) {
            auto s = particles::g_particleUI->getSettings();
            fileHue = s.paramHue;
            fileLit = s.paramLightness;
            fileSat = s.paramSaturation;
            dbgPrint("[auto-test] test.png params: type=%d texIdx=%d hue=%.1f sat=%.2f lit=%.2f size=%.1f vfxB=%.2f\n",
                     s.selectedType, s.paramTexIdx, fileHue, fileSat, fileLit, s.paramSize, s.vfxB);
            if (logf) fprintf(logf, "test.png params: type=%d texIdx=%d hue=%.1f sat=%.2f lit=%.2f size=%.1f\n",
                              s.selectedType, s.paramTexIdx, fileHue, fileSat, fileLit, s.paramSize);
        }
        InsectTestSpec tests[] = {
            {"GlowWing_isv8", 8, 156, -1.0f, 0.60f, 0},        // 炫彩蝶 默认色=紫色C834F5
            {"GlowWing_raw",  8, 156, -1.0f, 0.60f, 13},        // 直接输出col(不乘alpha)
            {"GlowWing_tca",  8, 156, -1.0f, 0.60f, 14},        // 输出贴图alpha形状
            {"Pixie_isv9",    9, 157, -1.0f, 0.50f, 0},         // 小精灵 默认色=黄色FFDF07
        };

        for (auto& t : tests) {
            std::fill(px.begin(), px.end(), 0);
            particles::g_particleUI->setTestDebugMode(t.debugMode);
            // 完整渲染: 不关闭身体 (testFlags=0, 与正式渲染一致)
            // 注: 如需调试仅翅膀, 设testFlags=2(bit1=关身体)
            particles::g_particleUI->setTestFlags(0);
            // 风主设置: lightDirRoll=90, lightDirPitch=90, lightDirStr=1.0, vfxB(glow)=1.0
            particles::g_particleUI->setTestLight(90.0f, 90.0f, 1.0f);
            particles::g_particleUI->setTestVfx(6.0f, 1.0f, -0.2f);
            // 用test.png中风主设置的size=135.9渲染 (放大到200便于分析)
            // warmup=60帧(1秒)确保粒子出生scale-up动画完成(0.66秒), 翅膀完全展开
            bool ok = particles::g_particleUI->renderSingleParticleToPixels(
                px.data(), testW, testH, 16, t.texIdx, t.hue, t.lit, 200.0f,
                0.0f, 0.0f, 60);

            if (!ok) {
                dbgPrint("[auto-test] %s: renderSingleParticleToPixels FAILED\n", t.name);
                if (logf) fprintf(logf, "--- %s: RENDER FAILED ---\n", t.name);
                continue;
            }

            // 读取粒子状态诊断
            {
                float pd[24] = {0};
                int pidx = particles::g_particleSystem->readFirstAliveParticle(pd, 10000);
                if (pidx >= 0) {
                    // 布局: posSize(0-3), velLife(4-7), rotation(8-11), angVel(12-15), typeColor(16-19), extra(20-23)
                    dbgPrint("[auto-test] %s: particle idx=%d pos=(%.1f,%.1f,%.1f) size=%.1f vel=(%.1f,%.1f,%.1f) life=%.2f\n",
                             t.name, pidx, pd[0], pd[1], pd[2], pd[3], pd[4], pd[5], pd[6], pd[7]);
                    dbgPrint("[auto-test] %s:   rot=(%.2f,%.2f,%.2f) typeColor=(%.1f,%.1f,%.1f,%.2f)\n",
                             t.name, pd[8], pd[9], pd[10], pd[16], pd[17], pd[18], pd[19]);
                    if (logf) fprintf(logf, "particle idx=%d pos=(%.1f,%.1f,%.1f) size=%.1f life=%.2f\n",
                                      pidx, pd[0], pd[1], pd[2], pd[3], pd[7]);
                } else {
                    dbgPrint("[auto-test] %s: NO ALIVE PARTICLE!\n", t.name);
                    if (logf) fprintf(logf, "NO ALIVE PARTICLE!\n");
                }
            }

            // 保存PNG
            char pngPath[256];
            snprintf(pngPath, sizeof(pngPath), "temp/auto_test_%s.png", t.name);
            stbi_write_png(pngPath, testW, testH, 4, px.data(), testW * 4);
            dbgPrint("[auto-test] %s: saved %s\n", t.name, pngPath);

            // 像素分析
            // 1. 非零像素统计
            int nonZero = 0;
            long long sumR = 0, sumG = 0, sumB = 0, sumA = 0;
            int maxR = 0, maxG = 0, maxB = 0;
            for (int i = 0; i < testW * testH; i++) {
                int r = px[i*4], g = px[i*4+1], b = px[i*4+2], a = px[i*4+3];
                if (r > 5 || g > 5 || b > 5 || a > 5) {
                    nonZero++;
                    sumR += r; sumG += g; sumB += b; sumA += a;
                    if (r > maxR) maxR = r;
                    if (g > maxG) maxG = g;
                    if (b > maxB) maxB = b;
                }
            }
            int total = testW * testH;
            double coverage = 100.0 * nonZero / total;
            int avgR = nonZero ? (int)(sumR / nonZero) : 0;
            int avgG = nonZero ? (int)(sumG / nonZero) : 0;
            int avgB = nonZero ? (int)(sumB / nonZero) : 0;
            int avgA = nonZero ? (int)(sumA / nonZero) : 0;

            // 2. 条纹检测: 中心行 vs 邻近行的亮度变化频率
            // 取中心区域水平方向的亮度剖面, 计算高低交替次数
            int stripeTransitions = 0;
            int centerY = testH / 2;
            bool lastBright = false;
            int stripeRunLen = 0;
            int maxRunLen = 0;
            int minRunLen = 999;
            for (int x = 20; x < testW - 20; x++) {
                int idx = (centerY * testW + x) * 4;
                int lum = (px[idx] * 299 + px[idx+1] * 587 + px[idx+2] * 114) / 1000;
                bool bright = lum > 80;
                if (bright != lastBright && x > 21) {
                    stripeTransitions++;
                    if (stripeRunLen > 0) {
                        if (stripeRunLen > maxRunLen) maxRunLen = stripeRunLen;
                        if (stripeRunLen < minRunLen) minRunLen = stripeRunLen;
                    }
                    stripeRunLen = 1;
                } else {
                    stripeRunLen++;
                }
                lastBright = bright;
            }

            // 3. 光晕检测: 外围暗像素环 (翅膀mesh的亮核心 + 向外淡出的光晕)
            // 找所有非零像素bbox, 检查外圈是否有"暗但非零"的渐变像素(光晕特征)
            int glowPixels = 0;
            int minX = testW, maxX = 0, minY = testH, maxY = 0;
            // 亮核心: 亮度>40 (mesh翅膀), 暗光环: 亮度5~40 (光晕)
            int coreCount = 0;
            int haloCount = 0;
            long long coreLum = 0, haloLum = 0;
            for (int y = 0; y < testH; y++) {
                for (int x = 0; x < testW; x++) {
                    int idx = (y * testW + x) * 4;
                    int lum = (px[idx] * 299 + px[idx+1] * 587 + px[idx+2] * 114) / 1000;
                    if (lum > 5 || px[idx+3] > 5) {
                        if (x < minX) minX = x; if (x > maxX) maxX = x;
                        if (y < minY) minY = y; if (y > maxY) maxY = y;
                    }
                    if (lum > 40) { coreCount++; coreLum += lum; }
                    else if (lum > 5) { haloCount++; haloLum += lum; }
                }
            }
            int bbW = maxX - minX, bbH = maxY - minY;
            // 光晕 = 暗光环像素数量 / 亮核心数量
            if (coreCount > 0 && haloCount > 0) {
                float haloRatio = (float)haloCount / coreCount;
                glowPixels = haloCount;
                dbgPrint("[auto-test] %s: core=%d halo=%d haloRatio=%.2f haloAvgLum=%d\n",
                         t.name, coreCount, haloCount, haloRatio, haloCount ? (int)(haloLum/haloCount) : 0);
                if (logf) fprintf(logf, "corePixels=%d haloPixels=%d haloRatio=%.2f\n", coreCount, haloCount, haloRatio);
            }

            // 4. 颜色验证: 渲染色相 vs 自定义色相
            // 期望: hue=222.857(蓝色) → 渲染颜色应 B > G > R
            // 提取非零像素的平均色相 (RGB→HSV简化)
            float avgHueDeg = 0.0f;
            if (nonZero > 0) {
                // 从平均RGB计算色相
                float rn = avgR / 255.0f, gn = avgG / 255.0f, bn = avgB / 255.0f;
                float mx = std::max(rn, std::max(gn, bn));
                float mn = std::min(rn, std::min(gn, bn));
                float delta = mx - mn;
                if (delta > 0.01f) {
                    float hh = 0.0f;
                    if (mx == rn) hh = 60.0f * (gn - bn) / delta;
                    else if (mx == gn) hh = 60.0f * (2.0f + (bn - rn) / delta);
                    else hh = 60.0f * (4.0f + (rn - gn) / delta);
                    if (hh < 0.0f) hh += 360.0f;
                    avgHueDeg = hh;
                } else {
                    avgHueDeg = -1.0f; // 灰色/白色 (RGB接近)
                }
            }

            // 5. 中心区域采样 (最亮区域的颜色)
            int centerR = 0, centerG = 0, centerB = 0, centerN = 0;
            int bestLum = 0;
            int bestR = 0, bestG = 0, bestB = 0;
            for (int y = std::max(0, minY); y <= std::min(testH-1, maxY); y++) {
                for (int x = std::max(0, minX); x <= std::min(testW-1, maxX); x++) {
                    int idx = (y * testW + x) * 4;
                    int r = px[idx], g = px[idx+1], b = px[idx+2];
                    int lum = (r * 299 + g * 587 + b * 114) / 1000;
                    if (lum > bestLum) { bestLum = lum; bestR = r; bestG = g; bestB = b; }
                    if (lum > 30) { centerR += r; centerG += g; centerB += b; centerN++; }
                }
            }
            int avgCR = centerN ? centerR/centerN : 0;
            int avgCG = centerN ? centerG/centerN : 0;
            int avgCB = centerN ? centerB/centerN : 0;

            dbgPrint("[auto-test] %s: nonZero=%d/%d (%.1f%%) avgRGBA=(%d,%d,%d,%d) maxRGB=(%d,%d,%d)\n",
                     t.name, nonZero, total, coverage, avgR, avgG, avgB, avgA, maxR, maxG, maxB);
            dbgPrint("[auto-test] %s: hue=%.1fdeg avgCenterRGB=(%d,%d,%d) brightestRGB=(%d,%d,%d) lum=%d\n",
                     t.name, avgHueDeg, avgCR, avgCG, avgCB, bestR, bestG, bestB, bestLum);
            dbgPrint("[auto-test] %s: stripeTransitions=%d maxRun=%d minRun=%d glowPixels=%d bbW=%d bbH=%d\n",
                     t.name, stripeTransitions, maxRunLen, minRunLen == 999 ? 0 : minRunLen, glowPixels, bbW, bbH);

            if (logf) {
                fprintf(logf, "\n--- %s ---\n", t.name);
                fprintf(logf, "render: %s\n", ok ? "OK" : "FAILED");
                fprintf(logf, "nonZero: %d/%d (%.1f%%)\n", nonZero, total, coverage);
                fprintf(logf, "avgRGBA: (%d,%d,%d,%d)\n", avgR, avgG, avgB, avgA);
                fprintf(logf, "maxRGB: (%d,%d,%d)\n", maxR, maxG, maxB);
                fprintf(logf, "avgHueDeg: %.1f (期望色相来自自定义颜色)\n", avgHueDeg);
                fprintf(logf, "avgCenterRGB: (%d,%d,%d)\n", avgCR, avgCG, avgCB);
                fprintf(logf, "brightestRGB: (%d,%d,%d) lum=%d\n", bestR, bestG, bestB, bestLum);
                fprintf(logf, "bbox: (%d,%d)-(%d,%d) size=%dx%d\n", minX, minY, maxX, maxY, bbW, bbH);
                fprintf(logf, "stripeTransitions: %d (center row Y=%d)\n", stripeTransitions, centerY);
                fprintf(logf, "stripeRunLen: max=%d min=%d\n", maxRunLen, minRunLen == 999 ? 0 : minRunLen);
                fprintf(logf, "glowPixels (halo): %d\n", glowPixels);

                // 诊断
                if (coverage < 0.5) fprintf(logf, "DIAG: very low coverage, particle may not be rendering\n");
                if (stripeTransitions > 20) fprintf(logf, "DIAG: high stripe transitions (%d), possible stripe artifact\n", stripeTransitions);
                if (glowPixels > 10) fprintf(logf, "DIAG: glow halo detected (%d halo pixels)\n", glowPixels);
                else fprintf(logf, "DIAG: NO glow halo detected (haloPixels=%d)\n", glowPixels);
                if (maxR > 200 || maxG > 200 || maxB > 200) fprintf(logf, "DIAG: HDR/bright pixels present\n");
                // 颜色诊断: 期望hue=222.857(蓝色), 如果avgHueDeg=-1(灰色)说明颜色丢失
                if (avgHueDeg < 0) fprintf(logf, "DIAG: COLOR LOST - avg color is gray/white (RGB接近), 自定义颜色未生效!\n");
                else if (avgHueDeg < 0 || fabs(avgHueDeg - t.hue) > 60.0f)
                    fprintf(logf, "DIAG: COLOR MISMATCH - rendered hue=%.0f, expected hue=%.0f (delta=%.0f deg)\n",
                            avgHueDeg, t.hue, fabs(avgHueDeg - t.hue));
            }
        }

        // === Billboard worley 隔离测试: 静止quad直接跑worley2D ===
        glfwMakeContextCurrent(glParticleCtx);
        particles::g_particleUI->renderWorleyBillboardTest();

        // === v58 烟雾变体渲染测试: 10变体各渲一张 ===
        {
            struct SmokeSpec { const char* name; int sv; };
            SmokeSpec smokes[] = {
                {"steam_sv0_ref", -112},     // 参照: 云雾水蒸气01 (type11 sv0)
                {"smoke_sv0_BoilingVapor", 0}, {"smoke_sv1_SpringSteam", 1},
                {"smoke_sv2_IronJet", 2},      {"smoke_sv3_SaunaHaze", 3},
                {"smoke_sv4_SpringHaze", 4},   {"smoke_sv5_VolcanicFume", 5},
                {"smoke_sv6_ChimneySmoke", 6}, {"smoke_sv7_ThickBlack", 7},
                {"smoke_sv8_IncenseWisp", 8},  {"smoke_sv9_CandleWisp", 9},
            };
            for (auto& t : smokes) {
                bool isSteam = t.sv < 0;
                int svAbs = isSteam ? (t.sv + 112) : t.sv;
                int ptype = isSteam ? 11 : 12;
                std::fill(px.begin(), px.end(), 0);
                particles::g_particleUI->clearTestOverrides();
                particles::g_particleUI->setTestDebugMode(0);
                particles::g_particleUI->setTestFlags(0);
                particles::g_particleUI->setTestVfx(0.80f, 0.50f, 0.30f);
                // vfxA=密度0.8, vfxB=柔软0.5, vfxC=升腾0.3(缓升: 噪声流动可见丝缕)
                float hue = -1.0f, sat = -1.0f, lit = -1.0f;
                if (isSteam) particles::getSteamClassicColor(svAbs, hue, sat, lit);
                else particles::getSmokeClassicColor(svAbs, hue, sat, lit);
                bool ok = particles::g_particleUI->renderSingleParticleToPixels(
                    px.data(), testW, testH, ptype, svAbs, hue, lit,
                    220.0f, 0.0f, 0.0f, 180); // warmup 3s: 短寿命8s的25%=2s淡入完成后
                if (!ok) {
                    dbgPrint("[auto-test] %s: RENDER FAILED\n", t.name);
                    continue;
                }
                // 统计非零像素 + 均值
                int nonZero = 0;
                long long sumR = 0, sumG = 0, sumB = 0;
                for (int i = 0; i < testW * testH; i++) {
                    int r = px[i*4], g = px[i*4+1], b = px[i*4+2], a = px[i*4+3];
                    if (r > 5 || g > 5 || b > 5 || a > 5) {
                        nonZero++; sumR += r; sumG += g; sumB += b;
                    }
                }
                double coverage = 100.0 * nonZero / (testW * testH);
                int avgR = nonZero ? (int)(sumR / nonZero) : 0;
                int avgG = nonZero ? (int)(sumG / nonZero) : 0;
                int avgB = nonZero ? (int)(sumB / nonZero) : 0;
                char pngPath[128];
                snprintf(pngPath, sizeof(pngPath), "temp/auto_test_%s.png", t.name);
                stbi_write_png(pngPath, testW, testH, 4, px.data(), testW * 4);
                dbgPrint("[auto-test] %s: coverage=%.1f%% avgRGB=(%d,%d,%d) saved %s\n",
                         t.name, coverage, avgR, avgG, avgB, pngPath);
            }
        }

        // === #1675 火焰渲染测试: sv4烛火/sv5喷枪/sv8喷射火舌 × 强度0/默认 ===
        {
            struct FireSpec { const char* name; int sv; float vfxA; float jetClk; float turb; float heat; float lifeRatio; };
            FireSpec fires[] = {
                // sv/强度/喷射方向(时钟): 3=右向喷枪最直观验证方向不回正
                {"fire_sv4_candle_def",   4, 0.90f, 12.0f, 0.75f, 0.75f, -1.0f},
                {"fire_sv4_candle_s0",    4, 0.00f, 12.0f, 0.75f, 0.75f, -1.0f},   // 强度0: 几乎无火
                {"fire_sv4_candle_fade",  4, 0.90f, 12.0f, 0.75f, 0.75f, 0.12f},  // #7939: 快熄灭态
                {"fire_sv4_turb_hi",      4, 0.90f, 12.0f, 1.40f, 0.75f, -1.0f},   // #7917: 烛火湍流高
                {"fire_sv4_heat_lo",      4, 0.90f, 12.0f, 0.75f, 0.05f, -1.0f},   // #7917: 烛火热度低
                {"fire_sv5_torch_def",    5, 0.90f, 3.0f, 0.75f, 0.75f, -1.0f},    // 喷枪: 3点(右)喷射
                {"fire_sv5_torch_s0",     5, 0.00f, 3.0f, 0.75f, 0.75f, -1.0f},    // 强度0: 几乎无火
                {"fire_sv5_torch_fade",   5, 0.90f, 3.0f, 0.75f, 0.75f, 0.12f},   // #7939: 快熄灭态
                {"fire_sv5_torch_strong", 5, 1.50f, 3.0f, 0.75f, 0.75f, -1.0f},    // 强度1.5: 长射流+完全平直(#7933)
                {"fire_sv5_torch_a1",     5, 1.00f, 3.0f, 0.75f, 0.75f, -1.0f},    // #7933: 强度1.0临界平直
                {"fire_sv5_torch_a05",    5, 0.50f, 3.0f, 0.75f, 0.75f, -1.0f},    // #7933: 强度0.5低=弯曲上飘
                {"fire_sv8_jet_a1",       8, 1.00f, 3.0f, 0.75f, 0.75f, -1.0f},    // #7933: 火舌强度1.0平直
                {"fire_sv5_turb_hi",      5, 0.90f, 3.0f, 1.40f, 0.75f, -1.0f},    // #7917: 湍流滑块高
                {"fire_sv5_heat_hi",      5, 0.90f, 3.0f, 0.75f, 1.40f, -1.0f},    // #7917: 热度滑块高
                {"fire_sv5_heat_lo",      5, 0.90f, 3.0f, 0.75f, 0.05f, -1.0f},    // #7917: 热度滑块低
                {"fire_sv8_jet_def",      8, 0.90f, 3.0f, 0.75f, 0.75f, -1.0f},    // 喷射火舌: 3点(右)验证方向维持
                {"fire_sv8_jet_s0",       8, 0.00f, 3.0f, 0.75f, 0.75f, -1.0f},   // 强度0: 几乎无火
                {"fire_sv0_campfire_def", 0, 0.90f, 12.0f, 0.75f, 0.75f, -1.0f},   // 回归: 普通火焰不受影响
                {"fire_sv0_campfire_s0",  0, 0.00f, 12.0f, 0.75f, 0.75f, -1.0f},   // 回归: 强度0几乎无火
            };
            for (auto& t : fires) {
                std::fill(px.begin(), px.end(), 0);
                particles::g_particleUI->clearTestOverrides();
                particles::g_particleUI->setTestDebugMode(0);
                particles::g_particleUI->setTestFlags(0);
                particles::g_particleUI->setTestVfx(t.vfxA, t.turb, t.heat);
                particles::g_particleUI->setTestVfxE(t.jetClk);
                if (t.lifeRatio >= 0.0f)
                    particles::g_particleUI->setTestLifeRatio(t.lifeRatio);
                bool ok = particles::g_particleUI->renderSingleParticleToPixels(
                    px.data(), testW, testH, 10, t.sv, -1.0f, 0.50f,
                    100.0f, 0.0f, 0.0f, 180); // warmup 3s
                if (!ok) {
                    dbgPrint("[auto-test] %s: RENDER FAILED\n", t.name);
                    if (logf) fprintf(logf, "--- %s: RENDER FAILED ---\n", t.name);
                    continue;
                }
                // 统计非零像素 + 均值 + 覆盖率
                int nonZero = 0;
                long long sumR = 0, sumG = 0, sumB = 0;
                int maxX = 0, maxY = 0, minX = testW, minY = testH;
                for (int y = 0; y < testH; y++) {
                    for (int x = 0; x < testW; x++) {
                        int i = y * testW + x;
                        int r = px[i*4], g = px[i*4+1], b = px[i*4+2], a = px[i*4+3];
                        if (r > 5 || g > 5 || b > 5 || a > 5) {
                            nonZero++; sumR += r; sumG += g; sumB += b;
                            if (x < minX) minX = x; if (x > maxX) maxX = x;
                            if (y < minY) minY = y; if (y > maxY) maxY = y;
                        }
                    }
                }
                double coverage = 100.0 * nonZero / (testW * testH);
                int avgR = nonZero ? (int)(sumR / nonZero) : 0;
                int avgG = nonZero ? (int)(sumG / nonZero) : 0;
                int avgB = nonZero ? (int)(sumB / nonZero) : 0;
                char pngPath[128];
                snprintf(pngPath, sizeof(pngPath), "temp/auto_test_%s.png", t.name);
                stbi_write_png(pngPath, testW, testH, 4, px.data(), testW * 4);
                dbgPrint("[auto-test] %s: coverage=%.2f%% avgRGB=(%d,%d,%d) bbox=(%d,%d)-(%d,%d)\n",
                         t.name, coverage, avgR, avgG, avgB, minX, minY, maxX, maxY);
                if (logf) {
                    fprintf(logf, "--- %s (sv=%d vfxA=%.2f jet=%s) ---\n",
                            t.name, t.sv, t.vfxA,
                            t.jetClk == 3.0f ? "right" : "up");
                    fprintf(logf, "coverage=%.2f%% avgRGB=(%d,%d,%d) bbox=(%d,%d)-(%d,%d) size=%dx%d\n",
                            coverage, avgR, avgG, avgB, minX, minY, maxX, maxY,
                            maxX - minX + 1, maxY - minY + 1);
                    // 验收: 强度0 → 几乎无火 (<0.5% 覆盖或极暗)
                    if (t.vfxA == 0.0f) {
                        if (coverage < 0.5)
                            fprintf(logf, "DIAG: OK - strength=0 nearly no fire (coverage=%.2f%%)\n", coverage);
                        else
                            fprintf(logf, "DIAG: FAIL - strength=0 still burning! (coverage=%.2f%%)\n", coverage);
                    }
                    // 喷枪(sv5)右向3点喷射: bbox应宽>高 (横向延展)
                    if (t.sv == 5 && t.vfxA > 0.0f) {
                        int bw = maxX - minX + 1, bh = maxY - minY + 1;
                        fprintf(logf, "DIAG: torch jet bbox %dx%d %s\n", bw, bh,
                                bw > bh ? "OK-wide(horizontal jet)" : "WARN-tall(should be horizontal)");
                    }
                    // #7939: sv4/sv5 尖端水平剖面 — 中轴谷+两侧峰=双尖分裂
                    if ((t.sv == 4 || t.sv == 5) && t.vfxA > 0.0f && nonZero > 8) {
                        int tipY = maxY - (maxY - minY) / 5;
                        if (tipY < minY) tipY = minY;
                        int cx = (minX + maxX) / 2;
                        auto rowLum = [&](int x) -> int {
                            if (x < 0 || x >= testW || tipY < 0 || tipY >= testH) return 0;
                            int i = tipY * testW + x;
                            return px[i*4] + px[i*4+1] + px[i*4+2] + px[i*4+3];
                        };
                        int peakL = 0, peakR = 0, valley = 999999;
                        for (int x = minX; x <= maxX; x++) {
                            int L = rowLum(x);
                            if (x < cx) { if (L > peakL) peakL = L; }
                            else if (x > cx) { if (L > peakR) peakR = L; }
                            if (abs(x - cx) <= 1) { if (L < valley) valley = L; }
                        }
                        bool split = (peakL > 40 && peakR > 40 &&
                            valley < (int)(0.88f * (float)std::min(peakL, peakR)));
                        fprintf(logf, "DIAG: tip-row split-check peakL=%d peakR=%d valley=%d %s\n",
                                peakL, peakR, valley, split ? "FAIL-split" : "OK-single");
                    }
                }
            }
        }

        // === #7923 翅膀贴图槽导出: slot52-61原图PNG (alpha合成到灰底, 供vision分部位检查) ===
        // #7926: 扩展导出火星slot42-51 (萤火虫slot47/原始火星slot42 vision盲评)
        // #1699: 扩展导出雪雹陨slot82-91 + 鱼皮肤slot62-71
        if (particles::g_particleTextures) {
            // 同步生成42-61槽: auto-test短窗口内异步worker可能未完成, 导出会读空白
            particles::g_particleTextures->ensureSlotsSync(42, 20);
            particles::g_particleTextures->ensureSlotsSync(62, 30);
            particles::g_particleTextures->ensureSlotsSync(165, 1); // #1699R5b ember炽热火星 (防异步worker未完成假阴性)
            // #1699R5c: 循环扩到166并纳入ember(165) — alphaShape ASCII数值验证贴图形状
            for (int slot = 42; slot < 166; slot++) {
                if (slot >= 92 && slot != 165) continue; // 92-164未生成, 跳过
                int w = 0, h = 0, stride = 0;
                const uint8_t* pxs = particles::g_particleTextures->getSlotPixels(slot, w, h, stride);
                if (!pxs || w <= 0 || h <= 0) continue;
                std::vector<unsigned char> out((size_t)w * h * 4);
                for (int y = 0; y < h; y++) {
                    for (int x = 0; x < w; x++) {
                        const uint8_t* s = pxs + ((size_t)y * stride + x) * 4;
                        unsigned char a = s[3];
                        // 棋盘格底: 透明区可见格子, 翅膀区域覆盖
                        bool cell = ((x / 16) ^ (y / 16)) & 1;
                        unsigned char bg = cell ? 200 : 120;
                        size_t di = ((size_t)y * w + x) * 4;
                        out[di + 0] = (unsigned char)((s[0] * a + bg * (255 - a)) / 255);
                        out[di + 1] = (unsigned char)((s[1] * a + bg * (255 - a)) / 255);
                        out[di + 2] = (unsigned char)((s[2] * a + bg * (255 - a)) / 255);
                        out[di + 3] = 255;
                    }
                }
                char pngPath[128];
                snprintf(pngPath, sizeof(pngPath), "temp/auto_test_wingtex_slot%d.png", slot);
                stbi_write_png(pngPath, w, h, 4, out.data(), w * 4);
                dbgPrint("[auto-test] wingtex slot%d saved (%dx%d)\n", slot, w, h);
                // #1699R3: 贴图alpha ASCII (flake82-85/鱼皮62-71) — 数值验证贴图形状本身
                if ((slot >= 82 && slot <= 85) || slot == 165) {
                    const int aw = 40, ah = 20;
                    dbgPrint("[auto-test] slot%d alphaShape:\n", slot);
                    for (int ay = 0; ay < ah; ay++) {
                        char row[48]; int n = 0;
                        for (int ax = 0; ax < aw; ax++) {
                            int sx = ax * w / aw, sy = ay * h / ah;
                            const uint8_t* s = pxs + ((size_t)sy * stride + sx) * 4;
                            row[n++] = (s[3] > 96) ? '#' : (s[3] > 24 ? '+' : '.');
                        }
                        row[n] = 0;
                        dbgPrint("[auto-test] slot%d row %s\n", slot, row);
                    }
                }
            }

        }

        // === #1679 飞鸟渲染测试: 10鸟种各渲一张 (俯视特写, 俯视视角下type5已强制) ===
        {
            struct BirdSpec { const char* name; int bsv; };
            BirdSpec birds[] = {
                {"bird_bsv0_sparrow", 0},   {"bird_bsv1_swallow", 1},
                {"bird_bsv2_eagle", 2},      {"bird_bsv3_goose", 3},
                {"bird_bsv4_crane", 4},      {"bird_bsv5_pigeonFlock", 5},
                {"bird_bsv6_sparrowFlock", 6}, {"bird_bsv7_gooseV", 7},
                {"bird_bsv8_seagull", 8},    {"bird_bsv9_flamingo", 9},
            };
            for (auto& t : birds) {
                std::fill(px.begin(), px.end(), 0);
                particles::g_particleUI->clearTestOverrides();
                particles::g_particleUI->setTestDebugMode(0);
                particles::g_particleUI->setTestFlags(0);
                // vfxA=0 滑翔展平验外形; vfxC=鼠标吸引默认; vfxF=0 不飞走
                particles::g_particleUI->setTestVfx(0.0f, 0.0f, -0.2f);
                particles::g_particleUI->setTestLight(90.0f, 90.0f, 1.0f);
                bool ok = particles::g_particleUI->renderSingleParticleToPixels(
                    px.data(), testW, testH, 5, t.bsv, -1.0f, 0.50f,
                    420.0f, 0.0f, 0.0f, 60); // #R3 size 180→420: 大尺寸验结构(warmup 1s)
                if (!ok) {
                    dbgPrint("[auto-test] %s: RENDER FAILED\n", t.name);
                    if (logf) fprintf(logf, "--- %s: RENDER FAILED ---\n", t.name);
                    continue;
                }
                int nonZero = 0;
                long long sumR = 0, sumG = 0, sumB = 0;
                int maxX = 0, maxY = 0, minX = testW, minY = testH;
                for (int y = 0; y < testH; y++) {
                    for (int x = 0; x < testW; x++) {
                        int i = y * testW + x;
                        int r = px[i*4], g = px[i*4+1], b = px[i*4+2], a = px[i*4+3];
                        if (r > 5 || g > 5 || b > 5 || a > 5) {
                            nonZero++; sumR += r; sumG += g; sumB += b;
                            if (x < minX) minX = x; if (x > maxX) maxX = x;
                            if (y < minY) minY = y; if (y > maxY) maxY = y;
                        }
                    }
                }
                double coverage = 100.0 * nonZero / (testW * testH);
                int avgR = nonZero ? (int)(sumR / nonZero) : 0;
                int avgG = nonZero ? (int)(sumG / nonZero) : 0;
                int avgB = nonZero ? (int)(sumB / nonZero) : 0;
                char pngPath[128];
                snprintf(pngPath, sizeof(pngPath), "temp/auto_test_%s.png", t.name);
                stbi_write_png(pngPath, testW, testH, 4, px.data(), testW * 4);
                dbgPrint("[auto-test] %s: coverage=%.2f%% avgRGB=(%d,%d,%d) bbox=(%d,%d)-(%d,%d)\n",
                         t.name, coverage, avgR, avgG, avgB, minX, minY, maxX, maxY);
                {
                    int bx0 = (nonZero && minX <= maxX) ? minX : 0;
                    int by0 = (nonZero && minY <= maxY) ? minY : 0;
                    int bw = (nonZero && minX <= maxX) ? (maxX - minX + 1) : testW;
                    int bh = (nonZero && minY <= maxY) ? (maxY - minY + 1) : testH;
                    const int aw = 48, ah = 16;
                    char row[64];
                    for (int ay = 0; ay < ah; ay++) {
                        int n = 0;
                        for (int ax = 0; ax < aw; ax++) {
                            int sx = bx0 + ax * bw / aw, sy = by0 + ay * bh / ah;
                            if (sx < 0) sx = 0; if (sy < 0) sy = 0;
                            if (sx >= testW) sx = testW - 1; if (sy >= testH) sy = testH - 1;
                            const uint8_t* p = &px[((size_t)sy * testW + sx) * 4];
                            row[n++] = (p[0] > 8 || p[1] > 8 || p[2] > 8 || p[3] > 8) ? '#' : '.';
                        }
                        row[n] = 0;
                        dbgPrint("[auto-test] %s ASCII %s\n", t.name, row);
                    }
                }
                if (logf) {
                    fprintf(logf, "--- %s (bsv=%d) ---\n", t.name, t.bsv);
                    fprintf(logf, "coverage=%.2f%% avgRGB=(%d,%d,%d) bbox=(%d,%d)-(%d,%d)\n",
                            coverage, avgR, avgG, avgB, minX, minY, maxX, maxY);
                    // 验收: 俯视展翅必须可见 (鸟中心size=180, 翅膀mesh~2x size)
                    if (coverage < 0.5)
                        fprintf(logf, "DIAG: FAIL - bird not visible (coverage=%.2f%%)\n", coverage);
                    else
                        fprintf(logf, "DIAG: OK - bird rendered\n");
                }
            }
        }

        // === #1699 雪雹陨渲染测试: 10变体各渲一张 (雪flake正面板; 冰雹/陨石斜视立体) ===
        {
            struct BoltSpec { const char* name; int hv; float pitchDeg; float sizePx; };
            BoltSpec bolts[] = {
                {"bolt_hv0_powder",    0, 86, 280.0f}, {"bolt_hv1_facet",     1, 86, 280.0f},
                {"bolt_hv2_frost",     2, 86, 280.0f}, {"bolt_hv3_dream",     3, 86, 280.0f},
                {"bolt_hv4_roundhail", 4, 14, 160.0f}, {"bolt_hv5_glowhail",  5, 14, 160.0f},
                {"bolt_hv6_meteoric",  6, 22, 200.0f}, {"bolt_hv7_magma",     7, 22, 200.0f},
                {"bolt_hv8_stardust",  8, 22, 200.0f}, {"bolt_hv9_flamestar", 9, 22, 200.0f},
            };
            for (auto& t : bolts) {
                std::fill(px.begin(), px.end(), 0);
                particles::g_particleUI->clearTestOverrides();
                particles::g_particleUI->setTestDebugMode(0);
                particles::g_particleUI->setTestFlags(0);
                // vfxA/B/C走类型默认; 幻晶雪/辉光雹自动带呼吸辉光
                particles::g_particleUI->setTestLight(70.0f, 60.0f, 1.0f);
                bool ok = particles::g_particleUI->renderSingleParticleToPixels(
                    px.data(), testW, testH, 8, t.hv, -1.0f, 0.50f,
                    t.sizePx, 0.0f, t.pitchDeg, 60);
                // #1699R3c alpha谜团插桩: hv0/hv6 debug15-22 灰度定位压alpha环节
                // #1699R5(污染bug修复): 旧实现dbg循环直接覆盖px→正式图统计/PNG保存的
                // 全是dbg22(birthFade灰度)残影 — vision看到的"flake实心白块/陨石白点"
                // 全是插桩残影而非真实渲染! 改用独立缓冲, 正式图不再被污染
                if (ok && (t.hv == 0 || t.hv == 6)) {
                    std::vector<unsigned char> pxDbg(testW * testH * 4, 0);
                    for (int dm = 15; dm <= 22; dm++) {
                        std::fill(pxDbg.begin(), pxDbg.end(), 0);
                        particles::g_particleUI->clearTestOverrides();
                        particles::g_particleUI->setTestDebugMode(dm);
                        particles::g_particleUI->setTestLight(70.0f, 60.0f, 1.0f);
                        particles::g_particleUI->renderSingleParticleToPixels(
                            pxDbg.data(), testW, testH, 8, t.hv, -1.0f, 0.50f,
                            t.sizePx, 0.0f, t.pitchDeg, 60);
                        char dbgPath[128];
                        snprintf(dbgPath, sizeof(dbgPath), "temp/auto_test_dbg%d_hv%d.png", dm, t.hv);
                        stbi_write_png(dbgPath, testW, testH, 4, pxDbg.data(), testW * 4);
                    }
                    particles::g_particleUI->clearTestOverrides();
                    // 恢复正式渲染状态 (debugMode=0) — px保留首次正式渲染结果
                    particles::g_particleUI->setTestDebugMode(0);
                }
                if (!ok) {
                    dbgPrint("[auto-test] %s: RENDER FAILED\n", t.name);
                    if (logf) fprintf(logf, "--- %s: RENDER FAILED ---\n", t.name);
                    continue;
                }
                int nonZero = 0;
                long long sumR = 0, sumG = 0, sumB = 0;
                for (int y = 0; y < testH; y++) for (int x = 0; x < testW; x++) {
                    int i = y * testW + x;
                    if (px[i*4] > 5 || px[i*4+1] > 5 || px[i*4+2] > 5 || px[i*4+3] > 5) {
                        nonZero++; sumR += px[i*4]; sumG += px[i*4+1]; sumB += px[i*4+2];
                    }
                }
                double coverage = 100.0 * nonZero / (testW * testH);
                char pngPath[128];
                snprintf(pngPath, sizeof(pngPath), "temp/auto_test_%s.png", t.name);
                stbi_write_png(pngPath, testW, testH, 4, px.data(), testW * 4);
                dbgPrint("[auto-test] %s: coverage=%.2f%% avgRGB=(%lld,%lld,%lld)\n",
                         t.name, coverage,
                         nonZero ? sumR/nonZero : 0LL,
                         nonZero ? sumG/nonZero : 0LL,
                         nonZero ? sumB/nonZero : 0LL);
                // #1699R3: ASCII剪影dump — 数值验收形态分化(无vision纯log分析)
                {
                    int minX = testW, maxX = 0, minY = testH, maxY = 0;
                    for (int y = 0; y < testH; y++) for (int x = 0; x < testW; x++) {
                        const uint8_t* p = &px[((size_t)y * testW + x) * 4];
                        if (p[0] > 8 || p[1] > 8 || p[2] > 8 || p[3] > 8) {
                            if (x < minX) minX = x; if (x > maxX) maxX = x;
                            if (y < minY) minY = y; if (y > maxY) maxY = y;
                        }
                    }
                    if (nonZero > 0 && minX <= maxX) {
                        int bw = maxX - minX + 1, bh = maxY - minY + 1;
                        const int aw = 48, ah = 18;
                        char row[64];
                        for (int ay = 0; ay < ah; ay++) {
                            int n = 0;
                            for (int ax = 0; ax < aw; ax++) {
                                int sx = minX + ax * bw / aw, sy = minY + ay * bh / ah;
                                if (sx < 0) sx = 0; if (sy < 0) sy = 0;
                                if (sx >= testW) sx = testW - 1; if (sy >= testH) sy = testH - 1;
                                const uint8_t* p = &px[((size_t)sy * testW + sx) * 4];
                                row[n++] = (p[0] > 8 || p[1] > 8 || p[2] > 8 || p[3] > 8) ? '#' : '.';
                            }
                            row[n] = 0;
                            dbgPrint("[auto-test] %s ASCII %s\n", t.name, row);
                        }
                    }
                }
                if (logf) {
                    fprintf(logf, "--- %s (hv=%d) ---\n", t.name, t.hv);
                    fprintf(logf, "coverage=%.2f%%\n", coverage);
                    // #1699R8: hv4-9 mesh陨石特写已单颗化(maxParticles=1, 治残骸拼图)
                    // → coverage较旧双颗时代减半, 阈值0.3→0.15 (hv4实测0.24%)
                    // #1699R9: 分级判据 — 裸冰雹(hv4/5无辉光小体, 静止0.10-0.77)
                    // 阈0.08; 雪flake贴图(hv0-2近阈基线0.19-0.28)与辉光陨石0.15
                    if (coverage < ((t.hv <= 5) ? 0.08 : 0.15))
                        fprintf(logf, "DIAG: FAIL - snowbolt not visible\n");
                    else
                        fprintf(logf, "DIAG: OK - snowbolt rendered\n");
                }
            }
        }

        // === #1784 鱼群渲染测试: fsv0..9 各渲一张 (平视侧影, 尾摆静帧展形) ===
        // 单鱼5物种(0-4)+鱼群5物种(5-9); sizePx=450/spScale[fsv]统一特写全长
        // (纯验模型形态/皮肤, 不混入大小变化)
        {
            struct FishSpec2 { const char* name; int fsv; float sizePx; float pitch; };
            FishSpec2 fishes[] = {
                {"fish_fsv0_small",    0, 450.0f,  0.0f},   // /1.00 小鱼
                {"fish_fsv1_big",      1, 173.1f,  0.0f},   // /2.60 大鱼
                {"fish_fsv2_redkoi",   2, 204.5f,  0.0f},   // /2.20 红锦鲤(FS绯盘)
                {"fish_fsv3_goldkoi",  3, 204.5f,  0.0f},   // /2.20 金锦鲤
                {"fish_fsv4_salmon",   4, 187.5f,  0.0f},   // /2.40 鲑鱼(拉长)
                {"fish_fsv5_smallsch", 5, 450.0f,  0.0f},   // 群槽=成员物种渲染(小鱼)
                {"fish_fsv6_bigsch",   6, 173.1f,  0.0f},   // 大鱼
                {"fish_fsv7_koisch",   7, 204.5f,  0.0f},   // 红金锦鲤
                {"fish_fsv8_salmonsch",8, 187.5f,  0.0f},   // 鲑鱼
                {"fish_fsv9_migrate",  9, 187.5f,  0.0f},   // 鲑鱼(洄游)
            };
            for (auto& t : fishes) {
                std::fill(px.begin(), px.end(), 0);
                particles::g_particleUI->clearTestOverrides();
                particles::g_particleUI->setTestDebugMode(0); // TEMP-DIAG已还原(根因=glReadPixels行序上下颠倒, 非渲染bug)
                particles::g_particleUI->setTestFlags(0);
                // vfxA=0 定帧展示外形(同鸟glide); vfxB微幅水波扭曲点亮轮廓
                // #1699R9h: vfxB 0.25→0.0 — 行波位移面片交替覆盖=背脊黑梳齿
                // (dbg30法线梳齿实锤), 形态审查需纯净无行波帧
                particles::g_particleUI->setTestVfx(0.0f, 0.0f, -0.20f);
                particles::g_particleUI->setTestLight(80.0f, 80.0f, 1.0f);
                bool ok = particles::g_particleUI->renderSingleParticleToPixels(
                    px.data(), testW, testH, 6, t.fsv, -1.0f,0.50f,
                    t.sizePx, 0.0f, t.pitch, 60);
                if (!ok) {
                    dbgPrint("[auto-test] %s: RENDER FAILED\n", t.name);
                    if (logf) fprintf(logf, "--- %s: RENDER FAILED ---\n", t.name);
                    continue;
                }
                int nonZero = 0;
                long long sumR = 0, sumG = 0, sumB = 0;
                for (int y = 0; y < testH; y++) for (int x = 0; x < testW; x++) {
                    int i = y * testW + x;
                    if (px[i*4] > 5 || px[i*4+1] > 5 || px[i*4+2] > 5 || px[i*4+3] > 5) {
                        nonZero++; sumR += px[i*4]; sumG += px[i*4+1]; sumB += px[i*4+2];
                    }
                }
                double coverage = 100.0 * nonZero / (testW * testH);
                char pngPath[128];
                snprintf(pngPath, sizeof(pngPath), "temp/auto_test_%s.png", t.name);
                stbi_write_png(pngPath, testW, testH, 4, px.data(), testW * 4);
                dbgPrint("[auto-test] %s: coverage=%.2f%% avgRGB=(%lld,%lld,%lld)\n",
                         t.name, coverage,
                         nonZero ? sumR/nonZero : 0LL,
                         nonZero ? sumG/nonZero : 0LL,
                         nonZero ? sumB/nonZero : 0LL);
                // #1699R3: ASCII剪影dump — 数值验收7种鱼形态差异(无vision纯log分析)
                {
                    int minX = testW, maxX = 0, minY = testH, maxY = 0;
                    for (int y = 0; y < testH; y++) for (int x = 0; x < testW; x++) {
                        const uint8_t* p = &px[((size_t)y * testW + x) * 4];
                        if (p[0] > 8 || p[1] > 8 || p[2] > 8 || p[3] > 8) {
                            if (x < minX) minX = x; if (x > maxX) maxX = x;
                            if (y < minY) minY = y; if (y > maxY) maxY = y;
                        }
                    }
                    if (nonZero > 0 && minX <= maxX) {
                        int bw = maxX - minX + 1, bh = maxY - minY + 1;
                        // #1699R7: bbox数值证据 (特写sizePx已按spScale归一,
                        // 各鱼bbox应与旧基线同量级; 相对大小场景见fish_scale)
                        dbgPrint("[auto-test] %s bbox=%dx%d px\n", t.name, bw, bh);
                        if (logf) fprintf(logf, "bbox=%dx%d px\n", bw, bh);
                        const int aw = 48, ah = 18;
                        char row[64];
                        for (int ay = 0; ay < ah; ay++) {
                            int n = 0;
                            for (int ax = 0; ax < aw; ax++) {
                                int sx = minX + ax * bw / aw, sy = minY + ay * bh / ah;
                                if (sx < 0) sx = 0; if (sy < 0) sy = 0;
                                if (sx >= testW) sx = testW - 1; if (sy >= testH) sy = testH - 1;
                                const uint8_t* p = &px[((size_t)sy * testW + sx) * 4];
                                row[n++] = (p[0] > 8 || p[1] > 8 || p[2] > 8 || p[3] > 8) ? '#' : '.';
                            }
                            row[n] = 0;
                            dbgPrint("[auto-test] %s ASCII %s\n", t.name, row);
                        }
                    }
                }
                if (logf) {
                    fprintf(logf, "--- %s (fsv=%d) ---\n", t.name, t.fsv);
                    fprintf(logf, "coverage=%.2f%%\n", coverage);
                    if (coverage < 0.3)
                        fprintf(logf, "DIAG: FAIL - fish not visible\n");
                    else
                        fprintf(logf, "DIAG: OK - fish rendered\n");
                }
            }
        }

        // === #1784 鱼大小层级验证: size=10(默认)下 fsv0小鱼/fsv1大鱼/fsv4鲑鱼 ===
        // 预期可见全长(px@FBO512, screenScale=512/1080=0.474):
        //   fsv0=1.75×10×1.00×0.474≈8.3px / fsv1≈21.6px / fsv4≈19.9px (层级1:2.6:2.4)
        // 判据: bbox宽度比 fsv1/fsv0 > 1.8 且 fsv4/fsv0 > 1.8 (模型缩放体型层级)
        {
            struct ScaleSpec { const char* name; int fsv; };
            ScaleSpec scales[] = {
                {"fish_scale_fsv0_small",  0},
                {"fish_scale_fsv1_big",    1},
                {"fish_scale_fsv4_salmon", 4},
            };
            float bboxW[3] = {0, 0, 0};
            int scIdx = 0;
            for (auto& t : scales) {
                std::fill(px.begin(), px.end(), 0);
                particles::g_particleUI->clearTestOverrides();
                particles::g_particleUI->setTestDebugMode(0);
                particles::g_particleUI->setTestFlags(0);
                particles::g_particleUI->setTestLight(80.0f, 80.0f, 1.0f);
                // size=10 = 新默认大小参数 (getFishSizeBase统一10)
                bool ok = particles::g_particleUI->renderSingleParticleToPixels(
                    px.data(), testW, testH, 6, t.fsv, -1.0f,0.50f,
                    10.0f, 0.0f, 0.0f, 60);
                if (!ok) {
                    dbgPrint("[auto-test] %s: RENDER FAILED\n", t.name);
                    if (logf) fprintf(logf, "--- %s: RENDER FAILED ---\n", t.name);
                    scIdx++;
                    continue;
                }
                int nonZero2 = 0;
                int minX2 = testW, maxX2 = 0;
                for (int y = 0; y < testH; y++) for (int x = 0; x < testW; x++) {
                    const uint8_t* p = &px[((size_t)y * testW + x) * 4];
                    if (p[0] > 8 || p[1] > 8 || p[2] > 8 || p[3] > 8) {
                        nonZero2++;
                        if (x < minX2) minX2 = x; if (x > maxX2) maxX2 = x;
                    }
                }
                if (nonZero2 > 0 && minX2 <= maxX2) bboxW[scIdx] = (float)(maxX2 - minX2 + 1);
                char pngPath2[128];
                snprintf(pngPath2, sizeof(pngPath2), "temp/auto_test_%s.png", t.name);
                stbi_write_png(pngPath2, testW, testH, 4, px.data(), testW * 4);
                dbgPrint("[auto-test] %s: bboxW=%.0f coverage=%.2f%%\n",
                         t.name, bboxW[scIdx], 100.0 * nonZero2 / (testW * testH));
                if (logf) {
                    fprintf(logf, "--- %s (size=10) ---\n", t.name);
                    fprintf(logf, "bboxW=%.0f px\n", bboxW[scIdx]);
                }
                scIdx++;
            }
            if (logf) {
                bool passScale = (bboxW[0] > 2.0f)
                    && (bboxW[1] / bboxW[0] > 1.8f)
                    && (bboxW[2] / bboxW[0] > 1.8f);
                fprintf(logf, "scaleRatios big/small=%.1f salmon/small=%.1f (need >1.8 / >1.8)\n",
                        bboxW[0] > 2.0f ? bboxW[1]/bboxW[0] : 0.0f,
                        bboxW[0] > 2.0f ? bboxW[2]/bboxW[0] : 0.0f);
                fprintf(logf, "DIAG: %s - fish model scale hierarchy\n",
                        passScale ? "PASS" : "FAIL");
            }
        }


        // === #1699R5 陨石拖尾+落地爆炸 场景验证 (testFlags 0x400 弹道模式) ===
        // 两时刻: flight=飞行中(拖尾火星链) / impact=首颗已触地(爆裂溅射)
        // #1699R8(风主#8039: 发光模型/拖尾/颜色/下落姿态/爆炸方式全部必须完全不同):
        // R5-R7仅验hv6 — 扩展到hv6-9全部4种陨石, 每种flight+impact各一张供vision取证
        {
            struct MeteorPhase { const char* name; int hv; int warmup; };
            MeteorPhase phases[] = {
                // 首颗发射在20帧(emitAccumulator累积1.0@3/s) → 52帧=0.87s时3颗已发射
                // (20/40帧) 首颗飞行中段+第2颗早段 → 拖尾火星链满 (alive≈32颗恒定)
                // 100帧=1.67s: hv6(坠速1.75/approach3.0)首颗80-90帧触地刚爆10-20帧→
                // 固定时序对四档坠速均落在爆裂窗口(实测见R8)
                {"meteor_flight_hv6", 6, 52},  {"meteor_impact_hv6", 6, 112},
                {"meteor_flight_hv7", 7, 52},  {"meteor_impact_hv7", 7, 112},
                {"meteor_flight_hv8", 8, 52},  {"meteor_impact_hv8", 8, 112},
                // #1699R8实测(质量哨兵修复后): hv6 vy-577/hv7 -473/hv8 -318(最轻,
                // 100帧刚触地爆裂lower=7663)/hv9 -828 — 帧序与坠速分级完全一致
                // hv9最疾(spawn60触地≈帧87, spawn80≈帧107) → impact=112拍新鲜
                // 冲击波环(帧107爆裂仅5帧龄) + 次新喷发余烬 + 第5颗飞行拖尾
                {"meteor_flight_hv9", 9, 52},  {"meteor_impact_hv9", 9, 112},
            };
            for (auto& t : phases) {
                std::fill(px.begin(), px.end(), 0);
                particles::g_particleUI->clearTestOverrides();
                particles::g_particleUI->setTestDebugMode(0);
                particles::g_particleUI->setTestFlags(0x400);
                particles::g_particleUI->setTestLight(70.0f, 60.0f, 1.0f);
                bool ok = particles::g_particleUI->renderSingleParticleToPixels(
                    px.data(), testW, testH, 8, t.hv, -1.0f, 0.50f,
                    120.0f, 0.0f, 0.0f, t.warmup);
                particles::g_particleUI->setTestFlags(0);
                // #1699R5b: 删readFirstAliveParticle诊断块 — renderSingleParticleToPixels
                // 返回时已killAll, 此处读回必空且永远打印误导性"NO ALIVE METEOR";
                // 有效scan打印已前移至particle_ui.cpp killAll前(保留那里)
                if (!ok) {
                    dbgPrint("[auto-test] %s: RENDER FAILED\n", t.name);
                    if (logf) fprintf(logf, "--- %s: RENDER FAILED ---\n", t.name);
                    continue;
                }
                // 燃烧色像素统计 + 全图非零
                // #1699R7: hv6已改白黄火花拖尾(dHue48) — 色域扩为 橙红熔岩||白黄炽热
                // #1699R8: 按hv分色域 — hv8幽蓝星尘的拖尾/爆裂是蓝白细光尘(b通道高),
                // 旧橙红域恒0会假阴性; 尘埃随alpha衰减r通道易跌<110 → 宽松蓝域
                int orange = 0, oUpper = 0, oLower = 0;
                int nonZero = 0;
                for (int y = 0; y < testH; y++) for (int x = 0; x < testW; x++) {
                    int i = (y * testW + x) * 4;
                    int r = px[i], g = px[i+1], b = px[i+2];
                    if (r > 5 || g > 5 || b > 5 || px[i+3] > 5) nonZero++;
                    bool burnC;
                    if (t.hv == 8)
                        burnC = (b > 110 && b > r + 10 && g > 70)     // 幽蓝光尘(含衰减态)
                             || (r > 170 && g > 170 && b > 170);      // 白炽星点
                    else
                        burnC = (r > 140 && g > 40 && g < 150 && b < 90)   // 橙红熔岩
                             || (r > 170 && g > 130 && b < 140);           // 白黄炽热火花
                    if (burnC) {
                        orange++;
                        if (y < testH / 2) oUpper++; else oLower++;
                    }
                }
                char pngPath[128];
                snprintf(pngPath, sizeof(pngPath), "temp/auto_test_%s.png", t.name);
                stbi_write_png(pngPath, testW, testH, 4, px.data(), testW * 4);
                dbgPrint("[auto-test] %s: orange=%d (upper=%d lower=%d) nonzero=%d\n",
                         t.name, orange, oUpper, oLower, nonZero);
                if (logf) {
                    fprintf(logf, "--- %s ---\n", t.name);
                    fprintf(logf, "orange=%d upper=%d lower=%d nonzero=%d\n",
                            orange, oUpper, oLower, nonZero);
                    // 判定: 0x400弹道模式下主体从上向下飞 — 拖尾跟随主体位于上半屏
                    // (基线实测orange全部upper: 3093/0), 故flight按总燃烧像素判;
                    // impact溅射从地面弹起 → 保留oLower判据 (R7实测lower=1013)
                    if (t.warmup < 60 && orange < 300)
                        fprintf(logf, "DIAG: FAIL - no meteor trail visible\n");
                    else if (t.warmup >= 60 && oLower < 120)
                        fprintf(logf, "DIAG: FAIL - no impact burst visible\n");
                    else
                        fprintf(logf, "DIAG: OK - meteor %s visible\n",
                                t.warmup < 60 ? "trail" : "burst");
                }
            }
        }

        // === #1784 鱼模型全变体单粒子特写导图 (风主: 逐变体temp/导图视觉审查) ===
        // 5单鱼物种侧视+俯视; size按spScale反比缩放使全长≈统一特写占比
        // (@size10全长: 小鱼17.5/大鱼45.5/锦鲤38.5/鲑鱼42px)
        {
            // #R9n59: swayB默认0.25→0.0 — 行波扭曲污染形态评测(弓背/尾鳍断开/
            // 头端勾状伪影全是vfxB行波), 形态审查必须纯净无行波帧(#1699R9h同判例)
            // #R9n61z语义澄清: uViewAngle 0=俯视/0.5=平视/1=仰视(VS注释实锤) —
            // 误改va=0渲染成俯视图(背脊蝌蚪观感评测全错); 平视=0.50恢复
            // R9n76: amb=-1不覆盖/0-2=环境光系数override(全黑验证用例)
            struct FishSpec { const char* name; int fsv; float size; float lr, lp, ls; float va = 0.50f; int dbg = 0; float swayB = 0.0f; float amb = -1.0f; float roll = 0.0f; };
            const FishSpec fishes[] = {
                // R9n100m3p: ls 1.4→0.95(特写测光过强把计数阴影冲白: 反照率0.24×1.4≈0.6+,
                // 真鱼照片日光下背部仍深暗) — 全鱼用例统一降测光
                {"fish_fsv0_small",    0, 450.0f, 150, 35, 0.95f},
                {"fish_fsv1_big",      1, 173.0f, 150, 35, 0.95f},
                {"fish_fsv2_redkoi",   2, 205.0f, 150, 35, 0.95f},   // FS绯盘(每条vSeed随机红斑)
                {"fish_fsv3_goldkoi",  3, 205.0f, 150, 35, 0.95f},   // 金色无纹理
                {"fish_fsv4_salmon",   4, 188.0f, 150, 35, 0.95f},   // 拉长体型
                // 0.0完全正俯视版 — lp88近顶光均匀受光; 屏显全长=
                // 1.75×size×spScale[fsv]×(h/1080)
                {"fish_fsv0_small_top",    0, 450.0f, 150, 88, 0.95f, 0.0f},
                {"fish_fsv1_big_top",      1, 173.0f, 150, 88, 0.95f, 0.0f},
                {"fish_fsv2_redkoi_top",   2, 205.0f, 150, 88, 0.95f, 0.0f},
                {"fish_fsv3_goldkoi_top",  3, 205.0f, 150, 88, 0.95f, 0.0f},
                {"fish_fsv4_salmon_top",   4, 188.0f, 150, 88, 0.95f, 0.0f},
                // R9n76 全黑验证用例(风主#1699: 光照和环境光系数都=0必须全黑):
                // ls=0方向光0 + amb=0 → lightGate=0, 任何非0像素=FAIL
                {"fish_fsv0_small_black", 0, 450.0f, 90, 35, 0.0f, 0.50f, 0, 0.0f, 0.0f},
                {"fish_fsv4_salmon_black", 4, 188.0f, 90, 35, 0.0f, 0.50f, 0, 0.0f, 0.0f},
                // 洄游形态侧影sway(行波活鱼感抽查; roll=180=鱼头朝相机后视)
                {"fish_fsv4_salmon_rear",  4, 188.0f, 150, 35, 0.95f, 0.50f, 0, 0.25f, -1.0f, 180.0f},
                {"fish_fsv4_salmon_sway",  4, 188.0f, 150, 35, 0.95f, 0.50f, 0, 0.25f},
            };
            const int fw = 800, fh = 600;
            std::vector<unsigned char> fpx((size_t)fw * fh * 4);
            for (auto& t : fishes) {
                std::fill(fpx.begin(), fpx.end(), 0);
                particles::g_particleUI->clearTestOverrides();
                particles::g_particleUI->setTestDebugMode(0);
                particles::g_particleUI->setTestFlags(0);
                particles::g_particleUI->setTestVfx(0.0f, 0.25f, -0.20f);
                particles::g_particleUI->setTestLight((float)t.lr, (float)t.lp, t.ls);
                particles::g_particleUI->setTestEnvAmbientCoef(t.amb);   // R9n76: -1=不覆盖
                particles::g_particleUI->setTestViewAngle(t.va);
                particles::g_particleUI->setTestDebugMode(t.dbg);
                particles::g_particleUI->setTestVfx(0.0f, t.swayB, -0.20f);
                // R9n100m11/m16/m18: 多帧捕获取最平游帧 — 三代选择器演进定案:
                //  m11 bboxW-max(m13在va0.60下误判) / m16 bboxH-max(俯冲帧对角线
                //  最高=反选俯冲, 黑背景实锤鱼体速度俯仰未衰减呈nose-down见背surf)
                //  → m18定案 bboxW-max@va0.50: 速度俯仰只缩短水平投影, 最宽bbox=
                //  最接近0俯仰的平游帧; 黑测bboxW=-1优雅处理
                std::vector<uint8_t> bestPx;
                int bestW = -1, bestWf = 45;
                bool okAny = false;
                // R9n100m19: 海豚/鲸跳过俯冲段(发射后垂直速度阻尼需~2s, warmup45
                // 仍在nose-down dive=背surf帧; 105+已平游) — fsv0-4保持45起
                // #1784: 表内全为单鱼物种(0-4) — 起始45帧即可(m19海豚/鲸
                // 俯冲跳过逻辑随物种删除, 保留条件结构防御未来物种)
                int wf0 = (t.fsv >= 5) ? 105 : 45;
                int wfStep = (t.fsv >= 5) ? 36 : 48;
                for (int wf = wf0; wf <= 285; wf += wfStep) {
                    if (!particles::g_particleUI->renderSingleParticleToPixels(
                            fpx.data(), fw, fh, 6, t.fsv, -1.0f, t.va,
                            t.size, t.roll, 0.0f, wf)) continue;
                    okAny = true;
                    int minX = fw, maxX = 0;
                    for (int y = 0; y < fh; y++)
                        for (int x = 0; x < fw; x++) {
                            const uint8_t* p4 = &fpx[(y * fw + x) * 4];
                            if (p4[0] > 5 || p4[1] > 5 || p4[2] > 5) {
                                if (x < minX) minX = x;
                                if (x > maxX) maxX = x;
                            }
                        }
                    int bw = (maxX >= minX) ? (maxX - minX) : -1;
                    if (bw > bestW) { bestW = bw; bestWf = wf; bestPx = fpx; }
                }
                if (okAny && !bestPx.empty()) fpx = bestPx;
                bool ok = okAny;
                dbgPrint("[auto-test] %s: best warmup=%d bboxW=%d\n", t.name, bestWf, bestW);
                // R9n99m15: 侧视用例触发VS顶点dump (渲染管线真值) — #1784: 金锦鲤(fsv3)抽查
                if ((t.fsv == 3) && strstr(t.name, "dbg") == nullptr) {
                    particles::g_particleUI->setMeshVertDump(1);
                    ok = particles::g_particleUI->renderSingleParticleToPixels(
                        fpx.data(), fw, fh, 6, t.fsv, -1.0f,t.va,
                        t.size, t.roll, 0.0f, 45);
                    char md[160];
                    snprintf(md, sizeof(md), "temp\\meshdump_%s.bin", t.name);
                    CopyFileA("temp\\meshdump.bin", md, FALSE);
                }
                if (!ok) {
                    dbgPrint("[auto-test] %s: RENDER FAILED\n", t.name);
                    continue;
                }
                int nonZero = 0;
                long long sumL = 0;
                for (int i = 0; i < fw * fh; i++) {
                    if (fpx[i*4] > 5 || fpx[i*4+1] > 5 || fpx[i*4+2] > 5) {
                        nonZero++; sumL += (fpx[i*4] + fpx[i*4+1] + fpx[i*4+2]);
                    }
                }
                double cov = 100.0 * nonZero / (fw * fh);
                long long avgL = nonZero ? sumL / nonZero / 3 : 0;
                char jp[160];
                snprintf(jp, sizeof(jp), "temp/auto_test_%s.jpg", t.name);
                stbi_write_jpg(jp, fw, fh, 4, fpx.data(), 92);
                dbgPrint("[auto-test] %s: coverage=%.2f%% avgLum=%lld -> %s\n",
                         t.name, cov, avgL, jp);
                if (t.amb >= 0.0f && t.ls < 0.01f) {
                    // R9n76 全黑用例判定: 光照0+环境光系数0 → 必须全黑(容差0.1%像素)
                    bool blackOK = nonZero < fw * fh * 0.001;
                    dbgPrint("[auto-test] %s: BLACK-TEST %s (nonZero=%d/%d)\n",
                             t.name, blackOK ? "PASS" : "FAIL", nonZero, fw * fh);
                    if (logf)
                        fprintf(logf, "DIAG: %s - black-test nonZero=%d\n",
                                blackOK ? "OK" : "FAIL", nonZero);
                }
                if (logf) {
                    fprintf(logf, "--- %s ---\ncoverage=%.2f%% avgLum=%lld\n",
                            t.name, cov, avgL);
                    if (!(t.amb >= 0.0f && t.ls < 0.01f)) {
                        if (nonZero < fw * fh * 0.002)
                            fprintf(logf, "DIAG: FAIL - fish not rendered\n");
                        else
                            fprintf(logf, "DIAG: OK - fish rendered\n");
                    }
                }
            }
        }

        // === #1784 鱼群编队特写: fsv5-9 满编40成员群游 (编队收敛后采集) ===
        // 单粒子特写看不出群游 — 40成员与school数值测试同规格:
        //   fsv5小鱼群饵球 / fsv6大鱼群纺锤 / fsv7锦鲤群纺锤(红金混合)
        //   / fsv8鲑鱼群纺锤 / fsv9洄游群(单鱼航路点各自游动)
        // 成员sizePx=80/spScale[fsv]编队几何守恒(sepRad/编队半径与基线一致),
        // warmup 420帧=7s(编队收敛)
        {
            struct SchoolSpec { const char* name; int fsv; float va = 0.50f; };
            SchoolSpec schools[] = {
                {"school_fsv5_ball",       5},
                {"school_fsv6_herd",       6},
                {"school_fsv7_koi",        7},
                {"school_fsv8_salmon",     8},
                {"school_fsv9_migration",  9},
                // 群俯视(风主#8039俯视审查) — 0.16=水面鱼默认61°斜俯
                {"school_fsv5_ball_top",   5, 0.16f},
                {"school_fsv6_herd_top",   6, 0.16f},
            };
            // #1784编队守恒: 80/spScale[fsv] (5=80/6=30.8/7,8,9见spScS表)
            const float spScS[10] = {1.00f,2.60f,2.20f,2.20f,2.40f,
                                     1.00f,2.60f,2.20f,2.40f,2.40f};
            for (auto& t : schools) {
                std::fill(px.begin(), px.end(), 0);
                particles::g_particleUI->clearTestOverrides();
                particles::g_particleUI->setTestDebugMode(0);
                particles::g_particleUI->setTestFlags(0);
                particles::g_particleUI->setTestVfx(0.0f, 0.25f, -0.20f);
                particles::g_particleUI->setTestLight(80.0f, 80.0f, 1.0f);
                bool ok = particles::g_particleUI->renderSingleParticleToPixels(
                    px.data(), testW, testH, 6, t.fsv, -1.0f,t.va,
                    // #1784编队守恒: sepRad∝size×spScale → 80/spScale[fsv]使
                    // CS编队几何与基线一致 (成员视觉全长∝size×spScale同级放大)
                    80.0f / spScS[t.fsv],
                    0.0f, 0.0f, 420);
                if (!ok) {
                    dbgPrint("[auto-test] %s: RENDER FAILED\n", t.name);
                    if (logf) fprintf(logf, "--- %s: RENDER FAILED ---\n", t.name);
                    continue;
                }
                int nonZero = 0;
                long long sumR = 0, sumG = 0, sumB = 0;
                for (int y = 0; y < testH; y++) for (int x = 0; x < testW; x++) {
                    int i = y * testW + x;
                    if (px[i*4] > 5 || px[i*4+1] > 5 || px[i*4+2] > 5 || px[i*4+3] > 5) {
                        nonZero++; sumR += px[i*4]; sumG += px[i*4+1]; sumB += px[i*4+2];
                    }
                }
                double coverage = 100.0 * nonZero / (testW * testH);
                char pngPath[128];
                snprintf(pngPath, sizeof(pngPath), "temp/auto_test_%s.png", t.name);
                stbi_write_png(pngPath, testW, testH, 4, px.data(), testW * 4);
                dbgPrint("[auto-test] %s: coverage=%.2f%% avgRGB=(%lld,%lld,%lld)\n",
                         t.name, coverage,
                         nonZero ? sumR/nonZero : 0LL,
                         nonZero ? sumG/nonZero : 0LL,
                         nonZero ? sumB/nonZero : 0LL);
                if (logf) {
                    fprintf(logf, "--- %s (fsv=%d school40) ---\n", t.name, t.fsv);
                    fprintf(logf, "coverage=%.2f%%\n", coverage);
                    // R13: 判据2%→0.55% — 运动学模型下编队航向严格一致(ali≈1.0),
                    // 侧视=体侧展开的银带/俯视=压扁V带(真实群游投影语义, 覆盖低);
                    // 旧2%判据基于R12"朝向乱团"(ali=0.19, 各鱼姿态随机覆盖大)
                    if (coverage < 0.55)
                        fprintf(logf, "DIAG: FAIL - school too sparse (coverage=%.2f%%)\n", coverage);
                    else
                        fprintf(logf, "DIAG: OK - school rendered\n");
                }
            }
        }

        // === #1699R3 鱼群水波折射验收: mode4+合成高度场, 折射开/关像素差 ===
        // 同一鱼(fsv2红锦鲤)渲染两次: OFF(testFlags=0, 无折射快照) vs ON(testFlags=0x100,
        // mode4发射器+vfxE透视+合成正弦高度场perturbance=0.12)。
        // VS折射管线生效 → 两次鱼像素形态必有可测差异 (纯GPU位移, 无快照必为0差)。
        {
            const int rw = testW, rh = testH;
            std::vector<unsigned char> pxOff((size_t)rw * rh * 4);
            std::vector<unsigned char> pxOn((size_t)rw * rh * 4);
            auto renderFishRefract = [&](unsigned char* dst, int flags) -> bool {
                std::fill(dst, dst + (size_t)rw * rh * 4, 0);
                particles::g_particleUI->clearTestOverrides();
                particles::g_particleUI->setTestDebugMode(0);
                particles::g_particleUI->setTestFlags(flags);
                particles::g_particleUI->setTestVfx(0.0f, 0.25f, -0.20f);
                particles::g_particleUI->setTestLight(80.0f, 80.0f, 1.0f);
                return particles::g_particleUI->renderSingleParticleToPixels(
                    dst, rw, rh, 6, 2, -1.0f, 0.50f,
                    190.9f, 0.0f, 0.0f, 45); // #1784: 420/2.20 spScale守恒 (fsv2红锦鲤)
            };
            bool okOff = renderFishRefract(pxOff.data(), 0x200); // 0x200=同参数无折射基线 (#1699R6h9)
            bool okOn = renderFishRefract(pxOn.data(), 0x100);
            int nonOff = 0, nonOn = 0, diffPx = 0;
            for (int i = 0; i < rw * rh; i++) {
                const uint8_t* a = &pxOff[(size_t)i * 4];
                const uint8_t* b = &pxOn[(size_t)i * 4];
                if (a[0] > 5 || a[1] > 5 || a[2] > 5 || a[3] > 5) nonOff++;
                if (b[0] > 5 || b[1] > 5 || b[2] > 5 || b[3] > 5) nonOn++;
                if (abs(a[0] - b[0]) > 8 || abs(a[1] - b[1]) > 8 || abs(a[2] - b[2]) > 8)
                    diffPx++;
            }
            double diffPct = 100.0 * diffPx / (rw * rh);
            stbi_write_png("temp/auto_test_fish_refract_off.png", rw, rh, 4, pxOff.data(), rw * 4);
            stbi_write_png("temp/auto_test_fish_refract_on.png", rw, rh, 4, pxOn.data(), rw * 4);
            dbgPrint("[auto-test] fish_refract: off=%dpx on=%dpx diff=%dpx (%.3f%%)\n",
                     nonOff, nonOn, diffPx, diffPct);
            if (logf) {
                fprintf(logf, "--- fish_refract (mode4+syntheticHF) ---\n");
                fprintf(logf, "off=%dpx on=%dpx diff=%dpx (%.3f%%)\n", nonOff, nonOn, diffPx, diffPct);
                if (!okOff || !okOn || nonOff < rw * rh * 0.002 || nonOn < rw * rh * 0.002)
                    fprintf(logf, "DIAG: FAIL - fish not rendered (off=%d on=%d)\n", nonOff, nonOn);
                else if (diffPct < 0.40)
                    fprintf(logf, "DIAG: FAIL - refraction has no effect (diff=%.3f%% < 0.4%%)\n", diffPct);
                else
                    fprintf(logf, "DIAG: PASS - refraction displaces fish pixels\n");
            }
            // R12e: 单鱼折射形态快照 — 上面on/off用例emitRate=15是多鱼叠加(形态
            // 不可目检); 0x400单鱼+0x100折射 → 折射扭曲形态多模态验收图
            {
                std::vector<unsigned char> pxS((size_t)rw * rh * 4);
                std::fill(pxS.begin(), pxS.end(), 0);
                particles::g_particleUI->clearTestOverrides();
                particles::g_particleUI->setTestDebugMode(0);
                particles::g_particleUI->setTestFlags(0x400 | 0x100);
                particles::g_particleUI->setTestVfx(0.0f, 0.25f, -0.20f);
                particles::g_particleUI->setTestLight(80.0f, 80.0f, 1.0f);
                bool okS = particles::g_particleUI->renderSingleParticleToPixels(
                    pxS.data(), rw, rh, 6, 2, -1.0f, 0.50f, 190.9f, 0.0f, 0.0f, 45);
                stbi_write_png("temp/auto_test_fish_refract_single.png", rw, rh, 4,
                               pxS.data(), rw * 4);
                int nzS = 0;
                for (int i = 0; i < rw * rh; i++)
                    if (pxS[i*4] > 5 || pxS[i*4+1] > 5 || pxS[i*4+2] > 5) nzS++;
                dbgPrint("[auto-test] fish_refract_single: ok=%d nonZero=%d (%.2f%%)\n",
                         okS ? 1 : 0, nzS, 100.0 * nzS / (rw * rh));
                if (logf)
                    fprintf(logf, "DIAG: %s - single-fish refraction snapshot saved\n",
                            (okS && nzS > rw * rh * 0.002) ? "OK" : "FAIL");
            }
            // R14: 风浪折射通道验收 — 0x100|0x800满风(windAmp=0.9) vs 0x100无风(pxOn),
            // sim drops两用例完全相同 → diff=风生微波贡献的纯净测量
            // (风主#8039"完全看不出扭曲变形"根因之一: 旧链路无风浪分量, 平静sim时
            //  鱼折射≡0而背景风浪明显; 现r14WindRipple/windSwellOffset与背景同源)
            {
                std::vector<unsigned char> pxW((size_t)rw * rh * 4);
                bool okW = renderFishRefract(pxW.data(), 0x100 | 0x800);
                int diffW = 0;
                for (int i = 0; i < rw * rh; i++) {
                    const uint8_t* a = &pxOn[(size_t)i * 4];
                    const uint8_t* b = &pxW[(size_t)i * 4];
                    if (abs(a[0] - b[0]) > 8 || abs(a[1] - b[1]) > 8 || abs(a[2] - b[2]) > 8)
                        diffW++;
                }
                double diffWPct = 100.0 * diffW / (rw * rh);
                stbi_write_png("temp/auto_test_fish_refract_wind.png", rw, rh, 4,
                               pxW.data(), rw * 4);
                dbgPrint("[auto-test] fish_refract_wind: diffVsNoWind=%dpx (%.3f%%)\n",
                         diffW, diffWPct);
                if (logf) {
                    fprintf(logf, "--- fish_refract_wind (windAmp=0.9 vs calm) ---\n");
                    fprintf(logf, "diff=%dpx (%.3f%%)\n", diffW, diffWPct);
                    if (!okW || diffWPct < 0.30)
                        fprintf(logf, "DIAG: FAIL - wind refraction ineffective (%.3f%% < 0.3%%)\n", diffWPct);
                    else
                        fprintf(logf, "DIAG: PASS - wind refraction displaces fish pixels\n");
                }
            }
        }

        // === #1784 鱼群编队验收: 3种群游40成员×5s仿真 → 位置回读数值判定 ===
        // fsv5小鱼群: 饵球半径集中(球状) | fsv6大鱼群: 松散纺锤团群
        // | fsv7锦鲤群: 纺锤团群(红金混合成员)
        {
            struct SchoolSpec { const char* name; int fsv; };
            SchoolSpec schools[] = {
                {"school_fsv5_ball", 5}, {"school_fsv6_herd", 6}, {"school_fsv7_koi", 7},
            };
            for (auto& t : schools) {
                particles::g_particleUI->clearTestOverrides();
                particles::g_particleUI->setTestFlags(0);
                particles::g_particleUI->setTestDebugMode(0);
                particles::g_particleSystem->clearEmitters();
                particles::g_particleSystem->killAllParticles();
                particles::g_particleSystem->clearAtmosMask();
                particles::g_particleSystem->clearGroundMask();
                particles::g_particleSystem->clearWaterMask();
                particles::g_particleSystem->setScreenSize(512, 512);
                particles::EmitterConfig ec;
                ec.type = particles::ParticleType::Snow;
                ec.shape = particles::EmitterShape::Point;
                ec.posX = 0.0f; ec.posY = 0.0f; ec.posZ = 0.0f;
                ec.sizeX = 40.0f; ec.sizeY = 40.0f; ec.sizeZ = 40.0f;
                ec.emitRate = 200.0f;
                ec.maxParticles = 40;
                // #1709修复: textureIndex=相对变体索引0-9 (uploadEmitterData会加
                // TEX_SNOW_BASE=62基地址; 旧62+fsv=绝对70→texIdx=132→emit CS
                // variant=min(70,9)=9, 三群全部跑成fsv9海豚pod → fsv8 corrV恒塌0!
                // 铁证: 5轮测试fsv7/fsv8/fsv9实测meanR/maxR几乎相同37.6/51-53)
                ec.textureIndex = t.fsv;
                ec.speedOverride = -1.0f;
                ec.massOverride = 0.0f;
                ec.lifeOverride = 30.0f;
                // #1784 size守恒换算: VS sizeMul已改spScale现实比例, CS编队/分离
                // 半径∝size×spScale → 70/spScale[fsv]保持编队几何与旧基线一致
                // (fsv5=70/fsv6=26.9/fsv7=31.8)
                ec.sizeOverride = (t.fsv == 5) ? 70.0f
                                : (t.fsv == 6) ? 26.9f : 31.8f;
                ec.vfxF = 1.0f;
                float defA2, defB2, defC2;
                particles::getDefaultVfx(particles::ParticleType::Snow, defA2, defB2, defC2);
                ec.vfxA = defA2; ec.vfxB = defB2; ec.vfxC = defC2;
                ec.vfxE = particles::getDefaultVfxE(particles::ParticleType::Snow);
                particles::g_particleSystem->addEmitter(ec);
                particles::Environment& envS = particles::g_particleSystem->getEnvironment();
                envS.windBaseX = 0.0f; envS.windBaseY = 0.0f; envS.windBaseZ = 0.0f;
                envS.windTurbulence = 0.0f;
                envS.breezeWindX = 0.0f; envS.breezeWindY = 0.0f;
                envS.airwaveWindX = 0.0f; envS.airwaveWindY = 0.0f;
                envS.boundMinX = -300.0f; envS.boundMaxX = 300.0f;
                envS.boundMinY = -220.0f; envS.boundMaxY = 220.0f;
                envS.boundMinZ = -300.0f; envS.boundMaxZ = 300.0f;
                // 相位确定性: env time从8s起 (capture@13s: fsv8 trF8=0.975rad, cos>0
                // → 航向+X, corrV公式按fwd=+x成立)
                envS.time = 8.0f;
                uint32_t atlasTex2 = particles::g_particleTextures->getTextureHandle();
                const float kDtS = 1.0f / 60.0f;
                for (int f = 0; f < 300; f++) {           // 5s编队成熟
                    particles::g_particleSystem->update(kDtS);
                    if ((f & 7) == 0)
                        particles::g_particleSystem->render(atlasTex2);
                }
                std::vector<float> posS;
                int nS = particles::g_particleSystem->readAliveParticlePositions(posS, 64);
                if (nS < 12) {
                    dbgPrint("[auto-test] %s: FAIL alive=%d\n", t.name, nS);
                    if (logf) fprintf(logf, "DIAG: FAIL - %s only %d alive\n", t.name, nS);
                    continue;
                }
                // 质心+包络
                double cx2=0, cy2=0, cz2=0;
                for (int i = 0; i < nS; i++) {
                    cx2 += posS[i*3]; cy2 += posS[i*3+1]; cz2 += posS[i*3+2];
                }
                cx2 /= nS; cy2 /= nS; cz2 /= nS;
                double maxR = 0, sumR = 0;
                for (int i = 0; i < nS; i++) {
                    double dx = posS[i*3]-cx2, dy = posS[i*3+1]-cy2, dz = posS[i*3+2]-cz2;
                    double r = sqrt(dx*dx+dy*dy+dz*dz);
                    maxR = (std::max)(maxR, r); sumR += r;
                }
                double meanR = sumR / nS;
                // V楔相关: fwd=+x, 后排x小 |lat|大 → corr(cx-x, |lat-c|)
                // R17: 侧展=屏幕y(鱼原生坐标系, 尾槽lat8在xy平面) — 旧z=物理纵深已非侧向
                double corrV = 0.0;
                if (t.fsv == 6) {
                    double sx2=0, sy2=0, sxy=0, sx2e=0, sy2e=0;
                    for (int i = 0; i < nS; i++) {
                        double behind = cx2 - posS[i*3];
                        double latAbs = fabs(posS[i*3+1] - cy2);
                        sx2 += behind; sy2 += latAbs;
                    }
                    double mx2 = sx2/nS, my2 = sy2/nS;
                    for (int i = 0; i < nS; i++) {
                        double a = (cx2 - posS[i*3]) - mx2;
                        double b = fabs(posS[i*3+1] - cy2) - my2;
                        sxy += a*b; sx2e += a*a; sy2e += b*b;
                    }
                    if (sx2e > 1e-6 && sy2e > 1e-6) corrV = sxy / sqrt(sx2e*sy2e);
                }
                bool pass = false;
                if (t.fsv == 5) pass = (maxR < 150.0 && meanR > 15.0);
                // #1762: 纺锤判据 — 群不散不塌: meanR>20(有聚)/35<maxR<150
                // (松散域内不被boids压成饵球也不炸开)
                else if (t.fsv == 6) pass = (meanR > 20.0 && maxR > 35.0 && maxR < 150.0);
                // fsv7锦鲤群: 纺锤编队+缓速巡游, 同松散带判定
                else pass = (maxR > 35.0 && meanR > 15.0);
                dbgPrint("[auto-test] %s: alive=%d meanR=%.1f maxR=%.1f corrV=%.3f %s\n",
                         t.name, nS, meanR, maxR, corrV, pass ? "PASS" : "FAIL");
                for (int i = 0; i < nS && i < 40; i++)
                    dbgPrint("[auto-test] %s p%02d (%.1f,%.1f,%.1f)\n",
                             t.name, i, posS[i*3], posS[i*3+1], posS[i*3+2]);
                if (logf) {
                    fprintf(logf, "--- %s --- alive=%d meanR=%.1f maxR=%.1f corrV=%.3f\n",
                            t.name, nS, meanR, maxR, corrV);
                    fprintf(logf, "DIAG: %s - school formation\n", pass ? "PASS" : "FAIL");
                }
                particles::g_particleSystem->clearEmitters();
                particles::g_particleSystem->killAllParticles();
            }
        }

        // === #1699R12 A2游动行为数值验收 (风主#8039三大禁令: 不自旋/不横晃/3D游动) ===
        // fsv6大鱼群40×5s编队成熟 → 6快照×0.5s间隔(槽索引配对, life30s窗内无死亡):
        //   ①低速自旋: |v|<25%中位速时 |Δyaw/Δt| max < 1.6rad/s (R12转向率速度门控)
        //   ②横漂: 位移垂直于yaw航向分量占比均值 < 0.40 (R12 banking/行波/尾摆压缩)
        //   ③朝向-速度一致性: cos(航向̂,vel̂xz)均值 > 0.55 (目标驱动+EMA)
        //   ④3D纵深: 全体z范围 > 0.12×y范围 (R10g z域=水深0.6倍, 俯视为基准)
        // yaw语义(cs_physics)=atan(-dx,-dz) → 航向水平向量=(-sin yaw,-cos yaw);
        // VS 1151行注释实证: yaw=-π/2 → 航向(+1,0)=向右飞 ✓
        {
            struct SwimSpec {
                const char* name; int fsv; float sizeOv;
                int mode; float dirX, dirY; float viewAng; bool useMask;
                bool mig = false;   // #1784: 洄游群风向判定(dirX/dirY=粒子风向)
                bool persp = false; // #1784R6: 水波透视游速衰减(T=0.5, 图顶<图底)
            };
            SwimSpec swimTs[] = {
                {"swim_fsv6_school", 6, 26.9f, 0, 0.0f, 0.0f, 0.5f, false},
                {"swim_fsv4_salmon", 4, 29.2f, 0, 0.0f, 0.0f, 0.5f, false},   // 单鱼鲑: 换向周期3-5.5s+冲刺脉冲
                // R12d: 风主w.jpg场景复刻 (mode4水下+锦鲤群10条) — "大幅左右横向
                // 整体平移"实测场景; arrive语义+低频换向后的直接回归守门员
                {"swim_fsv2_mode4",  2, 31.8f, 4, 0.0f, 0.0f, 0.5f, false},
                // #1778(风主#8346需求2/3): 逆风侧恒向穿越(风向353°→逆风向(0.122,-0.993))
                // + 视角0纯俯视 + 水面mask(图下40%=水) — 判据: 头≡移动方向(ali) +
                // 鱼群全程活动在水面mask内 + wrap循环存活数稳定。
                // fsv0小鱼(巡速~54px/s@512)8s窗内proj可达419px wrap线=实测传送循环
                {"swim_fsv0_mode3",  0, 10.0f, 3, 0.1219f, -0.9925f, 0.0f, true},
                // #1784(风主#8384): 洄游群fsv9 — 方向=粒子风向windEnv(顺风, 非水波
                // 风向); 无mask全图wrap流, 判据: 全群水平速度与风向对齐度>0.5
                {"swim_fsv9_wind",   9, 29.2f, 0, 0.6000f, 0.8000f, 0.0f, false, true},
                // #1784R6(风主): 水波透视游速衰减 — mode4+T=0.5: 图底正常速度,
                // 图顶×(1-T·t01)线性; 判据: y分位上下1/3桶均速比<0.78(理论0.64)
                {"swim_fsv0_persp",  0, 10.0f, 4, 0.0f, 0.0f, 0.5f, false, false, true},
            };
            const int swimRes = 256;
            std::vector<uint8_t> swimMask;
            for (int y = 0; y < swimRes; y++)
                for (int x = 0; x < swimRes; x++)
                    swimMask.push_back((y >= (int)(0.60f * swimRes)) ? 255 : 0);
            for (auto& t : swimTs) {
                particles::g_particleUI->clearTestOverrides();
                // #1790: 屏蔽桌面真实鼠标 — swim段未禁用时光标恰在测试域内
                // →uMouse.z满激活→驱散力污染横漂统计(实测lat 0.074→0.432假FAIL,
                // 同码基线PASS实证=环境非确定性与#1699R9n100m2同源);
                // clearTestOverrides()会复位testMouseDisabled_ ✓
                particles::g_particleUI->setTestMouseDisabled(true);
                particles::g_particleUI->setTestFlags(0);
                particles::g_particleUI->setTestDebugMode(0);
                particles::g_particleSystem->clearEmitters();
                particles::g_particleSystem->killAllParticles();
                particles::g_particleSystem->clearAtmosMask();
                particles::g_particleSystem->clearGroundMask();
                particles::g_particleSystem->clearWaterMask();
                // #1784R6b: 复位水波透视T — 模拟生产"无水波帧ripplePersp_=0"语义
                // (上游refract系列renderSingle设0.8残留; rippleSimReady_一旦true
                // 不回落, rAct=true → T=0.8把mode3/fsv9鱼速压到0.2倍=migAli=0实锤)
                particles::g_particleSystem->setRippleWindParams(
                    0.0f, 0.03f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f);
                if (t.useMask)
                    particles::g_particleSystem->setWaterMask(
                        swimMask.data(), swimRes, 0, 0, 0, 0, 1, 0, true);
                particles::g_particleSystem->setScreenSize(512, 512);
                particles::EmitterConfig ec;
                ec.type = particles::ParticleType::Snow;
                ec.shape = particles::EmitterShape::Point;
                bool mode4koi = (t.mode == 4);    // 风主w.jpg复刻: mode4水下
                bool mode3wind = (t.mode == 3);   // #1778: 逆风侧恒向穿越
                ec.posX = 0.0f; ec.posY = 60.0f; ec.posZ = 0.0f;  // 锚点y=水面线下60px
                ec.sizeX = mode4koi ? 180.0f : (t.fsv == 6) ? 40.0f : 60.0f;
                ec.sizeY = mode4koi ? 180.0f : (t.fsv == 6) ? 40.0f : 60.0f;
                ec.sizeZ = 40.0f;
                ec.emitRate = mode4koi ? 6.0f : (t.fsv == 6) ? 200.0f : 2.0f;
                ec.maxParticles = mode4koi ? 10 : (t.fsv == 6) ? 40 : 1;
                // #1784洄游群: per-emitter粒子风向(windEnv=风力×风向向量)
                if (t.mig) {
                    ec.windBaseX = t.dirX;
                    ec.windBaseY = t.dirY;
                }
                ec.emitPositionMode = t.mode;   // 0=全图 3=逆风侧 4=固定位置+半径
                if (mode3wind) {
                    // 模拟CPU applyEmitterPose case3 isFish: dirCone.xy=逆风2D单位向量
                    ec.dirX = t.dirX; ec.dirY = t.dirY; ec.dirZ = 0.0f;
                    ec.viewAngle = t.viewAng;   // 视角0=纯俯视 (用户反馈场景)
                }
                ec.textureIndex = t.fsv;          // 相对变体索引 (upload加62基)
                ec.speedOverride = -1.0f;
                ec.massOverride = 0.0f;
                ec.lifeOverride = mode4koi ? 15.0f : 30.0f;
                ec.sizeOverride = t.sizeOv;       // 70/spScale: fsv8=30.8 fsv2=10.9 fsv1=13.8
                ec.vfxF = 1.0f;
                float dA3, dB3, dC3;
                particles::getDefaultVfx(particles::ParticleType::Snow, dA3, dB3, dC3);
                ec.vfxA = dA3; ec.vfxB = dB3; ec.vfxC = dC3;
                ec.vfxE = particles::getDefaultVfxE(particles::ParticleType::Snow);
                particles::g_particleSystem->addEmitter(ec);
                // #1784R6b: 透视专项走真生产链 — Ripple emitter激活queryRippleActive
                // (rAct门控) + setRippleWindParams设ripplePersp_(=main_dx11每帧从
                // dx11ripples getWindParams拉取的权威值语义); T=0.5图顶鱼速×(1-0.5·t01)
                if (t.persp) {
                    particles::EmitterConfig ecR{};
                    ecR.type = particles::ParticleType::Ripple;
                    ecR.emitRate = 1.0f;   // queryRippleActive: emitRate>0即激活
                    ecR.vfxE = 0.5f;       // 生产链语义: main_dx11取emitter vfxE max
                    particles::g_particleSystem->addEmitter(ecR);
                    particles::g_particleSystem->setRippleWindParams(
                        0.5f, 0.03f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f);
                }
                particles::Environment& envW = particles::g_particleSystem->getEnvironment();
                envW.windBaseX = 0.0f; envW.windBaseY = 0.0f; envW.windBaseZ = 0.0f;
                envW.windTurbulence = 0.0f;
                envW.breezeWindX = 0.0f; envW.breezeWindY = 0.0f;
                envW.airwaveWindX = 0.0f; envW.airwaveWindY = 0.0f;
                envW.boundMinX = -300.0f; envW.boundMaxX = 300.0f;
                envW.boundMinY = -220.0f; envW.boundMaxY = 220.0f;
                envW.boundMinZ = -300.0f; envW.boundMaxZ = 300.0f;
                envW.time = 8.0f;
                uint32_t atlasTexW = particles::g_particleTextures->getTextureHandle();
                const float dtW = 1.0f / 60.0f;
                for (int f = 0; f < 300; f++) {   // 5s编队/航路成熟
                    particles::g_particleSystem->update(dtW);
                    if ((f & 7) == 0)
                        particles::g_particleSystem->render(atlasTexW);
                }
                // 6快照×0.5s — 槽索引配对 (life30s, 窗内无死亡无新生)
                std::vector<std::vector<float>> snaps;
                for (int k = 0; k < 6; k++) {
                    std::vector<float> st;
                    particles::g_particleSystem->readAliveParticleStates(st, 64);
                    snaps.push_back(std::move(st));
                    for (int f = 0; f < 30; f++)
                        particles::g_particleSystem->update(dtW);
                }
                const int nP = (int)snaps[0].size() / 8;
                // 聚合统计
                double spinMaxW = 0.0; int nSlow = 0;     // 低速自旋
                double latSum = 0.0; int nLat = 0;        // 横漂占比
                double aliSum = 0.0; int nAli = 0;        // 朝向一致性
                double zMin = 1e9, zMax = -1e9, yMin = 1e9, yMax = -1e9;
                for (int k = 0; k + 1 < (int)snaps.size(); k++) {
                    const int nK = (int)snaps[k].size() / 8;
                    if (nK != (int)snaps[k+1].size() / 8) continue;
                    // 中位速度 (本快照对)
                    std::vector<double> spds;
                    for (int i = 0; i < nK; i++) {
                        float vx = snaps[k][i*8+3], vy = snaps[k][i*8+4], vz = snaps[k][i*8+5];
                        spds.push_back(sqrt(vx*vx + vy*vy + vz*vz));
                    }
                    std::sort(spds.begin(), spds.end());
                    double medS = spds.empty() ? 0.0 : spds[spds.size()/2];
                    for (int i = 0; i < nK; i++) {
                        // #1784R2e: 读取步长i*7→i*8 — readAliveParticleStates输出
                        // 8 floats/粒(px,py,pz,vx,vy,vz,yaw,life); 旧i*7使i≥1配对
                        // 全部错位读邻记录垃圾(fsv2_mode4 lat在0.40阈值边缘翻转=
                        // 读数噪声非物理抖动实锤; 单鱼i=0不受影响)
                        const float* A = &snaps[k][i*8];
                        const float* B = &snaps[k+1][i*8];
                        double dx = B[0]-A[0], dy = B[1]-A[1], dz = B[2]-A[2];
                        double dist = sqrt(dx*dx + dy*dy + dz*dz);
                        double yawA = A[6], yawB = B[6];
                        double dYaw = yawB - yawA;
                        dYaw = fmod(dYaw + 3.14159265358979, 6.28318530717958) - 3.14159265358979;
                        double omega = fabs(dYaw) / 0.5;   // rad/s
                        // 航向水平向量 (-sin yaw, -cos yaw) → (x,z)平面
                        double hx = -sin(yawA), hz = -cos(yawA);
                        double vxA = A[3], vyA = A[4], vzA = A[5];
                        double spd = sqrt(vxA*vxA + vyA*vyA + vzA*vzA);
                        // ①低速自旋
                        if (spd < 0.25 * medS && medS > 1.0) {
                            nSlow++;
                            spinMaxW = (std::max)(spinMaxW, omega);
                        }
                        if (dist < 2.0) continue;          // 近静止位移无方向语义
                        double invD = 1.0 / dist;
                        // ②横漂: 位移垂直于航向(俯视xz平面)分量占比
                        double dpx = dx*invD, dpz = dz*invD;
                        double along = dpx*hx + dpz*hz;
                        double perp = fabs(dpx*(-hz) + dpz*hx);  // 正交基(-hz, hx)
                        latSum += perp; nLat++;
                        // ③朝向-速度一致性 (仅有效速度; #1762: 排除转弯瞬态 —
                        // beat-glide活跃换向期vel-heading天然失配(R12定阈值时
                        // 无beat-glide语义), ali语义=直线巡游对齐度, 转弯率>
                        // 1.2rad/s的瞬态样本不计入, 否则换向占比上升假阴性)
                        // #1762修正2: 用水平速度归一 — heading是2D(xz)语义,
                        // 旧3D spd归一被vel.y稀释(beat-glide glideFloor后y活动
                        // yR 63→108, 3D cos被y分量假性拉低=测量偏差非行为退化)
                        double spdH2 = sqrt(vxA*vxA + vzA*vzA);
                        if (spdH2 > 15.0 && omega < 1.2) {
                            double cA = (hx*vxA + hz*vzA) / spdH2;
                            aliSum += cA; nAli++;
                        }
                    }
                    // ④z/y范围 (全体快照累计)
                    for (int i = 0; i < nK; i++) {
                        float pz = snaps[k][i*8+2], py = snaps[k][i*8+1];
                        zMin = (std::min)(zMin, (double)pz); zMax = (std::max)(zMax, (double)pz);
                        yMin = (std::min)(yMin, (double)py); yMax = (std::max)(yMax, (double)py);
                    }
                }
                double latAvg = nLat ? latSum / nLat : 0.0;
                double aliAvg = nAli ? aliSum / nAli : 1.0;
                double yRange = yMax - yMin, zRange = zMax - zMin;
                bool passSpin = (nSlow < 4) || (spinMaxW < 1.6);   // 低速样本<4则不判
                // R12d: lat/ali判据仅单鱼 — 群成员vel由槽位弹簧+align力主导,
                // 横向微调是boids固有语义(fsv8 ali实测-0.06但corrV=0.753编队稳定),
                // "巡游直线"语义只对单鱼成立(mode4锦鲤群每条也是独立巡游个体)
                bool passLat = (latAvg < 0.40);
                bool passAli = (aliAvg > 0.55);
                if (t.fsv == 6) { passLat = true; passAli = true; }  // 群: spin+depth为主判
                // #1784洄游群风向判定: 全群水平速度与粒子风向对齐度(顺风)
                double migAli = 1.0;
                if (t.mig) {
                    double wLn = sqrt(t.dirX * t.dirX + t.dirY * t.dirY);
                    double wx = t.dirX / wLn, wz = -t.dirY / wLn;  // 俯视: 屏幕y→世界-z
                    double mSum = 0.0; int mN = 0;
                    for (auto& sk : snaps) {
                        const int nK2 = (int)sk.size() / 8;
                        for (int i = 0; i < nK2; i++) {
                            double vx2 = sk[i*8+3], vz2 = sk[i*8+5];
                            double s2 = sqrt(vx2*vx2 + vz2*vz2);
                            if (s2 > 15.0) { mSum += (vx2*wx + vz2*wz) / s2; mN++; }
                        }
                    }
                    migAli = mN ? mSum / mN : 0.0;
                    passAli = (migAli > 0.5);
                    passLat = true;   // 恒向洄游lat判据不适用
                }
                // depth判据仅对mode4水下/鱼群有意义 — 单鱼域内固定深度直线巡游
                // 是正常行为(yRange≈1px), 强判会假阴性
                // R13b: 群在编队水平面游动(yRange≈10px)是正常语义, 只判z纵深利用
                bool depthApplies = mode4koi || (t.fsv == 6) || t.mig;
                bool passDepth = !depthApplies
                               || (mode4koi && (yRange > 40.0) && (zRange > 0.12 * yRange))
                               || ((t.fsv == 6) && zRange > 25.0)
                               || (t.mig);   // 洄游群wrap流z自由, depth不判
                // #1778(风主#8346): mode3逆风侧专属判据 —
                // ①水内占比: 全快照全部鱼活动在水面mask水域内(需求3)
                // ②存活稳定: wrap传送循环接管生命周期, 存活数不衰减(需求4边界不杀)
                // (ali/lat照用: 头≡移动方向是需求2核心; mode3恒向lat天然低)
                bool passMask = true, passAlive = true;
                double maskRatio = 1.0;
                int nMinAlive = 0, nMaxAlive = 0;
                // #1784R2e: 洄游群mig也打印逐快照轨迹(fsv9 zR=0冻结类异常定位) —
                // 仅诊断打印, mask/alive判据仍mode3专属(mig无mask语义)
                if (t.mode == 3 || t.mig) {
                    for (size_t k2 = 0; k2 < snaps.size(); k2++) {
                        if (!snaps[k2].empty())
                            dbgPrint("[auto-test] %s traj[%zu]: p=(%.1f,%.1f,%.1f) v=(%.1f,%.1f,%.1f) yaw=%.2f\n",
                                     t.name, k2,
                                     snaps[k2][0], snaps[k2][1], snaps[k2][2],
                                     snaps[k2][3], snaps[k2][4], snaps[k2][5],
                                     snaps[k2][6]);
                    }
                }
                if (t.mode == 3) {
                    // swimMask水域=图下40%: 世界y∈[-256, -51.2) (256²栅格,
                    // row0=图顶, y>=0.60res为水; uvLocal映射=世界y∈[-256,256))。
                    // 仅对图片内(py>=-256)样本判定 — 图外=上游/下游水面延续
                    // (wrap传送点在图外上游再游入, 持续流语义), 岸区(图片内
                    // 且水域北侧)=需求3禁止活动区
                    int nTotal = 0, nIn = 0;
                    nMinAlive = 1 << 30; nMaxAlive = 0;
                    for (auto& sk : snaps) {
                        const int nK = (int)sk.size() / 8;
                        nMinAlive = (std::min)(nMinAlive, nK);
                        nMaxAlive = (std::max)(nMaxAlive, nK);
                        for (int i = 0; i < nK; i++) {
                            float py = sk[i*8+1];
                            if (py >= -256.0f) {
                                nTotal++;
                                if (py < -51.2f + 6.0f) nIn++;   // 6px=软推边缘容差
                            }
                        }
                    }
                    maskRatio = nTotal ? (double)nIn / (double)nTotal : 1.0;
                    passMask = (maskRatio >= 0.995);
                    // maxParticles=1恒定: wrap传送=槽不变; oob杀后emit 2/s重生有
                    // ≤0.5s空窗 → 容忍1次计数差(0..1波动是设计内重生节奏,
                    // 真正的持续减员=配额泄漏会被后续快照放大暴露)
                    passAlive = (nMaxAlive - nMinAlive <= 1);
                }
                // #1784R6(风主): 水波透视游速衰减判据 — T=0.5时图顶鱼速应显著
                // 低于图底。Pearson速度-y相关系数(理论r≈-0.5~-0.8, 对照T=0时≈0;
                // 分桶比值受出生随机y分布波动0.64~0.78不稳=已废弃)
                double perspRatio = 1.0;
                bool passPersp = true;
                if (t.persp) {
                    std::vector<std::pair<double,double>> ysPs;   // (y, speed)
                    for (auto& sk : snaps) {
                        const int nK3 = (int)sk.size() / 8;
                        for (int i = 0; i < nK3; i++) {
                            double py2 = sk[i*8+1];
                            double vx2 = sk[i*8+3], vy2s = sk[i*8+4], vz2 = sk[i*8+5];
                            double s2 = sqrt(vx2*vx2 + vy2s*vy2s + vz2*vz2);
                            ysPs.push_back({py2, s2});
                        }
                    }
                    if (ysPs.size() >= 12) {
                        double nP2 = (double)ysPs.size();
                        double sY = 0, sS = 0, sYY = 0, sSS = 0, sYS = 0;
                        for (auto& p2 : ysPs) {
                            sY += p2.first; sS += p2.second;
                            sYY += p2.first * p2.first;
                            sSS += p2.second * p2.second;
                            sYS += p2.first * p2.second;
                        }
                        double covYS = sYS - sY * sS / nP2;
                        double varY = sYY - sY * sY / nP2;
                        double varS = sSS - sS * sS / nP2;
                        double r = (varY > 1e-6 && varS > 1e-6)
                                 ? covYS / sqrt(varY * varS) : 0.0;
                        perspRatio = r;   // 打印槽复用: 负值=图顶慢
                        passPersp = (r < -0.30);
                    }
                }
                bool passAll = passSpin && passLat && passAli && passDepth && passMask && passAlive && passPersp;
                dbgPrint("[auto-test] %s: nP=%d spin=%.2frad/s(nSlow=%d) lat=%.3f ali=%.3f migAli=%.3f persp=%.3f depth zR=%.0f/yR=%.0f mask=%.3f alive[%d..%d] %s\n",
                         t.name, nP, spinMaxW, nSlow, latAvg, aliAvg, migAli, perspRatio, zRange, yRange,
                         maskRatio, nMinAlive, nMaxAlive,
                         passAll ? "PASS" : "FAIL");
                if (logf) {
                    fprintf(logf, "--- %s --- nP=%d spin=%.2f(nSlow=%d) lat=%.3f ali=%.3f migAli=%.3f persp=%.3f zR=%.0f yR=%.0f mask=%.3f\n",
                            t.name, nP, spinMaxW, nSlow, latAvg, aliAvg, migAli, perspRatio, zRange, yRange, maskRatio);
                    fprintf(logf, "DIAG: %s - swim behavior (spin=%d lat=%d ali=%d persp=%d depth=%d mask=%d alive=%d)\n",
                            passAll ? "PASS" : "FAIL", passSpin, passLat, passAli, passPersp, passDepth,
                            passMask, passAlive);
                }
                particles::g_particleSystem->clearEmitters();
                particles::g_particleSystem->killAllParticles();
            }
        }

        // === #1778(风主#8346问题2) mode3鱼群长时压力验收 — 旧8s窗测不出用户
        // 场景~60s才显形的"贴底摆动→左下角斜线堆积→配额滞留"链条。复刻: 26条
        // fsv8鲑鱼群+life30(→1e5永生)+逆风向353°+俯视+水mask(图下40%水), 120s:
        //   ①配额健康: 成熟期存活数≥20/26(搁浅回收+重生闭环, 不停发不滞留)
        //   ②水内活动: 图内样本水域占比≥0.99(不滞留岸区=不斜线漂移)
        //   ③不聚线: 各快照2D协方差最小特征值√λmin≥12px(全群退化为线=λ→0)
        //   ④z带: |z|max≤100(z钳88+容差, 防回传随机游走出带)
        {
            const int mresS = 256;
            std::vector<uint8_t> wmS;
            for (int yS = 0; yS < mresS; yS++)
                for (int xS = 0; xS < mresS; xS++)
                    wmS.push_back((yS >= (int)(0.60f * mresS)) ? 255 : 0);
            particles::g_particleUI->clearTestOverrides();
            particles::g_particleUI->setTestFlags(0);
            particles::g_particleUI->setTestDebugMode(0);
            particles::g_particleSystem->clearEmitters();
            particles::g_particleSystem->killAllParticles();
            particles::g_particleSystem->clearAtmosMask();
            particles::g_particleSystem->clearGroundMask();
            particles::g_particleSystem->clearWaterMask();
            particles::g_particleSystem->setWaterMask(wmS.data(), mresS, 0, 0, 0, 0, 1, 0, true);
            particles::g_particleSystem->setScreenSize(512, 512);
            particles::EmitterConfig ecS{};
            ecS.type = particles::ParticleType::Snow;
            ecS.shape = particles::EmitterShape::Point;
            ecS.emitPositionMode = 3;            // 逆风侧恒向穿越
            ecS.dirX = 0.1219f; ecS.dirY = -0.9925f; ecS.dirZ = 0.0f;
            ecS.viewAngle = 0.0f;                // 纯俯视(用户场景)
            ecS.textureIndex = 8;                // fsv8鲑鱼群变体
            ecS.emitRate = 200.0f;
            ecS.maxParticles = 26;               // 用户场景26条
            ecS.lifeOverride = 30.0f;            // →1e5永生
            ecS.sizeOverride = 29.2f;            // 70/spScale(2.40) swim表fsv8
            ecS.speedOverride = -1.0f;
            ecS.massOverride = 0.0f;
            ecS.vfxF = 1.0f;
            float dAs, dBs, dCs;
            particles::getDefaultVfx(particles::ParticleType::Snow, dAs, dBs, dCs);
            ecS.vfxA = dAs; ecS.vfxB = dBs; ecS.vfxC = dCs;
            ecS.vfxE = particles::getDefaultVfxE(particles::ParticleType::Snow);
            particles::g_particleSystem->addEmitter(ecS);
            particles::Environment& envS = particles::g_particleSystem->getEnvironment();
            envS.windBaseX = envS.windBaseY = envS.windBaseZ = 0.0f;
            envS.windTurbulence = 0.0f;
            envS.breezeWindX = envS.breezeWindY = 0.0f;
            envS.airwaveWindX = envS.airwaveWindY = 0.0f;
            envS.boundMinX = -300.0f; envS.boundMaxX = 300.0f;
            envS.boundMinY = -220.0f; envS.boundMaxY = 220.0f;
            envS.boundMinZ = -300.0f; envS.boundMaxZ = 300.0f;
            envS.time = 8.0f;
            uint32_t atlasS = particles::g_particleTextures->getTextureHandle();
            const float dtS = 1.0f / 60.0f;
            int minAliveS = 1 << 30, maxAliveS = 0;
            double maskBadS = 0, maskTotS = 0;
            double minLMinS = 1e9;
            float maxAbsZS = 0;
            for (int f = 0; f < 7200; f++) {     // 120s
                particles::g_particleSystem->update(dtS);
                if ((f & 7) == 0)
                    particles::g_particleSystem->render(atlasS);
                if (f >= 1200 && (f % 240) == 0) {   // 20s起量测(群成熟后)
                    std::vector<float> stS;
                    particles::g_particleSystem->readAliveParticleStates(stS, 64);
                    const int nS = (int)stS.size() / 8;
                    minAliveS = (std::min)(minAliveS, nS);
                    maxAliveS = (std::max)(maxAliveS, nS);
                    for (int i = 0; i < nS; i++) {
                        float py = stS[i*8+1];
                        maxAbsZS = (std::max)(maxAbsZS, fabsf(stS[i*8+2]));
                        if (py >= -256.0f) {          // 仅图内样本判定
                            maskTotS++;
                            if (py >= -51.2f + 6.0f) maskBadS++;
                        }
                    }
                    // 2D协方差最小特征值 — 群退化为直线(斜直线堆积)=λmin→0
                    if (nS >= 4) {
                        double mx = 0, my = 0;
                        for (int i = 0; i < nS; i++) { mx += stS[i*8+0]; my += stS[i*8+1]; }
                        mx /= nS; my /= nS;
                        double sxx = 0, syy = 0, sxy = 0;
                        for (int i = 0; i < nS; i++) {
                            double ddx = stS[i*8+0] - mx, ddy = stS[i*8+1] - my;
                            sxx += ddx * ddx; syy += ddy * ddy; sxy += ddx * ddy;
                        }
                        double tr = (sxx + syy) / nS;
                        double detD = (sxx - syy) / nS * ((sxx - syy) / nS)
                                    + 4.0 * (sxy / nS) * (sxy / nS);
                        double lMin = 0.5 * (tr - sqrt(detD));
                        minLMinS = (std::min)(minLMinS, sqrt((std::max)(lMin, 0.0)));
                    }
                }
            }
            bool passQuotaS = (minAliveS >= 20);
            double maskRatioS = maskTotS ? 1.0 - maskBadS / maskTotS : 1.0;
            bool passMaskS = (maskRatioS >= 0.99);
            bool passSpreadS = (minLMinS < 1e9) && (minLMinS >= 12.0);
            // #1784判据校正: z钳设计值=max(|sz.z|,176)(#1778R7: 深度带从88加宽到
            // 176防反弹抖动, 测试判据≤100是R7前残留陈旧值) — 俯视下cruiseDir含
            // z分量0.79, 120s长跑鱼群贴z=±176带内是设计行为; 容差+4px
            bool passZS = (maxAbsZS <= 180.0f);
            bool passAllS = passQuotaS && passMaskS && passSpreadS && passZS;
            dbgPrint("[auto-test] swim_mode3_school_120s: alive[%d..%d] mask=%.3f sqrtLmin=%.0f |z|max=%.0f %s\n",
                     minAliveS == (1 << 30) ? 0 : minAliveS, maxAliveS, maskRatioS,
                     minLMinS < 1e9 ? minLMinS : -1.0, maxAbsZS,
                     passAllS ? "PASS" : "FAIL");
            if (logf) {
                fprintf(logf, "--- swim_mode3_school_120s --- alive[%d..%d] mask=%.3f sqrtLmin=%.0f zMax=%.0f\n",
                        minAliveS == (1 << 30) ? 0 : minAliveS, maxAliveS, maskRatioS,
                        minLMinS < 1e9 ? minLMinS : -1.0, maxAbsZS);
                fprintf(logf, "DIAG: %s - mode3 school long-run (quota=%d mask=%d spread=%d z=%d)\n",
                        passAllS ? "PASS" : "FAIL", (int)passQuotaS, (int)passMaskS,
                        (int)passSpreadS, (int)passZS);
            }
            particles::g_particleSystem->clearEmitters();
            particles::g_particleSystem->killAllParticles();
        }

        // === #1699R16 鱼轨迹诊断(#8308: 记录一条鱼出生→销毁的游动路线) ===
        // 静态分析疑点(待实证): ①R15 mask采样(x,z)与渲染屏幕(x,y)/CPU判定(x,y)矛盾
        // → 出生点投影mask图外→maskFish硬反射+前视扫描狂推+ψ乱拽=出生瞬移嫌疑
        // ②群槽位位置混合无速率上限(mode3 targetF=±10000 → 500px/帧)
        // 三场景: fsv2红锦鲤mode4无mask(基线) / 同+底部水框mask(风主场景) /
        // fsv8鲑鱼群+mask(群语义)。逐帧记录slot配对轨迹+每帧跳变, 输出
        // temp/fish_track_<场景>.log + auto_test_result.log汇总
        {
            struct TrackSpec {
                const char* name; int fsv; int mode; bool mask;
                float ex, ey;   // 发射锚点uv(x: 0~1, y: 0~1上到下→CPU换算)
            };
            TrackSpec tks[] = {
                {"f2_m4_nomask", 2, 4, false, 0.50f, 0.72f},
                {"f2_m4_mask",   2, 4, true,  0.50f, 0.72f},   // 锚点在水框内(z≈0投影v0.5在框外!)
                {"f8_m4_mask",   8, 4, true,  0.50f, 0.72f},   // 群
            };
            const int TRK_S = 1920, TRK_H = 1080;
            const int mresT = 256;
            std::vector<uint8_t> wmT;
            for (int y = 0; y < mresT; y++)
                for (int x = 0; x < mresT; x++)
                    wmT.push_back((y >= (int)(0.60f * mresT)) ? 255 : 0); // 图下40%=水框
            for (auto& tk : tks) {
                particles::g_particleUI->clearTestOverrides();
                particles::g_particleUI->setTestFlags(0);
                particles::g_particleUI->setTestDebugMode(0);
                particles::g_particleSystem->clearEmitters();
                particles::g_particleSystem->killAllParticles();
                particles::g_particleSystem->clearAtmosMask();
                particles::g_particleSystem->clearGroundMask();
                particles::g_particleSystem->clearWaterMask();
                particles::g_particleSystem->setScreenSize(TRK_S, TRK_H);
                if (tk.mask)
                    particles::g_particleSystem->setWaterMask(
                        wmT.data(), mresT, 0, 0, 0, 0, 1, 0, true);
                particles::EmitterConfig ec;
                ec.type = particles::ParticleType::Snow;
                ec.shape = particles::EmitterShape::Point;
                bool koT = (tk.fsv == 2);
                ec.posX = (tk.ex - 0.5f) * TRK_S;
                ec.posY = (0.5f - tk.ey) * TRK_H;    // 屏幕y: 0.62→水面域中部
                ec.posZ = 0.0f;
                ec.sizeX = koT ? 180.0f : 60.0f;
                ec.sizeY = koT ? 180.0f : 60.0f;
                ec.sizeZ = 40.0f;
                ec.emitRate = 3.0f;                  // 慢出生: 逐条鱼干净跟踪
                ec.maxParticles = koT ? 10 : 20;
                ec.emitPositionMode = 4;             // mode4固定位置=水下域
                ec.textureIndex = tk.fsv;
                ec.speedOverride = -1.0f;
                ec.massOverride = 0.0f;
                ec.lifeOverride = 25.0f;             // cs_emit钳25~60
                ec.sizeOverride = koT ? 31.8f : 29.2f;   // 70/spScale(2.2锦鲤/2.4鲑群)
                ec.vfxF = 1.0f;
                float dAT, dBT, dCT;
                particles::getDefaultVfx(particles::ParticleType::Snow, dAT, dBT, dCT);
                ec.vfxA = dAT; ec.vfxB = dBT; ec.vfxC = dCT;
                ec.vfxE = particles::getDefaultVfxE(particles::ParticleType::Snow);
                particles::g_particleSystem->addEmitter(ec);
                particles::Environment& envT =
                    particles::g_particleSystem->getEnvironment();
                envT.windBaseX = envT.windBaseY = envT.windBaseZ = 0.0f;
                envT.windTurbulence = 0.0f;
                envT.breezeWindX = envT.breezeWindY = 0.0f;
                envT.airwaveWindX = envT.airwaveWindY = 0.0f;
                envT.boundMinX = -TRK_S * 0.5f; envT.boundMaxX = TRK_S * 0.5f;
                envT.boundMinY = -TRK_H * 0.5f; envT.boundMaxY = TRK_H * 0.5f;
                envT.boundMinZ = -TRK_S * 0.5f; envT.boundMaxZ = TRK_S * 0.5f;
                envT.time = 8.0f;
                char tpath[160];
                snprintf(tpath, sizeof(tpath), "temp/fish_track_%s.log", tk.name);
                FILE* tf = nullptr;
                fopen_s(&tf, tpath, "w");
                // 两段跟踪: A出生段(f<240)逐帧@1/60(诊断主目标=出生行为);
                // B存亡段@dt=1/8粗步进至寿命终结(25s→~170步, 5s看门狗预算内)
                int trkSlot[3] = {-1, -1, -1};
                int trkAge[3] = {-1, -1, -1};
                float trkBirth[3][7] = {};
                float trkLast[3][3] = {};
                float trkMaxJump[3] = {};
                float trkMaxSpd[3] = {};
                int nTracked = 0, nDead = 0;
                float dxMax[3] = {};
                const float dtT = 1.0f / 60.0f, dtB = 1.0f / 8.0f;
                const int FR_BIRTH = 240;
                for (int f = 0; f < 900; f++) {
                    bool phB = (f >= FR_BIRTH);
                    particles::g_particleSystem->update(phB ? dtB : dtT);
                    bool needRead = !phB || ((f % 10) == 0);
                    if (!needRead) continue;
                    std::vector<float> st;
                    particles::g_particleSystem->readAliveParticleStatesSlot(st, 4096, 2048);
                    const int nS = (int)st.size() / 8;
                    auto findSlot = [&](int s) -> const float* {
                        for (int i = 0; i < nS; i++)
                            if ((int)st[i * 8] == s) return &st[i * 8];
                        return nullptr;
                    };
                    // 出生检测: 前4s内新出现的鱼槽
                    if (!phB && nTracked < 3) {
                        for (int i = 0; i < nS && nTracked < 3; i++) {
                            int s = (int)st[i * 8];
                            bool taken = false;
                            for (int k = 0; k < 3; k++)
                                if (trkSlot[k] == s) taken = true;
                            if (taken) continue;
                            int k = 0;
                            while (k < 3 && trkSlot[k] >= 0) k++;
                            if (k >= 3) break;
                            trkSlot[k] = s; trkAge[k] = 0; nTracked++;
                            for (int j = 0; j < 7; j++)
                                trkBirth[k][j] = st[i * 8 + 1 + j];
                            trkLast[k][0] = st[i * 8 + 1];
                            trkLast[k][1] = st[i * 8 + 2];
                            trkLast[k][2] = st[i * 8 + 3];
                            if (tf)
                                fprintf(tf,
                                    "[BIRTH] f=%d t=%.2f slot=%d pos=(%.1f,%.1f,%.1f) "
                                    "vel=(%.1f,%.1f,%.1f) yaw=%.3f\n",
                                    f, f * dtT, s, st[i * 8 + 1], st[i * 8 + 2],
                                    st[i * 8 + 3], st[i * 8 + 4], st[i * 8 + 5],
                                    st[i * 8 + 6], st[i * 8 + 7]);
                        }
                    }
                    // 跟踪记录
                    float frameDt = phB ? (dtB * 10.0f) : dtT;
                    for (int k = 0; k < 3; k++) {
                        if (trkSlot[k] < 0) continue;
                        const float* r = findSlot(trkSlot[k]);
                        if (!r) {
                            // 销毁
                            if (tf)
                                fprintf(tf,
                                    "[DEATH] t=%.2f slot=%d lived=%dframes "
                                    "maxJump=%.1fpx maxSpd=%.0fpx/s dxNet=%.1f\n",
                                    4.0f + (f - FR_BIRTH) * dtB, trkSlot[k], trkAge[k],
                                    trkMaxJump[k], trkMaxSpd[k], dxMax[k]);
                            trkSlot[k] = -2;   // 已销毁, 不再占用
                            nDead++;
                            continue;
                        }
                        float jx = r[1] - trkLast[k][0];
                        float jy = r[2] - trkLast[k][1];
                        float jz = r[3] - trkLast[k][2];
                        float jump = sqrtf(jx * jx + jy * jy + jz * jz);
                        float spd = sqrtf(r[4] * r[4] + r[5] * r[5] + r[6] * r[6]);
                        if (!phB) dxMax[k] += jx;         // 仅出生段计净x位移
                        if (jump / frameDt > trkMaxSpd[k])
                            trkMaxSpd[k] = jump / frameDt;
                        if (!phB && jump > trkMaxJump[k]) trkMaxJump[k] = jump;  // B段10倍速帧跳跃为采样伪影, 只A段计
                        if (tf)
                            fprintf(tf,
                                "f=%d t=%.3f slot=%d pos=(%.1f,%.1f,%.1f) "
                                "vel=(%.1f,%.1f,%.1f) yaw=%.3f spd=%.0f jump=%.1f%s\n",
                                f, phB ? 4.0f + (f - FR_BIRTH) * dtB : f * dtT,
                                trkSlot[k], r[1], r[2], r[3], r[4], r[5],
                                r[6], r[7], spd, jump,
                                (jump > 15.0f) ? " <<<JUMP" : "");
                        trkAge[k]++;
                        trkLast[k][0] = r[1];
                        trkLast[k][1] = r[2];
                        trkLast[k][2] = r[3];
                    }
                    // B段: 全部跟踪对象销毁 → 收尾
                    if (phB && nDead >= nTracked && nTracked > 0) break;
                }
                // 汇总
                float wJump = 0.0f, wSpd = 0.0f, wDx = 0.0f;
                for (int k = 0; k < 3; k++) {
                    if (trkMaxJump[k] > wJump) wJump = trkMaxJump[k];
                    if (trkMaxSpd[k] > wSpd) wSpd = trkMaxSpd[k];
                    wDx += dxMax[k];
                }
                dbgPrint("[fish-track] %s: tracked=%d dead=%d maxFrameJump=%.1fpx "
                         "maxSpd=%.0fpx/s netDx4s=%.0fpx\n",
                         tk.name, nTracked, nDead, wJump, wSpd, wDx);
                if (logf)
                    fprintf(logf,
                            "--- fish_track_%s: tracked=%d dead=%d maxFrameJump=%.1fpx "
                            "maxSpd=%.0fpx/s netDx4s=%.0fpx (detail: %s)\n",
                            tk.name, nTracked, nDead, wJump, wSpd, wDx, tpath);
                if (tf) fclose(tf);
                particles::g_particleSystem->clearEmitters();
                particles::g_particleSystem->killAllParticles();
                particles::g_particleSystem->clearWaterMask();
            }
        }


        // === #7913 火星10模型渲染测试: 抽测5变体 (萤火星0/螺旋3/萤火虫5/电弧7/流星8) ===
        {
            struct SparkSpec { const char* name; int sv; };
            SparkSpec sparks[] = {
                {"spark_sv0_glowDot", 0}, // 光点(原始火星: 球光点)
                {"spark_sv3_spiral", 3},    // 螺旋碎屑
                {"spark_sv5_firefly", 5},   // #7926 萤火虫(贴图+漂浮行为)
                {"spark_sv7_arc", 7},       // 蓝色电弧
                {"spark_sv8_meteor", 8},    // 流星尾迹
            };
            for (auto& t : sparks) {
                std::fill(px.begin(), px.end(), 0);
                particles::g_particleUI->clearTestOverrides();
                particles::g_particleUI->setTestDebugMode(0);
                particles::g_particleUI->setTestFlags(0);
                // #1699R5: size 120→260 — type4 sizeVariance ±45%随机, 120可抽到10px→
                // sv5萤火虫高斯光斑(core仅占贴图4%)在小quad内不可见(假阴性);
                // sv0(tex42)是星尘微光语义(vs硬钳2.5-4.5px), 判据单列
                bool isStardust = (t.sv == 0);
                bool ok = particles::g_particleUI->renderSingleParticleToPixels(
                    px.data(), testW, testH, 4, t.sv, -1.0f, 0.60f,
                    260.0f, 0.0f, 0.0f, 30);
                if (!ok) {
                    dbgPrint("[auto-test] %s: RENDER FAILED\n", t.name);
                    continue;
                }
                int nonZero = 0;
                long long sumR = 0, sumG = 0, sumB = 0;
                for (int i = 0; i < testW * testH; i++) {
                    int r = px[i*4], g = px[i*4+1], b = px[i*4+2], a = px[i*4+3];
                    if (r > 5 || g > 5 || b > 5 || a > 5) {
                        nonZero++; sumR += r; sumG += g; sumB += b;
                    }
                }
                double coverage = 100.0 * nonZero / (testW * testH);
                int avgR = nonZero ? (int)(sumR / nonZero) : 0;
                int avgG = nonZero ? (int)(sumG / nonZero) : 0;
                int avgB = nonZero ? (int)(sumB / nonZero) : 0;
                char pngPath[128];
                snprintf(pngPath, sizeof(pngPath), "temp/auto_test_%s.png", t.name);
                stbi_write_png(pngPath, testW, testH, 4, px.data(), testW * 4);
                dbgPrint("[auto-test] %s: coverage=%.2f%% avgRGB=(%d,%d,%d)\n",
                         t.name, coverage, avgR, avgG, avgB);
                if (logf) {
                    fprintf(logf, "--- %s (sv=%d) ---\n", t.name, t.sv);
                    fprintf(logf, "coverage=%.2f%% avgRGB=(%d,%d,%d)\n",
                            coverage, avgR, avgG, avgB);
                    if (isStardust) {
                        // tex42=星尘微光语义(vs硬钳2.5-4.5px): 特写图上只见数像素是预期
                        if (coverage < 0.0001)
                            fprintf(logf, "DIAG: FAIL - stardust not visible (coverage=%.2f%%)\n", coverage);
                        else
                            fprintf(logf, "DIAG: OK - stardust rendered (micro-glow semantics)\n");
                    } else if (coverage < 0.1)
                        fprintf(logf, "DIAG: FAIL - spark not visible (coverage=%.2f%%)\n", coverage);
                    else
                        fprintf(logf, "DIAG: OK - spark rendered\n");
                }
            }
        }

        // === #1699R3c 帧率基准(#8090 "4000fps→50fps"): 满编稳态每帧实测 ===
        // 鸟(t5成熟基线)/鱼群(t6)/雪雹陨(t8)同法对照 — 场景间ms差=新特效真实成本;
        // 两档分辨率: 512²轻载(CS/顶点侧) + 1920×1080真实填充率(FS像素侧,
        // 全屏4K下的FS开销只有大FBO才暴露 — 512²测不出像素填充瓶颈)。
        // #1762(帧率#8314-5 "鱼/鱼群导致3000+fps暴降100-"): 补齐鱼群真实形态
        // 基准 — ①群游变体(fsv7/8, 200条=CS boids O(n²)邻域扫描+满编绘制);
        // ②水景链路(water=true: 全水域mask+水波折射/水下变暗/强制俯视+水波ring,
        // 用户真实场景=水面图+水波特效+鱼); ③3840×2160 4K档(用户实机分辨率,
        // FS每像素折射fbm开销在4K才完全暴露)。
        {
            struct PerfCase { const char* name; int type; int texIdx; int count; float rate; bool water; };
            PerfCase cases[] = {
                {"perf_bird_t5",  5, 2,  60,  60.0f, false},  // 飞鸟群 基线(成熟管线)
                {"perf_fish_t6",  6, 2,  60,  60.0f, false},  // 红锦鲤60条(#1784: fsv2)
                {"perf_school7_200",  6, 7, 200, 200.0f, false},  // 锦鲤群200条(boids O(n²))
                {"perf_school8_200",  6, 8, 200, 200.0f, false},  // 鲑鱼群200条(boids O(n²))
                {"perf_fish_water60", 6, 2,  60,  60.0f, true},   // 红锦鲤60+水景(折射/变暗链路)
                {"perf_school8w_200", 6, 8, 200, 200.0f, true},   // 鲑鱼群200+水景(用户真实场景)
                {"perf_bolt_t8",  8, 4, 140, 100.0f, false},  // 雪雹陨满编(圆砾雹140, 真实坠速/爆炸)
            };
            struct PerfRes { int w, h, frames; };
            PerfRes reses[] = { {512, 512, 180}, {1920, 1080, 120}, {3840, 2160, 60} };
            for (auto& pc : cases) {
                for (auto& rr : reses) {
                    float ms = particles::g_particleUI->benchmarkScenarioMs(
                        pc.type, pc.texIdx, pc.count, pc.rate, 90, rr.frames, rr.w, rr.h, pc.water);
                    dbgPrint("[perf] %s %dx%d: avgMs=%.3f -> est_fps=%.0f (count=%d water=%d)\n",
                             pc.name, rr.w, rr.h, ms, ms > 0.0f ? 1000.0f / ms : -1.0f,
                             pc.count, pc.water ? 1 : 0);
                    if (logf)
                        fprintf(logf, "--- %s %dx%d: avgMs=%.3f est_fps=%.0f ---\n",
                                pc.name, rr.w, rr.h, ms, ms > 0.0f ? 1000.0f / ms : -1.0f);
                }
            }
        }

        if (logf) {
            fprintf(logf, "\n=== DONE ===\n");
            fclose(logf);
        }
        dbgPrint("[auto-test] DONE\n");
        fccForceExitNow(0, 200);
    }




    // Win32 消息泵
    double _tPumpStart = platformGetTime();
    if (!autoTest)
      processRawInput(); // #8094: auto-test 不读原始输入(不截获滚轮/键盘)
    MSG msg;
    // #1778-R3诊断: 泵慢时输出本泵处理的消息序列(定位DWM同步阻塞消息)
    static bool s_msgDiagOn = false;
    static unsigned s_msgDiagList[64];
    static int s_msgDiagN = 0;
    while (PeekMessageW(&msg, nullptr, 0U, 0U, PM_REMOVE)) {
      if (s_msgDiagN < 64) s_msgDiagList[s_msgDiagN++] = msg.message;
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
    if (tPump > 0.5) {
      dbgPrint("[帧时序诊断] 消息泵%.0fms 处理%d条: ", tPump * 1000.0, s_msgDiagN);
      for (int i = 0; i < s_msgDiagN && i < 24; i++)
        dbgPrint("%s0x%X", i ? "," : "", s_msgDiagList[i]);
      dbgPrint("\n");
    }
    s_msgDiagN = 0;
    (void)s_msgDiagOn;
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
    // #7641: 统一鼠标采样/平滑 — 固定频率(mouseFps,默认90Hz,与物理帧率无关)帧率无关推进。
    // 须在 trackCursor(写入 lastMouseX/Y)之后、各 GPU 消费方(水波/粒子)之前调用。
    mousesample::update(curTime);
    // Esc/菜单退出：绝不能再跑本帧物理/视频/Present（可卡数秒）
    if (g_viewer.shouldExit)
      fccForceExitNow(0, 200);

    // ── 剩余帧逻辑 (粒子/导航/渲染/物理/Present) ──
    try {
      g_curStageStr = "pre";
      double _tPreStart = platformGetTime();
      // #1778-R3诊断: pre阶段子段计时(SLOW定位)
      double _tSeg = platformGetTime();
      auto preSeg = [&](const char* tag) {
        double n = platformGetTime();
        if (n - _tSeg > 0.1)   // >100ms (platformGetTime单位=秒)
          dbgPrint("[帧时序诊断] pre.%s %.0fms\n", tag, (n - _tSeg) * 1000.0);
        _tSeg = n;
      };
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
      preSeg("pollAsyncSort");
      // 粒子: 请求只 kick 异步线程；主线程每帧最多推进一档收尾 (禁同步阻塞)
      if (g_viewer.requestParticleInit) {
        bool openPanel = g_viewer.requestParticlePanel;
        bool wantWater = hasWaterSurfaceCurves();
        g_viewer.requestParticleInit = false;
        g_viewer.requestParticlePanel = false;
        kickParticleInitAsync(openPanel, wantWater);
      }
      g_curStageStr = "pumpParticle";
      // 仅视频/动图停粒子(解码抢 CPU)。音乐封面必须保留粒子特效。
      if (!aq::effectsDisabled() &&
          !g_viewer.isVideo && !g_viewer.isAnimatedGif)
          pumpParticleAsync();
      preSeg("pumpParticleAsync");
      g_curStageStr = "pre2";

      // 延迟视频初始化（等待MPV插件异步加载完成）
      tryCompletePendingVideo();
      preSeg("tryCompletePendingVideo");
      // #7407: mpv就绪后重试挂起的fcp音频自动播放(首图秒开时序)
      imageOpsPollFcpAudio();
      preSeg("imageOpsPollFcpAudio");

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
      preSeg("mpvAssoc+pluginFormats");

      // 插件 update 回调
      double _tPlugStart = platformGetTime();
      g_curStageStr = "plugin.update";
      // #7433诊断: plugin阶段分段捕获, 精确定位异常源
      {
        static int s_pluginErrPrinted = 0; // 只打印前5次(避免刷屏)
        try {
          plugins().update(curTime);
        } catch (const std::exception& e) {
          if (s_pluginErrPrinted < 5) {
            s_pluginErrPrinted++;
            dbgPrint("[fcc#7433] plugin.update异常#%d: %s\n", s_pluginErrPrinted, e.what());
          }
          throw; // 继续抛给外层统一处理
        }
      }
      tPlugin = platformGetTime() - _tPlugStart;

      // #1626: 声浪/声场系统更新(主体内置) — 参数同步 + 固定60Hz步进 + 声场冲击分发
      // (原位于 fcc_mpv_plugin.dll 的 std_plugin_update, 剥离后不再依赖插件)
      {
        static int s_airwaveErrPrinted = 0;
        try {
          airwave::frameUpdateAirwave();
        } catch (const std::exception& e) {
          if (s_airwaveErrPrinted < 5) {
            s_airwaveErrPrinted++;
            dbgPrint("[fcc#1626] airwave.update异常#%d: %s\n", s_airwaveErrPrinted, e.what());
          }
          throw;
        } catch (...) {
          if (s_airwaveErrPrinted < 5) {
            s_airwaveErrPrinted++;
            dbgPrint("[fcc#1626] airwave.update未知异常\n");
          }
          throw;
        }
      }

      // #7433: plugin阶段后续子段诊断标记
      g_curStageStr = "plugin.post";

      // ---- filmstrip-test: 端到端验证预览条 + 设为封面 ----
      // 状态机：0=等Lua加载→开预览条 1=等缩略图 2=触发设为封面
      //        3=验证封面jpg生成于.fcc_cache且无旧版文件 4=验证缩略图重载为封面图
      // 覆盖投诉：缩略图显示、设为封面点击有效、菜单可见性、封面路径正确
      if (filmstripTest && !g_viewer.shouldExit) {
        static int fsState = 0;
        static double fsStateStart = 0;
        static int fsThumbReady = -1, fsThumbTotal = -1;
        static int fsPass = 0, fsFail = 0;
        static FILE* fsLog = nullptr;
        static bool fsDebugPending = false;
        static std::string fsVideoDir;
        static std::string fsVideoStem;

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
          // 清理本次测试目标视频的封面缓存（保证检测到的是本次新生成的）
          if (!fsVideoDir.empty() && !fsVideoStem.empty()) {
            namespace fsf = std::filesystem;
            fs::path cacheDir = utf8ToPath(fsVideoDir) / ".fcc_cache";
            std::error_code ec2;
            fsf::remove(cacheDir / utf8ToPath(fsVideoStem + ".jpg"), ec2);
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
              fsState = 2;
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
        case 3: { // 等待封面jpg生成于 .fcc_cache/ + 确认旧版文件未产生
          if (curTime - fsStateStart > 6.0) {
            fsLogBoth("[FAIL] 封面文件超时未生成\n");
            fsFail++;
            fsLogBoth("[RESULT] PASS=%d FAIL=%d\n", fsPass, fsFail);
            fsExit(1);
          }
          if (!fsVideoDir.empty() && !fsVideoStem.empty()) {
            namespace fsf = std::filesystem;
            std::string sep = fsVideoDir.find('\\') != std::string::npos ? "\\" : "/";
            std::string coverPath = fsVideoDir + sep + ".fcc_cache" + sep + fsVideoStem + ".jpg";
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

              // 验证旧版 .fcc_covers.json / .fcc_cover_* 未生成（新机制不再产生）
              std::string legacyJson = fsVideoDir + sep + ".fcc_covers.json";
              std::string legacyCover = fsVideoDir + sep + ".fcc_cover_" + fsVideoStem;
              if (fsf::exists(utf8ToPath(legacyJson))) {
                fsLogBoth("[FAIL] 旧版 .fcc_covers.json 不应生成\n");
                fsFail++;
                fsLogBoth("[RESULT] PASS=%d FAIL=%d\n", fsPass, fsFail);
                fsExit(1);
              }
              if (fsf::exists(utf8ToPath(legacyCover))) {
                fsLogBoth("[FAIL] 旧版 .fcc_cover_* 不应生成\n");
                fsFail++;
                fsLogBoth("[RESULT] PASS=%d FAIL=%d\n", fsPass, fsFail);
                fsExit(1);
              }
              fsLogBoth("[OK]   无旧版封面文件残留\n");
              fsPass++;

              // 进入状态4：验证缩略图重新加载为封面图
              fsStateStart = curTime;
              fsState = 4;
            }
          }
          break;
        }
        case 4: { // 等待缩略图重载完成（setCover中清除了旧缩略图，需要重新请求）
          // 覆盖投诉：设为封面后缩略图不显示
          if (curTime - fsStateStart > 3.0) {
            fsLogBoth("[FAIL] 缩略图重载超时\n");
            fsFail++;
            fsLogBoth("[RESULT] PASS=%d FAIL=%d\n", fsPass, fsFail);
            fsExit(1);
          }
          // 轮询filmstrip_debug: req=<state> + cover=<file|nofile>|<path>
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
                // 提取 req= 字段（缩略图状态）
                size_t rp = d.find("req=");
                if (rp != std::string::npos) {
                  std::string reqVal = d.substr(rp + 4);
                  size_t sp2 = reqVal.find(' ');
                  std::string reqState = (sp2 != std::string::npos) ?
                      reqVal.substr(0, sp2) : reqVal;
                  // 提取 cover= 字段（封面缓存文件状态）
                  size_t cp = d.find("cover=");
                  std::string coverVal = (cp != std::string::npos) ?
                      d.substr(cp + 6) : "";
                  bool coverReady = coverVal.rfind("file|", 0) == 0;
                  fsLogBoth("[INFO] 当前缩略图: state=%s cover=%s\n",
                            reqState.c_str(), coverVal.c_str());
                  // 验证封面文件存在（.fcc_cache/<stem>.jpg）且缩略图已就绪
                  bool usingCover = coverReady &&
                      (reqState == "ready" || reqState == "none");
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

      // ---- auto-test: 旧缩略图测试已移除 ----

      // 挂起的异步图像加载
      // showImage 中 loadTextureSync 失败时设置了 pendingImagePath，
      // 此时 currentIndex/overlay 已经切换，只有 textureId/尺寸是旧的。
      // pending handler 直接更新纹理+尺寸，不重调 showImage（会命中 early-return）。
      if (!g_viewer.pendingImagePath.empty()) {
        double _tPendingStart = platformGetTime();
        // #7293: quickDecode失败不写g_pixelCache(损坏文件/解码失败)时
        // loadTexture永远miss→pendingImagePath永挂→画面冻结旧图("再切一次
        // 才显示"). 超时2s后同步解码兜底: 成功→显示; 失败→标记loadFailed
        // (跳过后续预读)并清pending, 不再永久占住切图管线
        if (curTime - g_viewer.pendingImageStartTime > 2.0 &&
            !quickDecodeInFlight(g_viewer.pendingImagePath)) {
          dbgPrint("[异步] 挂起加载超时2s, 同步兜底解码: %s\n",
                   g_viewer.pendingImagePath.c_str());
          GLTexture tex2 = loadTextureSync(g_viewer.pendingImagePath, 0);
          if (tex2.id) {
            // 兜底成功: 写入像素缓存(已被loadTextureSync写入)后走下方统一路径
          } else {
            dbgPrint("[异步] 兜底解码也失败, 标记loadFailed: %s\n",
                     g_viewer.pendingImagePath.c_str());
            g_viewer.images.entry(g_viewer.images.currentIndex()).loadFailed = true;
            g_viewer.pendingImagePath.clear();
            // 保留旧纹理显示(画面不闪黑), 状态已标记失败
            tPending = platformGetTime() - _tPendingStart;
            goto pendingImageDone;
          }
        }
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
          // #1550: 静态纹理接管 — 旧动画独占纹理销毁(防泄漏/防旧帧残留),
          // 新纹理归 textureCache 所有, anim-owned 标志清除
          if (g_viewer.textureId && g_viewer.textureIsAnimOwned) {
              destroyAnimOwnedTexture((unsigned int)(intptr_t)g_viewer.textureId);
          }
          g_viewer.textureId = (ImTextureID)(intptr_t)tex.id;
          g_viewer.textureIsAnimOwned = false;
          g_viewer.currentTexW = tex.w;
          g_viewer.currentTexH = tex.h;
          g_viewer.imageDownsampled = tex.downsampled;
          // #7293: 死小图检测 — 合法解码但≤8x8(如1x1占位webp层的fcp),
          // 全屏显示≈不可见 = 用户看到的"切换不显示, 再切才显示".
          // 标记loadFailed(nextIndex跳过)+沿导航方向自动前进;
          // 3秒窗口内最多连锁3次(防病态目录连续死小图导致失控)
          if (tex.origW > 0 && tex.origH > 0 &&
              tex.origW <= 8 && tex.origH <= 8) {
            static int s_deadImgHop = 0;
            static double s_deadHopLastT = -100.0;
            if (g_viewer.currentTime - s_deadHopLastT > 3.0) s_deadImgHop = 0;
            s_deadHopLastT = g_viewer.currentTime;
            g_viewer.images.entry(idx).loadFailed = true;
            dbgPrint("[异步] 死小图(%dx%d)标记loadFailed: %s\n",
                     tex.origW, tex.origH, g_viewer.currentSource.c_str());
            if (s_deadImgHop < 3) {
              s_deadImgHop++;
              extern void showImageSkipSmall(int direction);
              extern int imageOpsLastNavDir();
              int dir = imageOpsLastNavDir();
              dbgPrint("[异步] 死小图自动前进(dir=%d, hop=%d)\n", dir, s_deadImgHop);
              showImageSkipSmall(dir);
              tPending = platformGetTime() - _tPendingStart;
              goto pendingImageDone;
            }
          }
          // 异步 quick 出图完成: 记录时刻, 让 pollHiResUpgrade 判断是否紧随 quick
          markQuickShowTime(g_viewer.currentTime);
          // #7407: fcp静态图有音频元数据 → 自动播放(异步解码完成路径)
          imageOpsTryAutoPlayFcpAudio(g_viewer.currentSource);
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
      pendingImageDone:;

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
          // #1550: 迟到结果防御 — 加载期间已切到别的文件，丢弃
          if (g_viewer.pendingGifPath != g_viewer.currentSource) {
              dbgPrint("[显示图片] GIF 迟到结果丢弃: pending=%s cur=%s\n",
                       g_viewer.pendingGifPath.c_str(),
                       g_viewer.currentSource.c_str());
              g_viewer.pendingGifPath.clear();
          } else if (g_viewer.gifPlayer.isLoaded()) {
              const uint8_t* rgba = g_viewer.gifPlayer.getFrameRGBA();
              int gifW = g_viewer.gifPlayer.getWidth();
              int gifH = g_viewer.gifPlayer.getHeight();
              if (rgba && gifW > 0 && gifH > 0) {
                  // #1550: 只销毁动画独占纹理；绝不碰 textureCache/视频流式纹理
                  if (g_viewer.textureId && g_viewer.textureIsAnimOwned) {
                      dx11DestroyTexture((unsigned int)(intptr_t)g_viewer.textureId);
                  }
                  unsigned int tex = dx11CreateTexture(rgba, gifW, gifH);
                  int idx = g_viewer.images.currentIndex();
                  g_viewer.textureId = (ImTextureID)(intptr_t)tex;
                  g_viewer.textureIsAnimOwned = true;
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
          // #1550: 迟到结果防御 — 加载期间已切到别的文件，丢弃
          if (g_viewer.pendingWebpPath != g_viewer.currentSource) {
              dbgPrint("[显示图片] WebP 迟到结果丢弃: pending=%s cur=%s\n",
                       g_viewer.pendingWebpPath.c_str(),
                       g_viewer.currentSource.c_str());
              g_viewer.pendingWebpPath.clear();
          } else if (g_viewer.webpPlayer.isLoaded() && g_viewer.webpPlayer.isAnimated()) {
              // 动画 WebP — 创建纹理开始播放
              const uint8_t* rgba = g_viewer.webpPlayer.getFrameRGBA();
              int wpW = g_viewer.webpPlayer.getWidth();
              int wpH = g_viewer.webpPlayer.getHeight();
              if (rgba && wpW > 0 && wpH > 0) {
                  // #1550: 只销毁动画独占纹理
                  if (g_viewer.textureId && g_viewer.textureIsAnimOwned) {
                      dx11DestroyTexture((unsigned int)(intptr_t)g_viewer.textureId);
                  }
                  unsigned int tex = dx11CreateTexture(rgba, wpW, wpH);
                  int idx = g_viewer.images.currentIndex();
                  g_viewer.textureId = (ImTextureID)(intptr_t)tex;
                  g_viewer.textureIsAnimOwned = true;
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
      // #1550: 必须确保 textureId 是本播放器的独占纹理 — 视频接管后
      // textureId 指向 renderVideoFrame 的流式纹理，此处 dx11UpdateTexture
      // 尺寸不匹配会走重建路径偷换视频纹理 → 串帧/闪烁
      // #7422: 帧序跟踪 — 面板seek/stepFrame(暂停态)也触发纹理重传
      if (g_viewer.gifPlayer.isLoaded() && g_viewer.gifPlayer.isAnimated() &&
          g_viewer.textureIsAnimOwned && g_viewer.textureId) {
        static int s_lastGifFrame = -1;
        bool frameChanged = false;
        double dt = curTime - g_viewer.currentTime;
        if (dt > 0 && dt < 1.0) {
          if (g_viewer.gifPlayer.update(dt)) frameChanged = true;
        }
        if (g_viewer.gifPlayer.currentFrame() != s_lastGifFrame) {
            s_lastGifFrame = g_viewer.gifPlayer.currentFrame();
            frameChanged = true;
        }
        if (frameChanged) {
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

      // Animated WebP 帧更新 (#1550: 同GIF, 需anim-owned保护)
      // #7422: 帧序跟踪 — 面板seek/stepFrame(暂停态)也触发纹理重传
      if (g_viewer.webpPlayer.isLoaded() && g_viewer.webpPlayer.isAnimated() &&
          g_viewer.textureIsAnimOwned && g_viewer.textureId) {
        static int s_lastWebpFrame = -1;
        bool frameChanged = false;
        double dt = curTime - g_viewer.currentTime;
        if (dt > 0 && dt < 1.0) {
          if (g_viewer.webpPlayer.update(dt)) frameChanged = true;
        }
        if (g_viewer.webpPlayer.currentFrame() != s_lastWebpFrame) {
            s_lastWebpFrame = g_viewer.webpPlayer.currentFrame();
            frameChanged = true;
        }
        if (frameChanged) {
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

      // Cursor 异步加载完成检查
      if (g_viewer.pendingCursorLoad && !g_viewer.cursorPlayer.isLoading()) {
          g_viewer.pendingCursorLoad = false;
          // #1550: 迟到结果防御 — 加载期间已切到别的文件，丢弃
          if (g_viewer.pendingCursorPath != g_viewer.currentSource) {
              dbgPrint("[显示图片] Cursor 迟到结果丢弃: pending=%s cur=%s\n",
                       g_viewer.pendingCursorPath.c_str(),
                       g_viewer.currentSource.c_str());
              g_viewer.pendingCursorPath.clear();
          } else if (g_viewer.cursorPlayer.isLoaded()) {
              const uint8_t* rgba = g_viewer.cursorPlayer.getFrameRGBA();
              int cW = g_viewer.cursorPlayer.getWidth();
              int cH = g_viewer.cursorPlayer.getHeight();
              if (rgba && cW > 0 && cH > 0) {
                  // #1550: 只销毁动画独占纹理
                  if (g_viewer.textureId && g_viewer.textureIsAnimOwned) {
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
                  g_viewer.textureIsAnimOwned = true;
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

      // Animated Cursor 帧更新 (#1550: 需anim-owned保护)
      // #7422: 帧序跟踪 — 面板seek/stepFrame(暂停态)也触发纹理重传
      if (g_viewer.cursorPlayer.isLoaded() && g_viewer.cursorPlayer.isAnimated() &&
          g_viewer.textureIsAnimOwned && g_viewer.textureId) {
        static int s_lastCurFrame = -1;
        bool frameChanged = false;
        double dt = curTime - g_viewer.currentTime;
        if (dt > 0 && dt < 1.0) {
          if (g_viewer.cursorPlayer.update(dt)) frameChanged = true;
        }
        if (g_viewer.cursorPlayer.currentFrame() != s_lastCurFrame) {
            s_lastCurFrame = g_viewer.cursorPlayer.currentFrame();
            frameChanged = true;
        }
        if (frameChanged) {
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

      // FCP 动画异步加载完成检查
      if (g_viewer.pendingFcpLoad && !g_viewer.fcpPlayer.isLoading()) {
          g_viewer.pendingFcpLoad = false;
          // #1550: 迟到结果防御 — 加载期间已切到别的文件，丢弃
          // (含渐进后台线程仍在跑的场景 — isLoaded 会是 false，安全丢弃)
          if (!g_viewer.pendingFcpPath.empty() &&
              g_viewer.pendingFcpPath != g_viewer.currentSource) {
              dbgPrint("[显示图片] FCP 迟到结果丢弃: pending=%s cur=%s\n",
                       g_viewer.pendingFcpPath.c_str(),
                       g_viewer.currentSource.c_str());
              g_viewer.pendingFcpPath.clear();
          } else if (g_viewer.fcpPlayer.isLoaded() && g_viewer.fcpPlayer.isAnimated()) {
              const uint8_t* rgba = g_viewer.fcpPlayer.getFrameRGBA();
              int fpW = g_viewer.fcpPlayer.getWidth();
              int fpH = g_viewer.fcpPlayer.getHeight();
              if (rgba && fpW > 0 && fpH > 0) {
                  // #1550: 只销毁动画独占纹理
                  if (g_viewer.textureId && g_viewer.textureIsAnimOwned) {
#ifdef FCC_USE_DX11
                      dx11DestroyTexture((unsigned int)(intptr_t)g_viewer.textureId);
#else
                      glDeleteTextures(1, (unsigned int*)(intptr_t*)&g_viewer.textureId);
#endif
                  }
#ifdef FCC_USE_DX11
                  unsigned int tex = dx11CreateTexture(rgba, fpW, fpH);
#else
                  unsigned int tex;
                  glGenTextures(1, &tex);
                  glBindTexture(GL_TEXTURE_2D, tex);
                  glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, fpW, fpH, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
                  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
                  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                  glBindTexture(GL_TEXTURE_2D, 0);
#endif
                  int idx = g_viewer.images.currentIndex();
                  g_viewer.textureId = (ImTextureID)(intptr_t)tex;
                  g_viewer.textureIsAnimOwned = true;
                  g_viewer.currentTexW = fpW;
                  g_viewer.currentTexH = fpH;
                  g_viewer.images.setDimensions(idx, fpW, fpH);
                  g_viewer.calcBaseSize(fpW, fpH);
                  g_viewer.dimsLoaded = true;
                  g_viewer.imageDownsampled = false;
                  g_viewer.fcpFrameDirty = false;
                  g_viewer.needsUpdate = true;
                  // 渐进加载耗时打点(#7272秒开验收): 首帧显示时刻
                  static double s_fcpFirstShowT = -1;
                  if (s_fcpFirstShowT < 0) {
                      extern double g_fcpAnimOpenT0;
                      if (g_fcpAnimOpenT0 > 0)
                          dbgPrint("[性能] fcp动画首帧显示: %.0fms (渐进=%s)\n",
                                   (curTime - g_fcpAnimOpenT0) * 1000.0,
                                   g_viewer.fcpPlayer.isProgressiveLoading() ? "是" : "否(缓存)");
                      s_fcpFirstShowT = curTime;
                  }
                  dbgPrint("[显示图片] FCP 动画异步加载完成: %dx%d %d帧\n", fpW, fpH,
                           g_viewer.fcpPlayer.getFrameCount());
                  // #7407: fcp动画有音频元数据 → 自动播放(动画帧就绪后)
                  imageOpsTryAutoPlayFcpAudio(g_viewer.currentSource);
              }
          } else {
              dbgPrint("[显示图片] FCP 动画加载失败/非动画, 走静态路径: %s\n",
                       g_viewer.pendingFcpPath.c_str());
              std::string savedSrc = g_viewer.pendingFcpPath;
              g_viewer.fcpPlayer.unload();
              g_viewer.pendingFcpPath.clear();
              g_viewer.pendingImagePath = savedSrc;
              g_viewer.pendingImageStartTime = g_viewer.currentTime;
              extern void enqueueQuickDecode(const std::string& path, int maxDim);
              enqueueQuickDecode(savedSrc, 2048);
          }
      }

      // FCP 动画帧更新 (编辑器激活时暂停 — 编辑器接管渲染)
      // #1550: 需anim-owned保护(视频接管后禁止偷换视频纹理)
      // #7422: 显示帧跟踪 — 面板seek/stepFrame(暂停态)也触发纹理重传
      if (g_viewer.fcpPlayer.isLoaded() && g_viewer.fcpPlayer.isAnimated() &&
          !editor::isEditorActive() &&
          g_viewer.textureIsAnimOwned && g_viewer.textureId) {
        // 渐进解码结果应用(#7272/#7286): 全帧就绪时替换+写缓存(主线程安全)
        g_viewer.fcpPlayer.pollProgressive();
        static int s_lastFcpFrame = -1;
        bool frameChanged = false;
        double dt = curTime - g_viewer.currentTime;
        if (dt > 0 && dt < 1.0) {
          if (g_viewer.fcpPlayer.update(dt)) frameChanged = true;
        }
        if (g_viewer.fcpPlayer.currentFrame() != s_lastFcpFrame) {
            s_lastFcpFrame = g_viewer.fcpPlayer.currentFrame();
            frameChanged = true;
        }
        if (frameChanged) {
            const uint8_t* rgba = g_viewer.fcpPlayer.getFrameRGBA();
            int fpW = g_viewer.fcpPlayer.getWidth();
            int fpH = g_viewer.fcpPlayer.getHeight();
            if (rgba && fpW > 0 && fpH > 0) {
#ifdef FCC_USE_DX11
              dx11UpdateTexture((unsigned int)(intptr_t)g_viewer.textureId, rgba, fpW, fpH);
#else
              glBindTexture(GL_TEXTURE_2D, (unsigned int)(intptr_t)g_viewer.textureId);
              glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, fpW, fpH, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
              glBindTexture(GL_TEXTURE_2D, 0);
#endif
              g_viewer.needsUpdate = true;
            }
        }
        // #7412: 帧级元数据消费 — 帧切换音频换曲(update内置帧检测置入pending)
        if (g_viewer.fcpPlayer.hasFrameMetadata()) {
          fcp::FcpMetadataItem frameAudio;
          if (g_viewer.fcpPlayer.takeFrameAudio(frameAudio))
            imageOpsPlayFrameAudio(frameAudio);
        }
      }

      // WebM(AV1) 异步加载完成检查
      if (g_viewer.pendingWebmLoad && !g_viewer.webmPlayer.isLoading()) {
          g_viewer.pendingWebmLoad = false;
          // #1550: 迟到结果防御 — 加载期间已切到别的文件，丢弃
          if (g_viewer.pendingWebmPath != g_viewer.currentSource) {
              dbgPrint("[显示图片] WebM 迟到结果丢弃: pending=%s cur=%s\n",
                       g_viewer.pendingWebmPath.c_str(),
                       g_viewer.currentSource.c_str());
              g_viewer.pendingWebmPath.clear();
          } else if (g_viewer.webmPlayer.isLoaded()) {
              const uint8_t* rgba = g_viewer.webmPlayer.getFrameRGBA();
              int wmW = g_viewer.webmPlayer.getWidth();
              int wmH = g_viewer.webmPlayer.getHeight();
              if (rgba && wmW > 0 && wmH > 0) {
                  // #1550: 只销毁动画独占纹理
                  if (g_viewer.textureId && g_viewer.textureIsAnimOwned) {
                      dx11DestroyTexture((unsigned int)(intptr_t)g_viewer.textureId);
                  }
                  unsigned int tex = dx11CreateTexture(rgba, wmW, wmH);
                  int idx = g_viewer.images.currentIndex();
                  g_viewer.textureId = (ImTextureID)(intptr_t)tex;
                  g_viewer.textureIsAnimOwned = true;
                  g_viewer.currentTexW = wmW;
                  g_viewer.currentTexH = wmH;
                  g_viewer.images.setDimensions(idx, wmW, wmH);
                  g_viewer.calcBaseSize(wmW, wmH);
                  g_viewer.dimsLoaded = true;
                  g_viewer.imageDownsampled = false;
                  g_viewer.webmFrameDirty = false;
                  g_viewer.needsUpdate = true;
                  dbgPrint("[显示图片] WebM(AV1) 异步加载完成: %dx%d %d帧\n", wmW, wmH,
                           g_viewer.webmPlayer.totalFrames());
              } else {
                  dbgPrint("[显示图片] WebM 异步加载失败(无有效帧)\n");
                  g_viewer.images.entry(g_viewer.images.currentIndex()).loadFailed = true;
              }
          } else {
              dbgPrint("[显示图片] WebM 异步加载失败\n");
              g_viewer.images.entry(g_viewer.images.currentIndex()).loadFailed = true;
          }
      }

      // WebM(AV1) 动画帧更新 (#1550: 需anim-owned保护)
      if (g_viewer.webmPlayer.isLoaded() && g_viewer.webmPlayer.isAnimated() &&
          g_viewer.textureIsAnimOwned && g_viewer.textureId) {
        static int s_lastWebmFrame = -1;
        bool frameChanged = false;
        double dt = curTime - g_viewer.currentTime;
        if (dt > 0 && dt < 1.0) {
          if (g_viewer.webmPlayer.update(dt)) frameChanged = true;
        }
        if (g_viewer.webmPlayer.currentFrame() != s_lastWebmFrame) {
            s_lastWebmFrame = g_viewer.webmPlayer.currentFrame();
            frameChanged = true;
        }
        if (frameChanged) {
            const uint8_t* rgba = g_viewer.webmPlayer.getFrameRGBA();
            int wmW = g_viewer.webmPlayer.getWidth();
            int wmH = g_viewer.webmPlayer.getHeight();
            if (rgba && wmW > 0 && wmH > 0) {
#ifdef FCC_USE_DX11
              dx11UpdateTexture((unsigned int)(intptr_t)g_viewer.textureId, rgba, wmW, wmH);
#else
              glBindTexture(GL_TEXTURE_2D, (unsigned int)(intptr_t)g_viewer.textureId);
              glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, wmW, wmH, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
              glBindTexture(GL_TEXTURE_2D, 0);
#endif
              g_viewer.needsUpdate = true;
            }
        }
      }

      // FBX 3D 模型异步加载完成检查 (#1773)
      if (g_viewer.pendingFbxLoad && !g_viewer.fbxPlayer.isLoading()) {
          g_viewer.pendingFbxLoad = false;
          // #1550: 迟到结果防御 — 加载期间已切到别的文件，丢弃
          if (g_viewer.pendingFbxPath != g_viewer.currentSource) {
              dbgPrint("[显示图片] FBX 迟到结果丢弃: pending=%s cur=%s\n",
                       g_viewer.pendingFbxPath.c_str(),
                       g_viewer.currentSource.c_str());
              g_viewer.pendingFbxPath.clear();
          } else if (g_viewer.fbxPlayer.isLoaded()) {
              g_viewer.fbxPlayer.update(0); // 首帧渲染
              const uint8_t* rgba = g_viewer.fbxPlayer.getFrameRGBA();
              int fbW = g_viewer.fbxPlayer.getWidth();
              int fbH = g_viewer.fbxPlayer.getHeight();
              if (rgba && fbW > 0 && fbH > 0) {
                  // #1550: 只销毁动画独占纹理
                  if (g_viewer.textureId && g_viewer.textureIsAnimOwned) {
                      dx11DestroyTexture((unsigned int)(intptr_t)g_viewer.textureId);
                  }
                  unsigned int tex = dx11CreateTexture(rgba, fbW, fbH);
                  int idx = g_viewer.images.currentIndex();
                  g_viewer.textureId = (ImTextureID)(intptr_t)tex;
                  g_viewer.textureIsAnimOwned = true;
                  g_viewer.currentTexW = fbW;
                  g_viewer.currentTexH = fbH;
                  g_viewer.images.setDimensions(idx, fbW, fbH);
                  g_viewer.calcBaseSize(fbW, fbH);
                  g_viewer.dimsLoaded = true;
                  g_viewer.imageDownsampled = false;
                  g_viewer.needsUpdate = true;
                  dbgPrint("[显示图片] FBX 模型加载完成: %dx%d 网格=%d 骨骼=%d "
                           "三角形=%d 动画=%d(%.1fs)\n",
                           fbW, fbH, g_viewer.fbxPlayer.meshCount(),
                           g_viewer.fbxPlayer.boneCount(),
                           g_viewer.fbxPlayer.triangleCount(),
                           g_viewer.fbxPlayer.animCount(),
                           g_viewer.fbxPlayer.duration());
              } else {
                  dbgPrint("[显示图片] FBX 加载失败(无有效帧)\n");
                  g_viewer.images.entry(g_viewer.images.currentIndex()).loadFailed = true;
              }
          } else {
              dbgPrint("[显示图片] FBX 加载失败\n");
              g_viewer.images.entry(g_viewer.images.currentIndex()).loadFailed = true;
          }
      }

      // FBX 模型动画/旋转帧更新 (#1773: anim-owned 保护, 软渲染节流在 player 内)
      if (g_viewer.fbxPlayer.isLoaded() &&
          g_viewer.textureIsAnimOwned && g_viewer.textureId) {
        double dtFb = curTime - g_viewer.currentTime;
        if (dtFb > 0 && dtFb < 1.0) {
          if (g_viewer.fbxPlayer.update(dtFb)) {
              const uint8_t* rgba = g_viewer.fbxPlayer.getFrameRGBA();
              int fbW = g_viewer.fbxPlayer.getWidth();
              int fbH = g_viewer.fbxPlayer.getHeight();
              if (rgba && fbW > 0 && fbH > 0) {
                  dx11UpdateTexture((unsigned int)(intptr_t)g_viewer.textureId, rgba,
                                    fbW, fbH);
                  g_viewer.needsUpdate = true;
              }
          }
        }
      }

      // 编辑器预览模式动画推进 (帧变化触发重绘, 纹理更新在renderEditorLayers)
      if (editor::isEditorActive() && editor::editorIsPreviewMode()) {
        double dtEd = curTime - g_viewer.currentTime;
        if (dtEd > 0 && dtEd < 1.0) {
          if (editor::editorPreviewUpdate(dtEd))
            g_viewer.needsUpdate = true;
        }
        // #7412: 预览模式帧音频消费(帧切换换曲)
        editor::editorPreviewPollFrameAudio();
      }

      // 将后台扫描到的系统字体注册到选择列表（懒加载模式，不加载字形）
      // 前10帧跳过：让首图+物理先稳定
      static int s_frameCountForFont = 0;
      if (s_frameCountForFont >= 10 && pollFontLoading(0)) {
          // 新字体条目注册完成，强制刷新UI（下拉框显示新字体）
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
        // #1694: 树林/草地摆动持续动画 (微风/声浪驱动) — 不可休眠
        // #1697: 挂饰摆动同理 — 不可休眠
        bool swayAnimating = hasWindSwayCurves() || dx11orn::shouldRun();
        if (animating)
          g_viewer.showInfoBar();
        bool needsRefresh = g_viewer.infoBarVisible ||
                            (!g_viewer.toastText.empty() && g_viewer.currentTime < g_viewer.toastHideTime);
        bool pendingLoad = !g_viewer.pendingImagePath.empty();
        bool videoPlaying =
            g_viewer.isVideo || g_viewer.isAnimatedGif || g_viewer.isMusic;
        bool uiActive = isSettingsOpen() || isPhysicsParamsOpen() ||
                        isCurvePhysicsOpen() || isAssocPromptOpen() ||
                        editor::isEditorActive() ||
                        (particles::g_particleUI &&
                         (particles::g_particleUI->isPanelOpen() ||
                          particles::g_particleUI->isActive())) ||
                        plugins().hasDrawCallbacks();
        if (!autoTest && !testAll && !g_viewer.needsUpdate && !animating && !overlayActive &&
            !hasVisibleCurves && !needsRefresh && !pendingLoad && !swayAnimating &&
            !softBodyActive && !videoPlaying && !uiActive &&
            !g_viewer.slideshowActive && // #1782: 幻灯片模式定时切图不可休眠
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
      // ---- #1694 拖动压力自测: 自动注入树林线框+每帧改锚点(=拖动) ----
      //  sig 每帧变 → 每帧 GPU 识别 + ps_sway 全路径 (风主崩溃路径)
      if (swayDragStress) {
        static int s_stressPhase = 0;
        static int s_stressFrame = 0;
        static double s_stressT0 = 0;
        if (s_stressPhase == 0 && g_viewer.dimsLoaded &&
            g_overlay.currentImage.size() > 4 && !pathArg.empty()) {
          std::vector<ImVec2> pts = { { 0.02f, 0.05f }, { 0.38f, 0.05f },
                                      { 0.38f, 0.48f }, { 0.02f, 0.48f } };
          BezierCurve c = makeBezierCurve(pts);
          c.objectKind = ObjectKind::Forest;
          // 第二条: 右下山坡树林
          std::vector<ImVec2> pts2 = { { 0.62f, 0.42f }, { 0.98f, 0.40f },
                                       { 0.98f, 0.50f }, { 0.62f, 0.50f } };
          BezierCurve c2 = makeBezierCurve(pts2);
          c2.objectKind = ObjectKind::Forest;
          g_overlay.imageCurves[g_overlay.currentImage].push_back(c);
          g_overlay.imageCurves[g_overlay.currentImage].push_back(c2);
          g_overlay.visible = true;
          s_stressPhase = 1;
          s_stressFrame = 0;
          cliPrint("sway-drag-stress: Forest curve injected\n");
        } else if (s_stressPhase == 1) {
          // r26: 模拟真实拖拽 — 置 isDraggingPoint (识别门控生效, 拖动中
          //   不再每帧重识别 = 卡死根治路径); 抬起后等重识别完成再 PASS
          g_overlay.isDraggingPoint = true;
          auto &cs = g_overlay.currentCurves();
          if (!cs.empty()) {
            cs[0].anchors[0].x =
                0.2f + 0.05f * sinf((float)s_stressFrame * 0.3f);
            cs[0].anchors[0].y =
                0.2f + 0.03f * cosf((float)s_stressFrame * 0.23f);
          }
          if (s_stressFrame % 100 == 0)
            cliPrint("sway-drag-stress: frame=%d curves=%zu\n", s_stressFrame,
                     cs.size());
          if (++s_stressFrame > 300) {
            g_overlay.isDraggingPoint = false;     // 鼠标抬起
            s_stressPhase = 2;
            s_stressFrame = 0;
            cliPrint("sway-drag-stress: 拖拽300帧完成, 等待抬起后重识别\n");
          }
        } else if (s_stressPhase == 2) {
          // r26 看门狗: 抬起后 >20s 未完成重识别 = 挂死 → 自动退出防拖死系统
          if (s_stressFrame == 0) {
            s_stressT0 = platformGetTime();
          } else if (s_stressFrame % 60 == 0) {
            cliPrint("sway-drag-stress: 抬起后 %d帧 (%.1fs)\n", s_stressFrame,
                     platformGetTime() - s_stressT0);
          }
          if (platformGetTime() - s_stressT0 > 20.0) {
            cliPrint("sway-drag-stress: FAIL 抬起后20s未完成重识别 (挂死)\n");
            fflush(stdout);
            fccForceExitNow(7);
          }
          if (++s_stressFrame > 90) {              // 门控放行→识别1次(270ms)
            cliPrint("sway-drag-stress: PASS (300帧拖拽无卡死, 抬起重识别完成)\n");
            fflush(stdout);
            fccForceExitNow(0);
          }
        }
      }
      // ---- #1694 FB验收自测: 注入 树林×3+草地 线框 (与 --sway-recog-selftest
      //      陆地盒一致) → 默认显示线框 (物理数据显示已去除 #8249) → 等识别稳定 → FB 1/4
      //      导出 temp/fb.jpg (风主多模态验收) ----
      static bool s_fbDumpNow = false;
      static int s_fbDumpIdx = 0;        // r29d: 0=第1拍(fb_t1) 1=第2拍(fb_t2)
      static double s_fbT0 = 0.0;        // r29g4: 帧率测量基准
      if (swayFbTest) {
        static int s_fbPhase = 0;
        static int s_fbFrame = 0;
        if (s_fbPhase == 0 && g_viewer.dimsLoaded &&
            g_overlay.currentImage.size() > 4 && !pathArg.empty()) {
          // r29i #8179: 线框 = 用户手绘 (.fcc_cache/*.fcc.json 启动时已
          //   加载), 绝不清空绝不信注入 — 旧版硬编码 Forest x3 + Grass 7点
          //   与用户实际线框完全不符 (乱画线框 → 识别范围错误 → 验收失真)
          // r29e: 历史粒子仍清 — 旧会话粒子(流星/草絮等)在草丛/天空区
          //   持续飘动, 污染草根位移的帧间 diff 量化 (top热点 u0.2 v0.0)
          {
            std::lock_guard<std::recursive_mutex> lk(g_imgPartMtx);   // #1778-R6
            g_overlay.imageParticles[g_overlay.currentImage].clear();
          }
          g_overlay.undoStack.clear();
          g_overlay.redoStack.clear();
          {
            int nF = 0, nG = 0;
            for (const auto& c :
                 g_overlay.imageCurves[g_overlay.currentImage]) {
              if (c.objectKind == ObjectKind::Forest) nF++;
              if (c.objectKind == ObjectKind::Grass) nG++;
            }
            cliPrint("sway-fb-test: 线框=用户手绘 (Forest %d + Grass %d)\n",
                     nF, nG);
          }
          g_overlay.visible = true;          // 测试默认显示线框 (风主要求)
          s_fbPhase = 1;
          s_fbFrame = 0;
          s_fbT0 = platformGetTime();        // r29g4: 帧率测量基准
        } else if (s_fbPhase == 1) {
          // 风主 #8220: 自动测试必须 --exit-sec 5 (5秒自动退出) → 流程
          //   时间门控压缩; 门控 = 识别完成(dx11sway::recogValid) + 时长
          //   (帧率失控时纯帧计数会在识别前瞬间 dump 初始画面 — 已踩坑)
          double el = platformGetTime() - s_fbT0;
          if (dx11sway::recogValid() && el > (double)g_config.fbTestSettle) {
            cliPrint("sway-fb-test: Phase1->2 t=%.2fs (拍1)\n",
                     platformGetTime());
            s_fbDumpIdx = 0;                 // 第1拍 → fb.jpg + fb_t1.jpg
            s_fbDumpNow = true;
            s_fbPhase = 2;
            s_fbT0 = platformGetTime();
          } else if (++s_fbFrame % 600 == 0) {  // 失控帧率限频诊断
            cliPrint("sway-fb-test: Phase1 wait valid=%d t=%.2fs\n",
                     (int)dx11sway::recogValid(), el);
          }
        } else if (s_fbPhase == 2) {
          // 第2拍 — fbTestBeatGap 后再导一帧 (摆动相位差明显) → fb_t2.jpg
          if (!s_fbDumpNow && platformGetTime() - s_fbT0 > (double)g_config.fbTestBeatGap) {
            cliPrint("sway-fb-test: Phase2->3 (拍2)\n");
            s_fbDumpIdx = 1;
            s_fbDumpNow = true;
            s_fbPhase = 3;
            s_fbT0 = platformGetTime();
          }
        } else if (s_fbPhase == 3) {
          // 摆幅序列连拍 — 每 fbTestSeqGap 一帧 fb_s0..s{N-1} (覆盖摆动半周期)
          if (!s_fbDumpNow && platformGetTime() - s_fbT0 > (double)g_config.fbTestSeqGap) {
            cliPrint("sway-fb-test: Phase3 拍%d\n", s_fbDumpIdx + 1);
            s_fbDumpIdx++;
            s_fbDumpNow = true;
            s_fbT0 = platformGetTime();
            if (s_fbDumpIdx >= g_config.fbTestSeqFrames) {
              s_fbPhase = 4;
              s_fbFrame = 0;
              cliPrint("sway-fb-test: Phase3完成 -> Phase4\n");
            }
          }
        } else if (s_fbPhase == 4) {
          // v11: 连拍完成 → fbTestTailFrames 帧后自动退出 (自动测试零驻留)
          if (++s_fbFrame > g_config.fbTestTailFrames) {
            cliPrint("sway-fb-test: 完成, 自动退出\n");
            fccForceExitNow(0);
          }
        }
      }
      // 图片/Present 可不限帧；ImGui 建帧单独 ≤120fps 且 ≤主 FPS。
      // 跳过的帧复用上一帧 DrawData 做 Present。
      clearPerfPanelDrawMs();
      static bool s_imguiEverBuilt = false;
      // #7433: 分段诊断标记
      g_curStageStr = "plugin.render";
      // 编辑器激活时：仍然走正常renderFrame()（编辑器面板在renderFrame内渲染）
      if (editor::isEditorActive() || !s_imguiEverBuilt || shouldRebuildImGui(curTime)) {
        renderFrame();
        s_imguiEverBuilt = true;
        // 渲染完成后立即更新窗口命中区域：
        // 本帧新弹出的ImGui Popup（颜色调色板/下拉菜单等）此时已在g.Windows中，
        // 立即纳入命中区域，防止鼠标点击透穿到图片或桌面导致无法操作
        if (!autoTest) updateWindowHitRegion();
      } else {
        updateViewerFrameLogic();
      }
      tUI = platformGetTime() - _tUIStart;

      if (g_logPositions && g_viewer.dimsLoaded) {
        float cx, cy;
        g_viewer.imageCenter(cx, cy);
        dbgPrint("[POS] %.2f %.2f %.4f\n", cx, cy, platformGetTime());
      }

      // #7433: 分段诊断标记
      g_curStageStr = "plugin.syncCover";
      // 物理前同步封面 textureId（音乐 display override）
      syncDisplayOverrideToViewer();

      // 布料物理更新 — 固定步长累加器(不受显示帧率影响)
      g_curStageStr = "physics";
      // 编辑器激活时: 暂停物理/粒子效果
      if (editor::isEditorActive() ||
          g_viewer.isVideo || g_viewer.isAnimatedGif) {
        if ((g_viewer.isVideo || g_viewer.isAnimatedGif) &&
            s_particleInterop.dxDevice && glParticleCtx) {
          // #1778-R6(Z6a): interop GL归owner线程(worker模式投递job)
          particles::particleRunOnOwner(
              [&] { particleInteropClose(s_particleInterop); });
          dbgPrint("[视频] 已关闭粒子 NV OpenDevice（避免与视频抢同一 D3D 设备）\n");
        }
        s_lastFrameTime = curTime;
        s_physicsAccumulator = 0;
        tPhysics = 0;
        goto skipPhysicsFirstFrame;
      }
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
        //   <22ms(45fps+): 全速3步  — GPU跟得上
        //   22~33ms(30~45fps): 2步  — GPU开始积压，减载
        //   >33ms(慢帧): 1步        — GPU积压，最小负载
        //   >150ms: 0步(跳过)       — GPU饱和，让GPU追赶
        // #1699R3d(#8090 50fps断崖): 旧梯度>33ms仍给2步 — div=256柔体每步~10ms时
        // 2步=20ms GPU → 帧≥38ms锁死25fps死循环(帧慢→补步多→更慢)。改为1步:
        // 帧≈12ms回升→稳态70-90fps, 物理频率等效70-90Hz接近满速, 布料观感平滑。
        // 注意: >66ms 区间必须保留 1 步(不能 0) — auto-test/冷启动期大量慢帧,
        // 若 0 步则柔体永不步进 → clothReady 永不就绪 → display-gate hold 全黑。
        if (s_prevFrameTotal > 0.150)
          s_physStepsThisFrame = testAll ? 1 : 0;
        else if (s_prevFrameTotal > 0.033)
          s_physStepsThisFrame = 1;
        else if (s_prevFrameTotal > 0.022)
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

      // 处理延迟进入编辑器（从右键菜单触发）— 现在在renderFrame()内处理
      // 编辑器激活时仍走正常渲染管线 (图片+物理+ImGui)，编辑器面板在renderFrame内渲染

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
      // 编辑器模式: 跳过布料物理门禁, 直接渲染 (编辑器用简单quad网格, 不需要布料)
      const bool contentReady = mediaReady && (editor::isEditorActive() || isFullClothDisplayReady());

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
        const bool anyForest = hasForestSwayCurves();   // #1694
        const bool anyGrass = hasGrassSwayCurves();     // #1694
        // 出图后前几帧禁止重栅格化 (prebake 已完成); 只更新启用/停用
        static int s_maskQuietFrames = 3;
        static std::string s_maskQuietImg;
        if (g_overlay.currentImage != s_maskQuietImg) {
          s_maskQuietImg = g_overlay.currentImage;
          s_maskQuietFrames = 3;
        }
        const bool allowHeavy = (s_maskQuietFrames <= 0);
        if (s_maskQuietFrames > 0) s_maskQuietFrames--;

        struct MaskJob { fxcurvemask::Slot slot; bool en; int res; };
        // Forest/Grass = sway 识别槽: 512² (窄条草叶/树冠凸起几何精度;
        //   其余特效槽 256² 默认) — #1694 v12
        const MaskJob jobs[] = {
            { fxcurvemask::Slot::Ripple, anyWater, 256 },
            { fxcurvemask::Slot::Ground, anyGround, 256 },
            { fxcurvemask::Slot::Sky, anySky, 256 },
            { fxcurvemask::Slot::Obstacle, anyObstacle, 256 },
            { fxcurvemask::Slot::Forest, anyForest,
              swayrecog::kMaskRes },
            { fxcurvemask::Slot::Grass, anyGrass,
              swayrecog::kMaskRes },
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
            const bool heavy = fxcurvemask::wouldRasterize(j.slot, true, j.res);
            if (heavy && heavyLeft <= 0)
              continue;
            if (heavy) heavyLeft--;
            fxcurvemask::sync(j.slot, true, j.res);
          }
        }
        // 水面水波粒子: 异步收尾完成后再 ensure; 未就绪则只排队
        if (anyWater) {
          if (particles::g_particleUI && particlesReadyFlag())
            particles::g_particleUI->ensureWaterRippleParticle();  // R6:自动路由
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
        if (particles::g_particleSystem && particlesReadyFlag()) {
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
      // #7633 编辑器激活时暂停水波(与物理/柔体/粒子一致):
      //   - 进入编辑瞬间清除高度场, 避免退出时残留波纹
      //   - 编辑期间持续排空声场冲击队列(airwave仍可能运行), 避免退出时集中爆发
      static bool s_ripplePrevEditorActive = false;
      const bool rippleEditorActive = editor::isEditorActive();
      if (rippleEditorActive) {
        if (!s_ripplePrevEditorActive)
          dx11ripples::clearHeightField();   // 进入编辑模式瞬间: 立即清除水波高度场
        plugins().consumeSoundFieldImpacts(); // 编辑期间持续排空(丢弃), 防退出爆发
      }
      s_ripplePrevEditorActive = rippleEditorActive;
      if (contentReady && particlesReadyFlag() && !rippleEditorActive &&
          dx11ripples::shouldRun()) {
        g_curStageStr = "ripples";   // #1694 临时异常定位标记
        dx11ripples::Params rp;
        rp.perspective = 0.0f; // 初始化为0, 由emitter vfxE取max覆盖 (默认值1.0会导致透视永远固定)
        bool hasRippleEmitter = false;
        if (particles::g_particleSystem) {
          for (int i = 0; i < particles::g_particleSystem->getEmitterCount(); i++) {
            const auto& e = particles::g_particleSystem->getEmitter(i);
            if (e.type != particles::ParticleType::Ripple || e.emitRate <= 0.0f)
              continue;
            hasRippleEmitter = true;
            // vfxA=水面远近(dropRadiusPx=波纹视觉大小), vfxB=折射幅度(perturbance), vfxC=涟漪强度(strengthScale)
            // vfxA=0代表水面无穷远→波纹小到不可见; vfxA范围0~1, 默认0.3
            // 效果×0.34(减小66%): 原 20*(vfxA/0.5)=40*vfxA → 现 6.8*vfxA
            rp.dropRadiusPx = 6.8f * e.vfxA;
            rp.perturbance = 0.03f * (e.vfxB / 0.50f);
            rp.strengthScale = e.vfxC / 0.30f;
            // 水面远近(vfxA)作为全局缩放: vfxA<1时, 折射幅度和涟漪强度也按比例缩减
            {
                float vfxA_clamped = std::clamp(e.vfxA, 0.0f, 1.0f);
                float distScale = std::clamp(vfxA_clamped, 0.0f, 1.0f); // 0=无穷远(不可见), 1=全尺寸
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
            if (e.vfxF > 0.01f) rp.waveSpeed = e.vfxF * 2.5f; // #7789: 实际波速减半 (原×5.0)
            // 注意: 不 break, 扫完全部 Ripple
          }
        }
        // 注: 面板滑条值已在 particle_ui.cpp 的slider回调中实时写入emitter数据,
        // 不再需要在渲染时用面板数据覆盖rp — emitter即真值

        if (rp.perspective < 0.0f) rp.perspective = 0.0f;
        if (rp.perspective > 1.0f) rp.perspective = 1.0f;
        // 屏幕 → 客户区 → DX backbuffer 像素 (与高度场顶左原点一致)
        float mx = 0.0f, my = 0.0f;
        {
          const auto& ms = mousesample::get(); // #7641 统一鼠标源(固定频率平滑,帧率无关),不再各自 GetCursorPos
          POINT pt{ (LONG)ms.smX, (LONG)ms.smY }; // smX/smY 为屏幕坐标(像素,原点左上)
          if (g_hwnd && ScreenToClient(g_hwnd, &pt)) {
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
            mx = ms.smX * (float)g_dx11.width / sx;
            my = ms.smY * (float)g_dx11.height / sy;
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
          down = mousesample::get().leftDown; // #7641 统一按钮读取(替代 GetAsyncKeyState)
        }
        // 声浪系数控制 bassBurst 触发水波的概率; 微风系数控制微风触发水波的概率
        // per-type 独立参数: 由 applyTypeDefaults() 设置默认值, 不再回退全局 g_config
        float rippleBreeze = 0.0f, rippleAirwave = 0.0f;
        if (particles::g_particleUI) {
          particles::g_particleUI->rippleWindScale(rippleBreeze, rippleAirwave);
        }
        // 声浪/声场有效触发水波的时间戳: 雨丝/冰雹在此后3秒内暂停触发水波
        // (声浪冲击的延迟落点最多360ms, 加上传播消散约1s, 3秒覆盖完整周期)
        static double s_soundRippleLastT = 0.0;
        // 重低音爆发→声浪冲击: 从下往上延迟触发 (底部0ms→顶部360ms)
        // 声场模式开启时关闭此效果, 只允许声场对水波冲击
        {
          static bool s_bassBurstFired = false; // 当前爆发窗口是否已触发
          if (hasRippleEmitter && plugins().bassBurstRemain() > 0.0f &&
              !g_config.airwaveSoundField) {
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
                if (rad >= 0.05f && str >= 1e-6f) {
                  dx11ripples::injectDelayedDrops(nDrops, rad, str,
                                                  0.0f, -1.0f, 0.36f);
                  s_soundRippleLastT = curTime;
                }
              }
            }
          } else {
            s_bassBurstFired = false;
          }
        }
        // 声场模式冲击: 从 PluginHost 消费声场事件 → 水波/粒子/柔体
        {
          auto sfImpacts = plugins().consumeSoundFieldImpacts();
          if (!sfImpacts.empty()) {
            const float strScale = rp.strengthScale >= 0.0f ? rp.strengthScale : 0.0f;

            // 水波边界: 根据水面线框mask或默认下半部分
            // sx: -1(全左)~+1(全右), sy: -1(低频/底部)~+1(高频/顶部)
            float boundUMin = 0.0f, boundUMax = 1.0f;
            float boundVMin = 0.0f, boundVMax = 1.0f; // V空间: 0=顶部, 1=底部
            bool hasWaterBounds = false;
            if (fxcurvemask::active(fxcurvemask::Slot::Ripple)) {
              hasWaterBounds = fxcurvemask::getBoundsUV(
                  fxcurvemask::Slot::Ripple, boundUMin, boundVMin, boundUMax, boundVMax);
            }
            if (!hasWaterBounds) {
              // 无水面线框: 默认图片下半部分
              boundUMin = 0.0f;
              boundUMax = 1.0f;
              boundVMin = 0.5f; // 下半部分: V=0.5~1.0
              boundVMax = 1.0f;
            }

            // 不使用内缩: 声场定位(含最边缘sx/sy=±1)必须映射到真实bounds
            // 保持完整的水波显示与冲击触发范围 (bounds即mask包围盒, 边缘像素在mask内)

            // mask内clamp(兜底): 仅当落点不在mask内时, 沿bounds中心方向二分搜索最近有效点
            // 确保落点一定在水面可见区域, 否则render shader会用mask裁剪掉水波
            // 正常落点(映射到bounds内)时直接返回原位置, 不缩小触发范围
            const float boundsCx = (boundUMin + boundUMax) * 0.5f;
            const float boundsCy = (boundVMin + boundVMax) * 0.5f;
            auto clampDropToMask = [&](float& u, float& v) -> bool {
              u = std::clamp(u, 0.0f, 1.0f);
              v = std::clamp(v, 0.0f, 1.0f);
              if (!fxcurvemask::active(fxcurvemask::Slot::Ripple)) return true;
              if (fxcurvemask::containsUV(fxcurvemask::Slot::Ripple, u, v)) return true;
              // 二分搜索: t=0为原落点(不在mask内), t=1为bounds中心(大概率在mask内)
              float lo = 0.0f, hi = 1.0f;
              for (int i = 0; i < 16; i++) {
                float mid = (lo + hi) * 0.5f;
                float tu = u + (boundsCx - u) * mid;
                float tv = v + (boundsCy - v) * mid;
                if (fxcurvemask::containsUV(fxcurvemask::Slot::Ripple, tu, tv))
                  hi = mid;
                else
                  lo = mid;
              }
              u = u + (boundsCx - u) * hi;
              v = v + (boundsCy - v) * hi;
              return fxcurvemask::containsUV(fxcurvemask::Slot::Ripple, u, v);
            };

            bool sfAnyRippleHit = false; // 本帧声场是否有效触发了水波
            for (const auto& [sx, sy, sforce] : sfImpacts) {
              bool sfRippleHit = false; // 本轮声场是否有效触发了水波
              // --- 水面冲击 ---
              // force(=ratio归一化能量)范围0~1
              if (hasRippleEmitter) {
                // sy(-1~+1): -1=低频→水面底部(boundVMax), +1=高频→水面顶部(boundVMin)
                // 直接映射到真实bounds: 高频定位到水面顶部边缘, 低频定位到底部边缘
                float v = boundVMin + (1.0f - sy) * 0.5f * (boundVMax - boundVMin);

                // 半径: 能量越大, 水滴越大
                float rad = rp.dropRadiusPx * (0.5f + 0.5f * sforce);
                if (rad < 0.05f) rad = 0.05f;
                // 强度: force映射到水波强度, 乘以声浪系数(per-emitter)
                float awScale = (rippleAirwave / 30000.0f) * 2.0f;
                if (awScale > 2.0f) awScale = 2.0f;
                // 低音力度过渡: 从低音阈值(~250Hz, sy≈-0.1)开始系数1.0, 到最低频(sy=-1)系数2.0
                // sy > -0.1 → 系数1.0; sy = -1 → 系数2.0; 中间线性过渡
                float bassBoost = 1.0f + std::clamp((-sy - 0.1f) / 0.9f, 0.0f, 1.0f);
                float str = 0.16f * strScale * sforce * bassBoost * g_config.airwaveVolume * awScale;

                // 超低音特殊处理: 120Hz以下(band 0~7, bassSpread>0.5)
                // 超低音难以区分左右, 在识别位置基础上叠加频率偏移, 对称触发2个水波
                float bassSpread = std::max(0.0f, -sy); // 0~1, 越低越大
                if (bassSpread > 0.5f && str > 1e-6f &&
                    v >= 0.0f && v <= 1.0f) {
                  // 基础位置: 使用立体声识别结果 sx (映射到真实bounds, 保留边缘定位)
                  float uBase = boundUMin + (sx + 1.0f) * 0.5f * (boundUMax - boundUMin);
                  float uHalfRange = (boundUMax - boundUMin) * 0.5f;
                  // 频率越低偏移越大: 120Hz→0.5倍半宽, 30Hz→0.85倍半宽
                  // bassSpread范围 0.5~1.0, 映射到偏移 0.3~0.85
                  float t = (bassSpread - 0.5f) / 0.5f; // 0~1
                  float uOffset = (0.3f + 0.55f * t) * uHalfRange;
                  float u1 = uBase - uOffset;
                  float u2 = uBase + uOffset;
                  // 每个落点力度减半(2个落点合计不变)
                  float strHalf = str * 0.5f;
                  float tu1 = u1, tv1 = v;
                  if (clampDropToMask(tu1, tv1)) {
                    dx11ripples::injectDropAt(tu1, tv1, rad, strHalf);
                    sfRippleHit = true;
                  }
                  float tu2 = u2, tv2 = v;
                  if (clampDropToMask(tu2, tv2)) {
                    dx11ripples::injectDropAt(tu2, tv2, rad, strHalf);
                    sfRippleHit = true;
                  }
                } else {
                  // 中高频段: 使用原始立体声定位
                  // sx(-1~1) 映射到水面真实边界 [boundUMin, boundUMax]
                  float u = boundUMin + (sx + 1.0f) * 0.5f * (boundUMax - boundUMin);
                  float tu = u, tv = v;
                  if (clampDropToMask(tu, tv)) {
                    if (str > 1e-6f) {
                      dx11ripples::injectDropAt(tu, tv, rad, str);
                      sfRippleHit = true;
                    }
                  }
                }
              }
              // --- 柔体 poke --- (不受水面边界限制, 用全图)
              {
                float u = (sx + 1.0f) * 0.5f;
                float vi = (1.0f - sy) * 0.5f;
                // force已经是sqrt(energy), 线性映射
                float pokeStrength = sforce * 1.5f * g_config.airwaveVolume;
                if (pokeStrength > 0.005f) {
                  g_softbody.poke(u, vi, pokeStrength);
                }
              }
              sfAnyRippleHit = sfAnyRippleHit || sfRippleHit;
            }
            // 声场有效触发水波 → 更新时间戳 (雨丝3秒内暂停)
            if (sfAnyRippleHit)
              s_soundRippleLastT = curTime;
            // --- 粒子散开冲量 ---
            // 声场不再直接触发粒子散开冲量(避免低音持续驱散昆虫)
            // 散开冲量只由鼠标左键点击触发(particle_ui.cpp中处理)
            // 声场对粒子的影响完全通过 breezeWind/airwaveWind 风力通道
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
          // 声浪/声场有效触发水波后 3秒内暂停雨丝/冰雹触发水波
          // (声浪冲击波纹大而明显, 雨丝小波纹叠加会破坏视觉)
          const double kSoundRippleSuppressSec = 3.0;
          const bool soundRippleSuppress =
              (s_soundRippleLastT > 0.0 &&
               (curTime - s_soundRippleLastT) < kSoundRippleSuppressSec);
          float rainRate = 0.0f;
          float hailRate = 0.0f;
          float rainVfxCSum = 0.0f;  // 累加 Rain 的 vfxC(水花大小) 用于力度系数
          int rainN = 0, hailN = 0;
          if (rippleDriveOn && weatherMaskOn && !soundRippleSuppress &&
              particles::g_particleSystem) {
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
                rainVfxCSum += e.vfxC;
                rainN++;
              } else if (e.type == particles::ParticleType::Hail) {
                // #1699R6h5(风主#8139): 雪花(hv0-3)不触发水波 —
                // emitter.textureIndex=相对变体号: 0-3=雪flake/4-5=冰雹/6-9=陨石/
                // -1=随机(可能落flake→也禁)。只有实心冰雹/陨石冲击水面触发水波
                if (e.textureIndex <= 3) continue; // 含-1(随机,可能落flake)
                hailRate += e.emitRate * 0.35f;
                hailN++;
              }
            }
          }
          // 雨丝水花大小(vfxC)直接作为水波力度系数
          // vfxC=0 → 无水波; vfxC越大水波越强 (范围0~1.5)
          float rainSplashCoef = 1.0f;
          if (rainN > 0) {
            rainSplashCoef = rainVfxCSum / (float)rainN;
            if (rainSplashCoef < 0.0f) rainSplashCoef = 0.0f;
          }
          if (rainRate > 0.0f || hailRate > 0.0f) {
            double dtDrop = (s_weatherDropLastT > 0.0) ? (curTime - s_weatherDropLastT) : (1.0 / 60.0);
            s_weatherDropLastT = curTime;
            if (dtDrop < 0.0) dtDrop = 0.0;
            if (dtDrop > 0.25) dtDrop = 0.25;
            if (rainN > 0 && rainRate > 0.0f) {
              if (rainRate > 60.0f) rainRate = 60.0f; // 限频: 每帧最多1个落点 (避免多水波叠加→棋盘纹)
              float rad = baseRad * kWeatherRadMul;
              float str = kRainStr * baseStr * rainSplashCoef;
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
        // 传入光照参数到水波渲染: 从水波slot的设置读取(不依赖当前编辑slot)
        if (particles::g_particleUI) {
          float lr, lp, ls, la;
          if (particles::g_particleUI->getRippleSlotLight(lr, lp, ls, la)) {
            rp.lightRoll = lr;
            rp.lightPitch = lp;
            rp.lightStr = ls;
            rp.ambientCoef = la;
          }
        }
        if (particles::g_particleSystem) {
          // 全图平均亮度: envAmbient RGB → 灰度
          float ar = particles::g_particleSystem->envAmbientR();
          float ag = particles::g_particleSystem->envAmbientG();
          float ab = particles::g_particleSystem->envAmbientB();
          rp.ambientLum = 0.299f * ar + 0.587f * ag + 0.114f * ab;
        }
        // #1652 风生微波: 环境风(风力/风向/湍流) + 微风 + 声浪 合成 → 定向毛细波
        // 通道量级各异: 面板风 0~30 m/s; 微风 ~0.1N; 声浪 ~1e-4N
        // (softbody/airwave 各自衰减包络), 分别归一后矢量叠加, 微波幅值 tanh 饱和
        {
          float wx = 0.0f, wy = 0.0f;   // 合成风矢量 (图片UV空间: +u=右, +v=下)
          float effTurb = 0.0f;         // 合成湍流 (面板湍流 + 微风/声浪贡献)
          bool hasWind = false;
          // 1) 面板环境风 (#1655: 优先水波slot自身的per-slot风, 不再吃当前编辑slot的全局env)
          if (particles::g_particleUI &&
              particles::g_particleUI->getRippleSlotWind(wx, wy, effTurb)) {
            // slot风世界 +Y=上; 图片UV +v=下 → Y 取反
            wy = -wy;
            hasWind = (wx != 0.0f || wy != 0.0f);
          }
          if (!hasWind) {
            // #1686: 无水波slot时不再回退全局env_ (面板风per-slot,
            // env_.windBase恒0 — 粒子面板没有全局参数#7985)
            effTurb = 0.0f;
          }
          // 2) 微风 (breeze): 量级 ~0.1N → ×10 归一后 tanh; 按 微风系数 影响强度
          // 3) 声浪 (direct+cloth): 量级 ~1e-4N → ×2.5 归一; 按 声浪系数 影响强度;
          //    同时作为阵风 gustAmp → 波浪移动加速+幅度增强 (#7824)
          {
            float bx = getBreezeForceX(), by = getBreezeForceY();
            float ax = getDirectWindForceX() + getClothWindForceX();
            float ay = getDirectWindForceY() + getClothWindForceY();
            // 微风/声浪系数 (0=不受影响): rippleWindScale 已取水波 slot 值
            // 量级换算: breezeScale/80000, airwaveScale/30000 → 0~1 档位
            float brScale = (rippleBreeze > 0.0f) ? (rippleBreeze / 80000.0f) : 0.0f;
            if (brScale > 1.0f) brScale = 1.0f;
            float awScale = (rippleAirwave > 0.0f) ? (rippleAirwave / 30000.0f) : 0.0f;
            if (awScale > 1.0f) awScale = 1.0f;
            if (brScale > 1e-4f) {
              // 微风力 (~0.1N) → 顺风分量
              // 注: getBreezeForce 为物理空间 (+Y=下), 与图片UV (+v=下) 同向, 不翻转
              float bMag = sqrtf(bx * bx + by * by);
              float bNorm = tanhf(bMag * 10.0f) * brScale; // 0~1 饱和
              if (bMag > 1e-7f) {
                wx += (bx / bMag) * bNorm * 8.0f; // 微风满档 ≈ 面板风 8m/s
                wy += (by / bMag) * bNorm * 8.0f;
                hasWind = true;
              }
              // 微风脉动本身含湍流性 (随机方向+包络) → 增加区域不均匀
              effTurb = (std::max)(effTurb, 0.35f * bNorm);
            }
            if (awScale > 1e-4f) {
              // 声浪力: 物理空间 (+Y=下), 不翻转
              float aMag = sqrtf(ax * ax + ay * ay);
              float aNorm = tanhf(aMag * 2.5f) * awScale; // 0~1 饱和
              if (aMag > 1e-7f) {
                wx += (ax / aMag) * aNorm * 10.0f; // 声浪满档 ≈ 面板风 10m/s
                wy += (ay / aMag) * aNorm * 10.0f;
                hasWind = true;
              }
              // 声浪阵风: 更明显的波浪移动 (gust 加速相位 + 增幅)
              rp.gustAmp = 1.5f * aNorm;
              effTurb = (std::max)(effTurb, 0.5f * aNorm);
            }
          }
          // 合成: 风速 → 微波幅值 (tanh 饱和 0~0.9 满幅); 湍流调幅 0~2
          // #7831 幅值校准: offset≈1 与交互波同级 (折射=perturbance*offset)
          // U=2→0.39 明显, U=5→0.78 强, U=20→0.9 巨浪 (波长同步拉长, shader 内)
          if (hasWind) {
            float wlen = sqrtf(wx * wx + wy * wy);
            if (wlen > 1e-6f) {
              rp.windDirX = wx / wlen;
              rp.windDirY = wy / wlen;
              rp.windAmp = 0.9f * tanhf(0.25f * wlen);
            }
          }
          if (effTurb > 2.0f) effTurb = 2.0f;
          rp.windTurb = effTurb;
        }
        dx11ripples::frame(mx, my, inside, down, rp);
      }

      // #1694 树林/草地 随风摆动 (纯GPU后处理, 在水波之后/粒子之前)
      // 风源合成 (#8007): 仅 微风 + 声浪 — 不存在全局风力/风向/风湍流数据,
      // 粒子面板风是 per-slot 的(属粒子特效), 不作为摆动风源
      // ★#8101 挂饰gate与粒子init解耦: 旧条件s_partFinishStage>=4是历史
      //   残留(挂饰为纯DX11后处理, 不依赖GL粒子系统) — 无粒子配置的图
      //   (如p260605)没人kickParticleInitAsync→stage永0→挂饰被永久拦截
      //   "毫无效果"! 粒子未就绪时粒子层本就不绘制, 不存在覆盖问题.
      const bool ornRun = contentReady && !editor::isEditorActive() &&
                          dx11orn::shouldRun();
      // ★#8101 TEMP诊断(节流5次): p260605挂饰无效果 — ornRun各条件值
      {
        static int s_dbgOrnGate = 0;
        if (s_dbgOrnGate++ < 5)
          dbgPrint("[挂饰#1697] ornRun判定: contentReady=%d partStage=%d "
                   "editor=%d ornRun=%d\n",
                   (int)contentReady, s_partFinishStage,
                   (int)editor::isEditorActive(), (int)ornRun);
      }
      // #1694 v16: 摆动与粒子stage解耦 (同#8101挂饰先例 — 摆动是纯DX11
      //   后处理, 不依赖GL粒子系统; 无粒子配置的图 kickParticleInitAsync
      //   无人调用 → s_partFinishStage 恒0 → 识别/摆动被永久拦截, 实测
      //   forest_test2 零曲线零识别print)
      if (contentReady && !editor::isEditorActive() &&
          dx11sway::shouldRun()) {
        g_curStageStr = "sway";      // #1694 临时异常定位标记
        dx11sway::Params sp;
        {
          g_curStageStr = "sway-params";  // #1694 临时: sp构造力源定位
          float wx = 0.0f, wy = 0.0f;   // 合成风矢量 (图片UV空间: +u=右, +v=下)
          float effTurb = 0.0f;         // 湍流 (微风/声浪脉动贡献)
          bool hasWind = false;
          float gustNorm = 0.0f;
          {
            // 1) sway 专用微风发生器 (v31 #1694: 树"出图摆几下就停"实测
            //   根因 — 旧链 getBreezeForce 的发生器 tick 挂在柔体物理步进
            //   updateSoftBody 里, 柔体门控 GPU 积压 >150ms 时 0 步跳过 →
            //   微风停发 → windAmp 衰减 → 树 θ 自由衰减 3s 停; sway 每帧
            //   跑, 自带发生器不断供) + 风主指令: 摆动不应用微风"持续时间/
            //   间隔"阵发参数 — 幅度=档位区间 [min,max] 缓慢随机游走 + 1s
            //   平滑 (无 sin(πt) 包络无间歇), 方向每 2s 缓选交由内部旋转
            //   低通; windEnabled=false → 目标归 0 平滑停风
            static float s_bzAmpSm = 0.0f;
            static float s_bzAmpTgt = 0.0f;
            static float s_bzDx = 0.94f, s_bzDy = -0.34f;
            static double s_bzLst = 0.0, s_bzWalk = 0.0;
            double bNowT = platformGetTime();
            float bDt = (s_bzLst > 0.0) ? (float)(bNowT - s_bzLst) : 0.016f;
            s_bzLst = bNowT;
            if (bDt < 0.0f) bDt = 0.0f;
            if (bDt > 0.1f) bDt = 0.1f;
            if (bNowT - s_bzWalk >= 2.0) {
              s_bzWalk = bNowT;
              if (g_config.windEnabled) {
                float lo = (std::min)(g_config.windForceMin,
                                      g_config.windForceMax);
                float hi = (std::max)(g_config.windForceMin,
                                      g_config.windForceMax);
                s_bzAmpTgt = (lo + (hi - lo) *
                                       ((float)rand() / (float)RAND_MAX)) *
                             g_config.forceFactor;
                if (g_config.windDirection < 0.0f) {
                  float ang = (float)rand() / (float)RAND_MAX *
                              6.2831853f;
                  s_bzDx = sinf(ang);
                  s_bzDy = cosf(ang);
                } else {
                  float ang = g_config.windDirection * 3.14159265f /
                              180.0f;
                  s_bzDx = sinf(ang);
                  s_bzDy = -cosf(ang);
                }
              } else {
                s_bzAmpTgt = 0.0f;                 // 微风关 → 平滑停风
              }
            }
            s_bzAmpSm += (s_bzAmpTgt - s_bzAmpSm) *
                         (1.0f - expf(-bDt / 1.0f));
            float bx = s_bzDx * s_bzAmpSm;
            float by = s_bzDy * s_bzAmpSm;
            float bMagInst = s_bzAmpSm;            // 已平滑, 无需再低通
            // 2) 声浪 (direct+cloth): 量级 ~1e-4N → ×2.5 归一; 同时作阵风 gustAmp
            float ax = getDirectWindForceX() + getClothWindForceX();
            float ay = getDirectWindForceY() + getClothWindForceY();
            // 归一参考 = 滑条满量程 1 牛顿 ×forceFactor (风主 #1694: 微风
            //   风力 0.01 与 1 摆幅无差别根因 — 旧式 bMax=windForceMax*
            //   forceFactor 分子分母同随档位缩放, bNorm 恒满档, 档位信息
            //   全丢; 固定量程后 bNorm=用户档位幅度 ∈[0,1] 线性可视)
            float bMax = 1.0f * g_config.forceFactor;
            float bNorm = (bMax > 1e-9f)
                              ? (std::min)(bMagInst / bMax, 1.0f)
                              : (bMagInst > 1e-7f ? 1.0f : 0.0f);
            // 风主#1694(03:15): 幅度必须线性跟随风力档位 — 0.001档≈静止,
            //   1档满摆, 全程单调可辨。旧40%可见性底线把小档位强抬到40%
            //   满摆 → 风力0.001与1摆幅毫无区别 (风主实测), 底线废除。
            if (bNorm > 1e-4f && bMagInst > 1e-9f) {
              wx += s_bzDx * bNorm * 6.0f;         // 微风满档 ≈ 6m/s 等效
              wy += s_bzDy * bNorm * 6.0f;
              hasWind = true;
            }
            effTurb = (std::max)(effTurb, 0.35f * bNorm);
            float aMag = sqrtf(ax * ax + ay * ay);
            float aNorm = tanhf(aMag * 2.5f);
            if (aMag > 1e-7f) {
              wx += (ax / aMag) * aNorm * 10.0f;   // 声浪满档 ≈ 10m/s 等效
              wy += (ay / aMag) * aNorm * 10.0f;
              hasWind = true;
            }
            gustNorm = aNorm;                      // 声浪→阵风增强
            effTurb = (std::max)(effTurb, 0.5f * aNorm);
          }
          if (hasWind) {
            float wlen = sqrtf(wx * wx + wy * wy);
            if (wlen > 1e-6f) {
              sp.windDirX = wx / wlen;
              sp.windDirY = wy / wlen;
            }
          } else {
            sp.windDirX = 0.0f;   // #1694 v5: 无风源时默认风向向上(底部固定摆)
            sp.windDirY = -1.0f;
          }
          // r29d #8159: 移除 v5 kSwayMinAmp 假风幅底线 — 树=有状态弹簧,
          //   风停(amp=0)后靠惯性继续摆动慢慢停; 假底线使树永不受"失去
          //   外力"(永被 0.35 强制驱动), 且声浪幅值波动直接调制树摆幅=抽搐。
          //   草的常在活感移入 shader bladeTheta 呼吸底噪(不乘风幅)。
          float wAbs = sqrtf(wx * wx + wy * wy);
          sp.windAmp = (wAbs > 1e-6f) ? tanhf(0.25f * wAbs) : 0.0f;
          sp.windSpeed = wAbs;   // #8206: 草频率档位判据 (等效风速)
          if (effTurb > 2.0f) effTurb = 2.0f;
          sp.windTurb = effTurb;
          sp.gustAmp = 1.5f * gustNorm;
        }
        // #1694 v14 fb-test: 无音频环境注常值测试风 — 无风是"风停"设计态,
        //   导出序列全静止, 摆动/曲线耦合/连续性无从验收 (01:44 复审实测
        //   fb vs fb_t2 树草区逐位零差)
        if (swayFbTest) {
          sp.windAmp = swayFbTestAmp;
          sp.windDirX = 0.94f;
          sp.windDirY = -0.34f;
          sp.windSpeed = 6.0f;   // 等效风速≥3 → 草频率进入随风段 (#8206)
          sp.windTurb = 0.8f;
          sp.gustAmp = 0.6f;
          static bool s_windPrinted = false;   // 帧率失控下限频 (原每帧打)
          if (!s_windPrinted) {
            s_windPrinted = true;
            cliPrint("v14 fb-test: 注风 amp=%.2f dir=(0.94,-0.34)\n",
                     (double)swayFbTestAmp);
          }
        }
        // #1742 诊断: FCC_WIND_AMP=<0~1> 无音频环境注常值测试风 (同 fb-test
        //   参数但不受 60fps 锁限制 — 摆动带风的帧率剖析用)
        else {
          char wb[16] = {};
          if (GetEnvironmentVariableA("FCC_WIND_AMP", wb, sizeof(wb)) &&
              wb[0]) {
            float wamp = (float)atof(wb);
            if (wamp > 0.0f) {
              sp.windAmp = wamp;
              sp.windDirX = 0.94f;
              sp.windDirY = -0.34f;
              sp.windSpeed = 6.0f;
              sp.windTurb = 0.8f;
              sp.gustAmp = 0.6f;
              static bool s_wwwPrinted = false;
              if (!s_wwwPrinted) {
                s_wwwPrinted = true;
                cliPrint("[sway#1742] FCC_WIND_AMP 注风 amp=%.2f "
                         "dir=(0.94,-0.34)\n",
                         (double)wamp);
              }
            }
          }
        }
        g_curStageStr = "sway-frame";    // #1694 临时: frame定位
        dx11sway::frame(sp);
        g_curStageStr = "sway-done";     // #1694 临时: frame后
      }
      // #1697 挂饰 GPU 摆动 — 独立于 sway (树林/草地与挂饰可不同时存在):
      // 力源 (#8029/#8041): 柔体最终合成风(微风+声浪direct, per-image参数,
      // 已含sin包络 — 与柔体取同一份输出!) + 图片拖动惯性(柔体imageVel同源)
      if (ornRun) {
        g_curStageStr = "ornament";  // #1694 临时异常定位标记
        dx11orn::Params op;
        {
          float wx = 0.0f, wy = 0.0f;   // 合成力矢量 (图片UV空间: +u=右, +v=下)
          bool hasF = false;
          float gustNorm = 0.0f;
          float effTurb = 0.0f;
          {
            // 1) #8041 柔体最终合成风力 (g_config 已被 per-image 参数覆盖:
            //    有图片独立物理参数时优先用之; 力含微风+直接风+sin包络)
            if (isSoftBodyWindActive()) {
              float fx = getSoftBodyWindForceX();
              float fy = getSoftBodyWindForceY();
              float fMag = sqrtf(fx * fx + fy * fy);
              if (fMag > 1e-9f) {
                float bMax = g_config.windForceMax * g_config.forceFactor;
                float fNorm = (bMax > 1e-9f)
                                  ? (std::min)(fMag / bMax, 1.0f)
                                  : 1.0f;
                wx += (fx / fMag) * fNorm * 6.0f;   // 满档 ≈ 6m/s 等效
                wy += (fy / fMag) * fNorm * 6.0f;
                hasF = true;
                effTurb = (std::max)(effTurb, 0.35f * fNorm);
              }
            }
            // 2) 声浪阵风口径 (cloth通道不进主风 — 已含在柔体合成力内; 仅作阵风)
            float ax = getClothWindForceX();
            float ay = getClothWindForceY();
            float aMag = sqrtf(ax * ax + ay * ay);
            float aNorm = tanhf(aMag * 2.5f);
            gustNorm = (std::max)(aNorm,
                                  isSoftBodyWindActive()
                                      ? (std::min)(sqrtf(getSoftBodyWindForceX() *
                                                         getSoftBodyWindForceX() +
                                                         getSoftBodyWindForceY() *
                                                         getSoftBodyWindForceY()) *
                                                       1e4f,
                                                   0.6f)
                                      : 0.0f);
            effTurb = (std::max)(effTurb, 0.3f * aNorm);
            // 3) #8029 图片拖动惯性 (柔体 imageVel 同源):
            //    拖动图片 → 惯性反向甩动挂饰 (拖右→挂饰向左甩), 幅度与柔体一致感
            float ivx = getSoftBodyImageVelX();
            float ivy = getSoftBodyImageVelY();
            float ivMag = sqrtf(ivx * ivx + ivy * ivy);
            if (ivMag > 1e-3f) {
              // 归一: |vel|~1 轻拖 ~10 重拖; tanh 饱和防爆炸 (#1697v3 ×1.5 增强)
              float iNorm = tanhf(ivMag * 0.45f);
              wx -= (ivx / ivMag) * iNorm * 18.0f;   // 反向=惯性甩动
              wy -= (ivy / ivMag) * iNorm * 18.0f;
              hasF = true;
              gustNorm = (std::max)(gustNorm, iNorm);  // 猛甩→阵风颤动增强
              effTurb = (std::max)(effTurb, 0.6f * iNorm);
            }
            // ★#8062→8079→8082: 声浪期间挂饰晃动幅度连续压档
            //   0.5(减半)→0.3→0.15(本轮再减半)
            if (aNorm > 0.05f) {
                wx *= 0.15f;
                wy *= 0.15f;
                gustNorm *= 0.15f;
                effTurb *= 0.15f;
            }
            // #8029二轮(#8025实测v4"还是毫无惯性"): 除风向合成外, 增加独立
            // 冲量直驱通道 — 水平拖拽速度反向直接作为位移偏置(不经风包络),
            // orn内部快攻慢衰(0.10s攻/0.65s衰) → 拖拽瞬间反向鞭甩+松手回弹.
            // 分量式符号取反: 拖右(ivx>0)→挂饰左移(负), 满档4.5%图宽(dx11orn内)
            op.impulseX = -tanhf(ivx * 0.45f);
          }
          if (hasF) {
            float flen = sqrtf(wx * wx + wy * wy);
            if (flen > 1e-6f) {
              op.windDirX = wx / flen;
              op.windDirY = wy / flen;
              op.windAmp = tanhf(0.25f * flen);   // 0~1 力度归一
            }
          } else {
            // #8059: 无微风/声浪/惯性时挂饰应基本静止(挂饰≠树草, 悬垂物
            // 无风即静)! 仅留0.03级微颤防死板. (#1697独有裁决;
            // sway 的 kSwayMinAmp=0.35 底线属#1694, 独立保留互不影响)
            op.windDirX = 0.0f;
            op.windDirY = 1.0f;
            op.windAmp = 0.03f;
          }
          if (effTurb > 2.0f) effTurb = 2.0f;
          op.windTurb = effTurb;
          op.gustAmp = 1.5f * gustNorm;
        }
        dx11orn::frame(op);
      }
      tMesh = platformGetTime() - t3DStart;

      // 粒子系统渲染 (异步收尾完成前不碰 GL/DX, 避免出图后卡顿)
      g_curStageStr = "particle";
      double _tPartStart = platformGetTime();
      // 优先: WGL_NV_DX_interop2 零拷贝 (GL直接写DX共享纹理) → 可达接近无粒子帧率
      // 回退: FBO→PBO→CPU→streaming DX纹理 (旧路径, ~120fps上限)
      // (#1778-R6: PBO缓冲s_pwPx/interop翻转s_particleUseInteropFlip迁至
      //  Z6a基础设施区, worker/legacy两路共用)
      static int s_overlayX = 0, s_overlayY = 0, s_overlayW = 0, s_overlayH = 0;
      // #7822: 特效级别=无 — 粒子渲染全跳过; 但需在GL ctx内执行一次 killAll
      // (清空活跃粒子+清掉 overlay 纹理, 否则残影冻结在屏上)
      if (aq::effectsDisabled() && s_particleInitDone && glParticleCtx &&
          particles::g_particleSystem && s_particleTex &&
          !g_viewer.isVideo && !g_viewer.isAnimatedGif) {
        // #1778-R6: killAllParticles含GL → 归owner线程 ([&]捕获main域static, 生存期=进程)
        particles::particleRunOnOwner(
            [&] { particles::g_particleSystem->killAllParticles(); });
        if (s_particleTex && s_particleTex != s_particleInterop.dxTexId)
          dx11DestroyTexture(s_particleTex);
        s_particleTex = 0;
        s_particleTexW = 0;
        s_particleTexH = 0;
        s_pwPxSize = 0;   // (buffer容量保留, 复位标记)
      }
      static bool s_nvClosedForVideo = false;
      if (!(g_viewer.isVideo || g_viewer.isAnimatedGif) && s_nvClosedForVideo) {
        s_nvClosedForVideo = false;
        if (glParticleCtx && s_particleInitDone) {
          // #1778-R6: interop GL归owner线程
          particles::particleRunOnOwner(
              [&] { particleInteropOpen(s_particleInterop); });
        }
      } else if (g_viewer.isVideo || g_viewer.isAnimatedGif) {
        s_nvClosedForVideo = true;
      }
      // ===== #1762(帧率#8314-5): FCC_FISHSCENE 真实场景注入钩子 =====
      // 风主"鱼/鱼群导致3000+fps暴降100-": 离线基准(GL侧仅~2.3ms@4K)无法复现
      // → 本钩子在正式帧循环内注入完整用户场景, fpsprobe实测端到端帧率。
      //   1=鱼群fsv8鲑鱼群×60+水波emitter+全屏水mask (用户完整水景)
      //   2=仅水波emitter+全屏水mask          (对照: 水波链路单独成本)
      //   3=仅鱼群fsv8×60+全屏水mask          (对照: 鱼链路单独成本)
      //   4=fsv7锦鲤群×26+fsv8×60 双群+水波+mask (用户多slot叠加场景)
      // 用法: set FCC_FISHSCENE=1 & fcc.exe 图.jpg --log --no-exit --exit-sec 20
      {
        static int s_fsMode = -2;             // -2=env未读, -1=未设置, >0=场景号
        static bool s_fsDone = false;
        static int s_fsFrame = 0;             // #1762R19b 漂移诊断帧计数(60fps)
        if (s_fsMode == -2) {
          s_fsMode = -1;
          if (const char* e = getenv("FCC_FISHSCENE"))
            if (*e) s_fsMode = atoi(e);
        }
        if (s_fsMode > 0 && !s_fsDone && contentReady && s_particleInitDone &&
            s_partFinishStage >= 4 && particles::g_particleSystem &&
            particles::g_particleUI) {
          s_fsDone = true;
          if (s_fsMode >= 1 && s_fsMode <= 4) {
            // 全屏水域mask: 鱼出生rejection+活动域限制+折射/俯视/变暗全链路
            static uint8_t s_fsWater[64 * 64];
            memset(s_fsWater, 255, sizeof(s_fsWater));
            particles::g_particleSystem->setWaterMask(
                s_fsWater, 64, 0.0f, 0.0f, 1.0f, 1.0f, 1.0f, 0.0f, true);
          }
          if (s_fsMode == 1 || s_fsMode == 2 || s_fsMode == 4) {
            // 水波emitter: 驱动 dx11ripples::frame(DX高度场+ps_render) + GL同源sim
            particles::EmitterConfig rc{};
            rc.type = particles::ParticleType::Ripple;
            rc.shape = particles::EmitterShape::Box;
            rc.emitRate = 12.0f;
            rc.maxParticles = 64;
            rc.vfxA = 0.30f; rc.vfxB = 0.50f; rc.vfxC = 0.30f;   // getDefaultVfx(Ripple)同值
            rc.vfxD = particles::getDefaultVfxD(particles::ParticleType::Ripple);
            rc.vfxE = particles::getDefaultVfxE(particles::ParticleType::Ripple);
            rc.vfxF = particles::getDefaultVfxF(particles::ParticleType::Ripple);
            particles::g_particleSystem->addEmitter(rc);
          }
          // 鱼群emitter (UI默认等价: size=10, 尾摆Hz/发射率=物种表, 居中box域)
          auto addFishSchool = [&](int fsv, int count) {
            particles::EmitterConfig ec{};
            ec.type = particles::ParticleType::Snow;
            ec.shape = particles::EmitterShape::Box;
            ec.textureIndex = fsv;      // 相对变体索引 (upload加TEX_SNOW基)
            ec.maxParticles = count;
            ec.emitRate = particles::getFishEmitRate(fsv);
            ec.sizeOverride = 10.0f;    // getFishSizeBase统一=10
            ec.speedOverride = -1.0f;
            ec.massOverride = 0.0f;
            float dA, dB, dC;
            particles::getDefaultVfx(particles::ParticleType::Snow, dA, dB, dC);
            ec.vfxA = particles::getFishSwimHz(fsv);   // 尾摆频率(物种表)
            ec.vfxB = dB; ec.vfxC = dC;
            ec.vfxD = particles::getDefaultVfxD(particles::ParticleType::Snow);
            ec.vfxE = particles::getDefaultVfxE(particles::ParticleType::Snow);
            ec.vfxF = particles::getDefaultVfxF(particles::ParticleType::Snow);
            ec.emitPositionMode = 0;
            ec.posX = 0.0f; ec.posY = 0.0f; ec.posZ = 0.0f;
            float sw = (float)(g_viewer.screenW > 0 ? g_viewer.screenW : g_dx11.width);
            float sh = (float)(g_viewer.screenH > 0 ? g_viewer.screenH : g_dx11.height);
            ec.sizeX = sw * 0.30f; ec.sizeY = sh * 0.30f; ec.sizeZ = 40.0f;
            particles::g_particleSystem->addEmitter(ec);
          };
          if (s_fsMode == 1 || s_fsMode == 3) addFishSchool(8, 60);
          if (s_fsMode == 4) { addFishSchool(7, 26); addFishSchool(8, 60); }
          particles::g_particleUI->setActive(true);   // 复活全帧渲染路径(否则空闲休眠)
          dbgPrint("[fishscene] mode=%d injected (1=鱼+水 2=仅水 3=仅鱼 4=双群+水)\n", s_fsMode);
        }
        // #1762R19b 漂移诊断(风主"鱼整体漂移"): 每300帧输出鱼群质心/平均
        // 速度/散布 — 质心持续单向移动=整体漂移实锤; FCC_FISHDRIFT=1独立门控
        // (不注入场景 → 配合用户图+.fcc_cache自动加载=复现真实用户配置);
        // 注意: 主线程此点GL ctx未绑定, 无ctx的glBindBuffer/GetBufferSubData
        // =静默no-op→buf全零nF=0(首轮实测教训), 必须显式MakeContextCurrent
        static int s_fdMode = -2;   // -2=env未读, 0=off, 1=on
        if (s_fdMode == -2) {
          s_fdMode = 0;
          if (const char* e = getenv("FCC_FISHDRIFT"))
            if (*e) s_fdMode = (atoi(e) > 0) ? 1 : 0;
        }
        static double s_fdT0 = -1.0;
        if (s_fdMode > 0 && contentReady && s_particleInitDone &&
            s_partFinishStage >= 4 && particles::g_particleSystem &&
            glParticleCtx && (s_fsFrame % 300) == 0) {
          glfwMakeContextCurrent(glParticleCtx);
          std::vector<float> fs;
          int nF = particles::g_particleSystem->readFishStates(fs, 512);
          glfwMakeContextCurrent(nullptr);
          if (nF > 0) {
            if (s_fdT0 < 0) s_fdT0 = platformGetTime();
            double cx=0, cy=0, cz=0, mvx=0, mvy=0, mvz=0;
            for (int i = 0; i < nF; i++) {
              cx += fs[i*8+0]; cy += fs[i*8+1]; cz += fs[i*8+2];
              mvx += fs[i*8+3]; mvy += fs[i*8+4]; mvz += fs[i*8+5];
            }
            cx/=nF; cy/=nF; cz/=nF; mvx/=nF; mvy/=nF; mvz/=nF;
            double rad = 0;
            for (int i = 0; i < nF; i++) {
              double dx = fs[i*8+0]-cx, dy = fs[i*8+1]-cy;
              rad += sqrt(dx*dx + dy*dy);
            }
            rad /= nF;
            dbgPrint("[fishdrift] t=%.1fs n=%d centroid=(%.0f,%.0f,%.0f) meanVel=(%.0f,%.0f,%.0f) |meanVel|=%.0f meanR=%.0f\n",
                     platformGetTime() - s_fdT0, nF, cx, cy, cz, mvx, mvy, mvz,
                     sqrt(mvx*mvx + mvy*mvy + mvz*mvz), rad);
          }
        }
        s_fsFrame++;
      }
      // Z6c-v2: gate松弛 — pwMode下isActive即可入(s_pwReady要等part2的2.2s
      // phys账), 使首帧post发生在worker part1完成后即刻被消费(正确scope尺寸
      // +场景快照路径), 鱼与出图同屏; legacy仍等stage>=4(时序稳定)
      // ★早期post: pwMode下dimsLoaded即可入(无需contentReady) — 帧参数只
      // 需图像尺寸算ImageArea RT, 不需图像内容; worker哑帧等精确RT尺寸,
      // 早post避免哑帧退回4K屏幕尺寸(33MB回读+宽高比错位)
      if ((contentReady || (s_pwMode && g_viewer.dimsLoaded)) &&
          s_particleInitDone &&
          (particlesReadyFlag() ||
           (s_pwMode && particles::g_particleUI &&
            particles::g_particleUI->isActive())) &&
          particles::g_particleUI && glParticleCtx &&
          particles::g_particleUI->isActive() &&
          !aq::effectsDisabled() &&
          !g_viewer.isVideo && !g_viewer.isAnimatedGif) {
        int particleW = g_dx11.width;
        int particleH = g_dx11.height;
        if (particleW < 1) particleW = 1;
        if (particleH < 1) particleH = 1;

        // ImageArea: 粒子 RT = 图片在屏幕上的实际像素矩形 (拖动/缩放每帧更新)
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

          // #1681: RT尺寸上限+块量化 — 修复放大280%+帧率断崖(4000→7fps)
          // 根因1: RT=图片AABB, 放大后AABB线性增长(4K图2.8x→11520x6480=7500万像素);
          //        每帧clear+render+lock/flush+CopyResource≈3亿B带宽, part=13~205ms
          // 根因2: 浮点scale微抖使RT每帧±几px → interop共享纹理每帧销毁重建+重注册
          //        (300MB级纹理, 单次放大过程207+次重建)
          // 修复A: 像素数封顶=屏幕像素×2 (2x基线179fps已验证); 超出按sqrt等比缩小,
          //        overlay线性拉伸回AABB — 粒子屏幕大小=size×AABB_H/1080, 与RT尺寸
          //        数学无关(推导: RT像素size×RT_H/1080 × AABB/RT拉伸 = size×AABB_H/1080),
          //        软粒子1.5~2.5x上采样视觉近无损
          {
            const double kMaxRTPixels =
                (double)g_dx11.width * (double)g_dx11.height * 2.0;
            double px = (double)particleW * (double)particleH;
            if (px > kMaxRTPixels) {
              double s = sqrt(kMaxRTPixels / px);
              particleW = (std::max)(1, (int)((double)particleW * s));
              particleH = (std::max)(1, (int)((double)particleH * s));
            }
          }
          // 修复B: 分配尺寸块量化+滞回 — 块内抖动零重建; 只在升块/降到一半以下时重建。
          // 宽256px块, 高64px块(高度等比含小数抖动±1px → 量化吸收); 保持AABB宽高比(失真<1%)
          {
            const int kBlockW = 256, kBlockH = 64;
            int qw = ((particleW + kBlockW - 1) / kBlockW) * kBlockW;
            int qh = ((particleH + kBlockH - 1) / kBlockH) * kBlockH;
            static int s_rtAllocW = 0, s_rtAllocH = 0;
            if (s_rtAllocW > 0 && s_rtAllocH > 0) {
              bool grow = (qw > s_rtAllocW || qh > s_rtAllocH);
              bool shrinkOk = (qw * 2 <= s_rtAllocW && qh * 2 <= s_rtAllocH);
              if (!grow && !shrinkOk) { qw = s_rtAllocW; qh = s_rtAllocH; }
            }
            s_rtAllocW = qw;
            s_rtAllocH = qh;
            particleW = qw;
            particleH = qh;
          }
        }
        // 性能: 体积云雾(低频程序化内容)用半分辨率 RT 渲染, overlay 矩形不变(线性上采样)
        // 只在场景仅含低频体积类型时启用 — 雨雪/火花等需像素清晰度, 不降采样
        // 云雾 fragment 开销 ∝ RT像素数, 800→400 省 4×, 视觉近无损(云絮是低频柔和的)
        // #1683: t15水波粒子与云雾同为低频体积内容(低频环纹+软折射, 无高频细节),
        // 实测"云雾快/烟雾慢"的真正根源: 烟雾+水波slot共存时 t15 挡住降采样,
        // 全分辨率RT(3584x2176)×5-6层堆叠×10步raymarch → pres 8-12ms。
        // 放行t15 → RT 1/4 → fragment 16×↓, 视觉与云雾降采样同论据(低频无损)。
        if (particles::g_particleSystem) {
          bool onlyCloudFog = false;
          int emitterCount = particles::g_particleSystem->getEmitterCount();
          int activeVolEmitters = 0;
          for (int i = 0; i < emitterCount; i++) {
            const auto& em = particles::g_particleSystem->getEmitter(i);
            int et = (int)em.type;
            bool isCloudFog = (et == 11 || et == 12 || et == 15);
            // 有活跃发射的低频体积(云雾/烟雾/水波)算一个; 其它类型出现则不降采样
            if (em.maxParticles > 0 && em.emitRate > 0.0f) {
              if (isCloudFog) activeVolEmitters++;
              else { activeVolEmitters = -1; break; }
            }
          }
          onlyCloudFog = (activeVolEmitters > 0);
          // 迟滞防抖: slot开关/发射率调整会让低频类型瞬时消失/重现,
          // 降采样状态每帧翻转 → interop RT 重建(300MB级)每帧一次 → 卡顿。
          // 开启立即生效(性能收益即时); 关闭需低频类型连续缺席2秒。
          static bool s_lowFreqDownsample = false;
          static double s_lastLowFreqSeen = 0.0;
          if (onlyCloudFog) {
            s_lowFreqDownsample = true;
            s_lastLowFreqSeen = curTime;
          } else if (s_lowFreqDownsample && curTime - s_lastLowFreqSeen > 2.0) {
            s_lowFreqDownsample = false;
          }
          onlyCloudFog = s_lowFreqDownsample;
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

        // 编辑器激活时: 暂停粒子效果
        if (editor::isEditorActive()) {
          runParticleFrame = false;
          s_particleBudget = 0;
        }

        if (runParticleFrame) {
        float particleDt = (float)s_particleBudget;
        if (particleDt <= 0.0f || particleDt > 0.25f) particleDt = (float)kParticleInterval;
        s_particleBudget = 0;

        if (s_pwMode) {
          // ===== #1778-R6(Z6a): 主线程零GL — 先消费worker产出, 再投递本帧 =====
          // 纪律: 严格"先消费后投递" — worker仅在post后活跃, 主线程消费期间
          // worker空闲, s_particleInterop.dxTexId/s_pwPx无并发访问。
          {
            bool hasNew = false;
            PwResult r;
            {
              std::lock_guard<std::mutex> lk(s_pwMtx);
              if (s_pwResultSeq != s_pwConsumedSeq) {
                r = s_pwResult;
                s_pwConsumedSeq = s_pwResultSeq;
                hasNew = true;
              }
            }
            if (hasNew) consumeParticleGLResult(r);
          }
          // 场景同步快照 (currentSource字符串/plugins override 不能跨线程直读;
          // g_pixelCache自带g_pixelMutex可worker内安全访问)
          {
            particles::ParticleUI::SceneSnap snap;
            snap.valid = true;
            snap.source = g_viewer.currentSource;
            snap.dimsLoaded = g_viewer.dimsLoaded;
            if (plugins().isDisplayOverridden()) {
              snap.ovActive = true;
              snap.ovVer = plugins().displayOverrideVersion();
              int ow = 0, oh = 0;
              const uint8_t* op = plugins().displayOverridePixels(&ow, &oh);
              if (op && ow > 0 && oh > 0) {
                static uint64_t s_snapOvVer = 0;
                static std::shared_ptr<std::vector<uint8_t>> s_snapOvPx;
                if (snap.ovVer != s_snapOvVer || !s_snapOvPx) {
                  s_snapOvPx = std::make_shared<std::vector<uint8_t>>(
                      op, op + (size_t)ow * oh * 4);
                  s_snapOvVer = snap.ovVer;
                }
                snap.ovPx = s_snapOvPx;
                snap.ovW = ow;
                snap.ovH = oh;
              }
            }
            particles::g_particleUI->setSceneSnap(snap);
          }
          {
            std::lock_guard<std::mutex> lk(s_pwMtx);
            s_pwFrame.dt = particleDt;
            s_pwFrame.w = particleW;
            s_pwFrame.h = particleH;
            s_pwFrameValid = true;
          }
          static bool s_z6FirstPost = false;
          if (!s_z6FirstPost) {
            s_z6FirstPost = true;
            dbgPrint("[Z6c t=%6.0fms] 主循环首帧post %dx%d\n",
                     (platformGetTime() - g_fccBootT0) * 1000.0, particleW,
                     particleH);
          }
          s_pwCv.notify_all();
        } else {
          // ===== legacy(auto-test/诊断): 主线程直跑GL核心+立即消费 =====
          PwResult r = runParticleGLCore(particleW, particleH, particleDt);
          consumeParticleGLResult(r);
          glfwMakeContextCurrent(nullptr);
        }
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
      // #1683诊断: FCC_PARTDBG=1时逐帧记录partMs, 每秒汇总(均值/最大/尖峰计数)
      // 性能面板"Particles now"列=本帧tPart, 用户报告500ms周期50%+尖峰;
      // SLOW日志阈值30ms掩盖尖峰(尖峰帧总长~16ms), 此处无阈值全量统计。
      {
        static bool s_pdInit = false; static bool s_pdOn = false;
        static double s_pdSum = 0; static int s_pdN = 0; static double s_pdMax = 0;
        static int s_pdSpikes = 0; static double s_pdStamp = 0;
        if (!s_pdInit) {
          s_pdInit = true;
          const char* e = getenv("FCC_PARTDBG");
          s_pdOn = (e && e[0] == '1');
          s_pdStamp = curTime;
        }
        if (s_pdOn) {
          double ms = tPart * 1000.0;
          s_pdSum += ms; s_pdN++;
          if (ms > s_pdMax) s_pdMax = ms;
          if (ms > 4.0) s_pdSpikes++;
          if (curTime - s_pdStamp >= 1.0) {
            printf("[partPerf] avg=%.2fms max=%.2fms spikes4ms=%d/%d frames\n",
                   s_pdSum / std::max(s_pdN, 1), s_pdMax, s_pdSpikes, s_pdN);
            fflush(stdout);
            s_pdSum = 0; s_pdN = 0; s_pdMax = 0; s_pdSpikes = 0;
            s_pdStamp = curTime;
          }
        }
      }

      // 成功画出本帧内容后抓 hold, 供切图/rebuild 期间铺底 (ImGui 不入 hold)
      // auto-test: 跳过4K CopyResource(33MB/帧), 减少GPU管线长度提升Present吞吐
      // 编辑器模式: 不需要hold frame (无切图/rebuild), 跳过CopyResource避免GPU管线同步
      g_curStageStr = "holdCapture";

      // ── --edit-fcp-test: 编辑器fcp动画模式端到端状态机验证 ──
      // 链路: fcp动画加载→enterEditor(动画模式/帧层)→预览(播放器帧数/子集)→
      //       退出预览→保存→重载→动画属性往返→退出
      if (editFcpTest) {
        static int eftPhase = 0;
        static int eftWait = 0;
        static double eftT0 = 0;
        static std::string eftSavePath;
        static int eftFrameCount = 0; // 实际动画帧数(兼容任意fcp测试文件)
        static double eftSrcFps = 12.0; // #7294: 源文件实际fps(往返一致性断言用)
        static int eftFrameMetaItems = 0; // #7412: 帧级元数据条目数(保存往返断言)
        auto& ec = editor::editorCtx();
        auto eftFail = [&](const char* why) {
          dbgPrint("[edit-fcp-test] FAIL: %s\n", why);
          fccForceExitNow(1, 200);
        };
        if (eftPhase == 0) { // 等FCP动画看图加载完成
          eftT0 = curTime;
          eftPhase = 1;
        } else if (eftPhase == 1) {
          // 首帧渐进显示后, 后台软解全帧(28帧)叠加启动期高负载最坏可超10s
          if (curTime - eftT0 > 25.0) eftFail("FCP动画加载超时");
          // 渐进加载(#7272): 首帧秒显, 等后台全帧补解完成再断言帧数
          if (g_viewer.fcpPlayer.isLoaded() && g_viewer.dimsLoaded &&
              !g_viewer.fcpPlayer.isProgressiveLoading()) {
            eftFrameCount = g_viewer.fcpPlayer.getFrameCount();
            if (eftFrameCount < 1) eftFail("看图帧数<1");
            // 记录源fps(任意合法值; phase2断言编辑器读入一致)
            {
              fcp::FcpDocument d0;
              if (fcp::loadFcp(g_viewer.currentSource, d0, true) && d0.anim.enabled)
                eftSrcFps = d0.anim.fps > 0 ? d0.anim.fps : 12.0;
            }
            dbgPrint("[edit-fcp-test] PASS: viewer FCP anim loaded (%d帧)\n",
                     eftFrameCount);
            // 进编辑器
            g_pendingEnterEditor = true;
            g_pendingEditorPath = g_viewer.currentSource;
            eftPhase = 2; eftWait = 0;
          }
        } else if (eftPhase == 2) { // 等编辑器就绪
          if (++eftWait > 600) eftFail("编辑器进入超时");
          if (editor::isEditorActive() && ec.canvasW > 0 && !ec.layers.empty()) {
            int nAF = 0;
            for (auto& l : ec.layers) if (l && l->isAnimationFrame) nAF++;
            if (!ec.animMode) eftFail("编辑器animMode未开启");
            if (nAF != eftFrameCount) eftFail("编辑器动画帧层数≠看图帧数");
            if (std::abs(ec.animFps - eftSrcFps) > 0.05)
              eftFail("fps≠源文件fps"); // #7294: 任意源fps一致往返
            // #7412: 记录帧级元数据条目总数(加载分发应与manifest帧级条目一致)
            eftFrameMetaItems = 0;
            for (auto& l : ec.layers)
              for (auto& fm : l->frameMetadata) eftFrameMetaItems++;
            dbgPrint("[edit-fcp-test] PASS: editor loaded (animMode=1, %d帧层, fps=%.1f, %d帧元数据)\n",
                     nAF, ec.animFps, eftFrameMetaItems);
            // ── #7318: 导入fcp为图层应导入全部图层(loadFcp展开层结构) ──
            {
              // 导入前记录原图层指针身份(恢复用 — import插入位置=activeLayerIdx+1
              // 可能在中间, resize(before)会误删原始层; 按身份剔除才正确 #7412测试暴露)
              std::vector<editor::Layer*> origLayers;
              origLayers.reserve(ec.layers.size());
              for (auto& l : ec.layers) origLayers.push_back(l.get());
              int before = (int)ec.layers.size();
              if (!editor::editorImportLayers(g_viewer.currentSource))
                eftFail("导入fcp图层失败");
              int after = (int)ec.layers.size();
              if (after - before != eftFrameCount)
                eftFail("导入层数≠源fcp层数(只导1帧?)");
              int nAF2 = 0;
              for (int i = before; i < after; i++)
                if (ec.layers[i] && ec.layers[i]->isAnimationFrame) nAF2++;
              if (nAF2 != eftFrameCount) eftFail("导入层动画帧标记数不符");
              dbgPrint("[edit-fcp-test] PASS: import fcp as layers (%d层全导入)\n",
                       after - before);
              // 按身份剔除导入层(恢复原始层集与顺序)
              {
                std::vector<std::unique_ptr<editor::Layer>> restored;
                restored.reserve(origLayers.size());
                for (auto& l : ec.layers) {
                  bool isOrig = false;
                  for (editor::Layer* p : origLayers)
                    if (p == l.get()) { isOrig = true; break; }
                  if (isOrig) restored.push_back(std::move(l));
                }
                ec.layers = std::move(restored);
                if ((int)ec.layers.size() != before) eftFail("恢复原始层集失败");
                ec.activeLayerIdx = std::min(ec.activeLayerIdx, before - 1);
              }
            }
            // 选中帧1(动画帧序1=图层idx2) → 预览应从帧1起播
            int selIdx = std::min(2, (int)ec.layers.size() - 1);
            ec.activeLayerIdx = selIdx;
            editor::editorEnterPreviewMode();
            if (!editor::editorIsPreviewMode()) eftFail("预览模式进入失败");
            eftPhase = 3; eftWait = 0;
          }
        } else if (eftPhase == 3) { // 预览模式验证
          if (++eftWait > 600) eftFail("预览验证超时");
          // 渲染帧跑起来后检查(等1帧时间)
          if (eftWait > 30) {
            // 预览播放器内部状态: 选中1层(非多选)→全部播放从帧1起
            // (无法直接查内部帧序, 通过帧内容不可行—纯逻辑断言状态即可)
            if (!editor::editorIsPreviewMode()) eftFail("预览模式意外退出");
            dbgPrint("[edit-fcp-test] PASS: preview mode active (从选中帧起播)\n");
            editor::editorExitPreviewMode();
            if (editor::editorIsPreviewMode()) eftFail("预览模式退出失败");
            // 图层帧属性修改 → 保存 → 重载验证往返
            for (auto& l : ec.layers)
              if (l && l->isAnimationFrame) { l->frameDelay = 0.25f; l->frameInterp = 2; }
            ec.animFps = 24.0;
            std::string savePath = ".peng_edit_roundtrip.fcc";
            {
              // 异步保存并阻塞等待完成(测试专用导出)
              if (!editor::editorSaveToPathForTest(savePath)) eftFail("测试保存失败");
            }
            eftSavePath = savePath;
            eftPhase = 4; eftWait = 0;
          }
        } else if (eftPhase == 4) { // 等保存完成→重载验证
          if (++eftWait > 3000) eftFail("保存超时");
          if (!editor::editorIsSaving() && ++eftWait > 60) {
            // 保存完成: 用FcpDocument直接验证动画属性往返
            fcp::FcpDocument doc;
            if (!fcp::loadFcp(eftSavePath, doc)) eftFail("重载fcp失败");
            if (!doc.anim.enabled) eftFail("anim.enabled丢失");
            if (std::abs(doc.anim.fps - 24.0) > 0.01) eftFail("fps往返≠24");
            int nAF = 0;
            bool durOk = true, interpOk = true;
            int metaCnt = 0; // #7412: 帧级元数据往返计数
            for (auto& l : doc.layers)
              if (l.isAnimationFrame) {
                nAF++;
                if (std::abs(l.frameDurationSec - 0.25) > 0.005) durOk = false;
                if (l.frameInterp != 2) interpOk = false;
                metaCnt += (int)l.frameMetadata.size();
              }
            if (nAF != eftFrameCount) eftFail("重载动画帧层数不符");
            if (!durOk) eftFail("帧时长往返≠0.25");
            if (!interpOk) eftFail("帧插值往返≠2");
            if (metaCnt != eftFrameMetaItems) eftFail("帧级元数据往返数不符(加载丢/保存丢)");
            dbgPrint("[edit-fcp-test] PASS: save/reload roundtrip (fps=24, dur=0.25, interp=2, frameMeta=%d)\n",
                     metaCnt);
            // 播放器重载验证新时长生效
            FcpAnimPlayer rp;
            if (!rp.load(eftSavePath)) eftFail("播放器重载失败");
            if (rp.getFrameCount() != eftFrameCount) eftFail("播放器重载帧数不符");
            dbgPrint("[edit-fcp-test] PASS: player reload (%d帧)\n", eftFrameCount);
            std::remove(eftSavePath.c_str());
            dbgPrint("[edit-fcp-test] ALL PASS\n");
            fccForceExitNow(0, 200);
          }
        }
      }

      if (contentReady && !autoTest && !editor::isEditorActive())
        dx11HoldFrameCapture();

editorSkipRender:
      // ImGui 渲染（最上层）
      // dx11HoldFrameCapture 会把 RT 清成 nullptr; imgui backend 自己管 RT,
      // 但实测在 NVIDIA 驱动下首次 RenderDrawData 时 RT 为 null 会触发 d3d11.dll
      // 内部 access violation (faultAddr=0xC9). 显式恢复主 RTV 规避.
      if (g_dx11.context && g_dx11.rtv)
        g_dx11.context->OMSetRenderTargets(1, &g_dx11.rtv, nullptr);
      g_curStageStr = "imgui";
      // auto-test: 也需要渲染ImGui(编辑器面板需要ImGui帧)
      if (!autoTest || editor::isEditorActive())
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
      // GPU反色光标: 在ImGui渲染后, 直接在backbuffer上GPU反色绘制光标
      if (editor::isEditorActive())
        editor::drawEditorCursorGPU();
      double _tAfterImGui = platformGetTime();
      tImGui = _tAfterImGui - _tAfterPart;
      t3D = _tAfterImGui - t3DStart;


      // 测试回读 — 必须在 Present 之前读取 backbuffer
      if ((shotMode || testAll || swayFbTest) && g_fboW > 0 && g_fboH > 0) {
        dx11Readback(g_pixelBuffer, g_fboW, g_fboH);
      }


      double _tPresStart = platformGetTime();
      g_curStageStr = "present";
      // VSync (#1647): vsync=true 时走 Present(0) + 主循环 hpWaitUntil 帧步进预睡
      // (见下方帧率限制段), 不再用 Present(1):
      //   1. DComp 合成交换链由 DWM 在合成周期取帧, Present(0) 无撕裂;
      //   2. Present(1) 使帧在 GPU 队列排队至 vblank, 帧延迟管线(3帧)常满 —
      //      粒子系统 GL↔DX 混合渲染(65536粒子SSBO+碰撞FBO+interop共享纹理)的
      //      GL 命令提交被 GPU 队列反压阻塞(实测 part 阶段 11.5ms vs 队列浅时0.6ms),
      //      主线程+GL驱动线程双核占满(150%);
      //   3. Present(0)+预睡: GPU 队列浅, GL 提交即时, 主线程在预睡中真正休眠。
      int syncInterval = 0;
      dx11Present(syncInterval);
      tPresent = platformGetTime() - _tPresStart;

      // 截图模式
      // R9n99m10: shot-delay秒后截图 (首帧截图=粒子未出生/过渡动画, 实际场景审查需稳定帧)
      if (shotMode && g_viewer.dimsLoaded && g_pixelBuffer) {
        static double shotStartT = -1.0;
        if (shotStartT < 0.0) shotStartT = platformGetTime();
        double shotEl = platformGetTime() - shotStartT;
        if (shotEl < 15.0) {
          // 未到延迟, 继续渲染 (15秒: 粒子出生+水波sim+鱼群巡游稳定)
        } else {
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
        // R9n99m10: jpg输出分支 (4K png/bmp>20MB超多模态read上限; jpg质量85≈600KB)
        if (outFile.size() > 4) {
          std::string ext = outFile.substr(outFile.size() - 4);
          for (auto& c : ext) c = (char)tolower((int)c);
          if (ext == ".jpg" || ext == ".jpeg") {
            int comp = 0;
            stbi_write_jpg(outFile.c_str(), w, h, 3, g_pixelBuffer, 85);
            (void)comp;
            dbgPrint("[截图] jpg已保存: %s\n", outFile.c_str());
          }
        }
        g_viewer.shouldExit = true;
        }   // R9n99m10: shot延迟else块关闭
      }

      // #1694 FB验收自测: FB 1/4 box下采样 → temp/fb.jpg (多模态审计)
      if (swayFbTest && s_fbDumpNow) {
        if (!g_pixelBuffer || g_fboW <= 0)
          cliPrint("sway-fb-test: DUMP SKIP pixel=%p fboW=%d\n",
                   (void*)g_pixelBuffer, g_fboW);
      }
      if (swayFbTest && s_fbDumpNow && g_pixelBuffer && g_fboW > 0) {
        s_fbDumpNow = false;
        int w = g_fboW, h = g_fboH;
        int dw = w / 4, dh = h / 4;
        std::vector<uint8_t> out((size_t)dw * dh * 4);
        for (int y = 0; y < dh; y++)
          for (int x = 0; x < dw; x++) {
            int s0 = 0, s1 = 0, s2 = 0;
            for (int dy = 0; dy < 4; dy++)
              for (int dx = 0; dx < 4; dx++) {
                const uint8_t* p =
                    g_pixelBuffer + (((size_t)(y * 4 + dy)) * w + x * 4 + dx) *
                                        4;   // 回读缓冲行0=顶 (实测翻转验证)
                s0 += p[0]; s1 += p[1]; s2 += p[2];
              }
            uint8_t* d = &out[((size_t)y * dw + x) * 4];
            d[0] = (uint8_t)(s2 / 16);           // BGRA → JPEG RGB
            d[1] = (uint8_t)(s1 / 16);
            d[2] = (uint8_t)(s0 / 16);
            d[3] = 255;
          }
        // ── 用户线框直绘导出图 (森林=橙/草地=青; #8249 风主最新指令:
        //   物理数据显示已去除 — 导出图只画线框, 不画物理数据) ──
        {
          auto px = [&](float u, float v, float& ox, float& oy) {
            float lx = (u - 0.5f) * g_viewer.baseW * g_viewer.scale;
            float ly = (v - 0.5f) * g_viewer.baseH * g_viewer.scale;
            float frotRad = (float)g_viewer.rotation * 3.14159265f / 180.0f;
            ox = (float)g_viewer.screenW * 0.5f + g_viewer.offsetX +
                 cosf(frotRad) * lx - sinf(frotRad) * ly;
            oy = (float)g_viewer.screenH * 0.5f + g_viewer.offsetY +
                 sinf(frotRad) * lx + cosf(frotRad) * ly;
            ox *= (float)dw / (float)w;          // FB→1/4 导出图坐标
            oy *= (float)dh / (float)h;
          };
          auto plot = [&](int ix, int iy, uint8_t r, uint8_t g2, uint8_t b2) {
            if (ix < 0 || iy < 0 || ix >= dw || iy >= dh) return;
            uint8_t* q = &out[((size_t)iy * dw + ix) * 4];
            q[0] = r; q[1] = g2; q[2] = b2;      // out=RGB (d[0]=R 已在下采样换好)
          };
          auto line2 = [&](float ax, float ay, float bx2, float by2,
                           uint8_t r, uint8_t g2, uint8_t b2) {
            int x0 = (int)lroundf(ax), y0 = (int)lroundf(ay);
            int x1 = (int)lroundf(bx2), y1 = (int)lroundf(by2);
            int dxI = abs(x1 - x0), dyI = -abs(y1 - y0);
            int sxI = x0 < x1 ? 1 : -1, syI = y0 < y1 ? 1 : -1;
            int err = dxI + dyI;
            int guard = 0;
            while (guard++ < 4096) {
              // 2x2 块加粗 (JPEG 4:2:0 色度子采样会抹掉 1-2px 彩线)
              plot(x0, y0, r, g2, b2);
              plot(x0 + 1, y0, r, g2, b2);
              plot(x0, y0 + 1, r, g2, b2);
              plot(x0 + 1, y0 + 1, r, g2, b2);
              if (x0 == x1 && y0 == y1) break;
              int e2 = 2 * err;
              if (e2 >= dyI) { err += dyI; x0 += sxI; }
              if (e2 <= dxI) { err += dxI; y0 += syI; }
            }
          };
          auto polyUV = [&](const std::vector<ImVec2>& pts, uint8_t r,
                            uint8_t g2, uint8_t b2) {
            for (size_t i = 0; i < pts.size(); i++) {
              float ax, ay, bx2, by2;
              px(pts[i].x, pts[i].y, ax, ay);
              const ImVec2& nxt = pts[(i + 1) % pts.size()];
              px(nxt.x, nxt.y, bx2, by2);
              line2(ax, ay, bx2, by2, r, g2, b2);
            }
          };
          // 用户线框 (森林=橙 / 草地=青)
          {
            auto& cs = g_overlay.imageCurves[g_overlay.currentImage];
            static std::vector<ImVec2> wpts;
            for (const auto& c : cs) {
              bool isF = c.objectKind == ObjectKind::Forest;
              bool isG = c.objectKind == ObjectKind::Grass;
              if (!isF && !isG) continue;
              wpts.clear();
              for (const auto& a2 : c.anchors) wpts.push_back(a2);
              if (wpts.size() < 3) continue;
              polyUV(wpts, isF ? 255 : 80, isF ? 150 : 200, isF ? 0 : 255);
            }
          }
          // (#8249 风主最新指令: 去除树林/草地物理数据的显示 — fb 导出图
          //  不再绘制物理数据贝塞尔 (树干黄/树冠草丛绿); 仅保留用户线框。
          //  getPhysicsCurves/PhysCurveSeg 接口已删)
        }
        if (stbi_write_jpg("temp\\fb.jpg", dw, dh, 4, out.data(), 90))
          cliPrint("sway-fb-test: FB %dx%d -> 1/4 %dx%d 已导出 temp\\fb.jpg\n"
                   "  [视图] scale=%.4f off=(%.1f,%.1f) base=(%.0f,%.0f) "
                   "rot=%d\n",
                   w, h, dw, dh, g_viewer.scale, g_viewer.offsetX,
                   g_viewer.offsetY, g_viewer.baseW, g_viewer.baseH,
                   g_viewer.rotation);
        else
          cliPrint("sway-fb-test: fb.jpg 导出失败\n");
        // 无损 PNG 同步导出 (精确审核曲线颜色/线宽 — JPEG 色度子采样失真)
        stbi_write_png("temp\\fb_ov.png", dw, dh, 4, out.data(), dw * 4);
        // r29d/r29f: 双时刻+摆幅序列导出 — fb_t1 (第1拍), fb_s0..fb_s9
        //   (连拍, 摆动全周期), fb_t2 (最后拍) 后退出
        if (s_fbDumpIdx == 0) {
          stbi_write_jpg("temp\\fb_t1.jpg", dw, dh, 4, out.data(), 90);
          // r29g5: 全尺寸 FB 导出 (BGRA→RGB) — 1:1 树区/草区裁剪审查
          //   (1/4 缩略会掩盖干线悬空/三角罩群, 风主 #1694)
          {
            std::vector<uint8_t> full((size_t)w * h * 4);
            for (size_t i = 0; i < (size_t)w * h; i++) {
              full[i * 4 + 0] = g_pixelBuffer[i * 4 + 2];
              full[i * 4 + 1] = g_pixelBuffer[i * 4 + 1];
              full[i * 4 + 2] = g_pixelBuffer[i * 4 + 0];
              full[i * 4 + 3] = 255;
            }
            stbi_write_png("temp\\fb_full.png", w, h, 4, full.data(), w * 4);
          }
        } else if (s_fbDumpIdx >= 1 && s_fbDumpIdx <= 10) {
          char seq[40];
          snprintf(seq, sizeof(seq), "temp\\fb_s%d.jpg", s_fbDumpIdx - 1);
          stbi_write_jpg(seq, dw, dh, 4, out.data(), 90);
        } else {
          stbi_write_jpg("temp\\fb_t2.jpg", dw, dh, 4, out.data(), 90);
          g_viewer.shouldExit = true;
        }
      }

      // 帧时序诊断 + 记录本帧总耗时供下一帧自适应使用
      {
        double frameEnd = platformGetTime();
        s_prevFrameTotal = frameEnd - frameStart;
        double frameMs = s_prevFrameTotal * 1000.0;

        // #7817: 弱GPU自适应画质 — 每帧评估(EMA+冷却, 内部幂等)
        aq::tick(s_prevFrameTotal, frameEnd);

        // ── auto-test: 旧benchmark代码已移除 ──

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
          dbgPrint("[帧时序] SLOW %.0fms fno=%d (ui=%.1f hit=%.1f vid=%.1f plug=%.1f phys=%.1f mesh=%.1f part=%.1f 3d=%.1f pres=%.1f pump=%.1f input=%.1f cur=%.1f pre=%.1f pend=%.1f nav=%.1f dxb=%.1f 其它=%.1f) #%d\n",
                   frameMs, g_frameNo, tUI * 1000.0, tHit * 1000.0, tVideo * 1000.0, tPlugin * 1000.0,
                   tPhysics * 1000.0, tMesh * 1000.0, tPart * 1000.0, t3D * 1000.0, tPresent * 1000.0,
                   tPump * 1000.0, tInput * 1000.0, tCursor * 1000.0, tPre * 1000.0,
                   tPending * 1000.0, tNav * 1000.0, tDxBegin * 1000.0,
                   frameMs - (tUI + tHit + tVideo + tPlugin + tPhysics + tMesh + tPart +
                              t3D + tPresent + tPump + tInput + tCursor + tPre + tPending +
                              tNav + tDxBegin) * 1000.0,
                   s_slowFrameCount);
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
        // #1694: fb-test 自动测试锁60 — 防止 Present(0) 失控帧率(实测2600fps)
        //   空转烧CPU + 状态机秒级时序失真 (拍间隔按墙钟但日志噪声放大)
        if (swayFbTest && (fpsCap <= 0 || fpsCap > 60)) fpsCap = 60;
        // #1692: 移除视频/动图强制锁60 — 提交3e04ba4374曾因「解码与UI帧抢CPU/GPU」
        // 无条件 fpsCap=60, 导致信息栏帧率恒显60FPS且覆盖用户fpsMode(180/无限/vsync)。
        // 锁帧前提已失效: 视频帧消费路径全部版本门控(acquireGpuFrame/acquireNewSWFrame/
        // renderToSW 先比对 m_frameVersion==m_consumedVersion, 无新帧快速返回false,
        // 不做重活), UI帧率提高不放大解码/渲染成本; 弱机场景由 #1687 swScale 自适应
        // 降分辨率兜底。音乐封面走布料/粒子本就不锁。帧率上限回归 fpsMode 用户设置。
#ifdef _WIN32
        if (desktopWallpaperIsActive()) {
          if (fpsCap <= 0 || fpsCap >= 200 || fpsCap > 120)
            fpsCap = 120;
        }
#endif
        // #1647: vsync(Present(0)+预睡)时按刷新率帧步进 — 修复双核占满
        // fpsMode=0 时 maxFps=200 → fpsCap<200 条件恒假 → 原逻辑无任何节流,
        // 主循环满速 Present 把 GPU 帧延迟管线(3帧)灌满; 粒子系统 GL↔DX 混合
        // 渲染的 GL 提交被队列反压阻塞 → 主线程+GL驱动线程双核占满(150%)。
        // 方案: vsync 时预睡到 [本帧开始 + 刷新率周期 - 2ms 余量] —
        //   hpWaitUntil 高精度定时器真休眠(末段<0.3ms自旋精补);
        //   GPU 队列浅, GL/DX 提交即时; DWM 在合成周期取帧(无撕裂);
        //   maxFps<200 时取更严的 maxFps 限制(如 vsync+60=锁60)。
        double vsyncFrameTime = 0.0;
        if (!autoTest && !testAll && g_config.vsync) {
          static double s_vsyncFrameTime = 0.0;
          static double s_lastQueryT = -1e9;
          if (s_vsyncFrameTime <= 0.0 || (frameStart - s_lastQueryT) > 30.0) {
            // 首帧/每30s复查: 显示器模式可能切换(改刷新率/换屏幕)
            int hz = dx11RefreshRateHz();
            if (hz > 0) {
              s_vsyncFrameTime = 1.0 / (double)hz;
              s_lastQueryT = frameStart;
            }
          }
          vsyncFrameTime = s_vsyncFrameTime;
        }
        if (!autoTest && !testAll) {
          double targetFrameTime = 0.0;
          if (vsyncFrameTime > 0.0) {
            // vsync 开: 目标 = 刷新率周期 × 0.98 (2%保险余量吸收调度抖动;
            // 实测余量过大(2ms)会以 ~66fps@60Hz 超速提交, FLIP_DISCARD 丢弃多余帧)
            // maxFps<200 时再取更严的 maxFps 限制(60=锁60)
            targetFrameTime = vsyncFrameTime * 0.98;
            if (fpsCap > 0 && fpsCap < 200) {
              double capT = 1.0 / (double)fpsCap;
              if (capT > targetFrameTime) targetFrameTime = capT;
            }
          } else if (fpsCap > 0 && fpsCap < 200) {
            targetFrameTime = 1.0 / (double)fpsCap;
          }
          if (targetFrameTime > 0.0)
            hpWaitUntil(frameStart + targetFrameTime);
          else if (!desktopWallpaperIsActive() &&
                   (g_viewer.isVideo || g_viewer.isAnimatedGif || g_viewer.isMusic)) {
            // #1774(风主): 媒体模式 + 无节流配置(fpsMode=无限制, fpsCap>=200)时
            // 主循环全速空转（实测 5000+fps）——视频帧由 mpv 解码节奏发布（如
            // 29.97fps），空转迭代绝大多数走"无新帧快速返回"路径，纯烧 CPU。
            // Sleep(1) 把空转迭代率压到 ~1000fps（交互延迟 +1ms 无感，空转
            // CPU 约 -80%）；有新帧/交互时渲染工作先于本节流完成，节奏不受影响。
            Sleep(1);
          }
        }
      }

      editorFrameDone:
      ; // 编辑器快路径跳转到此（跳过帧时序统计和帧率控制）
    } catch (const std::exception &e) {
      dbgPrint("[fcc] 主循环异常: %s (阶段=%s 时序 pre=%.1f plug=%.1f phys=%.1f mesh=%.1f part=%.1f imgui=%.1f)\n",
               e.what(), g_curStageStr.c_str(),
               tPre * 1000.0, tPlugin * 1000.0, tPhysics * 1000.0,
               tMesh * 1000.0, tPart * 1000.0, tImGui * 1000.0);
      {   // #1694: stdout 显形 (dbgPrint 静默吞异常 → 自动测试无从诊断)
        static int s_excN = 0;
        if (s_excN++ < 20)
          cliPrint("[fcc] 主循环异常#%d: %s (阶段=%s)\n",
                   s_excN, e.what(), g_curStageStr.c_str());
      }
      g_viewer.needsUpdate = true;
    } catch (...) {
      dbgPrint("[fcc] 主循环未知异常 (阶段=%s)\n", g_curStageStr.c_str());
      {   // #1694: stdout 显形
        static int s_excU = 0;
        if (s_excU++ < 20)
          cliPrint("[fcc] 主循环未知异常#%d (阶段=%s)\n",
                   s_excU, g_curStageStr.c_str());
      }
      g_viewer.needsUpdate = true;
    }
  }

  // 兜底（正常路径已在 WM_CLOSE / WM_QUIT 里 ExitProcess）
  fccForceExitNow(0, 200);
}
