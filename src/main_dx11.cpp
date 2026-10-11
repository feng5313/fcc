// ============================================================================
// fcc — DX11 + DirectComposition 透明窗口入口
// 全 GPU 管线：D3D11 渲染 → SwapChain → DirectComposition → DWM
// 零 CPU 像素回读（测试模式用 staging texture 回读）
// ============================================================================
#include "backward.hpp"

#include "config.h"
#include "cpu_affinity.h"   // CPU 选核（--cpu-affinity / fcc.json display.cpu_affinity）
#include "curve.h"
#include "adaptive_quality.h" // 弱GPU自适应画质
#include "image_list.h"
#include "softbody.h"
#include "softbody_gpu.h"
#include "softbody_render.h"
#include "viewer.h"

#include "file_association.h"
#include "avif_codec.h"
#include "gl_helpers.h" // g_pixelBuffer, g_fboW, g_fboH, ensureFBO, initFBOFuncs
#include "i18n.h"
#include "fcc_version.h"

// stb_image_write 实现体在 image_save.cpp (FB 1/4 导出)
extern "C" int stbi_write_jpg(char const* filename, int w, int h, int comp,
                              const void* data, int quality);
#include "image_ops.h"
#include "image_save.h"
#include "image_transform.h"
#include "input_handler.h"
#include "input_events.h"
#include "mouse_sampler.h"  // 统一鼠标位置采样/平滑（固定频率, 帧率无关）
#include "keybind_system.h"
#include "log.h"
#include "platform_time.h"
#include "preloader.h"
#include "busy_indicator.h"   // #2103: 后台忙碌提示(图片左下角黑边黄字)
#include "render_backend.h"
#include "renderer.h"
#include "ui_theme.h"
#include "settings_ui.h"
#include "sfx_file.h"   // fccaudio::ensure() 启动预热(COM MTA主线程永驻)
#include "file_write_guard.h"
#include "texture_cache.h"
#include "fpk.h"
#include "font_registry.h"
#include "particle/particle_ui.h"
#include "particle/particle_registry.h"  // gen期lua登记数据完成度判定
#include "particle/insect_config.h"
#include "particle/particle_mesh.h"
#include "stb_image_write.h"
#include "particle_dx_interop.h"
#include "gl_shader_cache.h"
#include "photo_editor/editor.h"
#include "photo_editor/editor_ui.h"
#include "fcp_format.h"
#include "screenshot_tool.h"
#include "self_installer.h"  // 自安装单文件(--installer/安装GUI)
#include "cache_paths.h"
#include "updater.h"         // 自动更新(--update-orchestrate stage 编排 + init)
#include "crash_report.h"    // 崩溃捕获/报告/issue 提交/加星检测(docs/pay.md §4.6)
#include "env.h"             // 全局状态统一单例(远程调试)
#include "fcc_rpc.h"         // 通用RPC分发(app/env/particle/fbx域)
#include "debug_server.h"    // --debug-server HTTP调试服务 + --host客户端
#include "llm/llm_agent.h"   // AI助手agent(worker线程; 退出时shutdown join)
#include "main_dispatch.h"   // 主线程任务分发(fbx等rpc域的主线程路由)
#include "thumb_gen_cli.h"   // --gen-thumb 无头缩略图生成(资源管理器Shell扩展后端)

#ifdef _WIN32
#include "dx11_context.h"
#include "dx11_ripples.h"
#include "dx11_sky.h"
#include "dx11_ocean.h"
#include "dx11_ocean_fft.h"    // oceanfft precompileShaders (gen)
#include "contour_fit_gpu.h"   // contourGpu precompileShaders (gen)
#include "gpu_profiler.h"      // GPU timestamp query pass级剖析
#include "weather_system.h"   // 动态天空/体积云/海洋 天气状态
#include "dx11_sway.h"
#include "sway_recog_gpu.h"   // kMaskRes (sway 槽识别分辨率)
#include "dx11_ornament.h"
#include "shader_manager.h"  // shader 外部化+热重载
#include "hot_reload.h"      // 资源热重载中心(watcher+后台编译+扩展监视)
#include "hot_reload_error.h" // 热重载报错窗口休眠门控(isErrorWindowOpen)
#include "fx_curve_mask.h"
#include "platform_win32.h"
#include "desktop_wallpaper.h"
#include <windowsx.h>
#include <tlhelp32.h>
#include <mmsystem.h> // timeBeginPeriod/timeEndPeriod
#include "watchdog.h"
#pragma comment(lib, "dbghelp.lib")
#pragma comment(lib, "winmm.lib")
#endif

#include "gif_player.h"
#include "webp_player.h"
#include "cursor_player.h"

// 付费体系唯一明文入口（src/pay/pay_stub.h，实现位于 *.cpp.enc 密文模块）。
// 明文侧禁止 include pay_core.h 等密文模块内部头
// （金额/资格语义不得泄漏到密文模块之外，docs/pay.md §3.1 / §4.1.3）。
// P4：通道安装同样以本地声明触发（不 include pay_channel.h——该头引 pay_ui.h，
// decryptset 降级态下 pay_ui.h 为空头会导致 main_dx11 编译断链）。
#include "pay/pay_stub.h"
namespace pay {
namespace channel {
void install();
}
}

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

// ── debug-server 全屏粒子(FS)层像素快照桥 ────────────────────────────
// worker每帧把FS渲染回读像素写入s_fsPwPx(PBO双缓冲, 预乘RGBA, RT=窗口1:1)。
// 快照消费方(debug-server HTTP/lua)经下方seqlock接口拷贝最近可用帧:
// publish(渲染worker, 帧产出后): px/w/h写入+seq自增(release);
// snapshot(HTTP线程): seq前读→拷贝→seq后读, 不一致=拷贝期间有新帧→重试。
// 零每帧开销(worker只做几次原子写), 撕裂由读侧重试兜底(≤4次)。
static struct FsFrameBridge {
    std::atomic<uint32_t> seq{0};
    std::atomic<uint8_t*> px{nullptr};
    std::atomic<int> w{0};
    std::atomic<int> h{0};
} g_fsFrameBridge;
static void fsFramePublish(uint8_t* px, int w, int h) {
    g_fsFrameBridge.px.store(px, std::memory_order_release);
    g_fsFrameBridge.w.store(w, std::memory_order_release);
    g_fsFrameBridge.h.store(h, std::memory_order_release);
    g_fsFrameBridge.seq.fetch_add(1, std::memory_order_release);
}
bool debugServerFsFrameSnapshot(std::vector<uint8_t>& out, int& w, int& h,
                                int reqX, int reqY, int reqW, int reqH) {
    for (int attempt = 0; attempt < 4; attempt++) {
        uint32_t s1 = g_fsFrameBridge.seq.load(std::memory_order_acquire);
        uint8_t* px = g_fsFrameBridge.px.load(std::memory_order_acquire);
        w = g_fsFrameBridge.w.load(std::memory_order_acquire);
        h = g_fsFrameBridge.h.load(std::memory_order_acquire);
        if (!px || w <= 0 || h <= 0) return false;  // 尚无FS帧产出
        // 区域钳制(渲染分辨率像素; reqW/H<=0→右/下满幅)
        int x = reqX < 0 ? 0 : (reqX >= w ? w - 1 : reqX);
        int y = reqY < 0 ? 0 : (reqY >= h ? h - 1 : reqY);
        int cw = (reqW <= 0 || x + reqW > w) ? (w - x) : reqW;
        int ch = (reqH <= 0 || y + reqH > h) ? (h - y) : reqH;
        if (cw <= 0 || ch <= 0) return false;
        out.resize((size_t)cw * ch * 4);
        // 行拷贝+垂直翻转: 源缓冲=glReadPixels回读(行0=画面底; 屏幕呈现由
        // overlay_vs.hlsl按V翻转采样), 输出需屏幕序顶行优先 — 与/screenshot
        // 及PNG/BMP编码器(encodePng/BmpFromRgba均按顶行优先输入)约定一致。
        // 预乘RGBA原样保留
        for (int r = 0; r < ch; r++)
            memcpy(&out[(size_t)r * cw * 4],
                   px + ((size_t)(h - 1 - (y + r)) * w + x) * 4,
                   (size_t)cw * 4);
        uint32_t s2 = g_fsFrameBridge.seq.load(std::memory_order_acquire);
        if (s1 == s2 || attempt == 3) {  // 撕裂重试(末次容忍)
            w = cw; h = ch;
            return true;
        }
    }
    return false;
}
#include "imgui_freetype.h"

#include "imgui_impl_dx11.h"
#include "imgui_impl_win32.h"

#ifndef GLFW_INCLUDE_NONE
#define GLFW_INCLUDE_NONE
#endif
#include <GLFW/glfw3.h>
#ifdef _WIN32
#define GLFW_EXPOSE_NATIVE_WIN32
#define GLFW_EXPOSE_NATIVE_WGL
#include <GLFW/glfw3native.h>   // glfwGetWin32Window/WGLContext(热重载后台GL窗口交付)
#endif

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
#include <condition_variable>  // 粒子GL线程帧邮箱
#include <functional>          // std::function任务队列

#include "argparse.hpp"

namespace fs = std::filesystem;

// 全局查看器状态
ViewerState g_viewer;

int g_frameNo = 0;   // 主循环帧号
                     // 文件级定义(env.cpp app.frameNo 经extern访问)

// ==== rpc截图(app.screenshot) — 任意线程请求, 主线程Present前消费 ====
// 回读backbuffer(含ImGui粒子面板) → PNG落盘; 远程调试可视验收用。
static std::atomic<bool> s_shotReq{false};
static std::string s_shotPath;
static std::mutex s_shotMtx;

bool fccRequestScreenshot(const std::string& pathUtf8) {
    if (pathUtf8.empty()) return false;
    {
        std::lock_guard<std::mutex> lk(s_shotMtx);
        s_shotPath = pathUtf8;
    }
    s_shotReq.store(true);
    return true;
}

// 主线程: ImGui渲染完成后、Present前调用(此刻backbuffer=完整帧含面板)
static void consumeShotRequest() {
    if (!s_shotReq.exchange(false)) return;
    std::string path;
    { std::lock_guard<std::mutex> lk(s_shotMtx); path = s_shotPath; }
    if (path.empty() || !g_dx11.device || !g_dx11.context) return;

    UINT w = (UINT)g_dx11.width, h = (UINT)g_dx11.height;
    if (w < 2 || h < 2) return;
    D3D11_TEXTURE2D_DESC sd = {};
    sd.Width = w; sd.Height = h;
    sd.MipLevels = 1; sd.ArraySize = 1;
    sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    sd.SampleDesc.Count = 1;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D* stg = nullptr;
    if (FAILED(g_dx11.device->CreateTexture2D(&sd, nullptr, &stg)) || !stg)
        return;
    // #9656: 离屏 sceneTex 直拷 (MSAA 已移除) / 回退 backbuffer
    if (g_dx11.sceneTex) {
        g_dx11.context->CopyResource(stg, g_dx11.sceneTex);
    } else {
        ID3D11Texture2D* bb = nullptr;
        if (SUCCEEDED(g_dx11.swapChain->GetBuffer(
                0, __uuidof(ID3D11Texture2D), (void**)&bb)) && bb) {
            g_dx11.context->CopyResource(stg, bb);
            bb->Release();
        } else {
            stg->Release();
            return;
        }
    }
    D3D11_MAPPED_SUBRESOURCE mp = {};
    if (SUCCEEDED(g_dx11.context->Map(stg, 0, D3D11_MAP_READ, 0, &mp))) {
        std::vector<uint8_t> rgba((size_t)w * h * 4);
        for (UINT y = 0; y < h; ++y) {
            const uint8_t* row = (const uint8_t*)mp.pData + (size_t)y * mp.RowPitch;
            uint8_t* o = rgba.data() + (size_t)y * w * 4;
            for (UINT x = 0; x < w; ++x) {   // BGRA→RGBA
                o[x*4+0] = row[x*4+2];
                o[x*4+1] = row[x*4+1];
                o[x*4+2] = row[x*4+0];
                o[x*4+3] = row[x*4+3];
            }
        }
        g_dx11.context->Unmap(stg, 0);
        // stb_write用fopen(char*) — 路径须ASCII; 中文路径场景请调用方传ASCII路径
        if (stbi_write_png(path.c_str(), (int)w, (int)h, 4, rgba.data(),
                           (int)w * 4)) {
            dbgPrint("[rpc-screenshot] %ux%u -> %s\n", w, h, path.c_str());
        } else {
            dbgPrint("[rpc-screenshot] PNG写入失败: %s\n", path.c_str());
        }
    }
    stg->Release();
}

// 文件对话框初始目录 — 当前查看/编辑图片所在目录(主线程调用)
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
#include "plugins/mpv_fetch.h"  // applyPendingSwaps(启动期dll占位换名)
#include "airwave.h"   // 声浪/声场系统(主体内置)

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

// Env.dx11.width/height 访问器(env.cpp 经 extern 声明调用;
// dx11_context.h 结构体布局不进 env.h, 用此稳定桥)
void envGetDx11Size(int* w, int* h) {
  if (w) *w = g_dx11.width;
  if (h) *h = g_dx11.height;
}

#ifdef _WIN32
// ============================================================================
// 高精度等待到绝对时刻 deadline（platformGetTime 时基）
// 帧率限制专用。传统 sleep_for 粒度粗（定时器节拍+调度延迟, 超调 ~1.2ms），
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
// fcp动画首帧显示耗时计时起点(image_ops.cpp showImage设置)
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
        // 宽度自愈（fcc.jpg封面用embeddedDisplayWidth）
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
        // 渐进增量吸收: 封面播放也逐帧吸收后台解码结果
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
        // 纹理创建失败时不更新版本号，下帧自动重试（避免封面永久不显示）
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
          // 宽度自愈（同sync静态分支）：fcc.jpg封面用embeddedDisplayWidth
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
          // 宽度按当前封面类型配置源（fcc.jpg→embeddedDisplayWidth），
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
    dbgPrint("[kbd-probe] down VK=%X lParam=%llX\n", (unsigned)wParam,
             (unsigned long long)lParam); // 临时探针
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

  // 图片隐藏模式恢复 — 任务栏 fcc 图标点击(激活/SC_MINIMIZE)
  // 置于 ImGui 处理之前，确保不依赖 ImGui 对这两个消息的透传
  if (fccHiddenImageRestoreMsg(msg, wParam))
    return 0;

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

// fs::path → UTF-8 string：由 str_convert.h 提供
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

// 保存原始命令行（供截图模式等子模块查询日志开关 --debug/--log 等）
static int s_appArgc = 0;
static char** s_appArgv = nullptr;
double g_fccBootT0 = 0;   // 启动计时基准(main入口置位, 诊断日志用)
void getAppArgs(int* outArgc, char*** outArgv) {
  if (outArgc) *outArgc = s_appArgc;
  if (outArgv) *outArgv = s_appArgv;
}

// ==== --lua 参数状态(文件级: main 预扫赋值, pump/drain 共享) ====
static std::string s_luaCode;       // --lua 内容(文件已读入)
static bool s_luaIsFile = false;
static int64_t s_luaTaskId = 0;     // >0 = 已入队
static bool s_luaDone = false;      // 结果已打印
static double s_luaFirstTry = 0;    // 首次入队尝试时刻(60s插件不可用超时)

// ==== --run <name> 参数状态(lua扩展注册的游戏/功能入口) ====
// fcc.register_run(name, fn) 注册; fcc.run(name) 未注册返回{pending=true}
// → 1s 重试(扩展加载中), 60s 超时报错退出。
static std::string s_runName;
static int64_t s_runTaskId = 0;
static bool s_runDone = false;
static double s_runFirstTry = 0;
static double s_runLastTry = 0;

// --lua 结果打印(print输出+返回值; [LUA_ERROR: ]前缀解析)
static void fccLuaPrintResult(const std::string &result) {
  size_t epos = result.find("[LUA_ERROR: ");
  if (epos != std::string::npos) {
    cliPrint("%s", result.substr(0, epos).c_str());
    cliPrint(_("Lua错误: %s\n"),
             result.substr(epos + 12, result.size() - epos - 13).c_str());
  } else {
    if (!result.empty()) cliPrint("%s", result.c_str());
    if (result.empty() || result.back() != '\n') cliPrint("\n");
  }
}

// 每帧 pump: 插件异步扫描完成 → luaExec 入队(重试); 结果到达 → console 打印。
// --lua = 启动脚本语义 — 结果打印后查看器保持运行
// (内嵌fcc.jpg/用户图片均显示不退出); 一次性求值用 --host 客户端或
// fcc.exit() / --exit-sec N。
static void fccLuaPumpTick(double curTime) {
  if (s_luaCode.empty() || s_luaDone) return;
  if (s_luaTaskId <= 0) {
    if (s_luaFirstTry == 0) s_luaFirstTry = curTime;
    if (plugins().pluginsScanned()) {
      s_luaTaskId = plugins().luaExec(s_luaCode.c_str());
      if (s_luaTaskId > 0)
        dbgPrint("[fcc] --lua 已入队 (task=%lld)\n", (long long)s_luaTaskId);
    }
    // 60s 仍无法入队(无lua插件) → 报错退出(带退出码)
    if (s_luaTaskId <= 0 && curTime - s_luaFirstTry > 60.0) {
      cliPrint(_("错误: lua 插件不可用(fcc_lua_plugin.dll), "
                 "--lua 无法执行\n"));
      fccForceExitNow(1, 200);
    }
    return;
  }
  char rbuf[65536];
  int64_t rid = plugins().luaPoll(rbuf, sizeof(rbuf));
  if (rid == s_luaTaskId) {
    fccLuaPrintResult(std::string(rbuf));
    s_luaDone = true;
    dbgPrint("[fcc] --lua 完成(保持运行; 一次性退出用--exit-sec/fcc.exit)\n");
    return;
  }
  // rid>0 且非本任务: 转入 debug-server 共享 stash(其等待者按 taskid
  // 认领 — 两个消费者(pump/HTTP线程)并发 poll 不丢结果)
  if (rid > 0) debugServerStashLuaResult(rid, rbuf);
}

// 退出前最后一次排水 — 主循环退出检查(帧首/输入后处理)先于 pump
// 执行; worker 侧 fcc.exit()(置 shouldExit)与结果入队是两步, 中间可隔帧
// → 结果来不及打印。退出前同步等待本任务结果 ≤2s 并打印, 之后调用方退出。
static void fccLuaPumpDrainOnExit() {
  if (s_luaCode.empty() || s_luaTaskId <= 0 || s_luaDone) return;
  const double t0 = platformGetTime();
  while (platformGetTime() - t0 < 2.0) {
    char rbuf[65536];
    int64_t rid = plugins().luaPoll(rbuf, sizeof(rbuf));
    if (rid == s_luaTaskId) {
      fccLuaPrintResult(std::string(rbuf));
      s_luaDone = true;
      dbgPrint("[fcc] --lua 结果已退出前排水打印\n");
      return;
    }
    if (rid > 0) debugServerStashLuaResult(rid, rbuf);
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  dbgPrint("[fcc] --lua 排水2s仍无结果(脚本可能仍在执行/挂起)\n");
}

// --run <name> pump: lua扩展注册入口启动(fcc.register_run/fcc.run)
// 结果JSON: {"ok":true}=入口已执行; {"ok":false,"pending":true}=未注册
// (扩展加载中)→1s重试; 60s超时=fccForceExitNow(插件不可用/名字不存在)。
static void fccRunPumpTick(double curTime) {
  if (s_runName.empty() || s_runDone) return;
  if (s_runTaskId <= 0) {
    if (s_runFirstTry == 0) s_runFirstTry = curTime;
    // 1s 重试节流(pending 回落后重投)
    if (curTime - s_runLastTry < 1.0) return;
    s_runLastTry = curTime;
    if (plugins().pluginsScanned()) {
      std::string code = "return fcc.run and fcc.json_encode(fcc.run('"
                         + s_runName + "')) or 'no-run-api'";
      s_runTaskId = plugins().luaExec(code.c_str());
    }
    if (s_runTaskId <= 0 && curTime - s_runFirstTry > 60.0) {
      cliPrint(_("错误: --run %s 无法执行(lua 插件不可用)\n"),
               s_runName.c_str());
      fccForceExitNow(1, 200);
    }
    return;
  }
  char rbuf[65536];
  int64_t rid = plugins().luaPoll(rbuf, sizeof(rbuf));
  if (rid == s_runTaskId) {
    s_runTaskId = 0;   // 允许pending重投
    std::string res(rbuf);
    if (res.find("\"pending\":true") != std::string::npos ||
        res.find("\"pending\": true") != std::string::npos) {
      if (curTime - s_runFirstTry > 60.0) {
        cliPrint(_("错误: --run %s 60s内未注册(fcc.register_run)\n"),
                 s_runName.c_str());
        fccForceExitNow(1, 200);
      }
      return;   // 下个节流窗口重试
    }
    s_runDone = true;
    if (res.find("\"ok\":true") != std::string::npos) {
      cliPrint(_("--run %s 已启动\n"), s_runName.c_str());
    } else {
      cliPrint(_("--run %s 异常: %s\n"), s_runName.c_str(), res.c_str());
    }
    return;
  }
  if (rid > 0) debugServerStashLuaResult(rid, rbuf);
}

// ============================================================================
// GL粒子cache生成核心 — 供 --gen-shader-cache / --gen-gl-shader-cache
// 共用 (安装期生成cache必须运行lua脚本)。
//
// lua脚本会登记: Shader注入(shader.set_inject → cs_physics/vs/fs_particle_mesh
// 注入版源码) + atlas纹理/程序化贴图(particle.set_pixels) + 程序化模型
// (particle.set_mesh)。不跑lua的预热只覆盖非注入版程序与内置贴图 → 安装后
// 首跑现场编译550KB级注入版shader+现场生成贴图 = 粒子特效延迟数秒
// (实证: 旧安装目录gl缓存 physics×2/mesh×2 双hash条目)。
//
// 流程(#2126 全量安装期编译):
//   1. 注入snippet兜底预应用(<root>/particle/inject/*.glsl, 与运行时lua读同
//      批文件提交同内容 → setLuaInject幂等; lua插件缺席环境仍预热注入版)
//   2. 粒子owner路由=job队列: GL调用全部留在本线程(持GL ctx), lua worker
//      线程的粒子rpc(rpcOnOwnerSync/set_mesh)投递至此由pump消费
//   2b. settingsInit加载用户fcc.json — 扩展开关/本地扩展目录与运行期
//      装载集一致(禁用包不编, localDirs的注入不漏)
//   3. 加载插件(mpv显式关闭): lua auto-scripts在扫描线程同步执行 —
//      papers.lua set_inject 先于粒子首编译; applyOnce因粒子未就绪转
//      on_update重试
//   4. initParticleUI(主)+initParticleSystemFS(FS, MEM去重共享) 双系统
//      base编译; 注册"particles"组重建回调(main流程的注册点在gen早退
//      之后, 不注册则解除注入抑制后 pollHotReload 恒空转 — 注入版
//      安装期从未编译=首跑冷编译10s~71s的根因); 4帧+ensure懒加载集
//   5. 静默收敛泵(≤200s): drainJobs+update+pollHotReload+flush, 收敛
//      条件=lua启动脚本完成(fcc_lua_boot_done)+worker空闲+注入代数
//      稳定3s — 覆盖全部扩展(含安装目录既有包)晚到的set_inject
//   5a. 双系统全量warmup(physics懒加载+dispatch JIT入驱动GLCache)
//   5b/5c/5d. 宽限排水+法线槽泵(并入pollHotReload)+终局收敛(晚到注入
//      收尾编译) — 落盘前程序集=最终注入态
//   6. 落盘 atlas/perlin/mesh cache(此时覆盖lua登记数据) + prune孤儿
//
// 返回: 0=成功 | 3=GLSL编译/链接错误(调用方应阻断) | 2=GL/粒子初始化失败
// (容错语义, 运行期按需现编) | 1=glfwInit失败。
// ============================================================================
static int fccGenGLParticleCache(const char* outDir, int argc, char** argv) {
  cliPrint("Building GL shader cache (particles) -> %s\\gl\\\n", outDir);
  double tg0 = platformGetTime();
  if (!glfwInit()) { cliPrint("Error: glfwInit failed\n"); return 1; }
  // GL 卡跟随渲染卡（图形设置指定卡持有显示器时窗口建其上，
  // 使 GL 缓存编译落在与运行期一致的 GPU；无显示器保持默认）
  {
    LONG mx = 0, my = 0;
    if (dx11RenderAdapterMonitorOrigin(&mx, &my)) {
        glfwWindowHint(GLFW_POSITION_X, (int)mx);
        glfwWindowHint(GLFW_POSITION_Y, (int)my);
    }
  }
  glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
  glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 4);
  glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 3);
  glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);
  GLFWwindow* gw = glfwCreateWindow(16, 16, "particle_gl_cache", nullptr, nullptr);
  if (!gw) {
    cliPrint("Error: cannot create GL 4.3 context\n");
    glfwTerminate();
    return 2;
  }
  glfwMakeContextCurrent(gw);
  if (imgl3wInit() != 0) {
    cliPrint("Error: imgl3wInit failed\n");
    glfwMakeContextCurrent(nullptr);
    glfwDestroyWindow(gw);
    glfwTerminate();
    return 2;
  }
  int rv = 2;   // 兜底: 粒子初始化失败(容错, 运行期按需现编)
  std::string glDir = std::string(outDir) + "\\gl";
  glShaderCache::setCacheDir(glDir.c_str());
  glShaderCache::init();
  do {
    // ---- 0. FCC_GEN_NOGL=1 → 跳过GL程序预热(仅生成atlas/mesh/perlin
    //      本地cache + lua数据)。历史动机(#1939, 已过时): 机器级共享GLCache
    //      会被安装期变体驱逐 — #2108起 __GL_SHADER_DISK_CACHE_PATH 指向
    //      <exe>\.cache\glcache 独享目录(4GB), 各目录互不影响。
    //      现仅作诊断开关保留; build.bat 安装期兜底gen已不再设置。
    bool noGL = false;
    if (const char* v = getenv("FCC_GEN_NOGL"))
      if (*v && atoi(v) == 1) noGL = true;
    if (noGL) cliPrint("GL warmup SKIPPED (FCC_GEN_NOGL=1)\n");

    // ---- 1. 注入snippet兜底预应用 ----
    int nInj = shaderMgr::loadInjectSnippets();
    if (nInj > 0)
      cliPrint("Inject snippets pre-applied: %d\n", nInj);
    else
      cliPrint("Inject snippets: none found\n");

    // ---- 2. owner路由=job队列(GL留本线程, pump消费) ----
    static std::mutex s_genJobMtx;
    static std::vector<std::function<void()>> s_genJobs;
    auto drainJobs = []() {
      std::vector<std::function<void()>> take;
      {
        std::lock_guard<std::mutex> lk(s_genJobMtx);
        take.swap(s_genJobs);
      }
      for (auto& j : take) j();
    };
    particles::setParticleOwnerRoute([&](std::function<void()> j) {
      std::lock_guard<std::mutex> lk(s_genJobMtx);
      s_genJobs.push_back(std::move(j));
    });
    particles::enterParticleOwnerThread();   // 本线程=owner: 直调零路由

    // ---- 2b. 加载用户配置(#2126) ----
    // gen 原本早于 main 的 settingsInit → fcc.json 的扩展开关
    // (extension_enabled:*)与本地扩展目录(extensions.localDirs)不生效:
    // 禁用扩展被白编、本地扩展目录的注入被漏编(首跑冷编译)。装载集
    // 必须与运行期一致。I18n 已在 main 早期 init。
    {
      std::string cfgDir = fccExeDir();
      if (!cfgDir.empty()) {
        for (char& c : cfgDir)
          if (c == '/') c = '\\';
        settingsInit(cfgDir);
        cliPrint("User config applied (extension switches + localDirs)\n");
      }
    }

    // ---- 3. 加载插件(lua): auto-scripts同步跑完(set_inject先于首编译) ----
    g_config.mpvPluginEnabled = false;       // gen无需视频后端(免libmpv开销)
    plugins().setCommandLine(argc, argv);
    plugins().load(false);
    {
      int wMs = 0;
      while (!plugins().pluginsScanned() && wMs < 30000) {
        Sleep(10);
        wMs += 10;
        drainJobs();
      }
      cliPrint(plugins().pluginsScanned()
                   ? "Plugins loaded (lua auto-scripts ran)\n"
                   : "WARNING: plugin scan timeout, lua data may be missing\n");
    }

    // ---- 4. 粒子初始化+帧跑(注入版程序编译写缓存) ----
    // gen同款base-first — 抑制注入init编基础版: 基础版=运行期
    // worker启动路径(initParticleUI/A-B哑帧/part2 warmup)实际使用的程序集,
    // gen期暖它(本地gl盘缓存+机器级驱动缓存)保证任意冷缓存机器1秒出鱼;
    // !noGL时帧驱动后解除抑制+强制重建, pump(step5)收组编译注入版(运行期
    // bg换装同款内容寻址键)。noGL保持抑制到底(诊断模式, 不编注入变体集)。
    shaderMgr::setInjectSuppressed(true);
    bool ok = particles::initParticleUI(1280, 720);
    if (!ok || !particles::g_particleSystem) {
      cliPrint("GL shader cache WARNING: particle system init failed\n");
      break;
    }
    // ---- 4b. FS系统base预热(#2126) ----
    // 运行期 part2 会 init FS 系统(独立131072池)并 warmup — gen 从不创建
    // 它 → FS 基础版程序集安装期从未编译, 首跑 part2 冷编译。gen 在抑制期
    // init FS(程序对象与主系统 MEM 去重共享, 增量成本≈0)。
    if (!noGL) {
      if (particles::initParticleSystemFS())
        cliPrint("FS particle system init done (base programs shared via mem-dedup)\n");
      else
        cliPrint("WARNING: FS particle system init failed (runtime will compile on demand)\n");
    }
    // 触发所有 lazy shader (mesh/rain 等): 跑若干帧 update/render
    // (noGL模式跳过 — 帧驱动/ensure都会编译GL程序=驱动缓存污染源)
    particles::g_particleSystem->setScreenSize(1280, 720);
    if (!noGL) {
      for (int f = 0; f < 4; f++) {
        particles::g_particleSystem->update(1.0f / 60.0f);
        particles::g_particleSystem->render(
            particles::g_particleTextures ? particles::g_particleTextures->getTextureHandle() : 0);
      }
      // mesh shader 由 addMeshEmitter 触发; 这里显式调一次 ensure
      particles::g_particleSystem->ensureRainShader();
      // billboard渲染/水波sim程序 — gen场景无对应发射器, render()内
      // 懒加载不会触发, 显式预编译与水波sim预创建。
      particles::g_particleSystem->ensureRenderProgram();
      particles::g_particleSystem->ensureRippleSim();
      // (FS系统的 rain/render/ripple 变体与主系统同源同key, MEM去重共享
      //  — 上述 ensure 已覆盖其源码编译; FS 注入版由 4c 组重建+5a warmup 覆盖)
      // ---- 4c. 注册particles组重建回调(#2126 根因修复) ----
      // main 流程的 registerGroup("particles") 在 gen 早退点之后, gen 里
      // pollHotReload 因组未注册而恒空转 → 解除注入抑制后注入版变体
      // (含全部扩展注入)在安装期从未编译, 首跑冷编译10s~71s。
      // gen线程=GL owner+持ctx, 回调直跑两系统 reloadPrograms(内容寻址,
      // sig-skip 幂等) — 与运行期 legacy-sync 路径(fccParticlesHotReloadImpl)
      // 同构。
      shaderMgr::registerGroup(
          "particles",
          [](void*) {
            unsigned gen0 = shaderMgr::injectGen();
            if (particles::g_particleSystem)
              particles::g_particleSystem->reloadPrograms();
            if (particles::g_particleSystemFS)
              particles::g_particleSystemFS->reloadPrograms();
            shaderMgr::clearInjectDirtyIfUnchanged(gen0);
          },
          nullptr);
      // 注入版补编译 — 解除抑制+标记injectDirty, pump(step5)的
      // pollHotReload收组重建注入版, 5a双系统warmup覆盖FS同源注入集
      // (基础版帧驱动已在上面暖完)。
      shaderMgr::setInjectSuppressed(false);
      shaderMgr::forceInjectRebuild();
    }

    // ---- 5. 静默收敛泵(#2126): 等全部扩展脚本+注入重建完成 ----
    // 旧版以 papers anyCustom(注册变体)为完成代理, 600ms收尾即退 —
    // 排序在 papers 之后的扩展包脚本尚未跑完, 其 set_inject 晚到
    // 永远等不到 → 安装后首跑冷编译该扩展注入变体。
    // 收敛条件: lua启动脚本完成(fcc_lua_boot_done) + worker空闲
    // (fcc_lua_busy) + 注入代数稳定3s; 硬上限200s(25ms×8000)。
    {
      double tQuiet = platformGetTime();
      double tConv0 = tQuiet;
      unsigned lastGen = shaderMgr::injectGen();
      bool bootLogged = false;
      bool dataLogged = false;
      const double tBoot0 = platformGetTime();
      for (int iP = 0; iP < 8000; iP++) {
        drainJobs();
        // 模拟t封顶295(< 5c法线槽泵的300+起点): t节流型扩展逻辑要求
        // 单调前进, 越过300会让5c的t域落在过去 → 法线槽泵空转
        double updT = (double)iP * 0.05;
        if (updT > 295.0) updT = 295.0;
        plugins().update(updT);
        // 组重建(500ms节流) — 注入版编译在本线程同步执行(冷编译可数十秒,
        // 阻塞本循环=正确, 编完继续收敛判定)
        shaderMgr::pollHotReload();
        if (particles::g_particleTextures)
          particles::g_particleTextures->flushPendingUploads();
        bool bootDone = plugins().luaBootDone();
        if (bootDone && !bootLogged) {
          bootLogged = true;
          cliPrint("Lua boot scripts done in %.0f ms (all extension injects submitted)\n",
                   (platformGetTime() - tBoot0) * 1000.0);
        }
        if (!dataLogged) {
          bool anyCustom = false;
          for (int t = 0; t < particles::kMaxParticleTypes; t++) {
            if (particles::ParticleRegistry::instance().hasCustomVariants(t)) {
              anyCustom = true;
              break;
            }
          }
          if (anyCustom) {
            dataLogged = true;
            cliPrint("Lua particle data registered (atlas/mesh caches cover lua data)\n");
          }
        }
        unsigned genNow = shaderMgr::injectGen();
        if (genNow != lastGen) {
          lastGen = genNow;
          tQuiet = platformGetTime();
        } else if (plugins().luaBusy() > 0 || !bootDone) {
          tQuiet = platformGetTime();
        } else if (!dataLogged &&
                   platformGetTime() - tConv0 < 60.0) {
          // papers变体(atlas像素源)未注册 — 额外等(≤60s; 冷编译风暴阻塞
          // 90s期间on_update不驱动, 注册被推迟; 超时放弃由5c/5d兜底)
          tQuiet = platformGetTime();
        }
        // 周期帧驱动(500ms) — 懒加载程序用最终注入态编译(mesh/bb/ripple)
        if (!noGL && (iP % 20) == 19 && particles::g_particleSystem) {
          particles::g_particleSystem->update(1.0f / 60.0f);
          particles::g_particleSystem->render(
              particles::g_particleTextures
                  ? particles::g_particleTextures->getTextureHandle()
                  : 0);
        }
        if (platformGetTime() - tQuiet >= 3.0) break;
        Sleep(25);
      }
      if (!dataLogged)
        cliPrint("WARNING: lua scripts did not register particle data in time\n");
      cliPrint("Convergence pump done in %.0f ms (injectGen=%u)\n",
               (platformGetTime() - tConv0) * 1000.0, lastGen);
    }

    // ---- 5a. 双系统全量warmup(生成cache不得绑定分辨率) ----
    // physics/emit为懒加载(update首dispatch才建); gen期仅跑主系统帧(无发射器
    // 场景FS pass不触发) → 扩展注入版physics/emit(FS同源内容)不在gen cache,
    // pruneOrphans按"本次进程touched"判活把运行期生成的注入版bin当孤儿清掉
    // = 安装后首跑必冷编译(31s)。双系统warmup把全部注入版程序(含FS同源)
    // 在gen期构建+落cache并touch判活 → 运行期glProgramBinary直载(零编译)。
    // 注: 注入内容已分辨率无关(ZD2发射器运行时读/sizeK常数), gen期编译的
    // 字节码与运行期内容寻址键一致 → 跨分辨率命中。(此处init必已成功,
    // 失败路径已break)
    if (!noGL && particles::g_particleSystem) {
      particles::g_particleSystem->warmupCompute();
      cliPrint("Main system full warmup done\n");
    }
    if (!noGL && particles::g_particleSystemFS) {
      particles::g_particleSystemFS->warmupCompute();
      cliPrint("FS system full warmup done (mem-dedup: same-key programs shared)\n");
    }

    // ---- 5b. 宽限排水 ----
    // 泵(step5)退出后本线程不再drainJobs, 但lua worker可能仍有**在途RPC链**
    // (扩展applyOnce重试: mesh_groups解析1~2s间隙 + submitMeshes/set_texture_fbx
    //  多段rpcOnOwnerSync) — job无人消费=lua worker阻塞在fut.get() →
    // plugins().unload()的g_workThread.join()永久等待(Ensure .cache卡死)。
    // 此处不tick plugins().update(不再派发新on_update, watchdog不触发), 只排水
    // +冲刷异步贴图上传, 让在途链自然收尾: 队列静默5s退出, 硬上限45s。
    {
      double quietT0 = platformGetTime();
      double graceT0 = quietT0;
      int drainedTotal = 0;
      for (int iG = 0; iG < 4500; iG++) {
        int nJ = 0;
        {
          std::lock_guard<std::mutex> lk(s_genJobMtx);
          nJ = (int)s_genJobs.size();
        }
        if (nJ > 0) {
          drainJobs();
          drainedTotal += nJ;
          quietT0 = platformGetTime();
        }
        if (particles::g_particleTextures)
          particles::g_particleTextures->flushPendingUploads();
        double now = platformGetTime();
        if (now - quietT0 >= 5.0 || now - graceT0 >= 45.0) break;
        Sleep(10);
      }
      if (drainedTotal > 0)
        cliPrint("Grace drain: %d late lua job(s) consumed\n", drainedTotal);
    }

    // ---- 5c. 法线槽驻场管线驱动 — lua侧buildNormalSlot按
    // on_update的t节流0.15s/变体逐个计算+set_pixels异步上传(36×~40ms);
    // 仅泵~1.2s模拟t(~8槽)不够 → atlas cache会缺法线槽数据,
    // 安装后首跑每进程重算36次Sobel+上传。此处泵模拟t前进(0.25/步×120步
    // =30s模拟域, 覆盖36×0.15s节流+重试余量), 排水+冲刷+周期render推进
    // pending贴图并入atlas CPU缓冲; 步骤6的cache落盘在其后=法线槽一并入cache。
    // #2126: 并入 pollHotReload — 法线槽驱动期晚到的注入也能收组重建编译。
    {
      double nP0 = platformGetTime();
      for (int iN = 0; iN < 120; iN++) {
        drainJobs();
        plugins().update(300.0 + (double)iN * 0.25);
        shaderMgr::pollHotReload();
        if (particles::g_particleTextures)
          particles::g_particleTextures->flushPendingUploads();
        if ((iN % 10) == 9 && !noGL && particles::g_particleSystem) {
          particles::g_particleSystem->update(1.0f / 60.0f);
          particles::g_particleSystem->render(
              particles::g_particleTextures
                  ? particles::g_particleTextures->getTextureHandle()
                  : 0);
        }
        Sleep(25);
      }
      cliPrint("Normal-slot pump done (%.0f ms)\n",
               (platformGetTime() - nP0) * 1000.0);
    }

    // ---- 5d. 终局收敛(#2126): 5b/5c 期间晚到的注入收尾编译 ----
    // 法线槽泵的 on_update 可能触发新 set_inject(注入代数前进), 此处泵到
    // 注入代数+lua队列双静默(2s)或30s上限, 保证落盘前的程序集=最终注入态。
    {
      double tSettle = platformGetTime();
      unsigned lastGen2 = shaderMgr::injectGen();
      for (int iS = 0; iS < 1200; iS++) {
        drainJobs();
        plugins().update(400.0 + (double)iS * 0.05);
        shaderMgr::pollHotReload();
        if (particles::g_particleTextures)
          particles::g_particleTextures->flushPendingUploads();
        unsigned g2 = shaderMgr::injectGen();
        if (g2 != lastGen2 || plugins().luaBusy() > 0) {
          lastGen2 = g2;
          tSettle = platformGetTime();
        }
        if (platformGetTime() - tSettle >= 2.0) break;
        Sleep(25);
      }
    }

    int nSlow = glShaderCache::slowCount();
    cliPrint("GL shader cache done: misses=%d slow=%d (%.0f ms)%s\n",
             glShaderCache::missCount(), nSlow,
             (platformGetTime() - tg0) * 1000.0,
             nSlow > 0 ? "  (slow>0: driver cache was cold this run)" : "");
    // NV 驱动 GLCache 桶状态(诊断基线 — 落盘由驱动在进程退出后异步完成,
    // 安装日志凭此目录前后对比可确认落盘是否发生)
    {
      std::string glc = fccCacheDir();
      if (!glc.empty()) {
        for (char& c : glc)
          if (c == '/') c = '\\';
        std::error_code ecS;
        uintmax_t bytes = 0;
        int files = 0;
        for (auto it = std::filesystem::recursive_directory_iterator(
                 std::filesystem::path(glc + "\\glcache"), ecS);
             it != std::filesystem::recursive_directory_iterator();
             it.increment(ecS)) {
          if (ecS) break;
          std::error_code ecE;
          if (!it->is_regular_file(ecE) || ecE) continue;
          bytes += it->file_size(ecE);
          files++;
        }
        cliPrint("NV GLCache dir: %d file(s), %.1f MB\n", files,
                 (double)bytes / (1024.0 * 1024.0));
      }
    }
    // 增量模式下清理旧hash孤儿缓存（源码变更遗留）
    int pruned = glShaderCache::pruneOrphans();
    if (pruned > 0)
      cliPrint("GL shader cache pruned %d orphan(s)\n", pruned);

    // ---- 6. 落盘全部cache(此时atlas/mesh已含lua登记数据) ----
    if (particles::g_particleTextures) {
      std::string cacheDir = fccCacheDir();
      fccEnsureCacheDir();
      if (!cacheDir.empty()) {
        for (char& c : cacheDir)
          if (c == '/') c = '\\';
        std::string atlasPath = cacheDir + "\\particle_atlas.cache";
        if (particles::saveAtlasCache(atlasPath.c_str()))
          cliPrint("Atlas cache saved -> %s\n", atlasPath.c_str());
        std::string perlinPath = cacheDir + "\\particle_perlin.cache";
        if (particles::g_particleTextures->savePerlinCache(perlinPath.c_str()))
          cliPrint("Perlin cache saved -> %s\n", perlinPath.c_str());
        std::string meshPath = cacheDir + "\\particle_mesh.cache";
        if (particles::saveParticleMeshCache(meshPath.c_str()))
          cliPrint("Mesh cache saved -> %s\n", meshPath.c_str());
      }
    }
    rv = 0;
    // ---- 6b. LKG快照推进(#2126): 真源(include展开)写入last-good ----
    // 安装后首跑 serveLastGood 服役的快照=gen 编译用的同一份源 → init
    // 基础版 hash 一致(NV 驱动缓存热) + disengage 零 dirty(消除首跑
    // "旧快照热显→后台冷编新版"的 70s+ 冷编译路径)。仅全程无错时推进
    // (编译失败保留旧好快照); 返回>0=有文件差异被写入, 0=无变化(常态)。
    if (glShaderCache::errorCount() == 0) {
      int nSnap = shaderMgr::snapshotLastGood();
      if (nSnap > 0)
        cliPrint("Last-good snapshot advanced: %d file(s)\n", nSnap);
    }
  } while (false);

  // ---- 卸载插件(停lua worker线程; 之后粒子UI关闭无rpc进来) ----
  plugins().unload();

  // GLSL编译/链接失败必须暴露 — 退出码3供构建/安装阻断(2=容错, 3=真实GLSL错误)。
  int glErr = glShaderCache::errorCount();
  if (glErr > 0) {
    cliPrint("GL shader cache FAILED: %d program compile/link error(s)\n"
             "last error: %s\n",
             glErr, glShaderCache::lastBuildError());
    rv = 3;
  }
  if (particles::g_particleUI) {
    particles::g_particleUI->shutdown();
    delete particles::g_particleUI;
    particles::g_particleUI = nullptr;
  }
  glfwMakeContextCurrent(nullptr);
  glfwDestroyWindow(gw);
  glfwTerminate();
  return rv;
}

// 卡顿现场快照 (#9705): 主循环帧间隔超2s时枚举本进程全部线程抓RIP+所在
// 模块偏移(仅 GetThreadContext, 无 StackWalk64/符号锁; 跨线程 Suspend 每线程
// 仅数 ms 且 10s 冷却) — 显存紧张/WDDM整理期的"假死卡顿"此前只有帧间隔日志
// 无现场证据(实测 pump=10180ms/pres=3000ms 无法定位持有者)。fcc.exe 内偏移
// 可用 build\Release\fcc.map 事后符号化。跳过主线程(即本检测点自身)。
static void dumpStallThreadSnapshot(double dtMs) {
  static double s_lastDumpT = -100.0;
  double now = platformGetTime();
  if (now - s_lastDumpT < 10.0) return;
  s_lastDumpT = now;
  HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
  if (snap == INVALID_HANDLE_VALUE) return;
  DWORD pid = GetCurrentProcessId();
  DWORD selfTid = GetCurrentThreadId();
  THREADENTRY32 te{};
  te.dwSize = sizeof(te);
  int n = 0;
  dbgPrint("[卡顿现场] dt=%.0fms 全线程RIP快照(主线程=本检测点):\n", dtMs);
  if (Thread32First(snap, &te)) {
    do {
      if (te.th32OwnerProcessID != pid || te.th32ThreadID == selfTid) continue;
      HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT, FALSE,
                            te.th32ThreadID);
      if (!h) continue;
      if (SuspendThread(h) != (DWORD)-1) {
        CONTEXT ctx{};
        ctx.ContextFlags = CONTEXT_CONTROL;
        if (GetThreadContext(h, &ctx)) {
#ifdef _M_X64
          uint64_t rip = (uint64_t)ctx.Rip;
#else
          uint64_t rip = (uint64_t)ctx.Eip;
#endif
          HMODULE hm = nullptr;
          char name[96] = "(heap/stack)";
          if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                     GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                 (LPCWSTR)rip, &hm) &&
              hm) {
            wchar_t wpath[MAX_PATH] = {};
            if (GetModuleFileNameW(hm, wpath, MAX_PATH) > 0) {
              const wchar_t* base = wpath;
              for (const wchar_t* q = wpath; *q; ++q)
                if (*q == L'\\' || *q == L'/') base = q + 1;
              int len = WideCharToMultiByte(CP_UTF8, 0, base, -1, name, 95,
                                            nullptr, nullptr);
              if (len <= 0) snprintf(name, sizeof(name), "?");
            }
            dbgPrint("[卡顿现场]   tid=%lu pri=%ld rip=%s+0x%llx\n",
                     te.th32ThreadID, te.tpBasePri, name,
                     (unsigned long long)(rip - (uint64_t)(uintptr_t)hm));
          } else {
            dbgPrint("[卡顿现场]   tid=%lu pri=%ld rip=0x%llx (%s)\n",
                     te.th32ThreadID, te.tpBasePri, (unsigned long long)rip,
                     name);
          }
          n++;
        }
        ResumeThread(h);
      }
      CloseHandle(h);
      if (n >= 256) break;
    } while (Thread32Next(snap, &te));
  }
  CloseHandle(snap);
  dbgPrint("[卡顿现场] 完成, %d线程\n", n);
}

// ── #9707 看门狗钩子(供 watchdog.cpp 主线程卡死时调用) ──────────────────
// 当前文件: 主线程卡死后不再改写 currentSource, 跨线程读安全
static const char* wdCurrentFile() {
  return g_viewer.currentSource.c_str();
}
static void wdRestartWithFile(const char* fileUtf8) {
  // 重启重开: debugServerRestartProcess(参数=绝对exe+文件); 失败兜底强退
  std::string launch, wd, err;
  std::string args = (fileUtf8 && fileUtf8[0])
                         ? ("\"" + std::string(fileUtf8) + "\"")
                         : std::string();
  if (!debugServerRestartProcess(args, launch, wd, err)) {
    dbgPrint("[watchdog] 重启失败: %s — 强制退出\n", err.c_str());
    TerminateProcess(GetCurrentProcess(), 1);
    return;
  }
  g_viewer.shouldExit = true;
}
static void wdForceExitNow() {
  // 主线程已死, 正常清理路径不可用; 报告已落盘, 直接终止
  TerminateProcess(GetCurrentProcess(), 1);
}
// 看门狗弹窗避让矩形: 非全屏图片模式的图片内容屏幕矩形(badge 锚定同源
// 公式; 视频模式/未加载/图片铺满客户区时返回 false 不避让)
static bool wdAvoidImageRect(RECT& out) {
  if (!g_hwnd || !g_viewer.dimsLoaded || g_viewer.baseW <= 0 ||
      g_viewer.baseH <= 0 || g_viewer.screenW <= 0)
    return false;
  RECT rc;
  GetClientRect(g_hwnd, &rc);
  if (rc.right <= 0 || rc.bottom <= 0) return false;
  const float sc = rc.right / (float)g_viewer.screenW;  // 逻辑→客户像素
  const float cx = (g_viewer.screenW * 0.5f + g_viewer.offsetX) * sc;
  const float cy = (g_viewer.screenH * 0.5f + g_viewer.offsetY) * sc;
  float hw = g_viewer.baseW * g_viewer.scale * 0.5f * sc;
  float hh = g_viewer.baseH * g_viewer.scale * 0.5f * sc;
  if (g_viewer.isRotated90()) std::swap(hw, hh);
  POINT org{0, 0};
  ClientToScreen(g_hwnd, &org);
  out = {(LONG)(org.x + cx - hw), (LONG)(org.y + cy - hh),
         (LONG)(org.x + cx + hw), (LONG)(org.y + cy + hh)};
  // 图片几乎铺满客户区(全屏/最大化贴合)=无避让意义
  return (out.right - out.left) < rc.right * 9 / 10 ||
         (out.bottom - out.top) < rc.bottom * 9 / 10;
}
static int s_wdMainSlot = -1;  // #9707 主线程看门狗槽(beat用)

int main(int argc, char **argv) {
  backward::SignalHandling sh;
  // 注册退出前置钩子 — 所有 fccForceExitNow 退出路径(WM_CLOSE/
  // WM_QUIT/shouldExit检查/错误退出)统一先排干待打印的 --lua 结果
  g_fccPreExitHook = fccLuaPumpDrainOnExit;

  // ---- P6 崩溃捕获（docs/pay.md §4.6）：UEF 后装者生效 → 必须在
  // backward::SignalHandling 之后安装；filter 内零 CRT/零堆/零锁，写失败放弃。
  // 覆盖范围：全部线程的未处理异常（含 CLI 子命令/插件阶段）；
  // 诚实声明：堆损坏 __fastfail 等绕过 SEH 的致命错误无法捕获。----
  crashrep::installFilter();

  s_appArgc = argc;
  s_appArgv = argv;
  g_fccBootT0 = platformGetTime();   // 启动计时基准(诊断/measure消费)
  // 设置 C locale 为 UTF-8，防止 fs::path::string() 等 codecvt 操作
  // 对中文路径抛 "No mapping for the Unicode character" 异常（每帧卡死UI）
  // MSVC 扩展: ".UTF-8" = C locale + code page 65001 (UTF-8)
#ifdef _WIN32
  setlocale(LC_ALL, ".UTF-8");
#endif

#ifdef _WIN32
  // 请求 1ms 系统定时器分辨率。
  // 帧率上限(fpsMode=1, 180fps)依赖 sleep_for 粗等待 + QPC 自旋精补；
  // 不提高定时器分辨率时 sleep 粒度默认 15.6ms（即便其他进程请求过 1ms，
  // 也仅是全局共享值），粗等待阶段会过长 → 自旋阶段不足/失衡。
  // timeBeginPeriod 与 timeEndPeriod 必须配对；进程终止时系统自动回收，
  // fccForceExitNow(TerminateProcess) 路径无需显式恢复。
  timeBeginPeriod(1);
#endif

#ifdef _WIN32
  // fcc专属NVIDIA GLCache目录。
  // source-first架构的粒子GL程序SASS持久化全托付驱动盘缓存, 但
  // GLCache按exe分区~1GB上限且机器级共享(其他GL程序+fcc海量program变体
  // [多program×注入hash×pass模式]互相挤占): 分区写满后新源码hash永远
  // 写不进 → 每次启动对同样源码全量冷编译(cs_physics注入版30s+)。
  // 专属目录独享配额(驱动自LRU管理), 与机器共享池隔离
  // → 改shader/lua只冷编译一次。
  // ⚠必须在任何GL上下文创建(glfwInit)前设置 — 驱动在首个ctx创建时读取。
  {
    fccEnsureCacheDir();
    std::string glc = fccCacheDir();
    if (!glc.empty()) {
      for (char& c : glc)
        if (c == '/') c = '\\';
      glc += "\\glcache";
      std::error_code ecGlc;
      std::filesystem::create_directories(std::filesystem::path(glc), ecGlc);
      _putenv(("__GL_SHADER_DISK_CACHE_PATH=" + glc).c_str());
      // 4GB: 扩展注入变体(gens持续变异+fish/board组合)单会话可写600MB+;
      // 1GB时LRU驱逐稳定变体 → 下次启动冷编译(cs_physics注入版71s实测,
      // #2108: 鱼特效10s~2min延迟+双开忙碌光标的根因)。磁盘充裕(>100GB空闲)。
      _putenv("__GL_SHADER_DISK_CACHE_SIZE=4294967296");
      dbgPrint("[fcc] GLCache专属目录: %s\n", glc.c_str());
    }
  }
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
    srand((unsigned int)(ns & 0xFFFFFFFFu));
  }

  // === D3D11设备异步创建 ===
  // 历史设计曾为"GL worker先拿锁建窗, D3D随后"避免互踢; #9640 起改为
  // D3D先行/GL排队(worker等d3dCreateDone事件), #2131 进一步把启动点
  // 提前到 tStart 后(多语言/配置初始化之前, 见该处注释),
  // 3535/4185两处幂等调用仅兜底。

  // Vectored Exception Handler: 捕获所有线程的崩溃（包括 mpv 内部线程）
  // 在崩溃时立即写入崩溃日志（backward 的 SetUnhandledExceptionFilter
  // 只截获主线程）
  static auto s_vehHandler = [](PEXCEPTION_POINTERS ep) -> LONG {
    DWORD code = ep ? ep->ExceptionRecord->ExceptionCode : 0;
    // 只处理真正的致命异常（忽略 C++ 异常、断点等）
    if (code == 0xE06D7363 ||         // C++ exception — 已有 try-catch
        code == 0x80000003 ||         // breakpoint
        code == 0x406D1388 ||         // SetThreadName (MSVC线程命名，正常行为)
        code == DBG_PRINTEXCEPTION_C || // OutputDebugString
        (code & 0xFFFFFF00u) == 0xE24C4A00u) // LuaJIT LJ_EXCODE(lua
                                             // error()/运行时错误的SEH投递,
                                             // lua_pcall一阶即捕获, 非崩溃)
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

  // 安装 GUI: 以 fcc.exe 映像名拉起, 命中已有 NV GLCache(按进程名分区)。
#ifdef _WIN32
  {
    int child = 0;
    if (selfinst::relaunchGuiAsFccExe(argc, argv, &child))
      fccForceExitNow(child);
  }
#endif

  // CLI i18n: 尽早初始化I18n(系统UI语言检测+自定义翻译加载),
  // 随后若 fcc.json 中保存了用户语言则覆盖 → 所有CLI输出遵循用户选择。
  // GUI模式稍后 settingsInit/I18n::init 会再次设置, 互不影响。
  // FPK 必须先于 I18n 单例构造(initDefaults 读 res/i18n)。
  // --update-orchestrate 在 %TEMP% 副本运行, 禁止扫盘/等缓存。
  {
    bool skipFpk = false;
    for (int i = 1; i < argc; i++) {
      if (!strcmp(argv[i], "--update-orchestrate")) {
        skipFpk = true;
        break;
      }
    }
    if (!skipFpk) fpk::init();
  }
  I18n::instance().init();

  // ---- --i18n-dump <path> 导出运行期完整翻译表后退出 ----
  // (官方 res/i18n/*.json + language.json 用户自定义合并结果; 外置化等价
  // 验证与翻译编辑工具用; 无参数默认输出 i18n_dump.json 到 cwd)
  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "--i18n-dump") != 0) continue;
    const char *out = (i + 1 < argc && argv[i + 1][0] != '-') ? argv[i + 1]
                                                              : "i18n_dump.json";
    bool ok = I18n::instance().dumpAll(out);
    cliPrint(ok ? "i18n dump -> %s\n" : "i18n dump FAILED: %s\n", out);
    fccForceExitNow(ok ? 0 : 1);
  }

#ifdef _WIN32
  // ---- P5 自动更新: --update-orchestrate <plan> stage 编排进程 ----
  // 更新发起进程退出前复制自身到 %TEMP% 并以本参数拉起（见 updater.h 文件头）。
  // 必须极早拦截：stage 以 %TEMP% 副本运行，无插件/shader/i18n 环境，
  // 仅做「等待安装器→校验版本→重启/回滚」纯 Win32 编排，不进任何 UI。
  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "--update-orchestrate") != 0) continue;
    const char* plan = (i + 1 < argc && argv[i + 1][0] != '-') ? argv[i + 1] : nullptr;
    if (!plan) {
      cliPrint("%s", _("错误: --update-orchestrate 需要计划文件路径\n"));
      fccForceExitNow(1);
    }
    fccForceExitNow(upd::runOrchestrator(plan));
  }

  // ---- 自安装: --installer <target> 生成安装程序版 ----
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

  // ---- 自安装: 安装程序版标志(主界面右下角叠加"安装"入口) ----
  // 安装版功能与普通版完全一致: 正常显示 fcc.jpg + 全部
  // 粒子/物理/水波/声浪特效, 仅在主界面右下角多一个"安装"悬浮按钮
  // (renderer.cpp renderFrame 内绘制, 点击进入独立安装向导窗口)。
  // 插件/shader/lua 由尾部文件表提取加载(单 exe 全功能运行)。
  selfinst::g_installerMode = selfinst::isInstallerMode();

  // ---- 自安装: /S 静默安装(兼容旧安装器参数, build.bat install 用) ----
  // 安装程序版: 无 UI 同步安装到 %LOCALAPPDATA%\fcc(默认全选项), 退出码=结果。
  // 处理点在下方 isCli AttachConsole 之后 — 保证静默安装的失败详情
  // (shader编译错误等)经cliPrint输出时console已挂接, build.bat 能看到原因。
  bool g_silentInstallRequested = false;
  if (selfinst::g_installerMode) {
    for (int i = 1; i < argc; i++) {
      if (_stricmp(argv[i], "/S") == 0 || _stricmp(argv[i], "-S") == 0) {
        g_silentInstallRequested = true;
      }
    }
  }

  // 尽早加载配置（CLI i18n 语言）。日志默认关闭：
  // 仅当命令行带 --debug/--log 时启用日志输出；
  // fcc.json 的 debug 字段不再控制日志。
  {
    bool cliLog = false;
    for (int i = 1; i < argc; i++) {
      if (!strcmp(argv[i], "--debug") || !strcmp(argv[i], "--log")) {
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
          !strcmp(argv[i], "--installer") ||  // 生成安装程序(CLI)
          !strcmp(argv[i], "--i18n-dump") ||  // 导出翻译表(CLI)
          !strcmp(argv[i], "--update-orchestrate") ||  // 更新stage编排(CLI)
          !_stricmp(argv[i], "/S") ||         // 静默安装 — 失败详情
          !_stricmp(argv[i], "-S") ||         //   (shader编译错误等)必须打到
                                              //   build.bat 控制台(AttachConsole)
          !strcmp(argv[i], "--log") ||
          !strcmp(argv[i], "--debug") ||
          !strcmp(argv[i], "--lua") ||   // lua脚本执行(打印结果)
          !strcmp(argv[i], "--host")) {  // 远程调试客户端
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
  // ---- /S 静默安装实际执行点(isCli AttachConsole之后) —
  // silentInstall的cliPrint失败详情可正常打到build.bat控制台
  if (g_silentInstallRequested) {
    fccForceExitNow(selfinst::silentInstall());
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
      // ASCII-only CLI diagnostics: these messages flow through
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
    int nSky = dx11sky::precompileShaders();
    int nOcean = dx11ocean::precompileShaders();
    // #2126: 运行期懒编译集也安装期预编 — oceanfft(7个PASS_*宏变体CS)、
    // contour(8 CS, 首次照片编辑才编) — 消除首跑现场 D3DCompile。
    int nFft = dx11oceanfft::precompileShaders();
    int nContour = contourGpu::precompileShaders();
    double ms = (platformGetTime() - t0) * 1000.0;
    // expect: sway 预编译清单 vs+ps+csSwaySolver 共 3 个
    // (dx11_sway.cpp precompileShadersImpl)。
    // 全量 = 14+6+4+3+2+4+2+7+8 = 50 (#2126: render 7→14 含照片编辑器7;
    // sky 3→4 含 ps_mean; 新增 oceanfft 7 + contour 8)。
    const int expect = 14 + 6 + 4 + 3 + 2 + 4 + 2 + 7 + 8;
    int got = nRender + nSoft + nRipple + nSway + nOrn + nSky + nOcean +
              nFft + nContour;
    cliPrint("Done: render %d, softbody %d, ripples %d, sway %d, ornament %d, sky %d, ocean %d, oceanfft %d, contour %d  (total %d/%d, %.0f ms)\n",
             nRender, nSoft, nRipple, nSway, nOrn, nSky, nOcean, nFft,
             nContour, got, expect, ms);

    // GL 端 shader cache (粒子系统) — 统一helper(含运行lua: 注入版
    // 程序 + atlas/mesh登记数据一并预热落盘, 见 fccGenGLParticleCache 注释)
    if (outDir && outDir[0]) {
      int glRv = fccGenGLParticleCache(outDir, argc, argv);
      if (glRv == 3)
        fccGracefulExitNow(3);   // 真实GLSL错误 → 阻断构建/安装
    }
    // 温和退出(ExitProcess): DLL_PROCESS_DETACH 让 NV 驱动把本会话编译的
    // GL 程序 SASS 落盘 GLCache — fccForceExitNow(TerminateProcess) 会让
    // gen 的全部编译成果丢失(实测安装版 glcache 桶 0 字节新增, 首跑全冷)。
    fccGracefulExitNow((got == expect) ? 0 : 2);
  }
#endif

  // --gen-gl-shader-cache [目录]: 仅预编译 GL 端粒子 shader
  // (与 --gen-shader-cache 中的 GL 段等价, 但跳过 HLSL, 用于单独刷新 GL cache;
  //  同样经统一helper运行lua, 保证注入版程序与atlas/mesh登记数据完整)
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
    int glRv = fccGenGLParticleCache(outDir, argc, argv);
    // 退出码: 3=GLSL错误(阻断) | 0=成功 | 10=其它失败(容错)
    // 温和退出 — 同上: NV 驱动 GLCache 落盘依赖 DLL_PROCESS_DETACH。
    fccGracefulExitNow(glRv == 3 ? 3 : (glRv == 0 ? 0 : 10));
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
    std::vector<std::string> regd;  // 本轮实际注册的扩展名(带点), 收尾统一引导
    if (eq) {
      // 选择性注册：解析逗号分隔的扩展名列表
      std::string extList(eq + 1);
      std::string cur;
      for (size_t j = 0; j <= extList.size(); j++) {
        if (j == extList.size() || extList[j] == ',') {
          if (!cur.empty()) {
            std::string ext = (cur[0] != '.') ? ("." + cur) : cur;
            registerOneExtension(exePath, ext);
            regd.push_back(ext);
          }
          cur.clear();
        } else {
          cur += extList[j];
        }
      }
    } else {
      // 全部注册
      for (const auto& ext : getImageExts()) {
        registerOneExtension(exePath, ext);
        regd.push_back(ext);
      }
      for (const auto& ext : getVideoExts()) {
        registerOneExtension(exePath, ext);
        regd.push_back(ext);
      }
      for (const auto& ext : getMusicExts()) {
        registerOneExtension(exePath, ext);
        regd.push_back(ext);
      }
    }
    // Win11 24H2+ hash 不可伪造: 有竞争格式直写注册≠生效, 统一复查权威判定,
    // 有需确认项 → 打开「设置→默认应用」引导(无UI进程: 仅拉起设置页, 无toast)
    guideDefaultAppsForPending(regd);
    cliPrint(_("文件类型关联完成\n"));
    fccForceExitNow(0);
  }

  // 付费卸载事件（fcc_uninstaller RunCmd 触发；无 UI 无输出）：由 pay_core
  // （P2 起 *.cpp.enc 密文入库）写 unl=now、counter++ 并同步三副本后立即退出。
  // 明文侧仅此触发点，不含任何金额/资格语义（docs/pay.md §4.1.3）。
  // 注：声明而非 include pay_core.h —— 明文模块禁止触碰密文模块内部头（§3.1）。
  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "--pay-uninstall-event") != 0)
      continue;
    pay::notifyUninstallEvent();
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
  // 安装器使用: 写 fcc.json 的 association.auto_associate 后退出。
  // --set-auto-associate=0 → 安装时未勾选"关联文件类型": 关闭自动关联并
  // 清 associate_* 标志(首启 ensureFileAssociations 不再补全);
  // =1 → 恢复自动关联。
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
  // --gen-thumb 无头缩略图生成（资源管理器 FccThumb.dll Shell 扩展
  // 的缓存 miss 后端）。位于单实例检查之前 — 生成进程绝不参与实例互杀；
  // settingsInit 由 thumb_gen_cli 内部自行完成。
  {
    int rc = 0;
    if (thumbgen::tryGenThumbCli(argc, argv, &rc)) fccForceExitNow(rc);
  }
#endif

#ifdef _WIN32
  // --thumb-ext-register/--thumb-ext-unregister — UAC 提升副本分发。
  // 注册/注销触发方(安装向导/设置窗口)经 shellThumbExtRegUnreg 以 runas
  // 启动自身副本(UAC 显示本应用), 副本内已提升在此分发后调 regsvr32
  // (无二次 UAC)。位于单实例检查之前(同 --gen-thumb)。
  {
    int rc = 0;
    if (tryThumbExtCli(argc, argv, &rc)) fccForceExitNow(rc);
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


#ifdef _WIN32
  // --debug / --log 是诊断场景，需要独占运行，
  // 不做单实例互杀（避免被驻留实例挡住或把命令行转发给老实例）
  // --host(远程调试客户端)与 --lua(脚本执行)同属诊断场景 —
  // 客户端实例尤其不能误杀正在运行 debug-server 的目标实例
  // 实际 kill 延后到 settingsInit 之后执行（需读取 fcc.json 的
  // "允许多开"配置决定是否跳过；见下方单实例强制块）
  bool diagMode = false;
  {
    for (int i = 1; i < argc; i++) {
      if (!strcmp(argv[i], "--debug") || !strcmp(argv[i], "--log") ||
          !strcmp(argv[i], "--host") || !strcmp(argv[i], "--lua")) {
        diagMode = true; break;
      }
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

  // ==== 远程调试参数预扫(--debug-server / --lua / --host) ====
  // 手动解析并从 argv 移除后再走 argparse — 规避两类歧义:
  //   1) --debug-server [port] 的可选端口值会被位置参数 "path" 误吞;
  //   2) --lua <str> 的代码字符串任意开头, argparse 无法区分。
  // 语法:
  //   --debug-server [port] | --debug-server=port   默认端口 8620
  //   --lua <lua代码字符串|脚本文件路径>
  //   --host <addr[:port]>   与 --lua 配合=把代码发往远程 debug-server 执行
  static int s_dbgSrvPort = 0;        // >0 = 本进程开 debug-server
  // s_luaCode/s_luaIsFile 为文件级(pump/drain 函数共享)
  static std::string s_hostAddr;      // --host 目标(空=本地执行)
  static int s_hostPort = 8620;
  static std::string s_cudaDevicesOverride;  // --cuda-visible-devices(空=用 fcc.json 配置)
  {
    std::vector<std::string> kept;
    for (int i = 0; i < argc; i++) {
      std::string a = argv[i] ? argv[i] : "";
      if (a == "--debug-server") {
        s_dbgSrvPort = 8620;
        if (i + 1 < argc) {  // 可选端口(纯数字才算)
          std::string nx = argv[i + 1] ? argv[i + 1] : "";
          bool num = !nx.empty() && nx.size() <= 5;
          for (char c : nx)
            if (!isdigit((unsigned char)c)) { num = false; break; }
          if (num) { s_dbgSrvPort = atoi(nx.c_str()); i++; }
        }
      } else if (a.rfind("--debug-server=", 0) == 0) {
        s_dbgSrvPort = atoi(a.c_str() + 15);   // "--debug-server=" 恰 15 字符
        if (s_dbgSrvPort <= 0) s_dbgSrvPort = 8620;
      } else if (a == "--lua" && i + 1 < argc) {
        s_luaCode = argv[++i] ? argv[i] : "";
      } else if (a == "--run" && i + 1 < argc) {
        // lua扩展注册的游戏/功能入口(--run <name>)
        s_runName = argv[++i] ? argv[i] : "";
      } else if (a == "--cpu-affinity" && i + 1 < argc) {
        // CPU 选核（预扫层剥离：值格式任意，不进 argparse 注册表）
        cpuaff::setOverride(argv[++i] ? argv[i] : "");
      } else if (a.rfind("--cpu-affinity=", 0) == 0) {
        cpuaff::setOverride(a.c_str() + 15);
      } else if (a == "--cuda-visible-devices" && i + 1 < argc) {
        // CUDA 可见设备（预扫层剥离，同 --cpu-affinity 模式）
        s_cudaDevicesOverride = argv[++i] ? argv[i] : "";
      } else if (a.rfind("--cuda-visible-devices=", 0) == 0) {
        s_cudaDevicesOverride = a.c_str() + 23;   // "--cuda-visible-devices=" 恰 23 字符
      } else if (a == "--host" && i + 1 < argc) {
        std::string hp = argv[++i] ? argv[i] : "";
        size_t colon = hp.rfind(':');
        if (colon != std::string::npos && colon > 0) {
          s_hostAddr = hp.substr(0, colon);
          s_hostPort = atoi(hp.c_str() + colon + 1);
          if (s_hostPort <= 0) s_hostPort = 8620;
        } else {
          s_hostAddr = hp;
        }
      } else if (i > 0) {
        kept.push_back(a);
      } else {
        kept.push_back(a);  // argv[0]
      }
    }
    // 重建 argv(静态存储保活 — utf8Argv 生命周期不可靠)
    static std::vector<std::string> s_keptStrs;
    static std::vector<char *> s_keptArgv;
    s_keptStrs = kept;
    s_keptArgv.clear();
    for (auto &s : s_keptStrs) s_keptArgv.push_back(s.data());
    s_keptArgv.push_back(nullptr);
    argv = s_keptArgv.data();
    argc = (int)s_keptArgv.size() - 1;
  }

  // ---- --host + --lua = 纯客户端模式(无窗口/无GL/无单实例交互) ----
  // POST http://host:port/lua → 打印远程结果 → 退出
  // --lua 文件路径解析助手 — 先按原样(进程cwd)探测; 相对路径未命中
  // 再探测 FCC_CLI_CWD(fcc_cli.exe 透传的调用者cwd — fcc_cli 会把子进程
  // cwd 设为 exe 目录, 丢失用户 shell cwd, 此处还原)。命中则把参数重写为
  // 绝对路径并返回 true; 未命中=false(参数作为 lua 代码字符串执行)。
  auto luaArgResolveFile = [](std::string &code) -> bool {
    fs::path p = utf8ToPath(code);
    std::error_code ec;
    if (!code.empty() && fs::is_regular_file(p, ec)) return true;
    if (code.empty() || p.is_absolute()) return false;
    const char *cliCwd = getenv("FCC_CLI_CWD");
    if (!cliCwd || !*cliCwd) return false;
    std::error_code ec2;
    fs::path alt = fs::path(utf8ToPath(cliCwd)) / p;
    if (!fs::is_regular_file(alt, ec2)) return false;
    code = pathToUtf8(alt);
    return true;
  };
  if (!s_hostAddr.empty()) {
    if (s_luaCode.empty()) {
      cliPrint(_("错误: --host 需要与 --lua 配合使用\n"));
      fccForceExitNow(1);
    }
    // --lua 是文件路径且存在 → 读入; 否则原样作为代码(含调用者cwd解析)
    std::string code = s_luaCode;
    if (luaArgResolveFile(code)) {
      std::ifstream f(utf8ToPath(code).wstring().c_str(), std::ios::binary);
      if (f) {
        code.assign((std::istreambuf_iterator<char>(f)),
                    std::istreambuf_iterator<char>());
        s_luaIsFile = true;
      } else {
        cliPrint(_("错误: 无法读取 lua 文件: %s\n"), code.c_str());
        fccForceExitNow(1);
      }
    }
    std::string resp, err;
    cliPrint("[fcc] 远程执行: http://%s:%d/lua (%zu 字节)\n",
             s_hostAddr.c_str(), s_hostPort, code.size());
    if (!debugServerHttpPost(s_hostAddr, s_hostPort, "/lua", code, 60000,
                             resp, err)) {
      cliPrint(_("错误: 连接 %s:%d 失败: %s\n"), s_hostAddr.c_str(),
               s_hostPort, err.c_str());
      fccForceExitNow(1);
    }
    // 解析 {"ok":bool,"output":str,"error":str?}
    int rc = 0;
    try {
      auto j = nlohmann::json::parse(resp, nullptr, false);
      if (j.is_discarded()) {
        cliPrint("%s\n", resp.c_str());
        rc = 1;
      } else if (j.value("ok", false)) {
        std::string output = j.value("output", "");
        if (!output.empty()) cliPrint("%s", output.c_str());
        if (output.empty() || output.back() != '\n') cliPrint("\n");
      } else {
        cliPrint("%s", j.value("output", "").c_str());
        cliPrint(_("Lua错误: %s\n"), j.value("error", "?").c_str());
        rc = 1;
      }
    } catch (...) {
      cliPrint("%s\n", resp.c_str());
      rc = 1;
    }
    fccForceExitNow(rc);
  }

  // ---- --lua(本地) = 文件路径读入; 否则原样作为代码 ----
  // 文件探测含 FCC_CLI_CWD(调用者cwd)相对路径解析
  if (!s_luaCode.empty()) {
    if (luaArgResolveFile(s_luaCode)) {
      std::ifstream f(utf8ToPath(s_luaCode).wstring().c_str(),
                      std::ios::binary);
      if (f) {
        s_luaCode.assign((std::istreambuf_iterator<char>(f)),
                         std::istreambuf_iterator<char>());
        s_luaIsFile = true;
      } else {
        cliPrint(_("错误: 无法读取 lua 文件: %s\n"), s_luaCode.c_str());
        fccForceExitNow(1);
      }
    }
    dbgPrint("[fcc] --lua 待执行(%s, %zu 字节), 应用启动后经 lua 插件运行\n",
             s_luaIsFile ? "文件" : "代码串", s_luaCode.size());
  }

  // ---- 内建 CLI 子命令分发: convert / resize / rotate ----
  // 语法: fcc convert <in> <out> [--quality N]
  //       fcc resize <in> <out> <WxH|N%|Wx|xH>
  //       fcc rotate <in> <out> <deg> [--bg #RRGGBB]
  // 位置: 在插件子命令(lua等)之前 — 内建词优先; 插件扫描开销也省了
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
  // e.g. "fcc lua script.lua" → lua plugin handles it
  if (plugins().tryCommand(argc, argv)) fccForceExitNow(0);

  // ---- argparse 命令行解析 ----
  argparse::ArgumentParser ap("fcc", "1.0", argparse::default_arguments::none);

  ap.add_argument("path")
      .help("图片路径或目录")
      .nargs('?')
      .default_value(std::string{});

  ap.add_argument("--no-exit").flag().help("不自动退出");
  // 强制允许多开 — 单实例检查整体跳过(不杀已有实例)。
  //   调试/多实例测试场景: fcc_cli透传本参数 → fcc.exe跳过killExistingInstance,
  //   新旧实例并存(端口须显式区分, --debug-server默认8620会撞端口)。
  ap.add_argument("--allow-multi").flag().help("强制允许多开(跳过单实例检查, 不杀已有实例)");
  ap.add_argument("--particle").flag().help("启动时自动打开粒子面板");
  ap.add_argument("--cpu").flag().help(
      "强制 CPU 柔体模拟 (不限帧; 左上角显示 backend/cpuSteps/gpuSteps 证据)");
  ap.add_argument("--always-clothes")
      .flag()
      .help("严格全图布料: 排除视频/音乐/GIF; 布料未就绪禁止显示平面图");
  ap.add_argument("--aq-stress")
      .flag()
      .help("#7817 自适应画质压测: 目标帧率提至240fps驱动全链降级验证");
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
  ap.add_argument("--log")
      .help("开启日志输出（console+文件，同 --debug）")
      .default_value(false)
      .implicit_value(true);
  ap.add_argument("--exit-sec")
      .help("N秒后自动退出（调试用）")
      .scan<'i', int>()
      .default_value(0);
  ap.add_argument("--test-crash")
      .flag()
      .help("崩溃演练: 3个触发点(工作线程/渲染帧/主循环)轮流强制崩溃");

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
  bool noExit = ap.get<bool>("--no-exit");
  g_noExit = noExit;
  // 强制多开标志(单实例检查前消费, 见下方单实例块)
  bool allowMultiCli = ap.get<bool>("--allow-multi");
  int exitSec = ap.get<int>("--exit-sec");
  g_debugExitSec = exitSec; // 调试/自动测试模式: input_handler驻留门旁路(允许后台键盘注入)
  crashrep::setTestCrashEnabled(ap.get<bool>("--test-crash"));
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
  // 弱GPU自适应画质 — 压测模式用不可达目标(240fps)驱动全链降级
  aq::init(0.0, ap.get<bool>("--aq-stress"));

  // ---- 配置已由 settingsInit 从 fcc.json 加载 ----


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

  if (pathArg.empty()) {
    g_viewer.embeddedDisplay = true;
    g_viewer.residentMode = true;
    dbgPrint("[fcc] 无参数启动，显示 res/fcc.jpg\n");
  }

  // ---- 付费体系启动接线（docs/pay.md §8 P2）：参数解析后、UI 前，明文侧仅触发 ----
  // 三副本仲裁/删除期折算/落账重算由密文内核（src/pay/*.cpp.enc）完成；
  // 早于全部窗口创建与渲染循环（此处之后才是 I18n/设置/UI 初始化）。
  pay::init();
  // P4：注册支付通道传输与取消钩子（alipay 当面付 / PayPal Orders；
  // 通道网络仅在 worker 线程执行，凭据/签名逻辑全在密文侧）。
  pay::channel::install();

  // ---- 启动计时 ----
  double tStart = platformGetTime();

  // ---- D3D11设备异步创建·最前置 (#2131 启动提速) ----
  // D3D11CreateDevice 是启动关键路径(驱动级200~800ms, 双峰由驱动状态决定),
  // 越早启动出图越早(实测前置110ms: 总计1020→~910ms)。与配置/I18n/CUDA env
  // 全无关(pickDisplayAdapter只读注册表GPU preference), 可在全部初始化前跑。
  // 线程先于cpuaff::apply创建 → 被其"钉全部现有线程"一并钉住, 与原行为一致。
  // 顺序保证: 粒子GL worker等d3dCreateDone事件后才取GPU锁(#9640 D3D先行),
  // 提前D3D只会更早放行GL; 此处到3535之间无进程退出路径(killExistingInstance
  // 只杀旧不退新), 无浪费设备工作。3535/4185调用幂等跳过。
  // --gen-shader-cache / --gen-gl-shader-cache 不需要 DX11 设备;
  // --screenshot 已在上方独立模式提前退出, 不经过此处。
#ifdef FCC_USE_DX11
  {
    bool skipDeviceEarly = false;
    for (int i = 1; i < argc; i++) {
      if (!strcmp(argv[i], "--gen-shader-cache") ||
          !strcmp(argv[i], "--gen-gl-shader-cache")) { skipDeviceEarly = true; break; }
    }
    if (!skipDeviceEarly)
      dx11CreateDeviceAsync();
  }
#endif

  // ---- 多语言 + 设置初始化（必须尽早执行，mpvPluginEnabled 等配置在此加载） ----
  I18n::instance().init();
  {
    wchar_t exePathBufW[MAX_PATH];
    GetModuleFileNameW(nullptr, exePathBufW, MAX_PATH);
    fs::path exeDirPathW(exePathBufW);
    exeDirPathW = exeDirPathW.parent_path();
    settingsInit(pathToUtf8(exeDirPathW));
  }
  // ---- CPU 选核：settingsInit 之后、worker 线程创建之前。
  // fcc.json display.cpu_affinity 或 --cpu-affinity（预扫已 setOverride，优先）。
  // 钉全部现有线程 + 守护线程接管新线程；worker 数按该集合收缩。----
  cpuaff::apply(g_config.cpuAffinity);
  // ---- CUDA 可见设备：settingsInit 之后、一切 CUDA 上下文创建之前
  // (mpv 装载的解码器探测/插件加载/特效初始化都在后面)。非空值导出为
  // CUDA_VISIBLE_DEVICES，把 fcc 进程内全部 CUDA 消费者(nvdec 硬解、DLSS 等)
  // 固定到指定卡 — 与计算服务(如 Strata 推理)共卡时避免 CUDA 上下文抢 SM。----
  {
    const std::string cvd = s_cudaDevicesOverride.empty() ? g_config.cudaVisibleDevices
                                                          : s_cudaDevicesOverride;
    if (!cvd.empty()) {
      SetEnvironmentVariableA("CUDA_VISIBLE_DEVICES", cvd.c_str());
      dbgPrint("[CUDA设备] CUDA_VISIBLE_DEVICES=%s (%s)\n", cvd.c_str(),
               s_cudaDevicesOverride.empty() ? "fcc.json display.cuda_visible_devices"
                                             : "--cuda-visible-devices");
    }
  }
  // ---- audio域预热(主线程; #2077): XAudio2 首次创建所在线程决定 COM MTA
  // 生命周期 — 若惰性到 RPC/HTTP 线程创建, 该连接线程退出时隐式
  // CoUninitialize 拆 MTA → XAudio2 内部线程随后崩溃(0xC0000005
  // xaudio2_9.dll, 实测 audio.pos 后数秒必崩)。主线程启动即预热并永驻。
  fccaudio::ensure();
  // 应用持久化的特效级别(默认自动; 固定档立即生效)。
  // 必须在 settingsInit 之后 — fxQuality 从 fcc.json 加载。
  dbgPrint("[自适应画质] 启动档位=%d (fx_quality)\n", g_config.fxQuality);
  aq::setMode(g_config.fxQuality);

  // 统一日志: 配置要求始终记录 → 直接开启(%TEMP%\fcc_log.txt)
  if (g_config.debugLogAlways && !logDebugEnabled())
    setDebugEnabled(true);

  // ---- P5 自动更新接线（docs/pay.md §4.5）：settingsInit 之后（读 update
  // 配置与 last_check）、窗口创建之前；worker 延迟 3 分钟首检（mock 5 秒），
  // 全部网络在 worker 线程，失败静默。----
  upd::init();

  // ---- P6 崩溃报告接线（docs/pay.md §4.6）：崩溃标记检测（有则 Toast +
  // 定位关于页反馈区块）/ MAP 符号化 / Env 注册 / 加星检测 worker（+5min 首检
  // 此后每 24h，有 token 才做）/ FCC_CRASH_TEST 与 FCC_CRASH_MOCK_ISSUE 演练钩子。
  // 全部网络在 worker 线程，无网/无 token 全静默。----
  crashrep::startup();

#ifdef _WIN32
  // ---- 单实例强制（在 settingsInit 之后） ----
  // 须在配置加载后：读取"允许多开"(interaction.allow_multi_instance)决定
  // 是否跳过；须在 debug-server 启动/截屏热键注册之前：替换旧实例后
  // 端口/全局热键才能注册成功。
  // 未勾选"允许多开"=严格单实例：保留新的关闭老的 — 连驻留实例一并替换
  // (killResident=true)；壁纸模式/截屏/插件忙碌实例仍受保护不受影响。
  // 勾选"允许多开"：本实例以驻留(速退关)模式启动 → 不杀已有实例（多开）；
  // 本实例速退启动 → 仅替换旧速退实例（速退模式只允许单实例）。
  // 驻留判定与下方 applyResidentMode 启动逻辑一致：音乐始终驻留、
  // 无参数启动(embeddedDisplay)固定驻留、否则由 defaultResidentMode 决定。
  if (diagMode) {
    dbgPrint("[fcc] 诊断模式(--debug/--log/--host/--lua): 跳过单实例检查\n");
  } else if (allowMultiCli) {
    // --allow-multi 强制多开 — fcc_cli代理恒附加本参数,
    //   调试/多实例场景并存(不杀已有实例, 端口须显式区分防8620撞车)
    dbgPrint("[fcc] --allow-multi: 强制跳过单实例检查(多开并存)\n");
  } else {
    bool startupResident = g_viewer.embeddedDisplay ||
                           ImageList::isMusicFile(utf8ToPath(pathArg)) ||
                           !g_config.defaultResidentMode;
    if (g_config.allowMultiInstance && startupResident) {
      dbgPrint("[fcc] 允许多开: 跳过单实例检查(驻留模式启动)\n");
    } else {
      killExistingInstance(!g_config.allowMultiInstance);
    }
  }
#endif

  // ---- --debug-server [port] HTTP 远程调试服务 ----
  // Env 单例在首次访问时注册 config.*(依赖 settingsInit 已加载 fcc.json)。
  fcc::mainThreadInit();  // 标记主线程id(须先于debug-server收rpc请求)
  if (s_dbgSrvPort > 0) {
    Env::instance().debugServerPort = s_dbgSrvPort;
    int got = debugServerStart(s_dbgSrvPort);
    if (got > 0) {
      Env::instance().debugServerPort = got;
      cliPrint("[fcc] debug-server: http://127.0.0.1:%d "
               "(/health /env /lua /rpc)\n", got);
    } else {
      cliPrint(_("错误: debug-server 启动失败(端口 %d 可能被占用)\n"),
               s_dbgSrvPort);
    }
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

  if (pathArg.empty() || pathArg == "embedded://fcc.jpg" || pathArg == "__embedded__") {
    g_viewer.embeddedDisplay = true;
    g_viewer.residentMode = true;
    pathArg = fpk::factoryImagePath();
    dbgPrint("[fcc] 显示 %s\n", pathArg.c_str());
  }

  // ---- MPV插件可用性检查（用于决定视频是否进入图片列表） ----
  bool mpvPluginAvailable = false;
  if (g_config.mpvPluginEnabled) {
    // 安装程序版: fcc_mpv_plugin.dll 在 exe 尾部文件表中(插件扫描时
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
    // 如果输入是视频文件且MPV不可用，给出明确提示
    if (!mpvPluginAvailable && (ImageList::isVideoFile(utf8ToPath(pathArg)) ||
                                ImageList::isMusicFile(utf8ToPath(pathArg))))
      cliPrint(_("MPV插件不可用 (fcc_mpv_plugin.dll)，无法播放媒体: %s\n"),
               pathArg.c_str());
    else if (alwaysClothesCli)
      cliPrint(_("错误: --always-clothes 未找到可做全图布料的静止图 "
                "(已排除视频/音乐/GIF): %s\n"),
               pathArg.c_str());
    else if (!s_luaCode.empty()) {
      // --lua 模式图片列表为空(路径无效/目录无图) → 回退内嵌图
      // 继续执行 lua(与无图启动一致, 显示 fcc.jpg), 不再静默退出
      cliPrint(_("[fcc] 未找到图片: %s — 回退内嵌图继续执行 --lua\n"),
               pathArg.c_str());
      g_viewer.embeddedDisplay = true;
      pathArg = fpk::factoryImagePath();
      g_viewer.images.buildSingle(utf8ToPath(pathArg));
    } else {
      dbgPrint("未找到图片\n");
      fccForceExitNow(1);
    }
  }
  dbgPrint("[fcc] 输入=%s 索引=%d 来源=%s\n", pathArg.c_str(),
           g_viewer.images.currentIndex(),
           g_viewer.images.empty()
               ? "(无图)"
               : g_viewer.images.source(g_viewer.images.currentIndex()).c_str());
  dbgPrint("[启动] 首图就绪: %.0fms (列表后台扫描中, 当前 %zu 项)\n",
           (tDirEnd - tDirStart) * 1000, g_viewer.images.size());

  // ---- 获取屏幕尺寸 (粒子簇需要fbW/fbH且需在sidecar解析前kick) ----
  int fbW = GetSystemMetrics(SM_CXSCREEN);
  int fbH = GetSystemMetrics(SM_CYSCREEN);
  g_viewer.screenW = (float)fbW;
  g_viewer.screenH = (float)fbH;

  // ---- 粒子系统：全程异步（后台 GL 初始化；主线程分帧收尾 DX/设置）----
  // 禁止在 Present 前/同帧同步 init（会卡 100ms+）。ImGui 面板仅主线程。
  // static — captureless lambda(热重载注册/worker访问)要求
  static GLFWwindow* glParticleCtx = nullptr;
  static bool s_particleInitDone = false;
  static ParticleDxInterop s_particleInterop;
  static uint32_t s_particleTex = 0;
  static int s_particleTexW = 0, s_particleTexH = 0;
  static bool s_particleTexIsStreaming = false;
  // #9888 水下层纹理 (海洋折射源 t5): MRT attachment1 像素上传;
  // 生命周期跟随 s_particleTex (rendered=false 时一并销毁)
  static uint32_t s_fishTex = 0;
  static int s_fishTexW = 0, s_fishTexH = 0;
  // 全屏粒子流式纹理 — 主线程consume上传(dx11UpdateTexture)后经
  // DComp合成交换链GPU呈现(dx11FsOverlayEnsure/Present), 零CPU拉伸零UPLW
  static uint32_t s_fsParticleTex = 0;
  static int s_fsParticleTexW = 0, s_fsParticleTexH = 0;
  // DComp overlay创建失败(无DComp环境)→永久停用, 防每帧刷错误日志
  static bool s_fsOvlDead = false;
  // 0=idle 1=running 2=gl_ready 3=failed
  static std::atomic<int> s_partAsync{0};
  static std::atomic<bool> s_partWantPanel{false};
  static std::atomic<bool> s_partWantWater{false};
  static GLFWwindow* s_partAsyncCtx = nullptr;
  static int s_partAsyncFbW = 0, s_partAsyncFbH = 0;
  // 主线程收尾: 1=apply 2=interop 3=water/warmUp 4=done
  static int s_partFinishStage = 0;
  // ===== 粒子GL专用线程 =====
  // 驱动specialization账是per-thread的(worker代付无效, 主线程首次
  // dispatch phys仍付2.07s), 主线程永不碰粒子GL。本线程接管粒子
  // 全部GL工作(初始化收尾+每帧update/render), 主线程只做DX纹理消费+合成。
  // auto-test/test-all/FCC_FISHSCENE等诊断模式→legacy主线程路径(见kick)。
  static bool s_pwMode = false;          // worker模式(首次kick时裁定)
  static bool s_pwModeDecided = false;
  static std::mutex s_pwMtx;
  static std::condition_variable s_pwCv;
  static bool s_pwStop = false;
  static bool s_pwFrameValid = false;    // 有待处理帧参数
  static std::atomic<bool> s_pwReady{false};  // worker收尾链完成(替代stage>=4)
  static std::atomic<bool> s_pwFinishPosted{false};  // worker自执行收尾前置位(atomic防pump双投递)
  static std::atomic<bool> s_sidecarReady{false};    // setCurrentImage后置位(worker part1等待侧车解析)
  struct PwFrameParams { float dt = 0; int w = 0, h = 0; };
  static PwFrameParams s_pwFrame;
  // fsRendered/fsW/fsH=全屏粒子第二RT产出 (与图片RT独立 —
  // 全屏slot单独全屏显示, 走默认PBO→DX11流纹理合成管线+鼠标穿透)
  struct PwResult {
    bool rendered = false; bool usedInterop = false; int w = 0, h = 0;
    bool fsRendered = false; int fsW = 0, fsH = 0;
    bool fishRendered = false;   // #9888 水下层有效 (MRT attachment1)
  };
  static PwResult s_pwResult;            // worker最新帧产出(主线程消费)
  static uint64_t s_pwResultSeq = 0;     // worker完成序号
  static uint64_t s_pwConsumedSeq = 0;   // 主线程已消费序号
  // #9882 节律诊断(FCC_PARTDBG): worker产出/主线程消费/投递延迟计数(每秒打印)
  static std::atomic<int> s_pwStatProduced{0};
  static std::atomic<int> s_pwStatConsumed{0};
  static std::atomic<int> s_pwStatDeferred{0};
  static std::vector<std::function<void()>> s_pwJobs;  // 一次性GL任务队列
  static uint8_t* s_pwPx = nullptr;      // PBO路径共享像素buffer(worker写/主读)
  static int s_pwPxSize = 0;
  static uint8_t* s_fishPwPx = nullptr;  // #9888 水下层像素buffer(worker写/主读)
  static int s_fishPwPxSize = 0;
  // #9888 海洋折射分层: 主线程每帧更新 (worker GL核心读取; 标量宽松一致)
  static bool s_oceanSplit = false;
  // 对齐参数 a=(enable,camH,k,0) b=(horizonV,fovV,aspect,waveH)
  //   d=(风向x,风向z,峰波相速m/s,0): 主线程合成段写 / worker setOceanAlign读
  //   (值平缓, 撕裂帧无感)
  static float s_oceanAlignParams[12] = {};
  // #10077 昼夜/天气光照色 (weather::state().partLight 快照): 天气帧推进段写 /
  //   worker GL核心 setWeatherLight读 (主+FS双粒子系统; 值平缓同oceanAlign模式)
  static float s_weatherLight[3] = {1.0f, 1.0f, 1.0f};
  static uint8_t* s_fsPwPx = nullptr;    // 全屏粒子RT像素buffer(worker写/主读)
  static int s_fsPwPxSize = 0;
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
  // 粒子系统就绪判定(worker模式=s_pwReady; legacy=stage>=4)
  auto particlesReadyFlag = [&]() {
    return s_pwMode ? s_pwReady.load() : s_partFinishStage >= 4;
  };
  // 粒子热重载访问器 (文件级桥接; registerGroup 需无捕获函数指针)
  struct ParticleHotReloadAccess {
    GLFWwindow** ctx; bool* initDone; int* finishStage;
  };
  static ParticleHotReloadAccess s_partAccess{&glParticleCtx, &s_particleInitDone, &s_partFinishStage};
  static auto fccParticlesHotReloadImpl = []() -> int {
    // worker模式 → reloadPrograms(GL)投递到owner线程;
    // legacy → 主线程MakeCurrent直跑 (guarded by callers)
    // 早退路径不消费 injectDirty(pollHotReload为延迟清除)
    // — 未就绪窗口期提交的注入保留 dirty 下轮重试;
    // 实际执行 reloadPrograms 后 clearInjectDirtyIfUnchanged 对账清除。
    // 返回1=已投递/执行, 0=未就绪早退(热重载中心不发假"已重载"toast)
    if (s_pwMode) {
      if (!glParticleCtx || !s_particleInitDone || !s_pwReady.load())
        return 0;
      if (!particles::g_particleSystem) return 0;
      unsigned gen = shaderMgr::injectGen();
      dbgPrint("[particles] 热重载投递owner (via=legacy-pw)\n");
      pwPostJob([gen] {                    // 按值捕获 — [&]引用捕获在
        particles::g_particleSystem->reloadPrograms();  // 异步job执行时已悬垂
        if (particles::g_particleSystemFS)              // FS系统同源热重载
          particles::g_particleSystemFS->reloadPrograms();
        shaderMgr::clearInjectDirtyIfUnchanged(gen);
      });
      return 1;
    }
    if (!*s_partAccess.ctx || !*s_partAccess.initDone ||
        *s_partAccess.finishStage < 4)
      return 0;
    if (!particles::g_particleSystem) return 0;
    unsigned gen = shaderMgr::injectGen();
    dbgPrint("[particles] 热重载主线程直跑 (via=legacy-sync)\n");
    glfwMakeContextCurrent(*s_partAccess.ctx);
    particles::g_particleSystem->reloadPrograms();
    if (particles::g_particleSystemFS)          // FS系统同源热重载
      particles::g_particleSystemFS->reloadPrograms();
    glfwMakeContextCurrent(nullptr);
    shaderMgr::clearInjectDirtyIfUnchanged(gen);
    return 1;
  };

  // ---- 粒子帧GL核心 — worker线程与legacy主线程共用 ----
  // 只含GL调用+interop mutex内的DX拷贝(必须持NV mutex, 见原注释); 其余DX
  // 纹理管理(PBO上传/销毁/退休)在主线程consumeParticleGLResult。
  // 注意: 冗余wglMakeCurrent会强制冲刷pending队列(耗时可达1.9s), 已current则跳过。
  static bool s_particleUseInteropFlip = false;
  auto runParticleGLCore = [&](int particleW, int particleH,
                               float particleDt) -> PwResult {
    PwResult r;
    r.w = particleW;
    r.h = particleH;
    // 首次调用分段计时(一次性) — 定位A哑帧耗时构成
    // (update/render均<50ms, 慢点在FS pass/主pass/收尾其中之一)
    static bool s_coreTimed = false;
    const bool coreTimed = !s_coreTimed;
    auto coreT0 = platformGetTime();
    auto coreTag = [&](const char* tag) {
      if (coreTimed)
        dbgPrint("[coreT] %s %.0fms (%dx%d)\n", tag,
                 (platformGetTime() - coreT0) * 1000.0, particleW, particleH);
    };
    if (glfwGetCurrentContext() != glParticleCtx)
      glfwMakeContextCurrent(glParticleCtx);
    // 世界屏幕尺寸=显示空间(粒子世界坐标域) — uCollision/mask采样
    // 消费; 与RT尺寸(图片AABB量化)分离(RT泄漏进物理=4K鱼速缩到27%)。
    if (particles::g_particleSystem && g_dx11.width > 0 && g_dx11.height > 0)
      particles::g_particleSystem->setWorldScreenSize(g_dx11.width, g_dx11.height);
    // #9888 海洋3D对齐注入: 主线程语义参数 + RT域→图片UV仿射
    // (粒子RT=图片AABB 1:1 → iuv.x=0.5+pos.x/Wrt, iuv.y=0.5-pos.y/Hrt)
    if (particles::g_particleSystem) {
      float c[4] = { 1.0f / (std::max)(particleW, 1),
                     -1.0f / (std::max)(particleH, 1), 0.5f, 0.5f };
      particles::g_particleSystem->setOceanAlign(&s_oceanAlignParams[0],
                                                 &s_oceanAlignParams[4], c,
                                                 &s_oceanAlignParams[8]);
      // #10077 昼夜/天气光照: 主+FS 双粒子系统受光通道相乘
      // (天空线框存在时 weather 派生, 无=恒等 — 见 weather frameUpdate)
      particles::g_particleSystem->setWeatherLight(
          s_weatherLight[0], s_weatherLight[1], s_weatherLight[2]);
      if (particles::g_particleSystemFS)
        particles::g_particleSystemFS->setWeatherLight(
            s_weatherLight[0], s_weatherLight[1], s_weatherLight[2]);
    }
    static bool s_fboFuncsInitCore = false;
    if (!s_fboFuncsInitCore) {
      initFBOFuncs();
      s_fboFuncsInitCore = true;
    }

    // GL水波折射桥 — (1)一次性注册DX落点转发钩子(内部mutex线程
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

    // FS全屏粒子pass 解耦于粒子面板开关(isActive) — 脚本/RPC 注册的
    // FS 发射器(extensions 注册的FS发射器)必须自行上屏: 面板未开时
    // isActive()=false。主系统pass 仍严格由 isActive 门控; FS pass 由
    // hasFsEmitters() 门控(含"FS系统有活跃发射器"与"面板slot组含FS id"
    // 两种来源)。
    const bool partVideoBlocked = (g_viewer.isVideo || g_viewer.isAnimatedGif);
    // hasMainEmitters: 主系统RPC直加发射器(lua扩展/脚本路径, 面板未开时
    // isActive()=false)同样触发主系统pass — 与FS pass的hasFsEmitters对称
    const bool mainPassOn =
        !partVideoBlocked && (particles::g_particleUI->isActive() ||
                              particles::g_particleUI->hasMainEmitters());
    const bool fsPassOn =
        !partVideoBlocked && particles::g_particleUI->hasFsEmitters();
    if (fsPassOn || mainPassOn) {
      // ===== 全屏粒子pass — 先于图片RT渲染(不同FBO, 顺序无关) =====
      // 发射位置=全屏(5)的slot的粒子在独立全屏RT渲染(物理域=RT px, 独立FS粒子
      // 系统), PBO回读(预乘RGBA)后由主线程consume上传流式纹理+DComp合成交换链
      // GPU呈现(1:1像素); 哑帧
      // (16x16 JIT预热)跳过。无FS emitter时函数内部早退(仍消费pendingKillAllFs_
      // 清残留粒子 — 模式切走后FS发射器已删但存量粒子需清场)。
      if (g_dx11.width > 16 && g_dx11.height > 16) {
        int fsw = g_dx11.width, fsh = g_dx11.height;
        r.fsW = fsw;
        r.fsH = fsh;
        int fsNeed = fsw * fsh * 4;
        if (fsNeed > s_fsPwPxSize) {
          delete[] s_fsPwPx;
          s_fsPwPx = new uint8_t[fsNeed];
          s_fsPwPxSize = fsNeed;
        }
        r.fsRendered = particles::g_particleUI->renderFsToPixels(
            s_fsPwPx, fsw, fsh, particleDt, g_dx11.width, g_dx11.height);
        coreTag("fs-pass");
        if (r.fsRendered)
            fsFramePublish(s_fsPwPx, fsw, fsh);  // FS层快照发布
      }

      // 仅FS pass (面板未开) → 主系统pass整段跳过, 与整块早退同语义
      // (r.rendered=false 原样返回; 主系统粒子/水面波等零影响)
      if (!mainPassOn) return r;

      // ---- 零拷贝路径 (仅legacy; interop的NV mutex/GL lock与主线程DXGI
      // Present并发会驱动级死锁(t=10s冻结于present段),
      // worker模式强制PBO: 无interop/无共享DX纹理/worker零D3D调用) ----
      // #9888 海洋分层例外: interop FBO单附件无法承载MRT水下层 → 分层
      // 帧强制走PBO (worker模式本就恒PBO, 仅legacy+海洋受影响)
      if (!s_pwMode && !s_oceanSplit &&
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
        // #9888 海洋分层: 水下层像素buffer (MRT attachment1)
        uint8_t* fishPx = nullptr;
        if (s_oceanSplit) {
          if (need > s_fishPwPxSize) {
            delete[] s_fishPwPx;
            s_fishPwPx = new uint8_t[need];
            s_fishPwPxSize = need;
          }
          fishPx = s_fishPwPx;
        }
        coreTag("pre-mainpass");
        r.rendered = particles::g_particleUI->renderToPixels(
            s_pwPx, particleW, particleH, particleDt, fishPx);
        r.fishRendered = r.rendered && fishPx != nullptr;
        coreTag("main-pass");
        // 像素写入完成后由主线程consume消费(互斥由doneSeq先后序保证:
        // 主线程consume严格先于下一次post, worker此点空闲)
        if (r.rendered) {
          typedef void (*PFN_GLFLUSH)(void);
          static PFN_GLFLUSH pFlush =
              (PFN_GLFLUSH)glfwGetProcAddress("glFlush");
          if (pFlush) pFlush();
          coreTag("glFlush");
          s_coreTimed = true;
          return r;
        }
      }
    }
    coreTag("core-end");
    s_coreTimed = true;
    return r;   // rendered=false
  };

  // ---- 主线程消费worker/legacy帧产出 ----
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
      // #9888 水下层: 同款streaming纹理 (鱼层像素=渲染worker写出)
      if (r.fishRendered && s_fishPwPx) {
        if (s_fishTex && (s_fishTexW != r.w || s_fishTexH != r.h)) {
          dx11DestroyTexture(s_fishTex);
          s_fishTex = 0;
        }
        if (!s_fishTex) {
          s_fishTex = dx11CreateStreamingTexture(r.w, r.h);
          s_fishTexW = r.w;
          s_fishTexH = r.h;
        }
        if (s_fishTex)
          dx11UpdateTexture(s_fishTex, s_fishPwPx, r.w, r.h);
      } else if (s_fishTex) {
        // 分层关闭/鱼层无产出: 清除 (防旧鱼残影滞留折射)
        dx11DestroyTexture(s_fishTex);
        s_fishTex = 0;
        s_fishTexW = s_fishTexH = 0;
      }
    } else {
      // 未渲染帧: 保帧(#9400自动消除UI闪烁修复) — 粒子层仍有内容
      // (发射器在场或有活粒子)时保留上帧纹理继续合成, 单帧渲染跳过
      // 不再整层闪黑; 层确已死亡才销毁(防死帧残留)。interop纹理所有权
      // 在worker, 只清指针不销毁。
      const bool layerAlive =
          particles::g_particleUI &&
          particles::g_particleUI->hasMainEmitters();
      if (s_particleTex == s_particleInterop.dxTexId) {
        s_particleTex = 0;
      } else if (s_particleTex && !layerAlive) {
        dx11DestroyTexture(s_particleTex);
        s_particleTex = 0;
        s_particleTexW = 0;
        s_particleTexH = 0;
      } else if (s_particleTex && logDebugEnabled()) {
        static int s_keepLogged = 0;
        if (s_keepLogged++ < 8)
          dbgPrint("[particle_path] rendered=false保帧(layerAlive=%d %dx%d)\n",
                   (int)layerAlive, s_particleTexW, s_particleTexH);
      }
      // #9888 水下层跟主层同生命周期: 层死亡销毁 (防死帧鱼残影滞留折射)
      if (s_fishTex && !layerAlive) {
        dx11DestroyTexture(s_fishTex);
        s_fishTex = 0;
        s_fishTexW = s_fishTexH = 0;
      }
    }
    // ===== 全屏粒子第二RT呈现 — DComp合成交换链 =====
    // FS像素(预乘RGBA, RT=窗口1:1)上传流式纹理 → 全穿透overlay窗口上的
    // CreateSwapChainForComposition(PREMULTIPLIED) GPU呈现; 合成走DWM
    // GPU零CPU拉伸。overlay整窗WS_EX_TRANSPARENT穿透, 鼠标交互走
    // GetCursorPos全局轮询不受影响。
    if (!s_fsOvlDead && r.fsRendered && r.fsW > 0 && r.fsH > 0 && s_fsPwPx) {
      if (s_fsParticleTex &&
          (s_fsParticleTexW != r.fsW || s_fsParticleTexH != r.fsH)) {
        dx11DestroyTexture(s_fsParticleTex);
        s_fsParticleTex = 0;
      }
      if (!s_fsParticleTex) {
        s_fsParticleTex = dx11CreateStreamingTexture(r.fsW, r.fsH);
        s_fsParticleTexW = r.fsW;
        s_fsParticleTexH = r.fsH;
      }
      if (s_fsParticleTex)
        dx11UpdateTexture(s_fsParticleTex, s_fsPwPx, r.fsW, r.fsH);
      HWND ovl = platformFsOverlayAcquire(); // 壁纸模式/创建失败→nullptr(已隐藏)
      if (ovl) {
        if (!dx11FsOverlayEnsure(ovl, g_dx11.width, g_dx11.height)) {
          // DComp交换链/target创建失败=环境不支持(VM兼容模式等) → 永久停用
          s_fsOvlDead = true;
          platformFsOverlayHide();
          dbgPrint("[fcc] FS overlay DComp不可用, 全屏粒子overlay停用\n");
        } else {
          dx11FsOverlayPresent(s_fsParticleTex, g_dx11.width, g_dx11.height);
        }
      }
    } else {
      // FS未渲染/停用: 清纹理+隐藏overlay (无内容零合成开销)
      if (s_fsParticleTex) {
        dx11DestroyTexture(s_fsParticleTex);
        s_fsParticleTex = 0;
      }
      s_fsParticleTexW = 0;
      s_fsParticleTexH = 0;
      // 隐藏前把overlay交换链替换为全透明帧 — SW_HIDE
      // 不清除DComp visual最后呈现帧, 重显(SW_SHOWNA)时DWM先合成旧帧=
      // 闪现上次全屏粒子; 清空后重显瞬间零残留(幂等早退, 停用期零开销)
      dx11FsOverlayClearPresent();
      platformFsOverlayHide();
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

  // base-first注入抑制RAII — 粒子init线程专用: engage后getSource
  // 按无注入拼接(基础版程序指纹恒定, 驱动GLCache恒热); release解除+强制
  // 注入版重建(由热重载后台线程补编译adopt)。析构兜底所有失败早退路径
  // (抑制残留=本进程注入永久失效)。
  struct InjectSuppressGuard {
    bool active = false;
    void engage() {
      shaderMgr::setInjectSuppressed(true);
      active = true;
    }
    void release() {
      if (!active) return;
      active = false;
      shaderMgr::setInjectSuppressed(false);
      shaderMgr::forceInjectRebuild();
    }
    void disarm() { active = false; }
    ~InjectSuppressGuard() { release(); }
  };

  auto kickParticleInitAsync = [&](bool openPanel, bool wantWater) {
    // GL上下文创建失败(如Hyper-V VM无OpenGL ICD)后进程内缓存,
    // 不无限重试 — 否则带出厂水面曲线的图(fcc.jpg内嵌元数据)每帧
    // 重新 glfwCreateWindow 失败, 日志刷屏且浪费主线程时间。
    static bool s_glCtxFailed = false;
    // 快速渲染模式(无GPU/VM) — 粒子系统直接禁用(建了也跑不动,
    // 且GL在无ICD环境必然失败)。DX11水波依赖粒子系统, shouldRun 自动false。
    if (s_glCtxFailed || g_fastRenderMode) {
      glWindowPhaseMarkDone();  // #9640: 粒子禁用 — 无窗口创建, 放行预读
      return;
    }
    if (s_particleInitDone && particles::g_particleUI) {
      glWindowPhaseMarkDone();  // #9640: 已初始化(窗口早已建完) — 放行预读
      if (openPanel) s_partWantPanel.store(true);
      if (wantWater) s_partWantWater.store(true);
      if (particlesReadyFlag()) {
        if (wantWater && particles::g_particleUI)
          particles::g_particleUI->ensureWaterRippleParticle();  // 自动路由owner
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
    // #9621: 启动媒体判定快照(按值捕获进worker) — 启动即视频时粒子GL
    // 让路视频首帧(见worker内让路块注释); isVideoFile纯视频容器表,
    // 图片/音乐/GIF恒false → 零等待零改变。
    bool bootVideo = false;
    if (!g_viewer.images.empty()) {
      bootVideo = ImageList::isVideoFile(
          g_viewer.images.entry(g_viewer.images.currentIndex()).path);
    }
    // ===== 模式裁定 (一次性) =====
    // worker模式=粒子全部GL搬专用线程(主线程零GL);
    // 诊断/自动测试模式保持legacy主线程路径(CI时序稳定, 诊断自带MakeCurrent)。
    if (!s_pwModeDecided) {
      s_pwModeDecided = true;
      bool envDiag = false;
      for (const char* e : {"FCC_FISHSCENE", "FCC_FISHDRIFT", "FCC_FISHSIZE"}) {
        if (const char* v = getenv(e))
          if (*v && atoi(v) > 0) envDiag = true;
      }
      s_pwMode = !envDiag && !g_fastRenderMode;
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
      // ===== worker线程自建GLFW窗口 + 全链自执行 =====
      // 本worker永不退出(常驻帧循环, 进程退出走TerminateProcess), HWND/GL ctx
      // 不因线程退出而失效; 主线程零GL/零建窗(建窗~40ms在worker与主线程
      // 启动并行, 不阻塞主线程出图路径)。
      // #9640: D3D设备创建先于worker线程启动 — 进程内D3D先行/GL排队
      // 其后(worker内等d3dCreateDone再取GPU锁), 消除D3D与GL创建在NV驱动全局
      // 锁上的同进程互踢交错(实测互踢: DX11 1.3-2.1s随机+CreateWindow 1.2-2.7s,
      // AI推理负载下放大到十几秒+桌面忙碌光标)。出图链只等D3D, 不被GL拖累。
      // (#2131 已把首启点提前到main入口tStart后, 此处幂等跳过, 仅兜底;
      //  --gen-shader-cache等skip场景 worker侧15s事件超时照跑, 有界)
      dx11CreateDeviceAsync();
      std::thread([&, bootVideo]() {
        // #2108: 启动关键链提权 — 本线程的GPU初始化(glfwInit驱动wgl探测/
        // ctx创建)+A/B哑帧在编译风暴(多python/cl满载)下按默认继承优先级
        // 被调度饿死(实测无并行fcc时glfwInit >20s未返回 → 鱼十几秒不出)。
        // 风主#9621b: 启动即视频时降为NORMAL — 视频模式不需要粒子特效,
        // 粒子链CPU让位视频软解(dav1d多线程)与mpv缓冲建立。
        SetThreadPriority(GetCurrentThread(), bootVideo
                                              ? THREAD_PRIORITY_NORMAL
                                              : THREAD_PRIORITY_ABOVE_NORMAL);
        double t0 = platformGetTime();
        auto zms = [&]() {
          return (platformGetTime() - g_fccBootT0) * 1000.0;   // 绝对启动时刻
        };
        particles::enterParticleOwnerThread();
        // base-first: init期抑制注入 — initParticleUI编基础版
        // (指纹恒定不随lua注入内容漂移, 驱动GLCache恒热), lua注入冷编译
        // (5~10s/程序, 改注入后全key失效)移到part2完成后的热重载后台线程。
        InjectSuppressGuard isup;
        isup.engage();
        double wg0 = platformGetTime();
        // #9640: 进程内D3D先行 — 等D3D设备创建结束(其GPU锁已释放)再acquire,
        // 本进程内GL恒排在D3D之后(不互踢不交错); 出图链(dx11WaitDevice)在
        // 主线程独立等D3D完成即出图。15s兜底(--gen-shader-cache等无D3D场景)。
        dx11WaitD3dCreateDone(15000);
        // #9621: 启动即视频 → 粒子GL让路视频首帧。
        // 双卡机(显示2080Ti + AI 4090D)GL上下文全被NV驱动放4090D(无视
        // 显示器归属, 无WGL选卡API), AI占显存时驱动GL操作被放大数倍
        // (实测粒子CreateWindow 7.5s + initParticleUI 4.7s); 视频rc
        // (lite-GL+GL探测)与粒子GL链(窗口创建+shader编译)在NV驱动全局
        // 锁上串行 → 视频首帧被拖到13.6s(AI满载时成倍放大=风主"卡1分钟"
        // 启动侧主因)。视频是启动核心体验, 粒子渐进出现晚数秒无感:
        // 让路 = 视频rc先拿GPU锁(无竞争亚秒完成), 挂起补发装载mpv出
        // 首帧, 之后粒子GL再开跑(CreateWindow不与mpv装载并发, 避免驱动
        // 互踢, 见#9640 glWindowPhase门同因)。
        // 退出: 首帧已上屏 / 12s兜底(rc或装载异常不饿死粒子) / 进程退出。
        // 图片/音乐/GIF启动: isVideoFile=false零等待零改变。
        if (bootVideo) {
          double wy0 = platformGetTime();
          while (!s_pwStop &&
                 platformGetTime() - wy0 < 12.0 &&
                 !g_videoFirstFrameShown.load(std::memory_order_acquire))
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
          const bool wyFf = g_videoFirstFrameShown.load(std::memory_order_relaxed);
          double wyStab = 0.0;
          // 风主#9621b: 视频模式不需要粒子特效 — 首帧后再让10s播放稳定期
          // (mpv缓冲建立+软解全速+AO起播)。粒子链延后跑只为可能的切图
          // 模式准备(不完全禁止); 视频模式粒子pump本就停用。
          if (wyFf && !s_pwStop) {
            double ws0 = platformGetTime();
            while (!s_pwStop && platformGetTime() - ws0 < 10.0)
              std::this_thread::sleep_for(std::chrono::milliseconds(50));
            wyStab = platformGetTime() - ws0;
          }
          dbgPrint("[Z6c] #9621 视频优先让路%s(首帧等待%.1fs+稳定期%.1fs)"
                   " → 粒子GL开跑\n",
                   wyFf ? "完成(首帧已上屏)" : "12s兜底超时",
                   platformGetTime() - wy0 - wyStab, wyStab);
        }
        // #2108: GPU驱动初始化串行锁 — glfwInit(驱动wgl探测ctx)+worker窗口
        // +热重载bg共享窗口的创建全在NV驱动全局锁上排队; 多实例并发启动时
        // GL ctx创建与D3D设备创建互相无界阻塞(实测CreateWindow 11.6s, 无
        // 并行fcc也被拖20s+未返回 → "鱼十几秒~2分钟"+双开忙碌光标根因)。
        // 8s有界等待, 超时照跑(临界区=窗口创建~40-300ms短事务, 不死锁;
        // 单实例常态立即获得=零开销)。
        const bool gpuLk = gpuInitLockAcquire(8000);
        if (!gpuLk) dbgPrint("[Z6c] GPU初始化锁8s超时, 无锁直跑\n");
        if (!glfwInit()) {
          dbgPrint("[fcc] GLFW初始化失败（粒子系统不可用, 本进程不再重试）\n");
          if (gpuLk) gpuInitLockRelease();
          glWindowPhaseMarkDone();  // #9640: 阶段结束(失败) — 放行预读装载
          s_glCtxFailed = true;
          s_partAsync.store(3);
          return;
        }
        double wg1 = platformGetTime();
        // GL 卡跟随渲染卡：图形设置指定卡持有活动显示器时，隐藏窗口建在
        // 其上 → GL 上下文与 D3D 设备同卡（WGL 无法选卡，显示器路由是唯一
        // 途径，见 dx11_context.h）。无活动显示器保持默认（主显示器卡，
        // 跨卡由 interop 探测保护禁用）。
        LONG glmX = 0, glmY = 0;
        const bool glmHave = dx11RenderAdapterMonitorOrigin(&glmX, &glmY);
        auto applyGlMonitorHint = [&]() {
            if (glmHave) {
                glfwWindowHint(GLFW_POSITION_X, (int)glmX);
                glfwWindowHint(GLFW_POSITION_Y, (int)glmY);
            }
        };
        glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
        applyGlMonitorHint();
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
          if (gpuLk) gpuInitLockRelease();
          glWindowPhaseMarkDone();  // #9640: 阶段结束(失败) — 放行预读装载
          s_glCtxFailed = true;
          s_partAsync.store(3);
          return;
        }
        dbgPrint("[Z6c t=%6.0fms] worker窗口就绪(自建)\n", zms());
        glfwMakeContextCurrent(win);   // 常驻ctx: 不释放(release/重绑会冲刷
                                       // pending队列收驱动账)
        // 后台编译专用共享GL窗口 — worker线程内glfwCreateWindow
        // (share=win)创建(GLFW标准共享链; 自建ctx+ShareLists在常驻ctx
        // 占用下ERROR_BUSY不可行), 交付HWND+HGLRC给热重载中心后台线程
        // MakeCurrent(program跨ctx共享, 编译期间本线程旧program持续渲染)。
        // 版本/Profile提示必须与worker窗口(4.3 core)完全
        // 一致 — 若bg ctx版本由驱动任选, 与worker不同版本时
        // glProgramBinary 的blob跨ctx加载失败(LINK_STATUS≠TRUE)
        // → 同key先HIT后MISS→bg重编译覆写blob → 下次启动worker ctx
        // 又加载失败 = 跨运行ping-pong冷编译(每次启动几十秒才出鱼)。
        {
            glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
            applyGlMonitorHint();   // share ctx 必须与 worker ctx 同卡（同显示器）
            glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 4);
            glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 3);
            glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);
            GLFWwindow* hrBgWin =
                glfwCreateWindow(16, 16, "fcc_hr_bggl", nullptr, win);
            glfwDefaultWindowHints();
            if (hrBgWin) {
                hotreload::setParticleShareGfx(
                    (void*)glfwGetWin32Window(hrBgWin),
                    (void*)glfwGetWGLContext(hrBgWin));
                dbgPrint("[Z6c] 热重载后台GL窗口就绪(共享)\n");
            } else {
                dbgPrint("[Z6c] 热重载后台GL窗口创建失败(particles组走兜底)\n");
            }
        }
        // #2108: 两次GL ctx创建完成 → 归还GPU初始化锁(initParticleUI是
        // shader加载(GLCache命中~ms级), 不入临界区避免拉长占用)
        if (gpuLk) gpuInitLockRelease();
        // #9640: 窗口创建阶段完成 — 放行视频预读的mpv装载(解码器探测的
        // 驱动级D3D/CUDA创建须排在窗口创建之后, 并发=NV驱动全局锁互踢)
        glWindowPhaseMarkDone();
        // base-first下init建基础版
        // 不依赖注入落地(注入版由part2后后台线程补编译adopt), 无需等
        // lua扫描(扫描~190ms, 慢机2.5s上限, 等待白拖启动)。
        // last-good先行(启动显示必须≤2秒) —
        // 盘上粒子源码与上次成功构建快照不一致时, init期间getSource返回
        // 快照源码(驱动GLCache必热, 免12s+冷编译卡关键路径), 显示秒级达成;
        // init成功后disengage切回真实源码(日志报精确变更数), 由热重载管线
        // (watcher→bg GL线程→adopt)后台冷编新版无缝换装(失败保留旧+报错)。
        shaderMgr::serveLastGood(true);
        bool ok = (imgl3wInit() == 0 &&
                   particles::initParticleUI(s_partAsyncFbW, s_partAsyncFbH));
        if (!ok) {
          dbgPrint("[fcc] 粒子系统初始化失败（不影响主功能）\n");
          shaderMgr::serveLastGood(false);   // 恢复真实源码(pump重试不走快照)
          glfwMakeContextCurrent(nullptr);
          glfwDestroyWindow(win);   // worker自毁(创建线程=本线程)
          s_partAsync.store(3);     // pump见3重置(s_partAsyncCtx恒null, 不重复销毁)
          return;
        }
        glParticleCtx = win;      // 主线程只读(诊断/门控)
        s_particleInitDone = true;
        s_partAsync.store(2);
        dbgPrint("[Z6c t=%6.0fms] GL就绪(initParticleUI完成)\n", zms());
        // 快照服役窗口必须覆盖**全部懒加载程序** — physics(part1-A
        // 首update懒加载, 397KB级冷编译=几十秒)、render(part1-B needBillboard
        // 懒加载)、ripple×3(part2 ensureRippleSim)、FS physics(part2 warmup)。
        // disengage推迟到part2末尾(isup.release前, 见下方) — part1/part2
        // 所有懒加载均用快照暖内容, 显示秒级达成后再后台冷编新版换装。
        // ===== part1: 出鱼前置链(worker自执行, 不经pump投递) =====
        // JIT锁GPU期间延迟SetWindowRgn(DWM同步卡1.7s)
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
        // 鱼群场景判定(内置Fish槽 + 动态鱼类行为域6=鱼缸):
        // 决定emit defer+CPU爆发路径; 非鱼场景保持dt=1.0 GPU爆发
        // 发射, 无回归)。鱼缸扩展注册的动态类型(behavior=6)同样启用
        // rippleSimDeferred+gpuBurst(64) — 1秒出鱼的关键路径。
        bool hasFishSlot = false;
        for (const auto& s : list) {
          if (!s.active) continue;
          if (s.selectedType == (int)particles::ParticleType::Fish ||
              (s.selectedType >= (int)particles::ParticleType::Count &&
               particles::ParticleRegistry::instance().behaviorOf(
                   s.selectedType) == 6)) {
            hasFishSlot = true;
            break;
          }
        }
        dbgPrint("[Z6c t=%6.0fms] part1-apply完成 slots=%zu water=%d fish=%d\n",
                 zms(), list.size(), (int)wantWaterW, (int)hasFishSlot);
        // ===== part1核心: JIT前置 + A/B哑帧 =====
        // 首帧渲染在"等post(460ms)"之后才付mesh JIT 313ms → 关键路径
        // 388(GL就绪)→460空闲浪费。改为A哑帧在GL就绪后立即以16x16隐藏RT付清
        // 全部JIT(update首帧账/compact/mesh draw specialization), post到达时
        // B哑帧(正确RT尺寸)只剩CPU爆发注入+快渲染(~30ms) → 出鱼提前~60ms。
        if (particles::g_particleSystem) {
          particles::g_particleSystem->setPhysDeferred(true);   // phys账延后
          // emit不defer — emit CS JIT仅4ms(warmup prePhys已预热);
          // 出生走GPU cs_emit单源 + 水面sim init延后(3程序
          // 编译+FBO ~50ms) — part2统一付账再启用
          if (hasFishSlot) {
            particles::g_particleSystem->setRippleSimDeferred(true);
          }
        }
        // FS系统(鱼缸发射器所在)phys同样延后(1秒出鱼) — 仅主系统deferred时,
        // FS首update即付鱼注入版physics首dispatch JIT(5.5s=A哑帧主体)
        // → 出鱼被推到11s。FS defer后A哑帧只付emit/compact/sort JIT(ms级),
        // B哑帧burst出生+渲染 → 鱼可见提前到~2s; physics JIT由part2支付
        // (鱼出生点静态展示后开游)
        if (particles::g_particleSystemFS) {
          particles::g_particleSystemFS->setPhysDeferred(true);
        }
        if (particles::g_particleTextures)
          particles::g_particleTextures->flushPendingUploads(); // 鱼纹理先行上GPU
        // ---- A哑帧前排空GL任务队列(提交串行化) — 启动期lua扩展
        // 的model_to_particle把commitFbxVariants(36模型mesh SSBO上传)投递为
        // owner job, 与A/B帧并发=驱动级互踩(A帧fsT分段3.1s黑洞)。
        // 此处顺序执行(同worker线程, 上传~百ms级) → A/B零竞争。
        {
          double tD0 = platformGetTime();
          int drained = 0;
          for (int iG = 0; iG < 4000 && !s_pwStop; iG++) {   // 硬上限~20s
            std::vector<std::function<void()>> jobs;
            {
              std::lock_guard<std::mutex> lk(s_pwMtx);
              jobs.swap(s_pwJobs);
            }
            if (jobs.empty()) break;
            for (auto& j : jobs) {
              try {
                j();
              } catch (...) {
                dbgPrint("[fcc] part1 pre-drain job异常(忽略)\n");
              }
              drained++;
            }
          }
          if (drained > 0)
            dbgPrint("[Z6c t=%6.0fms] part1前置排水: %d个GL job 耗%.0fms\n",
                     zms(), drained, (platformGetTime() - tD0) * 1000.0);
        }
        // ---- A哑帧: 16x16隐藏RT, dt=0(零发射/零物理), 仅付JIT账; 结果丢弃
        //      (空粒子帧无消费价值; 16x16→后续大RT同程序specialization通用,
        //      与窗口resize不重新JIT同机制) ----
        {
          double tA0 = platformGetTime();
          PwResult rA = runParticleGLCore(16, 16, 0.0f);
          dbgPrint("[Z6c t=%6.0fms] part1-A JIT哑帧完成 耗%.0fms rendered=%d\n",
                   zms(), (platformGetTime() - tA0) * 1000.0, (int)rA.rendered);
        }
        // ===== 水面mask提前同步 — 主循环的setWaterMask要等
        // part2 s_pwReady(~3.2s)太晚; prebake(主线程物理预初始化, ~410ms完成)
        // 后fxcurvemask数据即可用。mode3鱼群出生水域rejection采样 + 首帧
        // emitterWaterFish水面鱼判定(折射/俯视/变暗)都依赖mask就绪。
        // (worker=GL线程, setWaterMask纯CPU+脏标记零GL调用; 启动期无曲线
        // 编辑, cpuData读侧无竞争; A哑帧期间prebake通常已完成)
        if (wantWaterW && particles::g_particleSystem) {
          // 水面在路上 → 冻结鱼类
          // 出生至mask激活帧(sidecar发射器恢复早于mask同步, 详见
          // setWaterMaskExpected注释)
          particles::g_particleSystem->setWaterMaskExpected(true);
          // FS全屏系统(mode5鱼)同源
          // 冻结 — mask存在=约束(FS不设mask则全域洄游, mode5
          // 鱼出生无检测+物理无约束=出生水外且不回归)。
          if (particles::g_particleSystemFS)
            particles::g_particleSystemFS->setWaterMaskExpected(true);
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
            // FS同步(uvLocal=false=世界坐标系; computeFishMaskRect
            // FullScreen分支center/disp→鱼域换算现成) — 同一mask数据双系统
            if (particles::g_particleSystemFS)
              particles::g_particleSystemFS->setWaterMask(
                  fxcurvemask::cpuData(fxcurvemask::Slot::Ripple),
                  fxcurvemask::resolution(fxcurvemask::Slot::Ripple),
                  map.centerX, map.centerY, map.dispW, map.dispH,
                  map.cosR, map.sinR, false);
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
          // 哑帧的33MB回读+宽高比错位(post晚到19ms)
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
          // 鱼群爆发置数(纯GPU) — B哑帧update(dt)内
          // uploadEmitterData按gpuBurstPending_调度本帧发射数, 出生采样/
          // 水域rejection全部由cs_emit GPU单源执行; waitMask=wantWaterW:
          // 水面mask数据未就绪(prebake超时)时逐帧保留pending, 就绪帧才
          // 放行burst(必经水域采样=出生恒在水内)。64=图内全部, GPU侧
          // min(emMax配额)截断。非鱼场景dt=1.0(GPU爆发发射路径)
          if (particles::g_particleSystem && hasFishSlot)
            particles::g_particleSystem->setGpuBurstPending(64, wantWaterW);
          // 鱼缸FS发射器在FS系统(mode=5路由) — burst需双系统同设
          // (主系统burst条件仍按Fish/行为域6判定, FS系统发射器存在才消费)
          if (particles::g_particleSystemFS && hasFishSlot)
            particles::g_particleSystemFS->setGpuBurstPending(64, wantWaterW);
          double tf0 = platformGetTime();
          PwResult r0 = runParticleGLCore(dw, dh,
                                          hasFishSlot ? (1.0f / 60.0f) : 1.0f);
          if (r0.rendered) {
            std::lock_guard<std::mutex> lk(s_pwMtx);
            s_pwResult = r0;
            s_pwResultSeq++;
          }
          s_pwStatProduced++;   // #9882 节律诊断(哑帧一次产出)
          dbgPrint("[Z6c t=%6.0fms] part1-B哑帧完成(鱼群爆发+快渲染) rendered=%d %dx%d 耗%.0fms\n",
                   zms(), (int)r0.rendered, dw, dh,
                   (platformGetTime() - tf0) * 1000.0);
        }
        dbgPrint("[Z6c t=%6.0fms] part1完成 → 鱼可显示(等主循环consume)\n", zms());
        s_pwFinishPosted.store(true);   // 收尾自执行(防护)
        // 首帧就绪 — 热重载派发恢复(此后bg编译不与JIT哑帧互踩),
        // 同步RPC恢复正常阻塞语义
        particles::setOwnerFirstFrameDone();
        // hit-rgn gate提前到B帧后解除 — gate语义只覆盖"GPU可能被锁"的
        // A/B哑帧窗口, 鱼可见即恢复交互(拖图/区域更新); part2剩余warmup
        // 在worker线程, DX合成不受影响。
        setHitRgnDeferred(false);
        invalidateHitRegionCache();     // gate期间漏设区域→下一帧补设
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
            // wait_for(400ms) — 超时兜底part2(视频/无帧场景), 正常帧驱动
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
          // 异步贴图上传泵(0发射器/无post帧场景的唯一驱动): set_pixels/
          // m2p的pending队列只由GL线程flushPendingUploads消费; 无发射器
          // 时core内renderToPixels早退不再泵 → 扩展注册链(m2p槽上传→
          // slot_info收敛→register_variant)永久滞留=资源死锁(#2070)。
          // 每轮迭代(帧驱动或400ms空闲超时)泵一次, 空队列零开销。
          if (particles::g_particleTextures)
            particles::g_particleTextures->flushPendingUploads();
          if (have) {
            double tf0 = platformGetTime();
            PwResult r = runParticleGLCore(f.w, f.h, f.dt);
            {
              std::lock_guard<std::mutex> lk(s_pwMtx);
              s_pwResult = r;
              s_pwResultSeq++;
            }
            s_pwStatProduced++;   // #9882 节律诊断
            frameN++;
            double ms = (platformGetTime() - tf0) * 1000.0;
            if (frameN <= 3 || ms > 50.0)
              dbgPrint("[pwFrame#%d] GL核心=%.1fms rendered=%d %dx%d\n",
                       frameN, ms, (int)r.rendered, (int)r.usedInterop, r.w, r.h);
            if (frameN == 1)
              dbgPrint("[Z6c t=%6.0fms] 首帧渲染完成(render JIT付讫) → 鱼可见\n",
                       zms());
          }
          // #2012变体补复活帧驱动检查点(deadline到期restore, 零开销轮询)
          particles::varRevivePollStep();
          // ===== part2: 首帧渲染后或400ms无帧兜底 → phys JIT付账+就绪 =====
          if (!part2Done && (frameN >= 1 || platformGetTime() - tLoop0 > 0.4)) {
            part2Done = true;
            double p2t0 = platformGetTime();
            if (!wantWaterW) wantWaterW = s_partWantWater.exchange(false);
            if (particles::g_particleSystem) {
              // ★付账: phys段sync warmup(含glFinish) ~2.2s在本worker线程收,
              // 主线程以首帧PBO持续合成(DX11零冻结)
              // 鱼群场景prePhys warmup
              // 保留(防御性预热emit/compact JIT, ~4ms), phys JIT紧随其后
              if (hasFishSlot) {
                particles::g_particleSystem->warmupComputePrePhys();
              }
              particles::g_particleSystem->setRippleSimDeferred(false);
              particles::g_particleSystem->warmupComputePhysOnly();
              particles::g_particleSystem->setPhysDeferred(false);   // 鱼群开游
            }
            // FS系统(鱼缸)phys JIT同收 — warmup含懒建+首dispatch
            // (鱼注入版physics 5.5s); 此时鱼已可见(B哑帧出生+首帧consume),
            // 开游前账单在worker线程支付(主线程持续合成无冻结)
            if (particles::g_particleSystemFS) {
              particles::g_particleSystemFS->warmupComputePhysOnly();
              particles::g_particleSystemFS->setPhysDeferred(false);
            }
            if (particles::g_particleTextures)
              particles::g_particleTextures->flushPendingUploads();
            if (particles::g_particleSystem)
              particles::g_particleSystem->ensureRippleSim();
            if (wantWaterW && particles::g_particleUI)
              particles::g_particleUI->ensureWaterRippleParticle();
            s_pwReady.store(true);
            // #2108: 启动关键链完成 → 降回常规优先级(常驻帧循环低负载,
            // 不长期抢占; 提权只覆盖GPU初始化+part1/part2启动链)
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL);
            // gate已在part1-B帧后解除, 此处无需再动
            // 注入版后台换装 — part2(phys warmup)完成即解除抑制,
            // injectDirty经watcher(≤150ms+0.25s静默)派发particles组后台编译:
            // 注入key未变(稳态)=缓存HIT秒级adopt; lua已改=冷编译10~30s全在
            // bg线程(鱼以基础版先游, 主线程/显示/交互零影响), 编完adopt无缝
            // 换装正确行为。
            if (selfinst::g_installerMode) {
              // 安装 GUI 预览只需基础版程序(落叶/昆虫/水波); 注入换装会冷编译
              // 数十秒占满 GPU, 向导交互卡顿。保持抑制到进程结束。
              // 快照disengage同跳过 — 其派发的后台重建同样冷编译
              // 占GPU(预览进程无后续换装消费, 服役快照内容即可)。
              isup.disarm();
            } else {
              // 快照退役点=此处(part2末尾) — 上方part1/part2全链(init
              // +A/B哑帧physics/render懒加载+ripple+FS warmup)已全部用快照暖
              // 内容完成, 显示早已上屏; 现在切回真实源码并标dirty(静默派发),
              // watcher收组后台冷编新版adopt换装(与注入版重建合并为同一周期)。
              int nReal = shaderMgr::serveLastGood(false);
              if (nReal > 0) {
                dbgPrint("[Z6c t=%6.0fms] #1960 last-good先行完成: %d个粒子shader已改(旧版秒显), 切回真实源码由热重载后台编译换装\n",
                         zms(), nReal);
                // 显式告知当前是旧版、
                // 新版后台编译换装中(快照收敛后 nReal=0 不再弹, 仅真改后首次启动一次)
                g_viewer.showToast(std::to_string(nReal) +
                                       _("个粒子shader已更新, 新版后台编译换装中"),
                                   4.0);
              }
              isup.release();
            }
            dbgPrint("[Z6c t=%6.0fms] part2完成(phys warmup %.0fms+就绪) → 鱼群开游 + 注入版后台换装启动\n",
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
    // #2108: 主线程GL ctx创建进GPU初始化串行锁(同worker路径语义, 8s有界)。
    const bool gpuLkL = gpuInitLockAcquire(8000);
    if (!glfwInit()) {
      dbgPrint("[fcc] GLFW初始化失败（粒子系统不可用, 本进程不再重试）\n");
      if (gpuLkL) gpuInitLockRelease();
      glWindowPhaseMarkDone();  // #9640: 阶段结束(失败) — 放行预读装载
      s_glCtxFailed = true;
      return;
    }
    // GL 卡跟随渲染卡（与 worker 模式同款；详见 worker 路径注释）
    LONG glmXL = 0, glmYL = 0;
    const bool glmHaveL = dx11RenderAdapterMonitorOrigin(&glmXL, &glmYL);
    glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
    if (glmHaveL) {
        glfwWindowHint(GLFW_POSITION_X, (int)glmXL);
        glfwWindowHint(GLFW_POSITION_Y, (int)glmYL);
    }
    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 4);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 3);
    glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);
    GLFWwindow* win =
        glfwCreateWindow(16, 16, "particle_gl", nullptr, nullptr);
    glfwDefaultWindowHints();
    if (gpuLkL) gpuInitLockRelease();
    glWindowPhaseMarkDone();  // #9640: 主线程窗口创建完成 — 放行预读装载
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
      // 与worker路径同款base-first — init期抑制注入(基础版指纹
      // 恒定驱动缓存恒热), init成功后解除+强制注入版重建(legacy主线程
      // pollHotReload ≤500ms收组回调重建)。
      InjectSuppressGuard isup;
      isup.engage();
      bool ok = (imgl3wInit() == 0 &&
                 particles::initParticleUI(s_partAsyncFbW, s_partAsyncFbH));
      glfwMakeContextCurrent(nullptr);
      if (!ok) {
        dbgPrint("[fcc] 粒子系统初始化失败（不影响主功能）\n");
        if (logDebugEnabled()) {
          FILE* ef = fopen((getLogDir() + "\\particle_shader_error.txt").c_str(), "ab");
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

  // ===== 早kick — 在sidecar解析(约+90ms)前发出, worker建窗/GL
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
                     e0ext == ".glb" || e0ext == ".gltf" || // 3D 模型同 FBX 排除
                     e0ext == ".cursor";
    if (!skipEarly) {
      // sidecar快探测: vfs 读 {dir}/.fcc_cache/{filename}.fcc.json
      // (出厂 fcc.jpg 在项目 res/ 或 fpk 内, {exe}/res 旁通常无磁盘文件)
      bool hasFx = false;
      try {
        std::string fname = pathToUtf8(e0p.filename());
        std::string dir = pathToUtf8(e0p.parent_path());
        for (char& c : dir)
          if (c == '\\') c = '/';
        std::string scPath = (dir.empty() ? ".fcc_cache" : dir + "/.fcc_cache") +
                             "/" + fname + ".fcc.json";
        std::vector<uint8_t> bytes;
        if (!fpk::vfsRead(scPath, bytes) || bytes.empty()) {
          if (fname == "fcc.jpg")
            fpk::vfsRead("res/.fcc_cache/fcc.jpg.fcc.json", bytes);
        }
        if (!bytes.empty()) {
          size_t n = bytes.size() < 65536 ? bytes.size() : 65536;
          std::string buf((const char*)bytes.data(), n);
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
  s_sidecarReady.store(true);   // worker part1可读imageParticles/curves

  // === D3D11设备异步创建(幂等; 通常已在粒子worker线程启动前提前发起) ===
  // #9640新时序: D3D先行/GL worker等d3dCreateDone事件后取锁(进程内严格
  // D3D先/GL后, 详见粒子worker链注释) — 出图链只等D3D不被GL拖累,
  // 且两者不再在NV驱动全局锁上互踢交错(旧"先GL后D3D"并发设计在AI推理
  // 负载下随机放大到十几秒+桌面忙碌)。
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

  // AV1硬件检测后台预热 — MFTEnumEx加载显卡驱动~2s,
  // 同步挡在首帧解码路径上会拖慢fcp动画首显(2387ms→目标<500ms)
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

  ShowWindow(g_hwnd, SW_SHOWNORMAL);

  // 应用 always_on_top 配置（统一入口；配置为 false 时把创建时的
  // WS_EX_TOPMOST 降级为 NOTOPMOST）
  applyAlwaysOnTop();

  // 注册原始鼠标滚轮输入
  {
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

  // 自适应画质降/恢复柔体渲染网格密度的重建钩子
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
    static double s_partWarmT0 = -1.0;   // stage1 warmup提交时刻
    s_pumpDiagFrame++;
    if (s_pumpDiagFrame % 300 == 0) {
      dbgPrint("[pumpDiag] frame=%d fno=%d async=%d initDone=%d stage=%d\n",
               s_pumpDiagFrame, g_frameNo, s_partAsync.load(), (int)s_particleInitDone, s_partFinishStage);
    }
    // === worker模式 — 主线程零GL, 收尾/维护全走作业队列 ===
    if (s_pwMode) {
      // init 失败: 重置允许 kick 重试 (pwMode窗口由worker自建自毁,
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
      // (收尾链由worker在kick线程内自执行: part1(apply+prePhys JIT+physDeferred)
      //  → 帧循环首帧(render JIT) → part2(physOnly JIT+ripple+s_pwReady+rgn gate off);
      //  s_pwFinishPosted由worker置位, 此处不投递任何job)
      // DX侧一次性收尾: ripples首帧预热 + 面板打开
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
      // legacy模式无专用worker — init完成即视为首帧就绪
      // (main线程pump天然逐帧驱动, 无JIT哑帧互踩窗口)
      particles::setOwnerFirstFrameDone();
      s_partFinishStage = 1;
      s_partAsync.store(0);
      dbgPrint("[fcc] 粒子系统接入主线程, 开始分帧收尾\n");
      return;
    }
    if (!s_particleInitDone || !glParticleCtx || !particles::g_particleUI)
      return;
    if (s_partFinishStage <= 0 || s_partFinishStage == 4)
      return;   // 4=完成态; 1/2/3/35/36=分帧收尾步 (35=atlas上传 36=ripple+interop预热)
    // (-37 gate在pump最前处理, 此处不可达)

    {
      // 接入后首个MakeCurrent计时(含在MakeContextCurrent内)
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
      // legacy路径(auto-test/诊断模式)保留同步warmup —
      // 驱动账per-thread由该线程冲刷点收取, 主线程无法免账;
      // 正式场景由专用GL线程根治(见kick/pump的worker模式); 本处主线程付账
      // ~2s仅在诊断模式可接受。
      if (particles::g_particleSystem) {
        setHitRgnDeferred(true);   // warmup锁GPU期间延迟SetWindowRgn(DWM同步卡)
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
      // 分帧摊薄收尾重活: atlas全量上传(167slot 10.6MB+mipmap)、ripple惰性
      // 创建、interop首次GL↔DX同步若并入首帧render会单帧冻结2.2s+
      // ~1.2s驱动JIT渐进恢复。3.5a: atlas上传单独成帧; 3.5b: ripple预创建
      // +interop空转预热。此后首帧render无大活。stage35/36期间 >=4 门控
      // 跳过粒子渲染。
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
      // 启动早期(异步init期间) lua 提交的注入会被 fccParticlesHotReloadImpl
      // (finishStage<4 早退) 与 reloadPrograms(!initialized_ 早退) 双重静默
      // 丢弃, 而 injectDirty 已被 shaderMgr 清除 → 注入永不生效。
      // stage=4 时 GL 就绪, 主动补跑一次全组重建: reloadPrograms 重新
      // getSource(拼接最新注入)后走内容寻址缓存 — 源码无变化 HIT 零成本,
      // 有新注入自动重编译, 幂等安全
      {
          glfwMakeContextCurrent(glParticleCtx);
          dbgPrint("[particles] stage36注入补跑 (via=stage36泵)\n");
          if (particles::g_particleSystem)
              particles::g_particleSystem->reloadPrograms();
          glfwMakeContextCurrent(nullptr);
      }
    }

    // 尾部释放ctx计时 — wglMakeCurrent(null)可能冲刷ctx待处理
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

  // ---- shader 热重载组注册 (res/shaders 运行期修改 → 自动重编) ----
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
    shaderMgr::registerGroup("sky", [](void*) {
      // sky 无注册回调: ensureShaders() 每帧检查 shaderMgr::version() 自动重建
    }, nullptr);
    shaderMgr::registerGroup("ocean", [](void*) {
      // ocean 无注册回调: ensureShaders() 每帧检查 shaderMgr::version() 自动重建
    }, nullptr);
    shaderMgr::registerGroup("sway", [](void*) {
      // sway 无注册回调: ensureShaders() 每帧检查 shaderMgr::version() 自动重建
    }, nullptr);
    shaderMgr::registerGroup("ornament", [](void*) {
      // ornament 无注册回调: ensureShaders() 每帧检查 shaderMgr::version() 自动重建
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
  // 运行中重下载的 dll 占位换名(插件加载前 dll 未被占用, 此刻必成功);
  // libmpv 一键下载与插件市场下载的 *.dll.new 共用本机制
  if (int nSw = mpvfetch::applyPendingSwaps(mpvfetch::exePluginsDirUtf8()))
    dbgPrint("[mpv_fetch] applied %d pending *.dll.new swap(s)\n", nSw);
  // 清理「扩展」页删除被加载插件时的 *.dll.deleted 改名占位
  if (int nDl = mpvfetch::cleanDeletedPlugins(mpvfetch::exePluginsDirUtf8()))
    dbgPrint("[mpv_fetch] cleaned %d *.dll.deleted placeholder(s)\n", nDl);
  // 清理被占用扩展删除时的 extensions/*.deleted 占位目录
  if (int nEd = mpvfetch::cleanDeletedExtensions())
    dbgPrint("[mpv_fetch] cleaned %d *.deleted extension dir(s)\n", nEd);
  plugins().load(g_config.mpvPluginEnabled);
  // 资源热重载中心 — watcher线程(shader事件+extensions目录
  // 监视→按包重跑lua)+后台组执行(DX11 bg编译/GL共享ctx编译)+完成toast+
  // 10s冷却。legacy(diag无owner路由)时particles组走fccParticlesHotReloadImpl
  // 主线程同步兜底。
  hotreload::setParticlesLegacyFallback(
      [] { return fccParticlesHotReloadImpl(); });
  hotreload::init();
  // 声浪系统主体内置 — 注册J键(面板开关), 不依赖mpv插件
  airwave::registerAirwaveKeybinds();
  // 天气系统主体内置 — 注册K键(面板开关) + Env (debug-server/Lua weather.*)
  {
    weather::registerWeatherKeybinds();
    weather::registerEnv();
    weather::loadCustomPresets(g_config.weatherCustomPresets);  // 用户自定义预设
  }
  double tPluginEnd = platformGetTime();

  // 应用速退模式（必须在 settingsInit 之后，确保已从 fcc.json 加载）
  // defaultResidentMode=true → 速退开启(residentMode=false)
  // defaultResidentMode=false → 速退关闭/驻留(residentMode=true)
  // 音乐文件始终驻留(速退关闭)
  // 无参数启动(embeddedDisplay)固定速退模式，无论设置如何
  if (inputIsMusic ||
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
    // 树林/草地摆动 shader 预热 (首帧 Present 前, 避免出图后编译卡顿)
    if (hasWindSwayCurves())
      dx11sway::shouldRun(); // 触发 ensureShaders 编译路径 (frame 内惰性编译)
    // 动态天空/体积云 + 海洋水体 shader 预热
    // (仅天气开且有对应线框时 — 空载零成本)
    // #2131: 旧条件 skyEnabled 恒 false(#9750 开关移除) → sky 预热从未执行,
    // bake+shader编译(~1.2s)全压首帧(首帧mesh 1.2s=出图慢根因)。改为与
    // dx11sky::shouldRun 一致的条件 + 后台线程执行: 预热期间 frame() 早退,
    // 天空/场景光照渐进出现(~1s), 图片立即出图。
    if (hasSkySurfaceCurves() || weather::params().oceanEnabled)
      std::thread([] { dx11sky::warmUpForFirstFrame(); }).detach();
    if (hasWaterSurfaceCurves() && weather::params().oceanEnabled)
      dx11ocean::warmUpForFirstFrame();
    // 挂饰摆动 shader 预热 (同样首帧前编译; 无独立预热入口,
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

  if (!g_viewer.dimsLoaded &&
      g_viewer.pendingImagePath.empty() && !g_viewer.isVideo &&
      !g_viewer.isAnimatedGif && !g_viewer.isMusic && !g_viewer.pendingGifLoad &&
      !g_viewer.pendingWebpLoad && !g_viewer.pendingCursorLoad &&
      !g_viewer.pendingFcpLoad && !g_viewer.pendingWebmLoad &&
      !g_viewer.pendingFbxLoad) { // FBX 异步加载中不误杀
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

  // #9707/#9710/#9711 看门狗: 主线程注册(5s 阈值)+钩子注入+启动;
  // 卡死报告走崩溃报告管线(pending.flag), 启动时由 crashrep::startup()
  // 自动加载弹窗
  {
    s_wdMainSlot = watchdog::registerThread("main", "main/frame-loop",
                                            watchdog::kMainThreadTimeoutMs);
    watchdog::setMainThreadSlot(s_wdMainSlot);
    watchdog::setCurrentFileHook(wdCurrentFile);
    watchdog::setRestartHook(wdRestartWithFile);
    watchdog::setForceExitHook(wdForceExitNow);
    watchdog::setPopupAvoidRectHook(wdAvoidImageRect);
    watchdog::start();
  }

  // --exit-sec: N秒后自动退出（调试用）
  static double s_exitSecStart = 0;
  while (running) {
    double frameStart = platformGetTime();
    g_frameNo++;   // 主循环帧号(文件级定义见上方)
    watchdog::beat(s_wdMainSlot);  // #9707 心跳(relaxed原子, 零成本)
    // --test-crash: 主循环触发点（每帧计数, 180帧≈3秒后强制崩溃）
    crashrep::testCrashMainTick();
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
          if (dtMs > 2000.0)
            dumpStallThreadSnapshot(dtMs); // #9705 假死卡顿现场抓线程RIP
        }
      }
      s_lastFrameStart = frameStart;
    }

    tPlugin = tPhysics = t3D = tPresent = tVideo = tUI = tHit = 0;
    tMesh = tPart = tImGui = 0;
    tPump = tInput = tCursor = tPre = tPending = tNav = tDxBegin = 0;

    // 主线程任务泵 — 每帧顶部无条件执行(mainThreadSync等待者在此
    // 完成; 配套lua renderDrawCallback try_lock_for防互等死锁, 详见
    // main_dispatch.h)。必须在消息泵/插件/渲染等一切可能阻塞的阶段之前。
    fcc::mainThreadPump();

    // 资源热重载: 检测/编译/换装全在hotreload中心(watcher
    // 线程pollEvents去抖冷却→后台编译→fcc::mainThreadPost主线程换装);
    // 主循环不调用pollHotReload(同步路径会与中心双重重建)。
    // 启动早期余量泵中的同步pollHotReload保持(此时中心尚未init)。

    // Win32 消息泵
    double _tPumpStart = platformGetTime();
    processRawInput();
    MSG msg;
    // 泵慢时输出本泵处理的消息序列(定位DWM同步阻塞消息)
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
    // 此处退出由 g_fccPreExitHook 统一排水(fccForceExitNow内)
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
    // 统一鼠标采样/平滑 — 固定频率(mouseFps,默认90Hz,与物理帧率无关)帧率无关推进。
    // 须在 trackCursor(写入 lastMouseX/Y)之后、各 GPU 消费方(水波/粒子)之前调用。
    mousesample::update(curTime);
    // Esc/菜单退出：绝不能再跑本帧物理/视频/Present（可卡数秒）
    // 此处退出由 g_fccPreExitHook 统一排水(fccForceExitNow内)
    if (g_viewer.shouldExit)
      fccForceExitNow(0, 200);

    // ── 剩余帧逻辑 (粒子/导航/渲染/物理/Present) ──
    try {
      g_curStageStr = "pre";
      double _tPreStart = platformGetTime();
      // pre阶段子段计时(SLOW定位)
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
      // mpv就绪后重试挂起的fcp音频自动播放(首图秒开时序)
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
      // plugin阶段分段捕获, 精确定位异常源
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

      // ---- --lua 本地启动脚本 pump (文件级函数, 见 main 前) ----
      fccLuaPumpTick(curTime);
      // ---- --run <name> 扩展入口 pump(fcc.register_run/fcc.run) ----
      fccRunPumpTick(curTime);

      // 声浪/声场系统更新(主体内置) — 参数同步 + 固定60Hz步进 + 声场冲击分发
      // (不依赖mpv插件)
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

      // plugin阶段后续子段诊断标记
      g_curStageStr = "plugin.post";

      // 挂起的异步图像加载
      // showImage 中 loadTextureSync 失败时设置了 pendingImagePath，
      // 此时 currentIndex/overlay 已经切换，只有 textureId/尺寸是旧的。
      // pending handler 直接更新纹理+尺寸，不重调 showImage（会命中 early-return）。
      if (!g_viewer.pendingImagePath.empty()) {
        double _tPendingStart = platformGetTime();
        // quickDecode失败不写g_pixelCache(损坏文件/解码失败)时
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
          // 静态纹理接管 — 旧动画独占纹理销毁(防泄漏/防旧帧残留),
          // 新纹理归 textureCache 所有, anim-owned 标志清除
          if (g_viewer.textureId && g_viewer.textureIsAnimOwned) {
              destroyAnimOwnedTexture((unsigned int)(intptr_t)g_viewer.textureId);
          }
          g_viewer.textureId = (ImTextureID)(intptr_t)tex.id;
          g_viewer.textureIsAnimOwned = false;
          g_viewer.currentTexW = tex.w;
          g_viewer.currentTexH = tex.h;
          g_viewer.imageDownsampled = tex.downsampled;
          // 死小图检测 — 合法解码但≤8x8(如1x1占位webp层的fcp),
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
          // fcp静态图有音频元数据 → 自动播放(异步解码完成路径)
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
          // 迟到结果防御 — 加载期间已切到别的文件，丢弃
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
                  // 只销毁动画独占纹理；绝不碰 textureCache/视频流式纹理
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
          // 迟到结果防御 — 加载期间已切到别的文件，丢弃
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
                  // 只销毁动画独占纹理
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
      // 必须确保 textureId 是本播放器的独占纹理 — 视频接管后
      // textureId 指向 renderVideoFrame 的流式纹理，此处 dx11UpdateTexture
      // 尺寸不匹配会走重建路径偷换视频纹理 → 串帧/闪烁
      // 帧序跟踪 — 面板seek/stepFrame(暂停态)也触发纹理重传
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

      // Animated WebP 帧更新 (同GIF, 需anim-owned保护)
      // 帧序跟踪 — 面板seek/stepFrame(暂停态)也触发纹理重传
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
          // 迟到结果防御 — 加载期间已切到别的文件，丢弃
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
                  // 只销毁动画独占纹理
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

      // Animated Cursor 帧更新 (需anim-owned保护)
      // 帧序跟踪 — 面板seek/stepFrame(暂停态)也触发纹理重传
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
          // 迟到结果防御 — 加载期间已切到别的文件，丢弃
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
                  // 只销毁动画独占纹理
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
                  // 渐进加载耗时打点: 首帧显示时刻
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
                  // fcp动画有音频元数据 → 自动播放(动画帧就绪后)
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
      // 需anim-owned保护(视频接管后禁止偷换视频纹理)
      // 显示帧跟踪 — 面板seek/stepFrame(暂停态)也触发纹理重传
      if (g_viewer.fcpPlayer.isLoaded() && g_viewer.fcpPlayer.isAnimated() &&
          !editor::isEditorActive() &&
          g_viewer.textureIsAnimOwned && g_viewer.textureId) {
        // 渐进解码结果应用: 全帧就绪时替换+写缓存(主线程安全)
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
        // 帧级元数据消费 — 帧切换音频换曲(update内置帧检测置入pending)
        if (g_viewer.fcpPlayer.hasFrameMetadata()) {
          fcp::FcpMetadataItem frameAudio;
          if (g_viewer.fcpPlayer.takeFrameAudio(frameAudio))
            imageOpsPlayFrameAudio(frameAudio);
        }
      }

      // WebM(AV1) 异步加载完成检查
      if (g_viewer.pendingWebmLoad && !g_viewer.webmPlayer.isLoading()) {
          g_viewer.pendingWebmLoad = false;
          // 迟到结果防御 — 加载期间已切到别的文件，丢弃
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
                  // 只销毁动画独占纹理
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

      // WebM(AV1) 动画帧更新 (需anim-owned保护)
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

      // FBX 3D 模型异步加载完成检查
      if (g_viewer.pendingFbxLoad && !g_viewer.fbxPlayer.isLoading()) {
          g_viewer.pendingFbxLoad = false;
          // 迟到结果防御 — 加载期间已切到别的文件，丢弃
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
                  // 只销毁动画独占纹理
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

      // FBX 模型动画/旋转帧更新 (anim-owned 保护, 软渲染节流在 player 内)
      // dt 必须用独立单调时钟 — curTime-currentTime 是渲染时刻差, 本块
      // 每轮循环都执行: 渲染后 currentTime 立即刷新 → 每轮 dt 只有 ~0.1ms,
      // 渲染/输入/物理耗时被系统性丢弃 → 动画实际速率仅 ~0.12x
      // (6s 墙钟动画只走 0.7s)
      if (g_viewer.fbxPlayer.isLoaded() &&
          g_viewer.textureIsAnimOwned && g_viewer.textureId) {
        static double s_lastFbxWall = 0;
        double nowFb = platformGetTime();
        double dtFb = s_lastFbxWall > 0 ? nowFb - s_lastFbxWall : 0;
        s_lastFbxWall = nowFb;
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
        // 预览模式帧音频消费(帧切换换曲)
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

      // 后台忙碌提示采样(#2103): 热重载/编译/插件/扩展/预加载/缩略图状态聚合
      busy::tick();

      // 脏标志优化
      {
        bool animating = g_viewer.zoomAnimating || g_viewer.rotAnimating ||
                         g_viewer.isDragging;
        bool overlayActive = g_overlay.isDrawing || g_overlay.isDraggingPoint ||
                             g_overlay.isDraggingCurve ||
                             g_overlay.hoverCurveIdx >= 0;
        bool hasVisibleCurves = hasSoftbodyCurves(g_overlay.currentCurves());
        bool softBodyActive = hasVisibleCurves || g_softbody.active;
        // 树林/草地摆动持续动画 (微风/声浪驱动) — 不可休眠
        // 挂饰摆动同理 — 不可休眠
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
                        crashrep::isCrashReportWindowOpen() ||
                        hotreload::isErrorWindowOpen() ||  // 报错窗口打开期间不休眠
                        editor::isEditorActive() ||
                        (particles::g_particleUI &&
                         (particles::g_particleUI->isPanelOpen() ||
                          particles::g_particleUI->isActive() ||
                          // RPC/扩展发射器在跑(面板可关) — 休眠=粒子帧停更
                          particles::g_particleUI->hasMainEmitters() ||
                          particles::g_particleUI->hasFsEmitters())) ||
                        plugins().hasDrawCallbacks();
        if (!g_viewer.needsUpdate && !animating && !overlayActive &&
            !hasVisibleCurves && !needsRefresh && !pendingLoad && !swayAnimating &&
            !softBodyActive && !videoPlaying && !uiActive &&
            !g_viewer.slideshowActive && // 幻灯片模式定时切图不可休眠
            g_viewer.deferredNavigateDelta.load(std::memory_order_relaxed) == 0 &&
            g_viewer.deferredNavigateAbs.load(std::memory_order_relaxed) < 0 &&
            !s_shotReq.load(std::memory_order_acquire) &&  // 截图请求须醒着消费
            !debugServerCapturePending()) {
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
      extern const char* g_uiStage;   // ui段细分标记(#9656卡顿定位,
      g_uiStage = "";                 // 每帧重置; SLOW打印在帧尾读最后段值)
      clearPerfPanelDrawMs();
      static bool s_imguiEverBuilt = false;
      // 分段诊断标记
      g_curStageStr = "plugin.render";
      // 编辑器激活时：仍然走正常renderFrame()（编辑器面板在renderFrame内渲染）
      if (editor::isEditorActive() || !s_imguiEverBuilt || shouldRebuildImGui(curTime)) {
        g_uiStage = "u.renderFrame";
        double _tRFS = platformGetTime();
        renderFrame();
        double _rfMs = (platformGetTime() - _tRFS) * 1000.0;
        if (_rfMs > 30.0)
          dbgPrint("[ui探针] renderFrame %.1fms\n", _rfMs);
        s_imguiEverBuilt = true;
        // 渲染完成后立即更新窗口命中区域：
        // 本帧新弹出的ImGui Popup（颜色调色板/下拉菜单等）此时已在g.Windows中，
        // 立即纳入命中区域，防止鼠标点击透穿到图片或桌面导致无法操作
        g_uiStage = "u.hitRegion";
        double _tHRS = platformGetTime();
        updateWindowHitRegion();
        double _hrMs = (platformGetTime() - _tHRS) * 1000.0;
        if (_hrMs > 30.0)
          dbgPrint("[ui探针] hitRegion %.1fms\n", _hrMs);
      } else {
        g_uiStage = "u.frameLogic";
        updateViewerFrameLogic();
      }
      tUI = platformGetTime() - _tUIStart;

      // 分段诊断标记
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
          // interop GL归owner线程(worker模式投递job)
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
        // 梯度说明: >33ms给1步(不给2步) — div=256柔体每步~10ms时
        // 2步=20ms GPU → 帧≥38ms锁死25fps死循环(帧慢→补步多→更慢);
        // 1步: 帧≈12ms回升→稳态70-90fps, 物理频率等效70-90Hz接近满速, 布料观感平滑。
        // 注意: >66ms 区间必须保留 1 步(不能 0) — 冷启动期大量慢帧,
        // 若 0 步则柔体永不步进 → clothReady 永不就绪 → display-gate hold 全黑。
        if (s_prevFrameTotal > 0.150)
          s_physStepsThisFrame = 0;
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
      // #9656 渲染门控: 未到期帧跳过全部 GPU pass(pmode2), 主循环只跑逻辑
      const bool doRender = dx11RenderDue();
      if (doRender) gpuprof::frameBegin(g_dx11.context);
      if (doRender && contentReady && !g_viewer.imageHidden) {
#ifdef _WIN32
        if (desktopWallpaperIsActive())
          dx11Clear(0.0f, 0.0f, 0.0f, 1.0f);
        else
#endif
          dx11Clear(0.0f, 0.0f, 0.0f, 0.0f);
        renderImage3D_Dynamic(0, 0, g_dx11.width, g_dx11.height);
      } else if (g_viewer.imageHidden) {
        // 图片隐藏模式 — 图片/阴影不渲染，清成全透明
        // （ImGui 信息栏等 UI 照常叠加；全屏粒子在独立 overlay 窗口不受影响）。
        // 不走 hold 路径：hold 帧含旧图片会被铺回造成"隐藏失败"。
        dx11Clear(0.0f, 0.0f, 0.0f, 0.0f);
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
      if (doRender) gpuprof::mark("img3d");

      // 水波/地面/天空/障碍 mask — 启动期已 prebake; 此处 sync 早退为主
      // 内容未就绪时仍可轻量 sync 停用, 但不跑重活/特效 (避免画在 hold 上错乱)
      if (contentReady) {
        const bool anyWater = hasWaterSurfaceCurves();
        const bool anyGround = hasGroundSurfaceCurves();
        const bool anySky = hasSkySurfaceCurves();
        // 障碍 mask 天空存在时同样栅格化 (#9634: 天空/海洋 pass 采样做前景遮挡);
        // atmos 云雾消费保持 Sky 优先分支不变, ripples 落点避障在天空场景同样合理
        const bool anyObstacle = hasObstacleCurves();
        const bool anyForest = hasForestSwayCurves();
        const bool anyGrass = hasGrassSwayCurves();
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
        //   其余特效槽 256² 默认)
        // Sky 1024²: 锐角AA基底1.28px (#9656); 扫描线栅格化后单次~几ms
        // 交互中(拖控制点/拖整框/手绘)锚点每帧变化 → 所属槽每帧重栅格化,
        // 交互分辨率摊薄单帧成本(Sky 1024→256), 松手后 res 恢复触发
        // 一次全精度重建 (res 参与 sync 缓存键, 自动失效重建)
        const bool curveInteract = g_overlay.isDraggingPoint ||
                                   g_overlay.isDraggingCurve ||
                                   g_overlay.isDrawing;
        const MaskJob jobs[] = {
            { fxcurvemask::Slot::Ripple, anyWater, 256 },
            { fxcurvemask::Slot::Ground, anyGround, 256 },
            { fxcurvemask::Slot::Sky, anySky, curveInteract ? 256 : 1024 },
            { fxcurvemask::Slot::Obstacle, anyObstacle, 256 },
            { fxcurvemask::Slot::Forest, anyForest,
              curveInteract ? 256 : swayrecog::kMaskRes },
            { fxcurvemask::Slot::Grass, anyGrass,
              curveInteract ? 256 : swayrecog::kMaskRes },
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
          if (particles::g_particleSystem)
            particles::g_particleSystem->setWaterMaskExpected(true); // 冻结鱼出生至mask激活
          if (particles::g_particleSystemFS)   // FS(mode5鱼)同源冻结
            particles::g_particleSystemFS->setWaterMaskExpected(true);
          if (particles::g_particleUI && particlesReadyFlag())
            particles::g_particleUI->ensureWaterRippleParticle();  // 自动路由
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
            // FS全屏系统同源mask
            // (uvLocal=false=世界系) — mode5鱼出生rejection+物理水域约束
            // 全链生效(FS不设mask则出生水外且不回归)
            if (particles::g_particleSystemFS)
              particles::g_particleSystemFS->setWaterMask(
                  fxcurvemask::cpuData(fxcurvemask::Slot::Ripple),
                  fxcurvemask::resolution(fxcurvemask::Slot::Ripple),
                  map.centerX, map.centerY, map.dispW, map.dispH,
                  map.cosR, map.sinR, false);
          } else {
            particles::g_particleSystem->clearWaterMask();
            // 无水面曲线=无mask语义, 解除鱼出生冻结(发射盒出生)。
            // ⚠曲线存在但栅格化未完成(anyWater=true)时保持冻结 — 该帧上方
            // anyWater块已置true, 此处清false会让鱼在栅格化窗口乱生。
            if (!anyWater) {
              particles::g_particleSystem->setWaterMaskExpected(false);
              if (particles::g_particleSystemFS) {
                particles::g_particleSystemFS->clearWaterMask();
                particles::g_particleSystemFS->setWaterMaskExpected(false);
              }
            }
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

      // ── 天气系统帧推进 (时间/昼夜循环 + 日月向量派生) ──
      // 切图检测: 载入该图天气参数 (.fcc.json "weather"节) + 复位动画钟
      {
        static std::string s_weatherImg;
        if (g_overlay.currentImage != s_weatherImg) {
          s_weatherImg = g_overlay.currentImage;
          weather::loadForImage(s_weatherImg);
          weather::resetAnimClock();
        }
        static double s_weatherLastT = 0.0;
        double wNow = platformGetTime();
        float wDt = (s_weatherLastT > 0.0) ? (float)(wNow - s_weatherLastT) : 0.016f;
        s_weatherLastT = wNow;
        if (wDt < 0.0f) wDt = 0.0f;
        if (wDt > 0.25f) wDt = 0.25f;
        weather::frameUpdate(wDt);
        weather::syncWeatherParticles(wDt);   // 天气→雨/雪/冰雹/闪电发射器 (#9632)
        weather::autoSaveIfChanged(wNow);
        // #10077 昼夜/天气光照快照 → 粒子受光通道 (GL owner线程消费)
        {
          const float* pl = weather::state().partLight;
          s_weatherLight[0] = pl[0];
          s_weatherLight[1] = pl[1];
          s_weatherLight[2] = pl[2];
        }
      }

      // 动态天空/体积云 — 图片区域天空替换 (水波之前: 折射/反射可采到天空)
      // 编辑器/隐藏图片/内容未就绪时暂停 (与水波/摆动同门控)
      if (doRender && contentReady && !editor::isEditorActive() &&
          !g_viewer.imageHidden && dx11sky::shouldRun()) {
        g_curStageStr = "sky";
        dx11sky::frame();
      }
      if (doRender) gpuprof::mark("sky");

      // Full-image ripples: 内容可上屏且粒子异步收尾完成后才跑
      // 编辑器激活时暂停水波(与物理/柔体/粒子一致):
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
      if (doRender && contentReady && particlesReadyFlag() && !rippleEditorActive &&
          !g_viewer.imageHidden && // 隐藏图片时水波后处理不绘制(暂停)
          dx11ripples::shouldRun()) {
        g_curStageStr = "ripples";   // 异常定位标记
        dx11ripples::Params rp;
        rp.perspective = 0.0f; // 初始化为0, 由emitter vfxE取max覆盖 (默认值1.0会导致透视永远固定)
        bool hasRippleEmitter = false;
        if (particles::g_particleSystem) {
          for (int i = 0; i < particles::g_particleSystem->getEmitterCount(); i++) {
            const auto& e = particles::g_particleSystem->getEmitter(i);
            if (e.type != (int)particles::ParticleType::Ripple || e.emitRate <= 0.0f)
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
            // (须扫完全部 emitter — 只取首个会在多 slot 时 UI 改了当前槽但渲染仍读到 vfxE=0)
            if (e.vfxE > rp.perspective) rp.perspective = e.vfxE;
            if (e.vfxF > 0.01f) rp.waveSpeed = e.vfxF * 2.5f; // 实际波速 = vfxF×2.5
            // 注意: 不 break, 扫完全部 Ripple
          }
        }
        // 注: 面板滑条值已在 particle_ui.cpp 的slider回调中实时写入emitter数据,
        // 渲染时无需用面板数据覆盖rp — emitter即真值

        if (rp.perspective < 0.0f) rp.perspective = 0.0f;
        if (rp.perspective > 1.0f) rp.perspective = 1.0f;
        // 屏幕 → 客户区 → DX backbuffer 像素 (与高度场顶左原点一致)
        float mx = 0.0f, my = 0.0f;
        {
          const auto& ms = mousesample::get(); // 统一鼠标源(固定频率平滑,帧率无关)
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
        // 翻转下鼠标X绕图像显示中心(RT像素, 与dx11FlipFrameH
        // 同轴)镜像 — 水波落点/轨迹贴合光标所见位置; 编辑器模式不镜像(同渲染
        // 门禁)。inside的RT矩形判定在居中图下自映射; mouseOnImage为图像AABB
        // 中心对称判定, 镜像不改变语义; fx mask检查用镜像值=视觉mask一致
        if (g_viewer.flipHRendered() && !editor::isEditorActive() &&
            g_viewer.screenW > 0.0f) {
          float sxScale = (float)g_dx11.width / g_viewer.screenW;
          float cxPx = (g_viewer.screenW * 0.5f + g_viewer.offsetX) * sxScale;
          mx = 2.0f * cxPx - mx;
        }
        // 鼠标轨迹水波: 水波粒子在跑 或 海洋水体模式 (#9656三轮: 海洋
        // 开启+水面mask时鼠标交互同样驱动高度场 — 无水波发射器时旧版
        // inside=false = 鼠标波纹无响应) (与面板当前选中类型无关)
        bool inside = false;
        bool down = false;
        const bool oceanRipple = weather::params().oceanEnabled &&
                                 fxcurvemask::active(fxcurvemask::Slot::Ripple);
        if (hasRippleEmitter || oceanRipple) {
            inside = (mx >= 0.0f && my >= 0.0f &&
                      mx < (float)g_dx11.width && my < (float)g_dx11.height);
            if (particles::g_particleUI && particles::g_particleUI->isImageAreaScope())
                inside = inside && g_viewer.mouseOnImage;
            if (inside && fxcurvemask::active(fxcurvemask::Slot::Ripple)) {
                inside = fxcurvemask::containsScreenPixel(
                    fxcurvemask::Slot::Ripple, mx, my);
            }
            down = mousesample::get().leftDown; // 统一按钮读取
        }
        // 海洋模式无水波发射器: 交互波默认参数 (半径收紧=细轨迹)
        if (!hasRippleEmitter && oceanRipple) {
            rp.dropRadiusPx = 8.0f;
            rp.strengthScale = 1.0f;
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
              // 强度 0.02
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
        // 冰雹: click 量级再 ×0.33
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
              if (e.type == (int)particles::ParticleType::Rain) {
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
              } else if (e.type == (int)particles::ParticleType::SnowHail) {
                // 雪花(hv0-3)不触发水波 —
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
              // 水花大小随降水强度 (#9656: 0.5×~1×, I=1与旧观感一致)
              float rad = baseRad * kWeatherRadMul
                        * std::clamp(weather::params().precipIntensity, 0.4f, 1.0f);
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
        // 风生微波: 环境风(风力/风向/湍流) + 微风 + 声浪 合成 → 定向毛细波
        // 通道量级各异: 面板风 0~30 m/s; 微风 ~0.1N; 声浪 ~1e-4N
        // (softbody/airwave 各自衰减包络), 分别归一后矢量叠加, 微波幅值 tanh 饱和
        {
          float wx = 0.0f, wy = 0.0f;   // 合成风矢量 (图片UV空间: +u=右, +v=下)
          float effTurb = 0.0f;         // 合成湍流 (面板湍流 + 微风/声浪贡献)
          bool hasWind = false;
          // 1) 面板环境风 (优先水波slot自身的per-slot风)
          if (particles::g_particleUI &&
              particles::g_particleUI->getRippleSlotWind(wx, wy, effTurb)) {
            // slot风世界 +Y=上; 图片UV +v=下 → Y 取反
            wy = -wy;
            hasWind = (wx != 0.0f || wy != 0.0f);
          }
          if (!hasWind) {
            // 无水波slot时不回退全局env_ (面板风per-slot,
            // env_.windBase恒0 — 粒子面板没有全局参数)
            effTurb = 0.0f;
          }
          // 2) 微风 (breeze): 量级 ~0.1N → ×10 归一后 tanh; 按 微风系数 影响强度
          // 3) 声浪 (direct+cloth): 量级 ~1e-4N → ×2.5 归一; 按 声浪系数 影响强度;
          //    同时作为阵风 gustAmp → 波浪移动加速+幅度增强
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
          // 幅值校准: offset≈1 与交互波同级 (折射=perturbance*offset)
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
        // 海洋水体模式: 水波渲染抑制 — 仿真继续 (交互波高度场供海洋采样),
        // 水面像素渲染由 dx11ocean 接管 (Gerstner 波面+反射/折射)
        dx11ripples::setRenderSuppressed(
            weather::params().oceanEnabled &&
            fxcurvemask::active(fxcurvemask::Slot::Ripple));
        // #9888 粒子触水事件注入DX水波场: 浮叶涟漪/雹水花/陨石爆波纹
        // (GL owner线程render()回读入队 → 此处主线程消费, injectDropAt
        // 非线程安全必须主线程; 海洋分层关闭时物理CS不产生事件)
        if (s_oceanSplit && particles::g_particleSystem) {
          static std::vector<particles::ParticleSystem::WaterDrop> s_wdrops;
          s_wdrops.clear();
          particles::g_particleSystem->drainWaterDrops(s_wdrops);
          for (const auto& wd : s_wdrops)
            dx11ripples::injectDropAt(wd.u, wd.v, wd.radius, wd.strength);
          if (!s_wdrops.empty()) {
            static int s_weN = 0;
            s_weN += (int)s_wdrops.size();
            if (logDebugEnabled() && (s_weN % 32) < (int)s_wdrops.size()) {
              static int s_wePr = 0;
              dbgPrint("[waterEvents#9888] 累计注入%d (+%zu 本帧)\n",
                       s_weN, s_wdrops.size());
              (void)s_wePr;
            }
          }
        }
        dx11ripples::frame(mx, my, inside, down, rp);
      }

      // ── #9888 海洋3D对齐: 粒子水下判定参数计算 (worker下一帧GL消费) ──
      //    对齐: P=(0,camH,0)+rd·(viewZ·k); k=水域mask中心 z=0 粒子沉水下1m
      //    d组(#9964 浮叶随波漂移): 云风向(单位向量)+峰波相速
      s_oceanSplit = dx11ocean::shouldRun();
      {
        float oa[12] = {};
        if (s_oceanSplit) {
          const weather::Params& wp = weather::params();
          const weather::State& wst = weather::state();
          const float fovV = 62.0f * 3.14159265f / 180.0f;   // ocean CB 同源
          float uMin, vMin, uMax, vMax;
          float vC = 0.75f;   // mask不可用兜底: 水域典型中带
          if (fxcurvemask::getBoundsUV(fxcurvemask::Slot::Ripple, uMin, vMin,
                                       uMax, vMax))
            vC = (vMin + vMax) * 0.5f;
          const float sinWm = sinf((wst.horizonV - vC) * fovV);
          float aspect = g_viewer.isRotated90()
              ? (float)g_viewer.baseH / (std::max)((float)g_viewer.baseW, 1.0f)
              : (float)g_viewer.baseW / (std::max)((float)g_viewer.baseH, 1.0f);
          // 水域中心在地平线下足够深才启用 (否则全水上=现状折射关闭)
          if (sinWm < -0.05f && g_dx11.height > 16) {
            float cPx = 2.0f * (float)g_dx11.height;   // 粒子相机距离(显示域高×2)
            // 锚定: 贴屏浅层最近端 z=+0.14C 恰在水面 (y=0), 浅层主体(z≤0)
            // 沉水下~0.16·camH — 鱼域整体水下✓, 比例与分辨率无关
            oa[0] = 1.0f;
            oa[1] = wp.camHeight;
            oa[2] = wp.camHeight / (cPx * 0.86f * (-sinWm));   // k m/px
            oa[3] = cPx;   // #9888 A.w=相机距离px(oceanSurfPx水面投影线消费)
            oa[4] = wst.horizonV;
            oa[5] = fovV;
            oa[6] = aspect;
            oa[7] = (std::max)(wp.waveHeight, 0.05f);   // 波高软过渡带(m)
            // #9964 浮叶随波漂移: 云风向(与FFT波传播/体积云漂移同源,
            // dx11_ocean_fft L474同判定; 静风wl≤0.5方向未定义→零向量=零漂移)
            // + 峰波相速 c=√(g·λ/2π)·waveSpeed (λ=级联0峰波长, FFT L491同源)
            float wlW = sqrtf(wst.cloudWindX * wst.cloudWindX
                              + wst.cloudWindZ * wst.cloudWindZ);
            if (wlW > 0.5f) {
              oa[8] = wst.cloudWindX / wlW;
              oa[9] = wst.cloudWindZ / wlW;
            }
            float peakLen = (std::max)(wp.waveLength, 4.0f);
            oa[10] = sqrtf(9.81f * peakLen / 6.2831853f) * wp.waveSpeed;
            oa[11] = 0.0f;
          }
        }
        for (int i = 0; i < 12; i++) s_oceanAlignParams[i] = oa[i];
      }

      // ── 粒子overlay合成前移 (#9657 鱼群水下): 涟漪后/海洋前 —
      //    海洋pass在其水面mask内重绘水面(折射采样下方场景), 粒子合成
      //    先于海洋 → 鱼群落入折射底部=水下观感; 雨丝入水即隐(交互波纹
      //    表现落点); 非海洋帧顺序不变(粒子仍在涟漪之上)。
      //    纹理为本帧粒子渲染尚未更新前的上一帧内容(16ms滞后不可感)。
      static int s_overlayX = 0, s_overlayY = 0, s_overlayW = 0, s_overlayH = 0;
      int partOX = s_overlayX, partOY = s_overlayY;
      int partOW = s_overlayW, partOH = s_overlayH;
      // ImageArea 已算好图片像素矩形; 勿因「铺满屏」误判回退成全屏
      if (partOW <= 0 || partOH <= 0) {
        partOX = 0; partOY = 0;
        partOW = g_dx11.width; partOH = g_dx11.height;
      }
      if (contentReady && s_particleTex && !g_viewer.imageHidden) {
        float map8[8] = {};
        ID3D11ShaderResourceView* msrv = nullptr;
        dx11DrawTexturedRectMasked(s_particleTex, partOX, partOY, partOW, partOH,
                                   true, s_particleUseInteropFlip, msrv, msrv ? map8 : nullptr);
      }
      if (doRender) gpuprof::mark("ripple");

      // 海洋折射底部注入粒子overlay (#9657/#9660: 不用后台缓冲重捕获 —
      // 图片模式基图非每帧重绘, 重捕会把上一帧海洋输出引入折射=反馈
      // 累积颗粒化; 直接传SRV给shader在折射采样处按overlay矩形合成)
      // #9888 3D判定: t5=水下层(s_fishTex, MRT分层) — 只有3D位置在水面
      // 之下的粒子进入折射 (鱼群水下/雨滴入水); 水上粒子海洋后直绘。
      // 鱼层强制PBO回读行序(row0=GL底) → partFlip=true (overlay_vs同语义,
      // ps_ocean puv.y翻转); interop单附件FBO承载不了MRT, 无flip=false分支。
      // FCC_OCEAN_NO_PART=1: 诊断开关 — 禁用t5粒子注入定位水下合成问题
      if (dx11ocean::shouldRun()) {
        static int s_noPart = -1;
        if (s_noPart < 0) {
          s_noPart = 0;
          if (const char* e = getenv("FCC_OCEAN_NO_PART"))
            if (*e) s_noPart = atoi(e);
        }
        dx11ocean::setParticleOverlay(
            (s_fishTex && !s_noPart) ? dx11GetTextureSRV(s_fishTex) : nullptr,
            true, partOX, partOY, partOW, partOH);
      }

      // 海洋/湖泊水体 (水波特效进阶版) — 水面 mask 内以 3A 海洋渲染替换:
      // Gerstner 多向波 + 交互波(鼠标/雨/声浪) + 平面反射(含天空) + 折射/泡沫
      // (在 ripples 之后: 仿真已推进, 高度场本帧最新; scene 含天空 pass 输出)
      if (doRender && contentReady && !rippleEditorActive &&
          !g_viewer.imageHidden && dx11ocean::shouldRun()) {
        g_curStageStr = "ocean";
        dx11ocean::frame();
        // 海洋帧后水面mask内直绘粒子层 (#9656五轮 → #9888 3D判定重构):
        // 海洋pass重绘水面mask区域覆盖先行overlay合成 → 在水面mask内再
        // 直绘恢复。直绘内容=水上层 (海洋模式MRT分流, 鱼已进折射层t5,
        // 不在此直绘=无重影); 非海洋帧不走此路径(单层=全部粒子)。
        // map8=图片放置 (与makeImageXform同公式)。
        if (s_particleTex) {
          if (ID3D11ShaderResourceView* wmask =
                  fxcurvemask::srv(fxcurvemask::Slot::Ripple)) {
            float scX2 = (float)g_dx11.width /
                         (float)(g_viewer.screenW > 0 ? g_viewer.screenW : 1);
            float scY2 = (float)g_dx11.height /
                         (float)(g_viewer.screenH > 0 ? g_viewer.screenH : 1);
            float rotRad = g_viewer.rotation * 3.14159265f / 180.0f;
            float mapRow8[8] = { 1.0f, 0.0f,
                            (g_viewer.screenW * 0.5f + g_viewer.offsetX) * scX2,
                            (g_viewer.screenH * 0.5f + g_viewer.offsetY) * scY2,
                            (std::max)(1.0f, g_viewer.baseW * g_viewer.scale * scX2),
                            (std::max)(1.0f, g_viewer.baseH * g_viewer.scale * scY2),
                            cosf(rotRad), sinf(rotRad) };
            dx11DrawTexturedRectMasked(s_particleTex, partOX, partOY, partOW, partOH,
                                        true, s_particleUseInteropFlip, wmask, mapRow8);
          }
        }
      }
      if (doRender) gpuprof::mark("ocean");

      // 树林/草地 随风摆动 (纯GPU后处理, 在水波之后/粒子之前)
      // 风源合成: 仅 微风 + 声浪 — 不存在全局风力/风向/风湍流数据,
      // 粒子面板风是 per-slot 的(属粒子特效), 不作为摆动风源
      // 挂饰gate与粒子init解耦: 挂饰为纯DX11后处理, 不依赖GL粒子系统 —
      //   无粒子配置的图没人kickParticleInitAsync→stage永0, 若以
      //   s_partFinishStage>=4 为条件挂饰会被永久拦截。粒子未就绪时粒子层
      //   本就不绘制, 不存在覆盖问题.
      const bool ornRun = doRender && contentReady && !editor::isEditorActive() &&
                          !g_viewer.imageHidden && // 隐藏图片时挂饰不绘制
                          dx11orn::shouldRun();
      // TEMP诊断(节流5次): ornRun各条件值
      {
        static int s_dbgOrnGate = 0;
        if (s_dbgOrnGate++ < 5)
          dbgPrint("[挂饰#1697] ornRun判定: contentReady=%d partStage=%d "
                   "editor=%d ornRun=%d\n",
                   (int)contentReady, s_partFinishStage,
                   (int)editor::isEditorActive(), (int)ornRun);
      }
      // 摆动与粒子stage解耦 (同挂饰gate — 摆动是纯DX11
      //   后处理, 不依赖GL粒子系统; 无粒子配置的图 kickParticleInitAsync
      //   无人调用 → s_partFinishStage 恒0 → 识别/摆动会被永久拦截)
      if (doRender && contentReady && !editor::isEditorActive() &&
          !g_viewer.imageHidden && // 隐藏图片时摆动后处理不绘制(暂停)
          dx11sway::shouldRun()) {
        g_curStageStr = "sway";      // 临时异常定位标记
        dx11sway::Params sp;
        {
          g_curStageStr = "sway-params";  // 临时: sp构造力源定位
          float wx = 0.0f, wy = 0.0f;   // 合成风矢量 (图片UV空间: +u=右, +v=下)
          float effTurb = 0.0f;         // 湍流 (微风/声浪脉动贡献)
          bool hasWind = false;
          float gustNorm = 0.0f;
          {
            // 1) sway 专用微风发生器 — 不用 getBreezeForce(其发生器 tick
            //   挂在柔体物理步进 updateSoftBody 里, 柔体门控 GPU 积压
            //   >150ms 时 0 步跳过 → 微风停发 → windAmp 衰减 → 树 θ 自由
            //   衰减 3s 停; sway 每帧跑, 自带发生器不断供)。摆动不应用微风
            //   "持续时间/间隔"阵发参数 — 幅度=档位区间 [min,max] 缓慢随机
            //   游走 + 1s 平滑 (无 sin(πt) 包络无间歇), 方向每 2s 缓选交由
            //   内部旋转低通; windEnabled=false → 目标归 0 平滑停风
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
            // 归一参考 = 滑条满量程 1 牛顿 ×forceFactor —
            //   若 bMax=windForceMax*forceFactor 分子分母同随档位缩放,
            //   bNorm 恒满档, 档位信息全丢; 固定量程后 bNorm=用户档位
            //   幅度 ∈[0,1] 线性可视
            float bMax = 1.0f * g_config.forceFactor;
            float bNorm = (bMax > 1e-9f)
                              ? (std::min)(bMagInst / bMax, 1.0f)
                              : (bMagInst > 1e-7f ? 1.0f : 0.0f);
            // 幅度线性跟随风力档位 — 0.001档≈静止,
            //   1档满摆, 全程单调可辨(无可见性底线)。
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
            sp.windDirX = 0.0f;   // 无风源时默认风向向上(底部固定摆)
            sp.windDirY = -1.0f;
          }
          // 无假风幅底线 — 树=有状态弹簧,
          //   风停(amp=0)后靠惯性继续摆动慢慢停; 假底线使树永不受"失去
          //   外力"(永被强制驱动), 且声浪幅值波动直接调制树摆幅=抽搐。
          //   草的常在活感由 shader bladeTheta 呼吸底噪提供(不乘风幅)。
          float wAbs = sqrtf(wx * wx + wy * wy);
          sp.windAmp = (wAbs > 1e-6f) ? tanhf(0.25f * wAbs) : 0.0f;
          sp.windSpeed = wAbs;   // 草频率档位判据 (等效风速)
          if (effTurb > 2.0f) effTurb = 2.0f;
          sp.windTurb = effTurb;
          sp.gustAmp = 1.5f * gustNorm;
        }
        // 诊断: FCC_WIND_AMP=<0~1> 无音频环境注常值测试风
        //   (摆动带风的帧率剖析用)
        {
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
        g_curStageStr = "sway-frame";    // 临时: frame定位
        dx11sway::frame(sp);
        g_curStageStr = "sway-done";     // 临时: frame后
      }
      // 挂饰 GPU 摆动 — 独立于 sway (树林/草地与挂饰可不同时存在):
      // 力源: 柔体最终合成风(微风+声浪direct, per-image参数,
      // 已含sin包络 — 与柔体取同一份输出!) + 图片拖动惯性(柔体imageVel同源)
      if (ornRun) {
        g_curStageStr = "ornament";  // 临时异常定位标记
        dx11orn::Params op;
        {
          float wx = 0.0f, wy = 0.0f;   // 合成力矢量 (图片UV空间: +u=右, +v=下)
          bool hasF = false;
          float gustNorm = 0.0f;
          float effTurb = 0.0f;
          {
            // 1) 柔体最终合成风力 (g_config 已被 per-image 参数覆盖:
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
            // 3) 图片拖动惯性 (柔体 imageVel 同源):
            //    拖动图片 → 惯性反向甩动挂饰 (拖右→挂饰向左甩), 幅度与柔体一致感
            float ivx = getSoftBodyImageVelX();
            float ivy = getSoftBodyImageVelY();
            float ivMag = sqrtf(ivx * ivx + ivy * ivy);
            if (ivMag > 1e-3f) {
              // 归一: |vel|~1 轻拖 ~10 重拖; tanh 饱和防爆炸
              float iNorm = tanhf(ivMag * 0.45f);
              wx -= (ivx / ivMag) * iNorm * 18.0f;   // 反向=惯性甩动
              wy -= (ivy / ivMag) * iNorm * 18.0f;
              hasF = true;
              gustNorm = (std::max)(gustNorm, iNorm);  // 猛甩→阵风颤动增强
              effTurb = (std::max)(effTurb, 0.6f * iNorm);
            }
            // 声浪期间挂饰晃动幅度压档
            //   ×0.15
            if (aNorm > 0.05f) {
                wx *= 0.15f;
                wy *= 0.15f;
                gustNorm *= 0.15f;
                effTurb *= 0.15f;
            }
            // 除风向合成外, 增加独立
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
            // 无微风/声浪/惯性时挂饰应基本静止(挂饰≠树草, 悬垂物
            // 无风即静)! 仅留0.03级微颤防死板.
            // (sway 的 kSwayMinAmp 底线独立保留互不影响)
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
      if (doRender) gpuprof::mark("swayorn");
      tMesh = platformGetTime() - t3DStart;

      // 粒子系统渲染 (异步收尾完成前不碰 GL/DX, 避免出图后卡顿)
      g_curStageStr = "particle";
      double _tPartStart = platformGetTime();
      // (s_overlayX/Y/W/H 已提升至涟漪后合成点之前 — #9657 粒子合成前移海洋下)
      // 优先: WGL_NV_DX_interop2 零拷贝 (GL直接写DX共享纹理) → 可达接近无粒子帧率
      // 回退: FBO→PBO→CPU→streaming DX纹理 (旧路径, ~120fps上限)
      // (PBO缓冲s_pwPx/interop翻转s_particleUseInteropFlip在
      //  基础设施区, worker/legacy两路共用)
      // 特效级别=无 — 粒子渲染全跳过; 但需在GL ctx内执行一次 killAll
      // (清空活跃粒子+清掉 overlay 纹理, 否则残影冻结在屏上)
      if (aq::effectsDisabled() && s_particleInitDone && glParticleCtx &&
          particles::g_particleSystem && s_particleTex &&
          !g_viewer.isVideo && !g_viewer.isAnimatedGif) {
        // killAllParticles含GL → 归owner线程 ([&]捕获main域static, 生存期=进程)
        particles::particleRunOnOwner([&] {
          particles::g_particleSystem->killAllParticles();
          if (particles::g_particleSystemFS)   // FS粒子一并清场
            particles::g_particleSystemFS->killAllParticles();
        });
        if (s_particleTex && s_particleTex != s_particleInterop.dxTexId)
          dx11DestroyTexture(s_particleTex);
        s_particleTex = 0;
        s_particleTexW = 0;
        s_particleTexH = 0;
        s_pwPxSize = 0;   // (buffer容量保留, 复位标记)
        if (s_fishTex) {                  // 水下层一并清理 (#9888)
          dx11DestroyTexture(s_fishTex);
          s_fishTex = 0;
          s_fishTexW = s_fishTexH = 0;
        }
        if (s_fsParticleTex) {                // FS纹理一并清理
          dx11DestroyTexture(s_fsParticleTex);
          s_fsParticleTex = 0;
          s_fsParticleTexW = s_fsParticleTexH = 0;
        }
        dx11FsOverlayClearPresent();          // 隐藏前清空交换链(防重显闪旧帧)
        platformFsOverlayHide();               // overlay隐藏
      }
      static bool s_nvClosedForVideo = false;
      if (!(g_viewer.isVideo || g_viewer.isAnimatedGif) && s_nvClosedForVideo) {
        s_nvClosedForVideo = false;
        if (glParticleCtx && s_particleInitDone) {
          // interop GL归owner线程
          particles::particleRunOnOwner(
              [&] { particleInteropOpen(s_particleInterop); });
        }
      } else if (g_viewer.isVideo || g_viewer.isAnimatedGif) {
        s_nvClosedForVideo = true;
      }
      // ===== FCC_FISHSCENE 真实场景注入钩子 =====
      // 离线基准(GL侧仅~2.3ms@4K)无法复现"鱼/鱼群致3000+fps暴降"类问题
      // → 本钩子在正式帧循环内注入完整用户场景, fpsprobe测端到端帧率。
      //   1=鱼群fsv8鲑鱼群×60+水波emitter+全屏水mask (用户完整水景)
      //   2=仅水波emitter+全屏水mask          (对照: 水波链路单独成本)
      //   3=仅鱼群fsv8×60+全屏水mask          (对照: 鱼链路单独成本)
      //   4=fsv7锦鲤群×26+fsv8×60 双群+水波+mask (用户多slot叠加场景)
      // 用法: set FCC_FISHSCENE=1 & fcc.exe 图.jpg --log --no-exit --exit-sec 20
      {
        static int s_fsMode = -2;             // -2=env未读, -1=未设置, >0=场景号
        static bool s_fsDone = false;
        static int s_fsFrame = 0;             // 漂移诊断帧计数(60fps)
        if (s_fsMode == -2) {
          s_fsMode = -1;
          if (const char* e = getenv("FCC_FISHSCENE"))
            if (*e) s_fsMode = atoi(e);
        }
        if (s_fsMode > 0 && !s_fsDone && contentReady && s_particleInitDone &&
            s_partFinishStage >= 4 && particles::g_particleSystem &&
            particles::g_particleUI) {
          s_fsDone = true;
          if (s_fsMode >= 1 && s_fsMode <= 5) {
            // 全屏水域mask: 鱼出生rejection+活动域限制+折射/俯视/变暗全链路
            // (须传真实全屏桌面矩形center/disp — (0,0,1,1)规范化参数
            //  在图片矩形域采样下退化为1×1矩形, waterFish判定全灭)
            static uint8_t s_fsWater[64 * 64];
            memset(s_fsWater, 255, sizeof(s_fsWater));
            float fsW = (float)(g_dx11.width > 0 ? g_dx11.width : 3840);
            float fsH = (float)(g_dx11.height > 0 ? g_dx11.height : 2160);
            particles::g_particleSystem->setWaterMask(
                s_fsWater, 64, fsW * 0.5f, fsH * 0.5f, fsW, fsH, 1.0f, 0.0f, true);
          }
          if (s_fsMode == 1 || s_fsMode == 2 || s_fsMode == 4 || s_fsMode == 5) {
            // 水波emitter: 驱动 dx11ripples::frame(DX高度场+ps_render) + GL同源sim
            particles::EmitterConfig rc{};
            rc.type = (int)particles::ParticleType::Ripple;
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
            ec.type = (int)particles::ParticleType::Fish;
            ec.shape = particles::EmitterShape::Box;
            ec.textureIndex = fsv;      // 相对变体索引 (upload加TEX_FISH基)
            ec.maxParticles = count;
            ec.emitRate = particles::getFishEmitRate(fsv);
            ec.sizeOverride = 10.0f;    // getFishSizeBase统一=10
            ec.speedOverride = -1.0f;
            ec.massOverride = 0.0f;
            float dA, dB, dC;
            particles::getDefaultVfx(particles::ParticleType::Fish, dA, dB, dC);
            ec.vfxA = particles::getFishSwimHz(fsv);   // 尾摆频率(物种表)
            ec.vfxB = dB; ec.vfxC = dC;
            ec.vfxD = particles::getDefaultVfxD(particles::ParticleType::Fish);
            ec.vfxE = particles::getDefaultVfxE(particles::ParticleType::Fish);
            ec.vfxF = particles::getDefaultVfxF(particles::ParticleType::Fish);
            ec.emitPositionMode = 0;
            ec.posX = 0.0f; ec.posY = 0.0f; ec.posZ = 0.0f;
            float sw = (float)(g_viewer.screenW > 0 ? g_viewer.screenW : g_dx11.width);
            float sh = (float)(g_viewer.screenH > 0 ? g_viewer.screenH : g_dx11.height);
            ec.sizeX = sw * 0.30f; ec.sizeY = sh * 0.30f; ec.sizeZ = 40.0f;
            particles::g_particleSystem->addEmitter(ec);
          };
          // 诊断: mode4固定位置/任意模式鱼注入 (透视跳变复现: 上部圆盘锦鲤群+洄游群)
          auto addFishAt = [&](int fsv, int count, int mode,
                               float px, float py, float sx, float sy) {
            particles::EmitterConfig ec{};
            ec.type = (int)particles::ParticleType::Fish;
            ec.shape = particles::EmitterShape::Box;
            ec.textureIndex = fsv;
            ec.maxParticles = count;
            ec.emitRate = particles::getFishEmitRate(fsv);
            ec.sizeOverride = 10.0f;
            ec.speedOverride = -1.0f;
            ec.massOverride = 0.0f;
            float dA, dB, dC;
            particles::getDefaultVfx(particles::ParticleType::Fish, dA, dB, dC);
            ec.vfxA = particles::getFishSwimHz(fsv);
            ec.vfxB = dB; ec.vfxC = dC;
            ec.vfxD = particles::getDefaultVfxD(particles::ParticleType::Fish);
            ec.vfxE = particles::getDefaultVfxE(particles::ParticleType::Fish);
            ec.vfxF = particles::getDefaultVfxF(particles::ParticleType::Fish);
            ec.emitPositionMode = mode;
            ec.posX = px; ec.posY = py; ec.posZ = 0.0f;
            ec.sizeX = sx; ec.sizeY = sy; ec.sizeZ = 40.0f;
            particles::g_particleSystem->addEmitter(ec);
          };
          if (s_fsMode == 1 || s_fsMode == 3) addFishSchool(8, 60);
          if (s_fsMode == 4) { addFishSchool(7, 26); addFishSchool(8, 60); }
          // 5=mode4上部圆盘锦鲤群+洄游群(UI mode4/物理mode3)+水波+全屏mask
          // (透视上小下大复现: 群锚Lissajous纵向游走→尺寸连续缩放, 观测跳变)
          if (s_fsMode == 5) {
            float sw5 = (float)(g_viewer.screenW > 0 ? g_viewer.screenW : g_dx11.width);
            float sh5 = (float)(g_viewer.screenH > 0 ? g_viewer.screenH : g_dx11.height);
            addFishAt(7, 24, 4, 0.0f, sh5 * 0.18f, sw5 * 0.16f, sh5 * 0.12f);
            addFishAt(9, 30, 4, 0.0f, 0.0f, sw5 * 0.30f, sh5 * 0.30f);
          }
          particles::g_particleUI->setActive(true);   // 复活全帧渲染路径(否则空闲休眠)
          dbgPrint("[fishscene] mode=%d injected (1=鱼+水 2=仅水 3=仅鱼 4=双群+水 5=mode4透视repro)\n", s_fsMode);
        }
        // 漂移诊断: 每300帧输出鱼群质心/平均
        // 速度/散布 — 质心持续单向移动=整体漂移; FCC_FISHDRIFT=1独立门控
        // (不注入场景 → 配合用户图+.fcc_cache自动加载=复现真实用户配置);
        // 注意: 主线程此点GL ctx未绑定, 无ctx的glBindBuffer/GetBufferSubData
        // =静默no-op→buf全零nF=0, 必须显式MakeContextCurrent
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
        // 诊断(临时): 鱼透视尺寸跳变定位 — 每15帧回读全部鱼槽24f原始数据+
        // uniform快照+emitter块, 追加写CWD/fishsize_diag.txt (离线Python重放VS尺寸
        // 公式, 逐帧因子分解定位跳变源)。FCC_FISHSIZE=1门控, 2400帧后自动停止。
        static int s_fszMode = -2;   // -2=env未读, 0=off, 1=on
        if (s_fszMode == -2) {
          s_fszMode = 0;
          if (const char* e = getenv("FCC_FISHSIZE"))
            if (*e) s_fszMode = (atoi(e) > 0) ? 1 : 0;
        }
        if (s_fszMode > 0 && s_fsFrame < 30000 && contentReady &&
            s_particleInitDone && s_partFinishStage >= 4 &&
            particles::g_particleSystem && glParticleCtx &&
            (s_fsFrame % 30) == 0 && s_fsFrame > 0) {
          glfwMakeContextCurrent(glParticleCtx);
          std::vector<float> ds;
          int nFish = particles::g_particleSystem->dumpFishDiagnostics(ds);
          // FS第二系统(mode5扩展FS发射器)同dump — FS粒子诊断
          std::vector<float> dsF;
          int nFishF = 0;
          if (particles::g_particleSystemFS) {
            nFishF = particles::g_particleSystemFS->dumpFishDiagnostics(dsF);
            glfwMakeContextCurrent(nullptr);
          } else {
            glfwMakeContextCurrent(nullptr);
          }
          FILE* df = fopen("fishsize_diag.txt", "a");
          if (df) {
            fprintf(df, "F %d %d", s_fsFrame, nFish);
            for (float v : ds) fprintf(df, " %.6g", v);
            fprintf(df, "\nFf %d %d", s_fsFrame, nFishF);
            for (float v : dsF) fprintf(df, " %.6g", v);
            fprintf(df, "\n");
            fclose(df);
          }
        }
        s_fsFrame++;
      }
      // gate松弛 — pwMode下isActive即可入(s_pwReady要等part2的2.2s
      // phys账), 使首帧post发生在worker part1完成后即刻被消费(正确scope尺寸
      // +场景快照路径), 鱼与出图同屏; legacy仍等stage>=4(时序稳定)
      // ★早期post: pwMode下dimsLoaded即可入(无需contentReady) — 帧参数只
      // 需图像尺寸算ImageArea RT, 不需图像内容; worker哑帧等精确RT尺寸,
      // 早post避免哑帧退回4K屏幕尺寸(33MB回读+宽高比错位)
      // (扩展FS发射器): 门控须含 hasFsEmitters() — 脚本/RPC 注册的 FS 发射器
      // 面板未开时 isActive()=false, 若只按isActive门控主循环不投递粒子帧
      // → FS pass 永不执行(右键菜单开关扩展FS层不依赖粒子面板)。
      // (主系统RPC发射器): hasMainEmitters() 同理 — lua扩展在主系统直加的
      // 发射器/emitter须触发粒子帧投递, 否则主系统pass死区(update不跑)。
      const bool extEmitterGate =
          particles::g_particleUI &&
          (particles::g_particleUI->hasFsEmitters() ||
           particles::g_particleUI->hasMainEmitters());
      if ((contentReady || (s_pwMode && g_viewer.dimsLoaded)) &&
          s_particleInitDone &&
          (particlesReadyFlag() ||
           (s_pwMode && particles::g_particleUI &&
            (particles::g_particleUI->isActive() || extEmitterGate))) &&
          particles::g_particleUI && glParticleCtx &&
          (particles::g_particleUI->isActive() || extEmitterGate) &&
          !aq::effectsDisabled() &&
          !g_viewer.isVideo && !g_viewer.isAnimatedGif) {
        int particleW = g_dx11.width;
        int particleH = g_dx11.height;
        if (particleW < 1) particleW = 1;
        if (particleH < 1) particleH = 1;

        // ImageArea: 粒子 RT = 图片在屏幕上的实际像素矩形 (拖动/缩放每帧更新)
        s_overlayX = 0; s_overlayY = 0; s_overlayW = particleW; s_overlayH = particleH;
        bool imgAreaRT = false;   // ImageArea: 帧末按最终FBO推imgContentRect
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

          // RT尺寸上限+块量化 — 防放大280%+帧率断崖(4000→7fps)
          // 问题1: RT=图片AABB, 放大后AABB线性增长(4K图2.8x→11520x6480=7500万像素);
          //        每帧clear+render+lock/flush+CopyResource≈3亿B带宽, part=13~205ms
          // 问题2: 浮点scale微抖使RT每帧±几px → interop共享纹理每帧销毁重建+重注册
          //        (300MB级纹理, 单次放大过程207+次重建)
          // 方案A: 像素数封顶=屏幕像素×2 (2x基线179fps); 超出按sqrt等比缩小,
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
          // 方案B: 分配尺寸块量化+滞回 — 块内抖动零重建; 只在升块/降到一半以下时重建。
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
          // 内容域矩形延后到云雾降采样之后按最终FBO尺寸推送(见下方imgAreaRT)
          imgAreaRT = true;
        }
        // 性能: 体积云雾(低频程序化内容)用半分辨率 RT 渲染, overlay 矩形不变(线性上采样)
        // 只在场景仅含低频体积类型时启用 — 雨雪/火花等需像素清晰度, 不降采样
        // 云雾 fragment 开销 ∝ RT像素数, 800→400 省 4×, 视觉近无损(云絮是低频柔和的)
        // t15水波粒子与云雾同为低频体积内容(低频环纹+软折射, 无高频细节),
        // 烟雾+水波slot共存时不降采样会: 全分辨率RT(3584x2176)×5-6层堆叠
        // ×10步raymarch → pres 8-12ms。放行t15 → RT 1/4 → fragment 16×↓,
        // 视觉与云雾降采样同论据(低频无损)。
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
          // 滞回仅适用于"低频缺席且无任何高频内容"的空窗 —
          // 高频类型(烟花/雨/火星等)在场时必须立即恢复全分辨率RT, 否则从
          // 云雾/水波切到烟花后前2秒烟花以1/4分辨率渲染再4x拉伸(前几秒烟花
          // 分辨率非常低)。高频在场→立即关, RT重建一次性成本可接受。
          static bool s_lowFreqDownsample = false;
          static double s_lastLowFreqSeen = 0.0;
          if (onlyCloudFog) {
            s_lowFreqDownsample = true;
            s_lastLowFreqSeen = curTime;
          } else if (s_lowFreqDownsample &&
                     (activeVolEmitters < 0 ||
                      curTime - s_lastLowFreqSeen > 2.0)) {
            // activeVolEmitters==-1: 有活跃高频发射器(需像素清晰度) → 立即恢复
            // ==0: 无任何活跃发射(空窗) → 保留2秒滞回防slot开关抖动重建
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

        // 推送内容域矩形(居中世界系, =本帧最终FBO=CS世界域) — b1p钉住粒子
        // 锚点绝对定位基准(setImgContentRect)+world_info暴露(方块出生后固定
        // 零重建#9501)。
        // ⚠不变式: imgContentRect≡实际FBO(cap/量化/云雾降采样全部生效后的
        // 最终尺寸)。锚点分数≡RT分数, overlay整幅RT→AABB拉伸精确逆映射 →
        // ≡屏幕分数; 尺寸锚size=锚×imgRect.h×1080/rtH≡锚×1080出生定死,
        // 屏上大小∝AABB_H — cap/量化滞回/窗口resize全免疫。
        // 反例(#9513根因): imgRect若用量化前cap尺寸, 量化滞回期RT分配滞留
        // 大于图片(实测1344 vs 668) → 锚点压至RT中央半高+屏上半尺寸, 且每次
        // RT量化步进锚点屏上±5%跳动=缩放方块闪烁。
        if (imgAreaRT && particles::g_particleSystem) {
          particles::g_particleSystem->setImgContentRect(
              -(float)particleW * 0.5f, -(float)particleH * 0.5f,
              (float)particleW, (float)particleH);
        }


        // 60Hz 粒子更新足够; 240Hz 上下文切换会拖垮展示帧率
        static double s_particleBudget = 0;
        static double s_particleStamp = 0;
        if (s_particleStamp <= 0) s_particleStamp = curTime;
        s_particleBudget += curTime - s_particleStamp;
        s_particleStamp = curTime;
        const double kParticleInterval = 1.0 / 60.0;
        // 无纹理旁路仅用于bootstrap(首帧强制产纹理)。FS-only场景
        // (直接开鱼缸图)主系统纹理s_particleTex恒0, 若按纹理存在判定,
        // 高帧率下每渲染帧都post → worker单槽s_pwFrame被覆盖, 已扣预算的
        // dt丢失 → 模拟时间∝worker吞吐/主循环帧率(222fps下env.time比率仅
        // 0.228, 鱼速帧率强相关)。FS纹理存在后同样回落60Hz节流。
        bool runParticleFrame = (s_particleBudget >= kParticleInterval) ||
                                (!s_particleTex && !s_fsParticleTex);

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
          // ===== 主线程零GL — 先消费worker产出, 再投递本帧 =====
          // 纪律: 严格"先消费后投递" — worker仅在post后活跃, 主线程消费期间
          // worker空闲, s_particleInterop.dxTexId/s_pwPx无并发访问。
          {
            bool hasNew = false;
            PwResult r;
            {
              std::lock_guard<std::mutex> lk(s_pwMtx);
              // #9882 根修(风主: 关vsync不限帧率时粒子系统非常卡顿): 旧版在
              // 锁内无条件推进 s_pwConsumedSeq 后才判 doRender — 落在跳帧迭代
              // (mode2渲染门控下约半数迭代 doRender=false)的 worker 结果被静默
              // 丢弃且永不补消费 = ~50% 粒子帧丢失(60Hz→随机20-30Hz纹理更新)
              // = 严重卡顿; vsync/上限模式 doRender 恒true零影响。
              // 现: doRender=false 的迭代不取结果(单槽保留), 下个渲染帧消费
              // 最新 — 落实"#9656 跳帧时不消费留单槽"的原设计意图。
              if (doRender && s_pwResultSeq != s_pwConsumedSeq) {
                r = s_pwResult;
                s_pwConsumedSeq = s_pwResultSeq;
                hasNew = true;
              }
            }
            if (hasNew) {
              s_pwStatConsumed++;   // #9882 节律诊断
              consumeParticleGLResult(r);
            }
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
          bool pwPostDeferred = false;
          {
            std::lock_guard<std::mutex> lk(s_pwMtx);
            // dt合并守恒 — worker未消费上一帧(单槽仍valid)时新dt累加
            // 进待处理帧而非覆盖: 覆盖=已扣预算(s_particleBudget清零)的dt凭空
            // 蒸发 → 模拟时间变慢且∝worker吞吐/post率。上限0.25s与上方stall
            // 恢复语义一致(极慢worker下一次大步进, 有界不爆)。
            // #9882 单飞行帧纪律: 上一结果未被消费(跳帧期)时不投递新帧 —
            // 否则 worker 立即开写 s_pwPx/s_fsPwPx, 与主线程稍后消费旧结果的
            // 读取并发(撕裂帧); dt退还budget守恒, 渲染帧到来即投递, 模拟时间
            // 零损失(粒子纹理更新率自适应=渲染帧率封顶, 显示看不到的不白算)。
            if (s_pwResultSeq != s_pwConsumedSeq) {
              pwPostDeferred = true;
            } else {
              if (s_pwFrameValid)
                s_pwFrame.dt = (std::min)(s_pwFrame.dt + particleDt, 0.25f);
              else
                s_pwFrame.dt = particleDt;
              s_pwFrame.w = particleW;
              s_pwFrame.h = particleH;
              s_pwFrameValid = true;
            }
          }
          if (pwPostDeferred) {
            s_pwStatDeferred++;   // #9882 节律诊断
            s_particleBudget = particleDt;   // dt退还(budget仅主线程读写, 锁外安全)
          } else {
            static bool s_z6FirstPost = false;
            if (!s_z6FirstPost) {
              s_z6FirstPost = true;
              dbgPrint("[Z6c t=%6.0fms] 主循环首帧post %dx%d\n",
                       (platformGetTime() - g_fccBootT0) * 1000.0, particleW,
                       particleH);
            }
            s_pwCv.notify_all();
          }
        } else {
          // ===== legacy(auto-test/诊断): 主线程直跑GL核心+立即消费 =====
          if (doRender) {
            PwResult r = runParticleGLCore(particleW, particleH, particleDt);
            consumeParticleGLResult(r);
          } else {
            // #9882: 跳帧迭代未跑GL核心 — dt退还budget守恒(mode2下模拟
            // 时间不随渲染门控丢帧而变慢)
            s_particleBudget = particleDt;
          }
          glfwMakeContextCurrent(nullptr);
        }
        } // runParticleFrame — 跳过的帧复用上一张粒子纹理叠加
      } // particles active

      // 粒子未激活时清理残留纹理
      // FS纹理清理+overlay隐藏
      // 面板未开但有 FS 发射器(脚本注册的FS发射器)时禁止清理/隐藏 — 否则FS层不可见
      if (particles::g_particleUI && !particles::g_particleUI->isActive() &&
          !particles::g_particleUI->hasFsEmitters()) {
        if (s_fsParticleTex) {
          dx11DestroyTexture(s_fsParticleTex);
          s_fsParticleTex = 0;
          s_fsParticleTexW = s_fsParticleTexH = 0;
        }
        dx11FsOverlayClearPresent(); // 隐藏前清空交换链(防重显闪旧帧)
        platformFsOverlayHide();
      }
      if (particles::g_particleUI && !particles::g_particleUI->isActive() &&
          !particles::g_particleUI->hasFsEmitters() &&
          !particles::g_particleUI->hasMainEmitters() && s_particleTex) {
        if (s_particleTex != s_particleInterop.dxTexId)
          dx11DestroyTexture(s_particleTex);
        s_particleTex = 0;
        s_particleTexW = 0; s_particleTexH = 0;
        if (s_fishTex) {                  // 水下层一并清理 (#9888)
          dx11DestroyTexture(s_fishTex);
          s_fishTex = 0;
          s_fishTexW = s_fishTexH = 0;
        }
      }

      // 粒子纹理叠加已前移至涟漪后/海洋前 (#9657 鱼群水下: 海洋折射底部
      // 含粒子overlay; 旧位置=海洋之上会让鱼群"飘在海面上")
      // 全屏粒子不进主swapchain合成 — DComp合成交换链overlay呈现
      // (见consumeParticleGLResult内dx11FsOverlayPresent)

      double _tAfterPart = platformGetTime();
      if (doRender) gpuprof::mark("part");
      tPart = _tAfterPart - _tPartStart;
      // 诊断: FCC_PARTDBG=1时逐帧记录partMs, 每秒汇总(均值/最大/尖峰计数)
      // 性能面板"Particles now"列=本帧tPart; SLOW日志阈值30ms会掩盖尖峰
      // (尖峰帧总长~16ms), 此处无阈值全量统计。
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
            // #9882 节律: produced=worker产出帧数(其GL核心节拍) /
            // consumed=实际上传DX纹理的帧数(修复后≈produced, 修复前mode2
            // 约半数落空) / deferred=结果未消费而延迟投递次数
            printf("[partPerf] avg=%.2fms max=%.2fms spikes4ms=%d/%d frames "
                   "pwCadence produced=%d consumed=%d deferred=%d\n",
                   s_pdSum / std::max(s_pdN, 1), s_pdMax, s_pdSpikes, s_pdN,
                   s_pwStatProduced.exchange(0),
                   s_pwStatConsumed.exchange(0),
                   s_pwStatDeferred.exchange(0));
            fflush(stdout);
            s_pdSum = 0; s_pdN = 0; s_pdMax = 0; s_pdSpikes = 0;
            s_pdStamp = curTime;
          }
        }
      }

      // 左右翻转 = 翻转渲染完成的FB(而非图片本身) —
      // 全部内容(图片+柔体+水波+摆动+挂饰+粒子overlay)画完后、hold/ImGui
      // 之前镜像主RT: 水面/特效区域随内容一起镜像, 整链一致。镜像轴=图像
      // 显示中心(同旋转绕中心语义, 命中测试等中心对称逻辑不受影响);
      // 编辑器模式不翻转(同旋转)。FS粒子层在 dx11FsOverlayPresent 内同轴镜像。
      if (contentReady && !g_viewer.imageHidden && g_viewer.flipH &&
          !editor::isEditorActive()) {
        float sxScale = (g_viewer.screenW > 0.0f)
                            ? (float)g_dx11.width / g_viewer.screenW
                            : 1.0f;
        float cxPx = (g_viewer.screenW * 0.5f + g_viewer.offsetX) * sxScale;
        if (doRender) dx11FlipFrameH(cxPx / (float)g_dx11.width);
      }

      // 成功画出本帧内容后抓 hold, 供切图/rebuild 期间铺底 (ImGui 不入 hold)
      // 编辑器模式: 不需要hold frame (无切图/rebuild), 跳过CopyResource避免GPU管线同步
      g_curStageStr = "holdCapture";


      if (doRender && contentReady && !editor::isEditorActive() &&
          !g_viewer.imageHidden) // 隐藏帧(全透明)不入hold
        dx11HoldFrameCapture();

      // ImGui 渲染（最上层, 画后备缓冲 — 不经FXAA, 字体清晰）
      // #9656三改: 合成(sceneTex→后备缓冲 FXAA/直拷/DLSS)与UI绘制分离;
      // composite 完成后后备缓冲 RTV 保持绑定 (ImGui backend 需非null RT,
      // 否则 NVIDIA 驱动 RenderDrawData 内 access violation);
      // WARP 模式 composite 绑回 sceneTex RTV (UI 画 sceneTex 随回读)。
      // #9656 渲染门控: 跳帧时跳过 composite+UI(无新内容); ImGui 帧
      // 数据由 renderFrame ≤120Hz 独立维护, 跳帧不影响 UI 状态推进。
      if (doRender) {
        dx11CompositeScene();
        gpuprof::mark("fxaa");
        g_curStageStr = "imgui";
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
        // GPU反色光标: 在ImGui渲染后, 直接在backbuffer上GPU反色绘制光标
        if (editor::isEditorActive())
          editor::drawEditorCursorGPU();
        gpuprof::mark("ui");
      }
      double _tAfterImGui = platformGetTime();
      tImGui = _tAfterImGui - _tAfterPart;
      t3D = _tAfterImGui - t3DStart;



      double _tPresStart = platformGetTime();
      g_curStageStr = "present";
      // rpc截图请求消费 — 此刻backbuffer含完整帧(ImGui面板已渲染)
      consumeShotRequest();
      // /screenshot 区域抓帧消费 — 同一完整帧时点(BMP直出)
      debugServerCaptureFrameTick();
      // VSync: vsync=true 时走 Present(0) + 主循环 hpWaitUntil 帧步进预睡
      // (见下方帧率限制段), 不用 Present(1):
      //   1. DComp 合成交换链由 DWM 在合成周期取帧, Present(0) 无撕裂;
      //   2. Present(1) 使帧在 GPU 队列排队至 vblank, 帧延迟管线(3帧)常满 —
      //      粒子系统 GL↔DX 混合渲染(65536粒子SSBO+碰撞FBO+interop共享纹理)的
      //      GL 命令提交被 GPU 队列反压阻塞(part 阶段 11.5ms vs 队列浅时0.6ms),
      //      主线程+GL驱动线程双核占满(150%);
      //   3. Present(0)+预睡: GPU 队列浅, GL 提交即时, 主线程在预睡中真正休眠。
      int syncInterval = 0;
      // SSR 历史帧更新 (#9642-5): Present 前复制本帧最终画面(含全部动态特效)
      // 供下一帧海洋 SSR 反射 — dx11ocean 内部自判海洋未开时零开销早退
      if (doRender) dx11ocean::updateHistory();
      dx11Present(syncInterval);
      if (doRender) gpuprof::frameEnd();
      tPresent = platformGetTime() - _tPresStart;



      // 帧时序诊断 + 记录本帧总耗时供下一帧自适应使用
      {
        double frameEnd = platformGetTime();
        s_prevFrameTotal = frameEnd - frameStart;
        double frameMs = s_prevFrameTotal * 1000.0;

        // 弱GPU自适应画质 — 每帧评估(EMA+冷却, 内部幂等)
        aq::tick(s_prevFrameTotal, frameEnd);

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
          extern const char* g_rfStage; // renderer.cpp renderFrame 分段标记(#9656)
          extern const char* g_uiStage; // ui段细分标记(#9656)
          dbgPrint("[帧时序] SLOW %.0fms fno=%d rf=%s ui=%s (ui=%.1f hit=%.1f vid=%.1f plug=%.1f phys=%.1f mesh=%.1f part=%.1f 3d=%.1f pres=%.1f pump=%.1f input=%.1f cur=%.1f pre=%.1f pend=%.1f nav=%.1f dxb=%.1f 其它=%.1f) #%d\n",
                   frameMs, g_frameNo, (g_rfStage && *g_rfStage) ? g_rfStage : "-",
                   (g_uiStage && *g_uiStage) ? g_uiStage : "-",
                   tUI * 1000.0, tHit * 1000.0, tVideo * 1000.0, tPlugin * 1000.0,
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
                   "presFps=%.0f "
                   "sb(backend=%s forceCPU=%d gpuInit=%d cpuSteps=%llu gpuSteps=%llu "
                   "active=%d hybrid=%d div=%d particles=%d forceDis=%d gpuActive=%d) "
                   "wind(br=%.4f/%.4f aw=%.4f/%.4f cl=%.4f/%.4f)\n",
                   mode, g_viewer.fps, s_sumFrame * inv,
                   s_sumUI * inv, s_sumHit * inv, s_sumVid * inv, s_sumPlug * inv,
                   s_sumPhys * inv, s_sumMesh * inv, s_sumPart * inv, s_sumImGui * inv,
                   s_sum3D * inv, s_sumPres * inv, s_sumN,
                   dx11GetPresentedFps(),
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
      // 视频/动图再以内容自身fps为上限(取更严者); 音乐/图片无额外上限按fpsMode
      {
        int fpsCap = g_config.maxFps;
        // 视频/动图不强制锁60 — 帧率上限按 fpsMode 用户设置:
        // 视频帧消费路径全部版本门控(acquireGpuFrame/acquireNewSWFrame/
        // renderToSW 先比对 m_frameVersion==m_consumedVersion, 无新帧快速
        // 返回false, 不做重活), UI帧率提高不放大解码/渲染成本; 弱机场景由
        // swScale 自适应降分辨率兜底。音乐封面走布料/粒子本就不锁。
#ifdef _WIN32
        if (desktopWallpaperIsActive()) {
          if (fpsCap <= 0 || fpsCap >= 200 || fpsCap > 120)
            fpsCap = 120;
        }
#endif
        // vsync(Present(0)+预睡)时按刷新率帧步进 — 防双核占满:
        // 主循环满速 Present 会把 GPU 帧延迟管线(3帧)灌满; 粒子系统 GL↔DX 混合
        // 渲染的 GL 提交被队列反压阻塞 → 主线程+GL驱动线程双核占满(150%)。
        // 方案: vsync 时预睡到 [本帧开始 + 刷新率周期 - 2ms 余量] —
        //   hpWaitUntil 高精度定时器真休眠(末段<0.3ms自旋精补);
        //   GPU 队列浅, GL/DX 提交即时; DWM 在合成周期取帧(无撕裂);
        //   maxFps<200 时取更严的 maxFps 限制(如 vsync+60=锁60)。
        // 刷新率查询条件含媒体模式 — 媒体内容更新率 ≤ 视频帧率 ≤ 刷新率,
        // 任何超出刷新率的主循环重绘都是纯浪费(DWM 只按刷新率合成), 且 4K 下
        // Present(0) 本身 ~3.7ms GPU 时间, 无限制重绘会把 GPU 灌满(4090D
        // 100%/221W), mpv GL 渲染的 fence 永远排队超时 → 视频帧全丢(4K60
        // 无画面只有声音; 详见下方封顶注释)。
        // 帧率治理分治 — ①视频/动图: 主循环刷新率上限=内容自身fps
        // (内容帧到达率=内容fps, 超出的循环只是重复Present同一帧; 见下方封顶),
        // 内容fps未知回落刷新率封顶兜底。②音乐/图片等其他模式: 不设任何
        // 额外帧率上限, 完全按 fpsMode 用户设置(vsync=锁刷新率绿/上限180蓝/无限
        // 全速橙)。媒体封顶作用域仅视频/动图 — 封顶动机(Present GPU饱和→
        // mpv fence超时)全部与mpv视频相关, 音乐封面=静态图+布料/粒子不经mpv,
        // 恒锁刷新率会覆盖fpsMode属误伤。
        const bool mediaMode = !desktopWallpaperIsActive() &&
            (g_viewer.isVideo || g_viewer.isAnimatedGif);
        double vsyncFrameTime = 0.0;
        if (g_config.vsync || mediaMode) {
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
        {
          double targetFrameTime = 0.0;
          if (vsyncFrameTime > 0.0 && g_config.vsync) {
            // vsync 开: 目标 = 刷新率周期 × 0.98 (2%保险余量吸收调度抖动;
            // 余量过大(2ms)会以 ~66fps@60Hz 超速提交, FLIP_DISCARD 丢弃多余帧)
            // maxFps<200 时再取更严的 maxFps 限制(60=锁60)
            targetFrameTime = vsyncFrameTime * 0.98;
            if (fpsCap > 0 && fpsCap < 200) {
              double capT = 1.0 / (double)fpsCap;
              if (capT > targetFrameTime) targetFrameTime = capT;
            }
          } else if (fpsCap > 0 && fpsCap < 200) {
            targetFrameTime = 1.0 / (double)fpsCap;
          }
          // 视频/动图主循环上限=内容自身fps。内容帧到达率=内容fps,
          // 更快的循环只是重复 Present 同一帧白烧 GPU(4K Present 饱和
          // → mpv fence 超时问题同样被本封顶解决, 且比刷新率封顶更省: 24fps
          // 视频@60Hz屏 Present 60→24次/s)。取值: 视频用 mpv estimated-vf-fps
          // (mpv属性观察+原子缓存, 与信息栏显示同源, 含掉帧的真实节奏); 内置
          // 动画(GIF/WebP/光标/FCP/WebM)用 总帧数/总时长。仅放缓不加速(取更大
          // 周期): vsync/180fps 更严时自然保留其约束。估计不可用(加载中/异常值)
          // 回落刷新率封顶兜底, GPU 保护不缺位。
          double contentFps = 0.0;
          if (mediaMode) {
            if (g_viewer.isVideo) {
              double ef = media::estimatedFps();
              if (ef > 5.0 && ef < 240.0) contentFps = ef;
            } else {
              int n = 0;
              double dur = 0.0;
              if (g_viewer.gifPlayer.isLoaded()) {
                n = g_viewer.gifPlayer.totalFrames();
                dur = g_viewer.gifPlayer.duration();
              } else if (g_viewer.webpPlayer.isLoaded()) {
                n = g_viewer.webpPlayer.totalFrames();
                dur = g_viewer.webpPlayer.duration();
              } else if (g_viewer.cursorPlayer.isLoaded()) {
                n = g_viewer.cursorPlayer.totalFrames();
                dur = g_viewer.cursorPlayer.duration();
              } else if (g_viewer.fcpPlayer.isLoaded()) {
                n = g_viewer.fcpPlayer.getFrameCount();
                dur = g_viewer.fcpPlayer.duration();
              } else if (g_viewer.webmPlayer.isLoaded()) {
                n = g_viewer.webmPlayer.totalFrames();
                dur = g_viewer.webmPlayer.duration();
              }
              if (n > 1 && dur > 0.0) {
                double f = (double)n / dur;
                if (f > 5.0 && f < 240.0) contentFps = f;
              }
            }
          }
          if (contentFps > 0.0) {
            double capT = 1.0 / contentFps;
            if (capT > targetFrameTime) targetFrameTime = capT;
          } else if (mediaMode && vsyncFrameTime > 0.0 &&
                     (targetFrameTime <= 0.0 || vsyncFrameTime * 0.98 > targetFrameTime))
            targetFrameTime = vsyncFrameTime * 0.98; // 兜底(内容fps未知)
          // #9656 pmode2: 主循环节流 900fps (跳帧空转迭代 13000fps 烧一核,
          // 900fps=风主要求目标, 消息泵+输入延迟<1.1ms 无感)
          if (!doRender && targetFrameTime < 1.0 / 900.0)
            targetFrameTime = 1.0 / 900.0;
          if (targetFrameTime > 0.0)
            hpWaitUntil(frameStart + targetFrameTime);
          else if (mediaMode) {
            // 媒体模式 + 无节流配置(fpsMode=无限制, fpsCap>=200)时
            // 主循环全速空转(5000+fps)——视频帧由 mpv 解码节奏发布（如
            // 29.97fps），空转迭代绝大多数走"无新帧快速返回"路径，纯烧 CPU。
            // Sleep(1) 把空转迭代率压到 ~1000fps（交互延迟 +1ms 无感，空转
            // CPU 约 -80%）；有新帧/交互时渲染工作先于本节流完成，节奏不受影响。
            // (内容fps估计与刷新率查询双双失败才落到这里)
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
      {   // stdout 显形(dbgPrint可能吞异常)
        static int s_excN = 0;
        if (s_excN++ < 20)
          cliPrint("[fcc] 主循环异常#%d: %s (阶段=%s)\n",
                   s_excN, e.what(), g_curStageStr.c_str());
      }
      g_viewer.needsUpdate = true;
    } catch (...) {
      dbgPrint("[fcc] 主循环未知异常 (阶段=%s)\n", g_curStageStr.c_str());
      {   // stdout 显形
        static int s_excU = 0;
        if (s_excU++ < 20)
          cliPrint("[fcc] 主循环未知异常#%d (阶段=%s)\n",
                   s_excU, g_curStageStr.c_str());
      }
      g_viewer.needsUpdate = true;
    }
  }

  // 兜底（正常路径已在 WM_CLOSE / WM_QUIT 里 ExitProcess）
  watchdog::stop();      // #9707 停看门狗线程(join≤1s; 此后主线程不再beat也不误报)
  hotreload::shutdown();   // 停watcher/GL后台线程(先于粒子GL worker销毁)
  fpk::shutdown();
  platformFsOverlayShutdown(); // 销毁FS全穿透overlay窗口(DComp交换链已由dx11Shutdown释放)
  llm::shutdown();     // AI助手agent worker取消+join(先于debug-server停止)
  debugServerStop();  // 关闭调试服务socket+线程(优雅退出)
  fccForceExitNow(0, 200);
}
