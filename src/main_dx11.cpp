// ============================================================================
// fcc — DX11 + DirectComposition 透明窗口入口
// 全 GPU 管线：D3D11 渲染 → SwapChain → DirectComposition → DWM
// 零 CPU 像素回读（测试模式用 staging texture 回读）
// ============================================================================
#include "crt_safe.h"
// vendored 3rd 头噪音隔离(#3086/G-5): backward.hpp 的 getenv/fopen 触发 C4996
#pragma warning(push)
#pragma warning(disable : 4996)
#include "backward.hpp"
#pragma warning(pop)

#include "config.h"
#include "cpu_affinity.h"  // CPU 选核（--cpu-affinity / fcc.json display.cpu_affinity）
#include "curve.h"
#include "adaptive_quality.h"  // 弱GPU自适应画质
#include "media_gate.h"        // #2654 媒体前台期(视频/动图)后台物化让路判定
#include "image_list.h"
#include "softbody.h"
#include "softbody_gpu.h"
#include "softbody_render.h"
#include "scene_snapshot.h"  // scenesnap::dirty (#2795 前缀缓存回放标脏)
#include "viewer.h"

#include "file_association.h"
#include "avif_codec.h"
#include "tex_limits.h"  // g_pixelBuffer, g_fboW, g_fboH（回读缓冲状态）
#include "i18n.h"
#include "fcc_version.h"

// stb_image_write 实现体在 image_save.cpp (FB 1/4 导出)
extern "C" int stbi_write_jpg(char const* filename, int w, int h, int comp, const void* data,
                              int quality);
#include "image_ops.h"
#include "image_save.h"
#include "image_transform.h"
#include "input_handler.h"
#include "input_events.h"
#include "pointer_input.h"  // WM_POINTER统一触摸/压感笔输入
#include "input_core.h"     // (#3049) 统一事件系统: WndProc事件入队+帧手势判定+查询
#include "mouse_sampler.h"  // 统一鼠标位置采样/平滑（固定频率, 帧率无关）
#include "keybind_system.h"
#include "log.h"
#include "platform_time.h"
#include "preloader.h"
#include "busy_indicator.h"    // #2103: 后台忙碌提示(图片左下角黑边黄字)
#include "capture_recorder.h"  // #2304: 退出收尾录制/完整帧时点tick
#include "render_backend.h"
#include "renderer.h"
#include "tip_dismiss.h"   // #2836: toast「不再提示」链接点击拦截
#include "ui_theme.h"
#include "settings_ui.h"
#include "sfx_file.h"  // fccaudio::ensure() 启动预热(COM MTA主线程永驻)
#include "file_write_guard.h"
#include "texture_cache.h"
#include "worker_pool.h"   // #3115 命名线程生命周期（启动/后台线程入注册表，退出屏障有界回收）
#include "fpk.h"
#include "font_registry.h"
#include "particle/particle_ui.h"
#include "particle/particle_registry.h"  // gen期lua登记数据完成度判定
#include "particle/insect_config.h"
#include "particle/particle_mesh.h"
#include "particle/mesh_cut_gpu.h"  // #2605风主#12343: GPU mesh任意切割模块自测钩子
#include "vendored_stb_write.h"
#include "photo_editor/editor.h"
#include "svg_anim.h"   // (#3042 S3) SVG SMIL/CSS 动画看图时钟推进
#include "photo_editor/editor_ui.h"
#include "fcp_format.h"
#include "fcp_crypto.h"      // (#3036) needsPassword — 加密档gate前移
#include "fcp_password_ui.h"   // (#3038) 加密档待密码输入: 启动期保窗判定
#include "screenshot_tool.h"
#include "self_installer.h"  // 自安装单文件(--installer/安装GUI)
#ifdef FCC_SELF_SEAL
#include "self_seal.h"  // #2413(风主令): Release 运行期 MD5 自校验
#endif
#include "share_program.h"  // #2410: 分享程序(挂载媒体启动重定向/制作)
#include "cache_paths.h"
#include "str_convert.h"  // (#2635) fcc::utf8ToPath: UTF-8 路径必须经其转 fs::path(文件前部 covAnimKindFor 等即需)
#include "gen_warmup.h"     // #2203 安装期全量暖机链(gen CLI 入口调用)
#include "updater.h"        // 自动更新(--update-download 独立下载stage + init)
#include "crash_report.h"   // 崩溃捕获/报告/issue 提交/加星检测(docs/pay.md §4.6)
#include "env.h"            // 全局状态统一单例(远程调试)
#include "engine/engine.h"        // 引擎核心 Object/Node/WorldTree (refine-plan P0)
#include "engine/engine_rpc.h"    // engineBootstrap/JSON RPC 通道
#include "fcc_rpc.h"        // 通用RPC分发(app/env/particle/fbx域)
#include "debug_server.h"   // --debug-server HTTP调试服务 + --host客户端
#include "llm/llm_agent.h"  // AI助手agent(worker线程; 退出时shutdown join)
#include "main_dispatch.h"  // 主线程任务分发(fbx等rpc域的主线程路由)
#include "thumb_gen_cli.h"  // --gen-thumb 无头缩略图生成(资源管理器Shell扩展后端)

#ifdef _WIN32
#include "dx11_context.h"
#include "warp_boot.h"  // (#2345) WARP首图先行呈现
#include "dx11_ripples.h"
#include "dx11_sky.h"
#include "dx11_ocean.h"
#include "dx11_ocean_grid.h"  // #2233 adoptGridStep 泵段统一推进
#include "dx11_ocean_fft.h"   // oceanfft precompileShaders (gen)
#include "contour_fit_gpu.h"  // contourGpu precompileShaders (gen)
#include "gpu_profiler.h"     // GPU timestamp query pass级剖析
#include "weather_system.h"   // 动态天空/体积云/海洋 天气状态
#include "dx11_sway.h"
#include "sway_recog_gpu.h"  // kMaskRes (sway 槽识别分辨率)
#include "dx11_ornament.h"
#include "shader_manager.h"    // shader 外部化+热重载
#include "hot_reload.h"        // 资源热重载中心(watcher+后台编译+扩展监视)
#include "hot_reload_error.h"  // 热重载报错窗口休眠门控(isErrorWindowOpen)
#include "fx_curve_mask.h"
#include "platform_win32.h"
#include "desktop_wallpaper.h"
#include <windowsx.h>
#include <tlhelp32.h>
#include <mmsystem.h>  // timeBeginPeriod/timeEndPeriod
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
#include "pay/pay_site.h"     // telemetryActiveAsync (活跃遥测 #12413)
namespace pay {
namespace channel {
void install();
}
}  // namespace pay

// DX11 纹理管理接口（定义在 render_backend_dx11.cpp 中）
extern "C" void* dx11GetTextureSRV(uint32_t handle);
extern "C" uint32_t dx11CreateTexture(const uint8_t* rgba, int w, int h);
extern "C" uint32_t dx11CreateStreamingTexture(int w, int h);
extern "C" uint32_t dx11CreateColorTexture(int w, int h);
extern "C" bool dx11CopyTexture(uint32_t dstId, uint32_t srcId);
extern "C" void dx11DestroyTexture(uint32_t handle);
extern "C" void dx11UpdateTexture(uint32_t handle, const uint8_t* rgba, int w, int h);
// F#2173: 外部SRV直挂登记(粒子RT直通合成, 附录A#0) — external条目
// destroy只摘登记不Release(SRV生命周期归owner)
extern "C" uint32_t dx11AdoptExternalSrv(void* srv, int w, int h);
// 全屏alpha blend叠加（定义在 render_backend_dx11.cpp 中）
void dx11DrawFullscreen(uint32_t texId, bool alphaBlend, bool flipY = false);
void dx11DrawTexturedRect(uint32_t texId, int x, int y, int w, int h, bool alphaBlend,
                          bool flipY = false);
void dx11DrawTexturedRectMasked(uint32_t texId, int x, int y, int w, int h, bool alphaBlend,
                                bool flipY, ID3D11ShaderResourceView* maskSrv,
                                const float* imageMap8);

#define IMGUI_DEFINE_MATH_OPERATORS
#include "imgui.h"

// ── debug-server 全屏粒子(FS)层像素快照桥 ────────────────────────────
// F#2173 DX域: steady态FS层=RT SRV直通上屏(规范§0零CPU回读) — staging回读
// 仅在快照请求(g_fsFrameWant)驱动的主循环下一帧wantPixels=true时产出。
// 快照消费方(debug-server HTTP/lua)经下方seqlock接口拷贝最近可用帧:
// publish(主循环, 按需回读后): px/w/h写入+seq自增(release);
// snapshot(HTTP线程): 置want→等新帧(≤150ms, 超时回退最近帧)→
// seq前读→拷贝→seq后读, 不一致=拷贝期间有新帧→重试。
// 零steady态开销(主循环只读一个atomic), 撕裂由读侧重试兜底(≤4次)。
static struct FsFrameBridge {
    std::atomic<uint32_t> seq{0};
    std::atomic<uint8_t*> px{nullptr};
    std::atomic<int> w{0};
    std::atomic<int> h{0};
} g_fsFrameBridge;
static std::atomic<bool> g_fsFrameWant{false};  // 快照请求(主循环消费后清)
bool fccFsFrameLatest(std::vector<uint8_t>& out, int& w, int& h, int reqX, int reqY, int reqW,
                      int reqH);  // 前向声明(#10886)
static void fsFramePublish(uint8_t* px, int w, int h) {
    g_fsFrameBridge.px.store(px, std::memory_order_release);
    g_fsFrameBridge.w.store(w, std::memory_order_release);
    g_fsFrameBridge.h.store(h, std::memory_order_release);
    // 版本号+2恒偶(标准seqlock惯例): 发布无持有期(fetch_add原子完成),
    // 奇数中位保留给未来真持有期写法; 若+1则seq奇偶交替, 读侧(s2&1)
    // 会把"刚发布完的奇数版本"误判为写中撕裂→隔帧失败(#10886闪烁根因)
    g_fsFrameBridge.seq.fetch_add(2, std::memory_order_release);
}
bool debugServerFsFrameSnapshot(std::vector<uint8_t>& out, int& w, int& h, int reqX, int reqY,
                                int reqW, int reqH) {
    // 请求新帧: 主循环下一帧做staging回读+publish(FS pass未激活时无新帧,
    // 超时回退最近一帧 — 与"尚无FS帧产出"语义兼容)
    g_fsFrameWant.store(true, std::memory_order_release);
    uint32_t seq0 = g_fsFrameBridge.seq.load(std::memory_order_acquire);
    for (int spin = 0; spin < 75; spin++) {
        if (g_fsFrameBridge.seq.load(std::memory_order_acquire) != seq0) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return fccFsFrameLatest(out, w, h, reqX, reqY, reqW, reqH);
}

// #10886: capture 截屏/录屏请求下一帧 FS 层 staging 回读+发布
// (本帧 FS pass 在主循环更早阶段已过, 置位服务下一帧)
void captureRequestFsFrame() { g_fsFrameWant.store(true, std::memory_order_release); }

// seqlock 读侧拷贝最近可用 FS 层快照(预乘RGBA, 顶行序); 无帧=false。
// 区域参数透传(reqX/Y<0=0, reqW/H<=0=右/下满幅)。
bool fccFsFrameLatest(std::vector<uint8_t>& out, int& w, int& h, int reqX, int reqY, int reqW,
                      int reqH) {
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
        // 行直拷(附录A#4): DX staging回读行0=画面顶(顶行优先), 输出屏幕序
        for (int r = 0; r < ch; r++) {
            uint32_t s2 = g_fsFrameBridge.seq.load(std::memory_order_acquire);
            if (s1 != s2 || (s2 & 1)) break;  // 撕裂: 重试
            memcpy(out.data() + (size_t)r * cw * 4, px + ((size_t)(y + r) * w + x) * 4,
                   (size_t)cw * 4);
        }
        uint32_t s2 = g_fsFrameBridge.seq.load(std::memory_order_acquire);
        if (s1 == s2 && !(s2 & 1)) {  // 完整拷贝
            w = cw;
            h = ch;
            return true;
        }
        // 撕裂重试退避: 拷贝(33MB级)期间有新发布(跨线程快照路径) —
        // 短歇避开发布高峰再重读; 主线程同帧读零撕裂不受影响
        std::this_thread::sleep_for(std::chrono::microseconds(500));
    }
    return false;
}
#include "imgui_freetype.h"

#include "imgui_impl_dx11.h"
#include "imgui_impl_win32.h"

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
#include <mutex>
#include <set>
#include <thread>
#include <condition_variable>  // 粒子GL线程帧邮箱
#include <functional>          // std::function任务队列

#include "argparse.hpp"

namespace fs = std::filesystem;

// 全局查看器状态
ViewerState g_viewer;

int g_frameNo = 0;  // 主循环帧号

// (#2354) 拖动延迟测量链(风主#11225钦点): ①鼠标move(input_handler记) →
// ②本帧渲染开始(下方记) → ③呈现完成(dx11Present记)。env读数:
// drag.mouseToPresentMs=完整链(跟手性), drag.renderToPresentMs=渲染呈现段。
// 拖动结束后保留末次值(诊断读数不闪没)。
double g_dragMouseT = -1.0;
double g_dragRenderT = -1.0;
double g_dragPresentT = -1.0;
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
    {
        std::lock_guard<std::mutex> lk(s_shotMtx);
        path = s_shotPath;
    }
    if (path.empty() || !g_dx11.device || !g_dx11.context) return;

    UINT w = (UINT)g_dx11.width, h = (UINT)g_dx11.height;
    if (w < 2 || h < 2) return;
    D3D11_TEXTURE2D_DESC sd = {};
    sd.Width = w;
    sd.Height = h;
    sd.MipLevels = 1;
    sd.ArraySize = 1;
    // (#2564) 格式跟源: sceneTex=16F → staging 16F (跨格式 CopyResource 非法),
    // 换算经 dx11MapStagingToBgra (half→255); 回退 backbuffer 保持 BGRA8
    sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    if (g_dx11.sceneTex) {
        D3D11_TEXTURE2D_DESC td = {};
        g_dx11.sceneTex->GetDesc(&td);
        sd.Format = td.Format;
    }
    sd.SampleDesc.Count = 1;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D* stg = nullptr;
    if (FAILED(g_dx11.device->CreateTexture2D(&sd, nullptr, &stg)) || !stg) return;
    // #9656: 离屏 sceneTex 直拷 (MSAA 已移除) / 回退 backbuffer
    if (g_dx11.sceneTex) {
        g_dx11.context->CopyResource(stg, g_dx11.sceneTex);
    } else {
        ID3D11Texture2D* bb = nullptr;
        if (SUCCEEDED(g_dx11.swapChain->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&bb)) &&
            bb) {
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
        if (dx11MapStagingToBgra(stg, mp, rgba.data(), (int)w, (int)h)) {
            for (size_t i = 0; i + 3 < rgba.size(); i += 4) {  // BGRA→RGBA
                uint8_t t = rgba[i]; rgba[i] = rgba[i + 2]; rgba[i + 2] = t;
            }
        }
        g_dx11.context->Unmap(stg, 0);
        // stb_write用fopen(char*) — 路径须ASCII; 中文路径场景请调用方传ASCII路径
        if (stbi_write_png(path.c_str(), (int)w, (int)h, 4, rgba.data(), (int)w * 4)) {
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
        if (idx >= 0 && idx < (int)g_viewer.images.size()) path = g_viewer.images.source(idx);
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
#include "airwave.h"            // 声浪/声场系统(主体内置)

// DX11 后端实例（g_mesh 定义在 renderer.cpp 中）
extern HWND g_hwnd;

// Win32 ImGui 后端需要的外部函数声明
extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND, UINT, WPARAM, LPARAM);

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

// (#2354) Env.dx11.hwndSwapChain 访问器(同上稳定桥) — 呈现路径判读:
// 1=HWND交换链(纯VM=UPLW / 真iGPU门控=blt Present直呈), 0=DComp合成链
bool envGetDx11HwndSwapChain() { return g_dx11.hwndSwapChain; }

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
// (#2354) 可等待定时器句柄（主线程独占）— 睡眠/恢复会取消等待型定时器
// (Windows 文档: 待机期间到期的定时器恢复时不补发信号), 句柄失灵需可重建。
static HANDLE& hpTimerHandle() {
    static HANDLE h = []() -> HANDLE {
        // Win10 1803+：HIGH_RESOLUTION 标志的定时器睡眠可达亚毫秒精度
        HANDLE x = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                          TIMER_MODIFY_STATE | SYNCHRONIZE);
        if (!x)  // 旧系统回退普通定时器（分块循环仍能收敛，只是粗些）
            x = CreateWaitableTimerW(nullptr, FALSE, nullptr);
        return x;
    }();
    return h;
}
static void hpTimerRebuild() {
    HANDLE& h = hpTimerHandle();
    if (h) {
        CancelWaitableTimer(h);
        CloseHandle(h);
    }
    h = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                               TIMER_MODIFY_STATE | SYNCHRONIZE);
    if (!h) h = CreateWaitableTimerW(nullptr, FALSE, nullptr);
}

static void hpWaitUntil(double deadline, HANDLE evt = nullptr, double earliestWake = 0.0) {
    double remain = deadline - platformGetTime();
    if (remain <= 0) return;

    HANDLE s_timer = hpTimerHandle();

    // 保险余量：吸收单次等待的超调。首块 0.6ms；高精度定时器下实际
    // 超调远小于此，循环会立即用自旋收尾；普通定时器下则逐块减半收敛。
    double guardMs = 0.6;
    while (true) {
        double now = platformGetTime();
        remain = deadline - now;
        if (remain <= 0) break;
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
                due.QuadPart = (LONGLONG)(sleepSec * -1e7);  // 负值=相对时间, 100ns 单位
                // (#2354) 等待必须有界 — 绝不 INFINITE: 睡眠/恢复取消定时器后句柄
                // 永不再信号, INFINITE = 主线程永久冻结(xin 实测 35s+, minidump 铁证)。
                // 超时上限 = 请求睡眠 + 150ms 宽容(20ms~1s); 正常信号远快于此不受影响。
                DWORD waitMs = (DWORD)((sleepSec + 0.15) * 1000.0);
                if (waitMs < 20) waitMs = 20;
                if (waitMs > 1000) waitMs = 1000;
                if (SetWaitableTimer(s_timer, &due, 0, nullptr, nullptr, FALSE)) {
                    // (#2654) evt = 媒体「新帧已发布」事件(与定时器一起等，谁先到谁醒):
                    //   帧到达且已过 earliestWake → 立即返回去渲染消费(满帧率根修，
                    //   旧纯 deadline 睡眠因定时器超调 loop=58.2 < 内容到达60 → 漏帧);
                    //   未过 earliestWake(内容fps>刷新率) → 继续睡到 deadline 合并帧，
                    //   迭代率不超刷新率(不超额烧 CPU/GPU)。
                    DWORD wr;
                    if (evt) {
                        HANDLE objs[2] = { s_timer, evt };
                        wr = WaitForMultipleObjects(2, objs, FALSE, waitMs);
                        if (wr == WAIT_FAILED) {
                            // 播放器已拆卸(句柄失效) → 退回纯定时器等待
                            evt = nullptr;
                            earliestWake = 0.0;
                            wr = WaitForSingleObject(s_timer, waitMs);
                        } else if (wr == WAIT_OBJECT_0 + 1) {
                            if (earliestWake <= 0.0 || platformGetTime() >= earliestWake)
                                return;  // 新帧到达且已过合并点 → 立刻去渲染
                            continue;  // 提前到达：按 deadline 节奏合并，不超额迭代
                        }
                    } else {
                        wr = WaitForSingleObject(s_timer, waitMs);
                    }
                    if (wr == WAIT_OBJECT_0) {
                        // 醒来后重新测量剩余（高精度定时器超调极小；普通定时器
                        // 可能超调 guardMs 以上 → 下一轮 guardMs 减半再试）
                        continue;
                    }
                    // 超时 = 定时器失灵(睡眠/恢复取消/驱动异常): 重建句柄, 若已睡过
                    // deadline(唤醒场景)立即返回交主循环恢复节奏, 否则重建后继续收敛。
                    static double s_lastAnomLog = -1e9;
                    if (platformGetTime() - s_lastAnomLog > 5.0) {
                        s_lastAnomLog = platformGetTime();
                        dbgPrint("[hpWait] 定时器等待超时(睡眠/恢复取消?) → 重建句柄\n");
                    }
                    hpTimerRebuild();
                    s_timer = hpTimerHandle();
                    if (deadline - platformGetTime() <= 0) break;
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
        } else {
            hpTimerRebuild();
            s_timer = hpTimerHandle();
        }
        // 无定时器/等待段不足余量：自旋收尾
        while (platformGetTime() < deadline)
            YieldProcessor();
        break;
    }
}
#endif  // _WIN32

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
static GifPlayer s_covGif;    // 音乐封面动画 GIF 播放器（独立于看图模式）
static WebpPlayer s_covWebp;  // 音乐封面动画 WebP 播放器
// fcp动画首帧显示耗时计时起点(image_ops.cpp showImage设置)
double g_fcpAnimOpenT0 = 0.0;
static CursorPlayer s_covCursor;  // 音乐封面动画光标播放器
static FcpAnimPlayer s_covFcp;    // 音乐封面动画 FCP 播放器 (.fcc 动画)
enum class CovAnim { None, Gif, Webp, Cursor, Fcp };
static CovAnim s_covAnim = CovAnim::None;  // 当前接管中的动画类型
static std::string s_covAnimPath;          // 接管中的动画源路径
static uint32_t s_covAnimTex = 0;          // 动画封面纹理
static int s_covAnimW = 0, s_covAnimH = 0;
static bool s_covAnimPending = false;  // 动画异步加载中

// 判定封面源路径是否为动画文件（主体自己的格式知识，与插件无关）
static CovAnim covAnimKindFor(const std::string& path) {
    if (path.empty()) return CovAnim::None;
    // (#2635) path 是 UTF-8 — 隐式 fs::path(char*) 按 ACP 解释会在 GBK 系统
    // 中文路径上抛 system_error, 必须经 utf8ToPath 中转。
    std::string ext = fcc::utf8ToPath(path).extension().string();
    for (auto& c : ext)
        c = (char)tolower((unsigned char)c);
    if (ext == ".gif") return CovAnim::Gif;  // GIF 加载完成后按 isAnimated 再回退
    if (ext == ".webp") return WebpPlayer::isAnimatedFile(path) ? CovAnim::Webp : CovAnim::None;
    if (ext == ".ani") return CursorPlayer::isAnimatedFile(path) ? CovAnim::Cursor : CovAnim::None;
    if (ext == ".fcc") return FcpAnimPlayer::isAnimatedFile(path) ? CovAnim::Fcp : CovAnim::None;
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
        // 宽度自愈（displayMode 感知: 0=配置宽 1=全屏 2=原始像素; fcc.jpg封面用
        // embeddedDisplayWidth），musicCoverTargetWidth 统一实现
        float wantW = musicCoverTargetWidth(w, h);
        if (wantW > 0 && (g_viewer.baseW < 1.0f || std::abs(g_viewer.baseW - wantW) > 0.5f))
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
                w = s_covGif.getWidth();
                h = s_covGif.getHeight();
            }
            break;
        case CovAnim::Webp:
            loading = s_covWebp.isLoading();
            if (!loading && s_covWebp.isLoaded()) {
                loaded = true;
                animated = s_covWebp.isAnimated();
                rgba = s_covWebp.getFrameRGBA();
                w = s_covWebp.getWidth();
                h = s_covWebp.getHeight();
            }
            break;
        case CovAnim::Cursor:
            loading = s_covCursor.isLoading();
            if (!loading && s_covCursor.isLoaded()) {
                loaded = true;
                animated = s_covCursor.isAnimated();
                rgba = s_covCursor.getFrameRGBA();
                w = s_covCursor.getWidth();
                h = s_covCursor.getHeight();
            }
            break;
        case CovAnim::Fcp:
            loading = s_covFcp.isLoading();
            if (!loading && s_covFcp.isLoaded()) {
                loaded = true;
                animated = s_covFcp.isAnimated();
                rgba = s_covFcp.getFrameRGBA();
                w = s_covFcp.getWidth();
                h = s_covFcp.getHeight();
            }
            break;
        default:
            break;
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
        w = s_covGif.getWidth();
        h = s_covGif.getHeight();
        break;
    case CovAnim::Webp:
        changed = s_covWebp.isLoaded() && s_covWebp.update(dt);
        rgba = s_covWebp.getFrameRGBA();
        w = s_covWebp.getWidth();
        h = s_covWebp.getHeight();
        break;
    case CovAnim::Cursor:
        changed = s_covCursor.isLoaded() && s_covCursor.update(dt);
        rgba = s_covCursor.getFrameRGBA();
        w = s_covCursor.getWidth();
        h = s_covCursor.getHeight();
        break;
    case CovAnim::Fcp:
        // 渐进增量吸收: 封面播放也逐帧吸收后台解码结果
        s_covFcp.pollProgressive();
        changed = s_covFcp.isLoaded() && s_covFcp.update(dt);
        rgba = s_covFcp.getFrameRGBA();
        w = s_covFcp.getWidth();
        h = s_covFcp.getHeight();
        break;
    default:
        return;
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
        const uint8_t* ovPixels = plugins().displayOverridePixels(&ovW, &ovH);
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
                    case CovAnim::Gif:
                        s_covGif.loadAsync(src);
                        break;
                    case CovAnim::Webp:
                        s_covWebp.loadAsync(src);
                        break;
                    case CovAnim::Cursor:
                        s_covCursor.loadAsync(src);
                        break;
                    case CovAnim::Fcp:
                        s_covFcp.loadAsync(src);
                        break;
                    default:
                        break;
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
                if (render::g_backend) render::g_backend->setDeformBuffer(nullptr, 0);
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
                    // 宽度自愈（displayMode 感知: 0=配置宽 1=全屏 2=原始像素），
                    // musicCoverTargetWidth 统一实现；三态切换(cycleDisplayMode)已按
                    // 目标落位 → 零偏差无操作（修复全屏/原始尺寸被拉回配置宽的错乱）
                    float wantW = musicCoverTargetWidth(s_covAnimW, s_covAnimH);
                    if (wantW > 0 && (g_viewer.baseW < 1.0f ||
                                      std::abs(g_viewer.baseW - wantW) > 0.5f))
                        g_viewer.baseW = wantW;
                    float newBaseH = g_viewer.baseW * (float)s_covAnimH / (float)s_covAnimW;
                    if (g_viewer.baseH > 0 && std::abs(newBaseH - g_viewer.baseH) > 0.01f) {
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
                    // 宽度 displayMode 感知（0=配置宽, fcc.jpg→embeddedDisplayWidth；
                    // 1=全屏适配 2=原始像素），与当前baseW偏差超阈值则纠正（自愈启动
                    // 竞态：占位路径在封面列表就绪前label为空误用musicCoverWidth；
                    // 以及运行中切换封面宽度源变化）；三态切换已按目标落位零偏差
                    float wantW = musicCoverTargetWidth(s_ovrTexW, s_ovrTexH);
                    if (wantW > 0 && (g_viewer.baseW < 1.0f ||
                                      std::abs(g_viewer.baseW - wantW) > 0.5f))
                        g_viewer.baseW = wantW;
                    float newBaseH = g_viewer.baseW * (float)s_ovrTexH / (float)s_ovrTexW;
                    if (g_viewer.baseH > 0 && std::abs(newBaseH - g_viewer.baseH) > 0.01f) {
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

// 编辑器延迟进入标记（settings_ui.cpp设置，主循环消费）
bool g_pendingEnterEditor = false;
std::string g_pendingEditorPath;

// (#2665) ImGui输入事件即时消费门 — WndProc把点击/按键/滚轮/字符入ImGui
// 事件队列(backend仅在NewFrame消费), 静止休眠期主循环节拍250ms + ImGui建帧
// 限速(shouldRebuildImGui上限取自静态期g_viewer.fps≈4Hz)两段叠加 = 点击延迟
// 可达0.5s(风主实锤"点击后半秒才有反应")。输入消息置位本标志: ①唤醒主循环
// (needsUpdate), ②renderFrame绕过建帧限速立即NewFrame消费 → 事件→画面=一圈。
static bool s_imguiInputPending = false;
static bool fccIsImGuiInputMsg(UINT m) {
    return m == WM_MOUSEWHEEL || m == WM_MOUSEHWHEEL ||
           m == WM_CHAR || m == WM_SYSCHAR || m == WM_IME_CHAR ||
           m == WM_KEYDOWN || m == WM_KEYUP ||
           m == WM_SYSKEYDOWN || m == WM_SYSKEYUP ||
           (m >= WM_XBUTTONDOWN && m <= WM_XBUTTONUP);
}

// (#2951) 物理鼠标消息族 = RPC注入会话期的丢弃对象: 客户区/非客户区移动与离开、
// 按下/抬起/双击、滚轮 — 均写入 imgui io(MousePos/MouseButton)或影响其
// TrackMouseEvent 跟踪态(MouseTrackedArea==0 时后端逐帧 GetCursorPos 兜底)。
static bool fccIsPhysicalMouseMsg(UINT msg) {
    switch (msg) {
    case WM_MOUSEMOVE: case WM_NCMOUSEMOVE:
    case WM_MOUSELEAVE: case WM_NCMOUSELEAVE:
    case WM_LBUTTONDOWN: case WM_LBUTTONUP: case WM_LBUTTONDBLCLK:
    case WM_RBUTTONDOWN: case WM_RBUTTONUP: case WM_RBUTTONDBLCLK:
    case WM_MBUTTONDOWN: case WM_MBUTTONUP: case WM_MBUTTONDBLCLK:
    case WM_XBUTTONDOWN: case WM_XBUTTONUP: case WM_XBUTTONDBLCLK:
    case WM_MOUSEWHEEL: case WM_MOUSEHWHEEL:
    case WM_NCLBUTTONDOWN: case WM_NCLBUTTONUP: case WM_NCLBUTTONDBLCLK:
        return true;
    default:
        return false;
    }
}

static LRESULT WINAPI WndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    // (#2951) RPC注入会话期丢弃物理鼠标消息(抗机主鼠标覆盖): 注入序列与物理
    // 消息同队列混排时 imgui "后入者胜" → 注入点击命中/文本焦点被物理光标改写
    // (监督终验 T2 tool未切text/focus=None、T3 字符不上屏 根因)。注入消息由
    // editor_rpc 在 lParam bit32 打标记 → 放行。
    if (editor::rpcInputSessionActive() && !editor::rpcInputMsgTagged((long long)lParam) &&
        fccIsPhysicalMouseMsg(msg))
        return 0;
    // (#3049) 统一事件系统: 键盘/鼠标键消息归一化为原子事件入队(带精确时刻与
    // 屏幕坐标)。不消费消息 — ImGui与既有链路照旧收到。pointer_input合成的
    // 鼠标消息(dwExtraInfo=kPtrSynthExtraInfo)在核心内跳过, 触摸/笔手势真值
    // 由 reportPointer 上报(带压感), 防同一手势计两次。
    inputcore::onWinMessage(hWnd, msg, wParam, lParam);

    // Track keys BEFORE ImGui so keybinds see physical edges even when ImGui
    // consumes the message.
    switch (msg) {
    case WM_SETCURSOR:
        // (#2678风主令·终版) 画笔光标统一GPU反色环(硬件光标机制已删除);
        // 环绘制期(editorGpuCursorHidesArrow)隐藏系统箭头防双光标,
        // 环结束后editorUpdateBrushCursorFrame恢复箭头。
        // (#14072-5) 强制箭头(绑定线框模式): 画布区无ImGui窗口, ImGui后端
        // 会隐藏OS光标(None) — 不强制则环(已抑制)与鼠标双双消失
        if (LOWORD(lParam) == HTCLIENT) {
            // (#2836) toast「不再提示」链接悬停手型（链接形式视觉反馈）
            // (#2998) 右上角红叉关闭按钮悬停同为手型(可点击形式视觉反馈)
            if (tipToastLinkHovered() || tipToastCloseHovered()) {
                SetCursor(LoadCursor(nullptr, IDC_HAND));
                return TRUE;
            }
            // (#2868) toast 拖动中=四向移动光标（拖动可拖的视觉反馈）
            // (#2876) hover 提示面板拖动同款
            if (g_viewer.toastDragging || g_viewer.hoverTipDragging) {
                SetCursor(LoadCursor(nullptr, IDC_SIZEALL));
                return TRUE;
            }
            if (editor::editorGpuCursorHidesArrow()) {
                SetCursor(nullptr);
                return TRUE;
            }
            if (editor::editorArrowForced()) {
                SetCursor(LoadCursor(nullptr, IDC_ARROW));
                return TRUE;
            }
        }
        break;
    case WM_CLOSE:
        // #10645: 市场下载任务进行中 → 弹退出确认框(下一帧渲染), 本次不退出;
        // 其余路径保持原语义: 最先处理, 不让 ImGui/DestroyWindow/当前帧拖住退出
        if (!requestAppExitConfirm()) {
            g_viewer.needsUpdate = true;  // 唤醒帧泵渲染确认框
            return 0;
        }
        fccForceExitNow(0, 200);
        return 0;
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN: {
        // (#3036风主令#15431) 密码框不独占: 弹框显示中 ←/→/PgUp/PgDn =
        // 切图导航(无修饰键; Ctrl+←→=旋转/Alt=微调等组合键语义不变)。
        // 键不喂 ImGui(InputText 光标编辑让位给导航), 入 fcc 队列后直接
        // 切换 — showImage 内 gate 自动跟随: 新图加密→弹框重置到新目标,
        // 普通图→关弹框直接显示(编辑模式不豁免, 编辑器键语义不受影响)。
        if (msg == WM_KEYDOWN && fcpui::pwdDialogActive() &&
            !editor::isEditorActive() &&
            (wParam == VK_LEFT || wParam == VK_RIGHT ||
             wParam == VK_PRIOR || wParam == VK_NEXT) &&
            !(GetKeyState(VK_CONTROL) & 0x8000) &&
            !(GetKeyState(VK_MENU) & 0x8000)) {
            // 直切, 不入 fcc 队列(防主帧 edge 分发重复再切一张), 不喂 ImGui
            extern void showImageSkipSmall(int direction);
            extern void showImagePage(int direction);
            if (wParam == VK_LEFT)
                showImageSkipSmall(-1);
            else if (wParam == VK_RIGHT)
                showImageSkipSmall(1);
            else if (wParam == VK_PRIOR)
                showImagePage(-1);
            else
                showImagePage(1);
            s_imguiInputPending = true;   // 唤醒帧泵(弹框跟随新图重绘)
            g_viewer.needsUpdate = true;
            return 0;
        }
        inputOnKeyMessage((int)wParam, true, (lParam & (1 << 30)) != 0);
        break;
    }
    case WM_KEYUP:
    case WM_SYSKEYUP:
        inputOnKeyMessage((int)wParam, false, false);
        break;
    case WM_LBUTTONDOWN:
        // (#2836) toast「不再提示」链接命中：屏蔽该提示并隐藏当前 toast
        // (hideToast 立即清文本+挂起+链接矩形), 消息就地吞掉 — toast 非
        // ImGui 窗口，点击本会穿透到底层 UI。
        // (#2893风主令) 点击后 toast 必须立刻消失: 旧实现仅置 toastHideTime=0,
        // 但点击时鼠标必在 toast 盒内 → toastHoverHold 挽留 → 过期清理被挡,
        // toast 挂到鼠标离开才消失; hideToast 直接清 toastHoverHold 修复。
        // (#2876) 链接槽由当前显示面板登记(toast 或 hover 提示)，命中即
        // dismiss 对应文本；两种面板一并清理(未显示侧为无操作)。
        if (tipToastLinkClickHit((float)(short)LOWORD(lParam),
                                 (float)(short)HIWORD(lParam))) {
            g_viewer.hideToast();
            g_viewer.hideHoverTip();
            g_viewer.needsUpdate = true;
            return 0;
        }
        // (#2998) toast/hover提示面板右上角红叉命中: 隐藏当前提示(两通道
        // 一并清理, 未显示侧为无操作 — 同链接命中范式), 消息就地吞掉
        // (红叉在提示盒内, 必须前置于下方盒内拖动判定)。
        if (tipToastCloseClickHit((float)(short)LOWORD(lParam),
                                  (float)(short)HIWORD(lParam))) {
            g_viewer.hideToast();
            g_viewer.hideHoverTip();
            g_viewer.needsUpdate = true;
            return 0;
        }
        // (#2868) toast 盒内按下(链接矩形已在上行先行命中处理)=拖动开始。
        // 消息就地吞掉: ImGui 不见按下沿(底部控件/视频面板滑条不误响应),
        // 拖动推进由 input_handler trackCursor 每帧轮询推进(统一采样器+
        // GetAsyncKeyState, 不依赖消息路由, 扫出窗口仍跟手)。双击(系统
        // 双击时限内两次按下)=解除固定锚点恢复跟随鼠标, 当前 toast 立即
        // 跳回光标旁(并可继续按住拖动)。
        {
            const float pmx = (float)(short)LOWORD(lParam);
            const float pmy = (float)(short)HIWORD(lParam);
            if (g_toastRect.valid && !g_viewer.toastText.empty() &&
                (g_viewer.currentTime < g_viewer.toastHideTime ||
                 g_viewer.toastHoverHold) &&
                pmx >= g_toastRect.x1 && pmx <= g_toastRect.x2 &&
                pmy >= g_toastRect.y1 && pmy <= g_toastRect.y2) {
                static double s_lastToastPressT = -1e9;
                const double now = (double)GetTickCount64() * 0.001;
                if (now - s_lastToastPressT <
                    (double)GetDoubleClickTime() * 0.001) {
                    s_lastToastPressT = -1e9;
                    g_config.toastAnchorValid = false;
                    settingsSave();
                    g_viewer.toastX = pmx;   // 双击: toast 跳回光标旁
                    g_viewer.toastY = pmy;
                } else {
                    s_lastToastPressT = now;
                }
                g_viewer.toastDragging = true;
                g_viewer.toastGrabDX = g_viewer.toastX - pmx;
                g_viewer.toastGrabDY = g_viewer.toastY - pmy;
                g_viewer.toastDragMoveDist = 0;
                SetCapture(hWnd);           // 捕获语义同下行通用块(释放必达)
                g_viewer.needsUpdate = true;
                return 0;
            }
        }
        // (#2876) hover 提示面板盒内按下(链接矩形已在上行先行命中处理)=拖动
        // 开始。消息就地吞掉(同 toast)；拖动推进由 input_handler trackCursor
        // 每帧轮询推进。与 toast 不同: 拖动不持久化锚点(新 hover 提示重弹
        // 鼠标旁)、无「双击解除锚点」语义。
        {
            const float pmx = (float)(short)LOWORD(lParam);
            const float pmy = (float)(short)HIWORD(lParam);
            if (g_hoverTipRect.valid && !g_viewer.hoverTipText.empty() &&
                (g_viewer.currentTime < g_viewer.hoverTipHideTime ||
                 g_viewer.hoverTipHoverHold) &&
                pmx >= g_hoverTipRect.x1 && pmx <= g_hoverTipRect.x2 &&
                pmy >= g_hoverTipRect.y1 && pmy <= g_hoverTipRect.y2) {
                g_viewer.hoverTipDragging = true;
                g_viewer.hoverTipGrabDX = g_viewer.hoverTipX - pmx;
                g_viewer.hoverTipGrabDY = g_viewer.hoverTipY - pmy;
                SetCapture(hWnd);           // 捕获语义同 toast(释放必达)
                g_viewer.needsUpdate = true;
                return 0;
            }
        }
    case WM_RBUTTONDOWN:
    case WM_MBUTTONDOWN:
        // (#2220) 按下期间捕获鼠标 — 拖拽/点击越过窗口边界时(快速渲染模式
        // ULW 逐像素 alpha 穿透区/阴影带/窗口边缘), WM_xBUTTONUP 会被路由给
        // 下层窗口, 本窗口收不到释放消息 → ImGui MouseDown 残留按下态:
        // 后续点击没有按下沿("第一次点击无反应, 第二次点击才执行第一次的
        // 操作"), 且 WantCaptureMouse 持续抑制图片交互(鼠标"卡死"感, 键盘
        // 走焦点不受影响)。SetCapture 标准语义: 捕获期间全部鼠标消息直达
        // 本窗口, 释放消息必然到达。
        SetCapture(hWnd);
        s_imguiInputPending = true;   // (#2665) 即时NewFrame消费(修点击半秒延迟)
        g_viewer.needsUpdate = true;
        break;
    case WM_LBUTTONUP:
    case WM_RBUTTONUP:
    case WM_MBUTTONUP:
        ReleaseCapture();
        s_imguiInputPending = true;   // (#2665) 释放沿同须即时消费(点击=按下+释放)
        g_viewer.needsUpdate = true;
        break;
    case WM_SETFOCUS:
        dbgPrint("[焦点] WM_SETFOCUS 获得键盘焦点 pid=%lu\n",
                 GetCurrentProcessId());
        g_fccKeyboardFocusLost = false;
        inputOnFocusChanged(true);
        inputcore::onFocusChanged(true);  // (#3049) 焦点事件入核心(分发+电平清理)
        break;
    case WM_KILLFOCUS:
        dbgPrint("[焦点] WM_KILLFOCUS 失去键盘焦点 pid=%lu\n",
                 GetCurrentProcessId());
        g_fccKeyboardFocusLost = true;
        inputOnFocusChanged(false);
        inputcore::onFocusChanged(false);  // (#3049) 失焦: 电平归零防幽灵按住
        break;
    default:
        break;
    }

    // (#2820/#14009-6) Tab/Shift+Tab悬停线框控制点=调整层内遮盖次序(keybind分发
    // editor_curve_forward/backward处理): 键已由上方inputOnKeyMessage入fcc输入队列,
    // 此处拦截 — 不入ImGui事件队列, 防止ImGui消费Tab切换面板输入焦点。
    // (#14093风主令) 编辑器模式Tab完全拦截(editorTabBlockImGui): 彻底去除
    // 面板输入焦点切换; 层级调整判定(editorWantsTabKey)在keybind分发侧独立。
    if ((msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN) && wParam == VK_TAB &&
        editor::editorTabBlockImGui()) {
      s_imguiInputPending = true;   // 唤醒帧泵: keybind分发需要一帧
      g_viewer.needsUpdate = true;
      return DefWindowProcW(hWnd, msg, wParam, lParam);
    }

    // (#2665) 滚轮/按键/字符等其余输入消息 — 入ImGui队列前同样置即时消费
    // 标志(面板滚动/菜单键盘导航/文本输入的响应不依赖250ms节拍)
    if (fccIsImGuiInputMsg(msg)) {
        s_imguiInputPending = true;
        g_viewer.needsUpdate = true;
    }

    // (#2952 D5diag) 注入鼠标消息到达WndProc观测(--debug 期诊断输出)
    if (editor::rpcInputSessionActive() && editor::rpcInputMsgTagged((long long)lParam) &&
        (msg == WM_MOUSEMOVE || msg == WM_LBUTTONDOWN || msg == WM_LBUTTONUP))
        dbgPrint("[D5diag] WndProc %s (%d,%d)\n",
                 msg == WM_MOUSEMOVE ? "MOVE" : (msg == WM_LBUTTONDOWN ? "LDOWN" : "LUP"),
                 (int)(short)LOWORD(lParam), (int)(short)HIWORD(lParam));

    // (#15109) RPC注入鼠标消息的修饰键同步: PostMessage 不更新 GetKeyState, 而
    // imgui_impl_win32 按键处理以 GetKeyState 为准 → 注入的 Ctrl/Shift 点击永远拿不到
    // io.KeyCtrl/KeyShift(自动化无法验证多选/区间语义)。注入期按 wParam MK_* 标志直接
    // 喂给 ImGui; 真实输入消息无注入标记, 零影响。
    if (editor::rpcInputSessionActive() && editor::rpcInputMsgTagged((long long)lParam) &&
        (msg == WM_MOUSEMOVE || msg == WM_LBUTTONDOWN || msg == WM_LBUTTONUP ||
         msg == WM_RBUTTONDOWN || msg == WM_RBUTTONUP || msg == WM_MBUTTONDOWN ||
         msg == WM_MBUTTONUP || msg == WM_MOUSEWHEEL) &&
        ImGui::GetCurrentContext()) {
        ImGuiIO& io = ImGui::GetIO();
        io.AddKeyEvent(ImGuiMod_Ctrl, (wParam & MK_CONTROL) != 0);
        io.AddKeyEvent(ImGuiMod_Shift, (wParam & MK_SHIFT) != 0);
        io.AddKeyEvent(ImGuiMod_Alt, (wParam & 0x08) != 0);
    }

    // 图片隐藏模式恢复 — 任务栏 fcc 图标点击(激活/SC_MINIMIZE)
    // 置于 ImGui 处理之前，确保不依赖 ImGui 对这两个消息的透传
    if (fccHiddenImageRestoreMsg(msg, wParam)) return 0;

    // WM_POINTER(触摸/压感笔/精密触摸板) — 消费后抑制 DefWindowProc 的
    // legacy 鼠标提升; 由 pointer_input 手势状态机自行合成鼠标输入
    // (看图/预览条/线框编辑/图片编辑全部现有鼠标路径零改动生效)
    if (ptrinput::wndProcFilter(hWnd, msg, wParam, lParam))
        return 0;

    // (#2952 R5) 画布文本直编期 IME 组合结果显式取串(GCS_RESULTSTR→WM_CHAR);
    // 消费后不再进 imgui/DefWindowProc, 防双写。非直编态透传(InputText 原链不变)
    if (fccWndProcImeComposition(hWnd, msg, (long long)lParam)) return 0;

    if (ImGui_ImplWin32_WndProcHandler(hWnd, msg, wParam, lParam)) return true;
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
        FrameTransformFn tf = [&](const uint8_t* rgba, int w, int h, std::vector<uint8_t>& out,
                                  int& outW, int& outH) -> bool {
            if (cacheValid && w == cachedSrcW && h == cachedSrcH) {
                outW = cachedW;
                outH = cachedH;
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
                        tw = (int)v;
                        okSpec = true;  // Wx
                    } else if (endp != s && *endp == '\0' && v > 0) {
                        // 纯数字不允许(歧义), 走默认失败
                        okSpec = false;
                    } else if (s[0] == 'x' && s[1] != '\0') {
                        long h2 = std::strtol(s + 1, &endp, 10);
                        if (endp && *endp == '\0' && h2 > 0) {
                            th = (int)h2;
                            okSpec = true;  // xH
                        }
                    } else {
                        // WxH
                        long w2 = std::strtol(s, &endp, 10);
                        if (endp && *endp == 'x' && endp[1] != '\0') {
                            char* endp2 = nullptr;
                            long h3 = std::strtol(endp + 1, &endp2, 10);
                            if (endp2 && *endp2 == '\0' && w2 > 0 && h3 > 0) {
                                tw = (int)w2;
                                th = (int)h3;
                                okSpec = true;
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
                    outW = tw;
                    outH = th;
                } else if (tw > 0) {
                    outW = tw;
                    outH = (int)((double)h * tw / w + 0.5);
                } else {
                    outH = th;
                    outW = (int)((double)w * th / h + 0.5);
                }
                if (outW < 1) outW = 1;
                if (outH < 1) outH = 1;
                cachedW = outW;
                cachedH = outH;
                cachedSrcW = w;
                cachedSrcH = h;
                cacheValid = true;
            }
            if (outW == w && outH == h) return true;  // 恒等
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
        // argc==4 时 argv[4] 是 NULL(argv[argc]) — strtod(NULL) 未定义行为,
        // 必须先按缺参数报错(usage), 不能直接解析
        if (argc < 5) {
            cliPrint(_("错误: 缺少角度参数\n"));
            usage();
            return 1;
        }
        double deg = 0.0;
        char* endp = nullptr;
        deg = std::strtod(argv[4], &endp);
        if (endp == argv[4] || *endp != '\0') {
            cliPrint(_("错误: 无效角度: %s\n"), argv[4]);
            usage();
            return 1;
        }
        uint8_t bg[3] = {0, 0, 0};
        for (int i = 5; i < argc - 1; i++) {
            if (!strcmp(argv[i], "--bg")) {
                std::string c = argv[i + 1];
                if (c.size() == 7 && c[0] == '#') {
                    unsigned v = 0;
                    if (sscanf_s(c.c_str(), "#%06x", &v) == 1) {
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

        FrameTransformFn tf = [&](const uint8_t* rgba, int w, int h, std::vector<uint8_t>& out,
                                  int& outW, int& outH) -> bool {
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
double g_fccBootT0 = 0;  // 启动计时基准(main入口置位, 诊断日志用)

// (#2345) 启动关键路径打点 — 相对 bootT0 累计 + 自上次打点耗时(--debug)。
// "[启动]分项"计时栏跨越多个子系统(插件段含窗口/字体/ImGui/hotreload),
// 不看细分无法归因; 插件加载自 #2269 起已是异步, 本行号段实测归位。
void bootMark(const char* what) {
    static double s_last = -1;
    if (!logDebugEnabled()) return;
    double now = (platformGetTime() - g_fccBootT0) * 1000.0;
    dbgPrint("[启动细分] %s: +%.0fms (累计%.0fms)\n", what, s_last < 0 ? 0.0 : now - s_last, now);
    s_last = now;
}

void getAppArgs(int* outArgc, char*** outArgv) {
    if (outArgc) *outArgc = s_appArgc;
    if (outArgv) *outArgv = s_appArgv;
}

// ==== --lua 参数状态(文件级: main 预扫赋值, pump/drain 共享) ====
static std::string s_luaCode;  // --lua 内容(文件已读入)
static bool s_luaIsFile = false;
static int64_t s_luaTaskId = 0;   // >0 = 已入队
static bool s_luaDone = false;    // 结果已打印
static double s_luaFirstTry = 0;  // 首次入队尝试时刻(60s插件不可用超时)

// ==== --run <name> 参数状态(lua扩展注册的游戏/功能入口) ====
// fcc.register_run(name, fn) 注册; fcc.run(name) 未注册返回{pending=true}
// → 1s 重试(扩展加载中), 60s 超时报错退出。
static std::string s_runName;
static int64_t s_runTaskId = 0;
static bool s_runDone = false;
static double s_runFirstTry = 0;
static double s_runLastTry = 0;

// --lua 结果打印(print输出+返回值; [LUA_ERROR: ]前缀解析)
static void fccLuaPrintResult(const std::string& result) {
    size_t epos = result.find("[LUA_ERROR: ");
    if (epos != std::string::npos) {
        cliPrint("%s", result.substr(0, epos).c_str());
        cliPrint(_("Lua错误: %s\n"), result.substr(epos + 12, result.size() - epos - 13).c_str());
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
            std::string code =
                "return fcc.run and fcc.json_encode(fcc.run('" + s_runName + "')) or 'no-run-api'";
            s_runTaskId = plugins().luaExec(code.c_str());
        }
        if (s_runTaskId <= 0 && curTime - s_runFirstTry > 60.0) {
            cliPrint(_("错误: --run %s 无法执行(lua 插件不可用)\n"), s_runName.c_str());
            fccForceExitNow(1, 200);
        }
        return;
    }
    char rbuf[65536];
    int64_t rid = plugins().luaPoll(rbuf, sizeof(rbuf));
    if (rid == s_runTaskId) {
        s_runTaskId = 0;  // 允许pending重投
        std::string res(rbuf);
        if (res.find("\"pending\":true") != std::string::npos ||
            res.find("\"pending\": true") != std::string::npos) {
            if (curTime - s_runFirstTry > 60.0) {
                cliPrint(_("错误: --run %s 60s内未注册(fcc.register_run)\n"), s_runName.c_str());
                fccForceExitNow(1, 200);
            }
            return;  // 下个节流窗口重试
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
// F#2173 DX粒子域预热 — 纯D3DCompile批量预热(dx11CompileShaderEx带FNV-1a
// 磁盘缓存; 无GL上下文/无窗口/无D3D设备需求), 供 --gen-shader-cache 调用。
// 覆盖两类键(与运行期编译路径同键, 首跑全HIT):
//   ① 基础版(=运行期init同键): buildBaseProgramSet(getSourceCopyBase) —
//      (#2613) 枚举=粒子组文件全集自动扫描(groupSourcePaths×前缀形态
//      推导, 与运行期 buildReloadProgs 同构), 新增 shader 文件自动纳入;
//      此处(暖机链前)为种子集, 暖机链 jit_dispatch 后 group_sweep 段
//      以懒登记全集再兜底补齐。
//   ② 磁盘snippet注入版(=热重载buildReloadProgs同键): loadInjectSnippets
//      预应用后getSourceCopy注入拼接(通用机制; 当前顶层inject为空)
// 运行期lua自定义注入(fish子目录等)的注入版键由暖机链 inject_full/
// group_sweep 段以终态预编; 装载批量屏障(#2613)保证运行期只见
// base/终态两版键, 无半注册中间态漂移。atlas/perlin/mesh cache 与驱动
// JIT 由 gen 暖机链(genwarm, #2203)在安装期收取并落盘, 首跑零生成。
// 返回: 0=成功 | 3=HLSL编译错误(构建/安装阻断)。
// ============================================================================
static int fccPrecompileParticleHlsl(bool coreOnly = false, bool parallel = false,
                                     bool injected = true) {
    int nInj = shaderMgr::loadInjectSnippets();
    bool okBase = particles::ParticleSystem::buildBaseProgramSet(coreOnly, parallel,
                                                                 /*fullSet=*/true);
    // (#2349) injected=false: gen 预热跳过注入版 — 泵期注入代数演进
    // (papers/fish/block-ai 分批提交)期间此处的注入态非最终态, 编了也会被
    // particleChain settle 后的最终态重建覆盖(同源大 shader 白编 107s);
    // 最终注入版由 genwarm::particleChain 收敛后统一编译一次。
    bool okInj = !injected || particles::ParticleSystem::precompileInjectedSet(coreOnly, parallel,
                                                                               /*fullSet=*/true);
    if (!okBase || !okInj) {
        cliPrint("Particle HLSL FAILED: base=%d injected=%d (snippets=%d)\n"
                 "last error: %s\n",
                 (int)okBase, (int)okInj, nInj, dx11LastShaderError());
        return 3;
    }
    cliPrint("Particle HLSL precompiled (base%s, snippets=%d%s)\n",
             injected ? "+injected" : "-only", nInj, coreOnly ? ", core-only" : "");
    return 0;
}

// (#2219/#2424) gen 编译通知: ①计数进度→GENPROG 行(安装器轮询解析映射
// 进度) ②文件级耗时→GENFILE 行(安装器记录耗时+UI 显示正在处理的文件)。
// phase 0=HLSL组(0.06..0.42) 1=粒子域(0.42..0.52)。回调 n 为进程累计 —
// 按段基线换算段内计数; 泵期额外计数被 genProgress 单调保护丢弃(无害),
// GENFILE 持续上报(注入版 settle 重建也文件可见)。
// 段内总数随集模式变化: 全量(默认)=53/38, 核心子集(=core)=23/34。
static int s_genHlslPhase = 0;
static int s_genHlslBase = 0;
static int s_genHlslTotalHlsl = 53;  // 9组段(最小集23: core7+soft6+rip5+sway3+orn2)
static int s_genHlslTotalPart = 38;  // 粒子段(最小集34: 无mesh对×2版本)
// (#2494) GENFILE 行输出互斥 — 与 genProgress 的 GENPROG 共用 genwarm::printMx
// (并行编译线程 GENFILE 与泵/主线程 GENPROG 并发 cliPrint 撕裂行 → 安装器
// timing 解析出残缺 stage 名, 耗时记录污染)
static void genCompileNotify(int n, const char* label, const char* entry, const char* target,
                             double ms, bool hit) {
    // (#2494) START 事件(n<0): 编译开始通知 — 大 shader 冷编译数十秒期间
    // 完成事件未到, 安装 UI 文件路径停在上一条; 开始即上报让安装器实时
    // 显示正在编译的文件(ms=-1 START 行, 安装器解析后驱动耗时计时)。
    // 不计数不推进度(frac 仍由完成计数驱动)。
    if (n < 0) {
        std::lock_guard<std::mutex> lk(genwarm::printMx());
        const char* id = (label && label[0]) ? label : ((entry && entry[0]) ? entry : "unknown");
        cliPrint("GENFILE %s %s -1 START\n", id, target ? target : "");
        return;
    }
    const bool ph = s_genHlslPhase != 0;
    const double base = ph ? 0.42 : 0.06;
    const double span = ph ? 0.10 : 0.36;
    const int total = ph ? s_genHlslTotalPart : s_genHlslTotalHlsl;
    int seg = n - s_genHlslBase;
    if (seg < 0) seg = 0;
    if (seg > total) seg = total;
    genwarm::genProgress(base + span * (double)seg / (double)total, ph ? "particle_hlsl" : "hlsl",
                         seg, total);
    // (#2424) label 优先(源文件 rel / embed 合成标签), 空=entry 合成
    {
        std::lock_guard<std::mutex> lk(genwarm::printMx());
        const char* id = (label && label[0]) ? label : ((entry && entry[0]) ? entry : "unknown");
        cliPrint("GENFILE %s %s %.1f %s\n", id, target ? target : "", ms > 0.0 ? ms : 0.0,
                 hit ? "HIT" : "MISS");
    }
}

// 卡顿现场快照 (#9705): 主循环帧间隔超2s时枚举本进程全部线程抓RIP+所在
// 模块偏移。#2655死锁根修: 旧版 SuspendThread→符号化→ResumeThread 在挂起
// 窗口内取 LoaderLock/堆锁 — 被挂起线程若恰持该锁(igc64 冷编译期高频
// LoadLibrary)则本函数永久死锁(xin UHD620 首帧>2s 必触发, 实测 RIP 停在
// ntdll RtlWaitOnAddress, UI 永不显示)。现改为零挂起两段式: 先仅
// GetThreadContext 采样 RIP 到静态数组(无 malloc 无锁), 结束后统一符号化
// +打印(锁安全窗口)。运行中线程的 RIP 为瞬时近似值, 诊断足够。fcc.exe 内
// 偏移可用 build\Release\fcc.map 事后符号化。force=true(#2654诊断): 无视
// 冷却每次抓拍, 主线程也入列。
static void dumpStallThreadSnapshot(double dtMs, bool force = false) {
    static double s_lastDumpT = -100.0;
    double now = platformGetTime();
    if (!force && now - s_lastDumpT < 10.0) return;
    s_lastDumpT = now;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) return;
    DWORD pid = GetCurrentProcessId();
    THREADENTRY32 te{};
    te.dwSize = sizeof(te);
    struct RipRec { DWORD tid; LONG pri; uint64_t rip; };
    static RipRec recs[256];
    int n = 0;
    dbgPrint("[卡顿现场] dt=%.0fms 全线程RIP快照%s:\n", dtMs,
             force ? "(含主线程)" : "(主线程=本检测点)");
    // 第一段: 零挂起采样(无锁无分配, 不存在死锁窗口)
    if (Thread32First(snap, &te)) {
        do {
            if (te.th32OwnerProcessID != pid) continue;
            HANDLE h = OpenThread(THREAD_QUERY_INFORMATION | THREAD_GET_CONTEXT, FALSE,
                                  te.th32ThreadID);
            if (!h) continue;
            CONTEXT ctx{};
            ctx.ContextFlags = CONTEXT_CONTROL;
            if (GetThreadContext(h, &ctx)) {
#ifdef _M_X64
                uint64_t rip = (uint64_t)ctx.Rip;
#else
                uint64_t rip = (uint64_t)ctx.Eip;
#endif
                recs[n].tid = te.th32ThreadID;
                recs[n].pri = te.tpBasePri;
                recs[n].rip = rip;
                ++n;
            }
            CloseHandle(h);
            if (n >= 256) break;
        } while (Thread32Next(snap, &te));
    }
    CloseHandle(snap);
    // 第二段: 采样全部完成后统一符号化+打印(此时取 LoaderLock/堆锁安全)
    for (int i = 0; i < n; ++i) {
        HMODULE hm = nullptr;
        char name[96] = "(heap/stack)";
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                   GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               (LPCWSTR)recs[i].rip, &hm) &&
            hm) {
            wchar_t wpath[MAX_PATH] = {};
            if (GetModuleFileNameW(hm, wpath, MAX_PATH) > 0) {
                const wchar_t* base = wpath;
                for (const wchar_t* q = wpath; *q; ++q)
                    if (*q == L'\\' || *q == L'/') base = q + 1;
                int len = WideCharToMultiByte(CP_UTF8, 0, base, -1, name, 95, nullptr,
                                              nullptr);
                if (len <= 0) snprintf(name, sizeof(name), "?");
            }
            dbgPrint("[卡顿现场]   tid=%lu pri=%ld rip=%s+0x%llx\n", recs[i].tid,
                     recs[i].pri, name,
                     (unsigned long long)(recs[i].rip - (uint64_t)(uintptr_t)hm));
        } else {
            dbgPrint("[卡顿现场]   tid=%lu pri=%ld rip=0x%llx (%s)\n", recs[i].tid,
                     recs[i].pri, (unsigned long long)recs[i].rip, name);
        }
    }
    dbgPrint("[卡顿现场] 完成, %d线程\n", n);
}

// ── #9707 看门狗钩子(供 watchdog.cpp 主线程卡死时调用) ──────────────────
// 当前文件: 主线程卡死后不再改写 currentSource, 跨线程读安全
static const char* wdCurrentFile() { return g_viewer.currentSource.c_str(); }
static void wdRestartWithFile(const char* fileUtf8) {
    // 重启重开: debugServerRestartProcess(参数=绝对exe+文件); 失败兜底强退
    // (#2925) 看门狗重启=用户主动语义(卡死弹窗中选择重启) → --foreground
    // 前台激活; 否则裸CreateProcess重启不抢焦点违背用户预期
    std::string launch, wd, err;
    std::string args = "--foreground";
    if (fileUtf8 && fileUtf8[0])
        args += " \"" + std::string(fileUtf8) + "\"";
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
    if (!g_hwnd || !g_viewer.dimsLoaded || g_viewer.baseW <= 0 || g_viewer.baseH <= 0 ||
        g_viewer.screenW <= 0)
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
    out = {(LONG)(org.x + cx - hw), (LONG)(org.y + cy - hh), (LONG)(org.x + cx + hw),
           (LONG)(org.y + cy + hh)};
    // 图片几乎铺满客户区(全屏/最大化贴合)=无避让意义
    return (out.right - out.left) < rc.right * 9 / 10 ||
           (out.bottom - out.top) < rc.bottom * 9 / 10;
}
static int s_wdMainSlot = -1;  // #9707 主线程看门狗槽(beat用)

// (#2247) 粒子init线程(detach)存活标志: 失败退出路径排空用。return式退出
// 会走CRT静态析构 — atexit持onexit锁期间, 仍在跑的detach线程首次触达
// magic-static(如birdUniversal)在_register_onexit_function上与主线程
// 三角死锁(实测安装器冷缓存启动: 3D后端init失败return -1后进程永久
// Not Responding)。所有离开main的路径须先drain再走force-exit。
static std::atomic<bool> s_partThreadAlive{false};
static void drainParticleInitThread(const char* why, double maxSec) {
    if (!s_partThreadAlive.load()) return;
    g_fccExiting.store(true);  // 线程内ShBuild等锁等待立即放弃, 加速排空
    double t0 = platformGetTime();
    while (s_partThreadAlive.load() && platformGetTime() - t0 < maxSec)
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    dbgPrint("[fcc] 粒子init线程排空(%s): %s (%.1fs)\n", why,
             s_partThreadAlive.load() ? "超时未退, 继续强制退出" : "已退出",
             platformGetTime() - t0);
}

// (#2345/#2567) WARP先行可显示的静态图扩展 — 首图判断与
// WARP期换图(跳过视频/音乐/动画等WARP无法解码的条目)共用。
// (#2567) 解码统一走 image_decoder::decodeFileQuick: webp(libwebp)/
// avif(libavif)/fcc(首帧合成)/tiff/gif 等均可解 — 旧版 stbi 解不了 webp
// 且 WIC 无 WebP 编解码器, .webp 先行图恒失败(实测"首图解码失败"),
// .avif/.fcc/.tiff/.gif 则根本不在集合内 → 出图被 DX 设备创建绑架。
static bool isWarpStaticImagePath(const char* utf8Path) {
    const char* dot = strrchr(utf8Path, '.');
    if (!dot) return false;
    static const char* kExt[] = {".jpg", ".jpeg", ".png", ".bmp", ".webp",
                                 ".avif", ".tiff", ".tif", ".fcc", ".gif"};
    for (auto e : kExt)
        if (!_stricmp(dot, e)) return true;
    return false;
}

// (#2431) 媒体先行守恒点 — early-kick线程(argv扫描后)与原判定点
// (壁纸/嵌入/设备已建守卫评估)握手: 判定点写 allow 并 SetEvent 放行。
static HANDLE g_bootWarmupGate = nullptr;
static bool g_bootWarmupAllow = false;



// (#2560) WARP先行图尺寸**唯一来源** = 主链 fbW/fbH (GetSystemMetrics, 但那时
// enableDpiAwareness 已执行 → 物理像素)。本 kick 早于 awareness 切换, 此处
// GetSystemMetrics 返回 DPI 虚拟化值(xin 175%: DIP 2194x1234 vs 主链物理
// 3840x2160) — 两套尺寸语义打架正是先行图偏大/未居中/ULW只取左上的根因。
// EnumDisplaySettingsExW 不受 virtualization 影响, 恒真实面板分辨率 = 与主链一致。
static void bootPrimaryPhysSize(int* outW, int* outH) {
    int w = GetSystemMetrics(SM_CXSCREEN), h = GetSystemMetrics(SM_CYSCREEN);
    DEVMODEW dm = {};
    dm.dmSize = sizeof(dm);
    if (EnumDisplaySettingsExW(nullptr, ENUM_CURRENT_SETTINGS, &dm, 0) &&
        dm.dmPelsWidth > 0 && dm.dmPelsHeight > 0) {
        w = (int)dm.dmPelsWidth;
        h = (int)dm.dmPelsHeight;
    }
    *outW = w;
    *outH = h;
}

// (#15140) 高精度短睡眠(百 us 级): std::this_thread::sleep_for(us<1000) 经
// MSVC STL 上取整为 Sleep(1), 系统定时器粒度下实测睡 ~1.7ms — 编辑器静止
// 跳帧/看图静态休眠的空转迭代率被压低(415fps, 风主要求 500+)。Win10 1803+
// CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 精确到 ~百 us; 不支持(老系统)回退
// sleep_for。仅主线程使用(两处休眠门), magic static 初始化线程安全。
static void preciseSleepUs(int us) {
    static HANDLE hTimer = [] {
        return CreateWaitableTimerExW(nullptr, nullptr,
                                      CREATE_WAITABLE_TIMER_MANUAL_RESET |
                                          CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                      TIMER_ALL_ACCESS);
    }();
    if (hTimer) {
        LARGE_INTEGER due;
        due.QuadPart = -(LONGLONG)us * 10;   // 100ns 单位, 负数=相对时限
        if (SetWaitableTimer(hTimer, &due, 0, nullptr, nullptr, FALSE))
            WaitForSingleObject(hTimer, INFINITE);
        else
            std::this_thread::sleep_for(std::chrono::microseconds(us));
    } else {
        std::this_thread::sleep_for(std::chrono::microseconds(us));
    }
}

// (#2635) mainImpl: 原 main 体 — 拆出供顶层 catch 包装
// (竖屏4K视频打开触发未捕获 C++ 异常 0xE06D7363, catch 打印 what() 定位根因)
static int mainImpl(int argc, char** argv) {
    // #2523: AppX(MSIX)/COM 激活的进程命令行被系统注入 "-ServerName:
    // App.AppX...mca" 宿主参数(非用户意图) — 最早期从 argv 剥离, 否则
    // 参数解析报 Unknown argument 直接退出(向导无法弹出)。
    {
        int keep = 1;
        for (int i = 1; i < argc; i++) {
            if (_strnicmp(argv[i], "-ServerName:", 12) == 0) continue;
            argv[keep++] = argv[i];
        }
        argc = keep;
    }
    backward::SignalHandling sh;
#ifdef FCC_SELF_SEAL
    // #2413(风主令): Release 运行期自校验 — 基础 exe 代码段 MD5 封印比对
    // (构建期 selfseal 工具追加) + 安装/分享尾部 CRC 严格化(尾部 magic 命中
    // 但校验失败=篡改)。先于一切初始化执行; 仅哈希基础 exe(尾部数据由
    // trailer CRC 覆盖) → 分享程序带大尾部仍恒定 ≤30ms。
    {
        const char* why = nullptr;
        double sealMs = 0.0;
        const bool sealOk = selfseal::verifySelfPath(nullptr, &why, &sealMs);
        const bool tailOk = !selfinst::tailInvalid();
        if (!sealOk || !tailOk) {
            const char* reason =
                !sealOk ? (why ? why : "seal verify failed") : "installer tail corrupt";
            wchar_t msg[512];
            _snwprintf_s(msg, 512, _TRUNCATE,
                         L"程序文件校验失败: 文件已损坏或被篡改, 请从官方渠道重新"
                         L"下载安装。\nIntegrity check failed (%hs): file corrupted "
                         L"or tampered.\nPlease re-download from the official source.",
                         reason);
            if (AttachConsole(ATTACH_PARENT_PROCESS)) {  // CLI 场景尽力输出
                HANDLE err = GetStdHandle(STD_ERROR_HANDLE);
                DWORD w = 0;
                if (err && err != INVALID_HANDLE_VALUE)
                    WriteConsoleW(err, msg, (DWORD)wcslen(msg), &w, nullptr);
            }
            MessageBoxW(nullptr, msg, L"fcc", MB_ICONERROR | MB_OK);
            ExitProcess(1);
        }
        dbgPrint("[selfseal] 自校验通过 %.1fms\n", sealMs);
    }
#endif
    // #2233五轮根修: D3D设备创建在 main 第一行同步执行 — 探针A/B铁证:
    // 此位(一切初始化前) 421~447ms, tStart后(+installFilter/pay::init/
    // cpuaff) 1400ms, 后台线程 1400ms(线程/时机身份根因, HIGHEST/VEH/UEF/
    // IO/负载/窗口/precompile并发逐项排除)。同步阻塞无窗口期main无泵需求
    // (crash filter未装, 421ms窗口内崩溃无报告—可接受); 幂等, 后续前置点
    // 调用跳过。gen离线模式预扫跳过(不需要设备, 免白付421ms+占GPU)。
    {
        bool skipDevEarly = false;
        for (int i = 1; i < argc; i++)
            if (!strcmp(argv[i], "--gen-shader-cache") ||
                !strcmp(argv[i], "--gen-gl-shader-cache") ||
                // #2343: 无头缩略图不建主设备 — 3D走gpu_scene worker专用设备,
                // 图像走CPU解码, 视频走mpv独立管线(cb_get_dx11_device=null时
                // mpv自行回退), 均不依赖g_dx11主设备。跳过后进程内只有worker
                // 单D3D设备, 消除双设备+双驱动线程池(实测145线程/1.1GB)及
                // NV驱动在双设备并发下贴图上传异常逃逸引发的整进程fastfail。
                !strcmp(argv[i], "--gen-thumb") || !strncmp(argv[i], "--gen-thumb=", 12)) {
                skipDevEarly = true;
                break;
            }
        // (#2431) 媒体先行early-kick — argv扫描后立刻起线程(不等主线程后续
        // 启动段; 消除主线程启动波动传导: 实测插件段302ms轮先行晚175ms→出图
        // 1235ms)。线程内部自等插件就绪+守恒点放行; 守卫(壁纸/嵌入/设备已建)
        // 在原判定点评估后经事件放行/拒绝。
        // (#2608) warmPath 必须 UTF-8: 此处先于2439 getUtf8Argv重建argv, 直接
        // 调用转换(纯CommandLineToArgvW无依赖); 原ANSI(GBK)路径会让中文名/
        // 特殊字符文件的预热loadfile失败(mpv按UTF-8打开)→promote永远miss,
        // 预读池对非ASCII文件名整体失效(实测中文名反而因祸躲过promote冻结bug,
        // ASCII名test.mp4吃到首帧后437ms冻结=专属卡顿根因)。
        // (#2819) 本段所有媒体/首图路径一律 UTF-8: argv 此刻仍是 ANSI(GBK, 2625行
        // 才重建), 中文文件名按 UTF-8 解释会解出错误路径 → warpboot 首图解码失败
        // (实测 "哈尔兹堡.JPG" 无先行图, DX图延迟全暴露) + 预热 loadfile miss。
        // 与 #2608 warmPath 同源, 统一取 getUtf8Argv()。
        auto utf8Args = getUtf8Argv();
        std::string warmUtf8;
        const char* warmPath = nullptr;   // 首个非-参数(UTF-8)=启动媒体, null=无文件参数
        bool warmMusic = false;
        if (!skipDevEarly) {
            {
                for (size_t i = 1; i < utf8Args.size(); i++) {
                    if (!utf8Args[i].empty() && utf8Args[i][0] == '-') continue;
                    warmUtf8 = utf8Args[i];
                    // (#2635) warmUtf8 是 UTF-8 — 严禁 char* 隐式构造 fs::path
                    // (MSVC 按 ACP/GBK 解释 UTF-8 字节, 非法序列 → filesystem
                    // 抛 std::system_error → main 未捕获 → 0xE06D7363 崩溃;
                    // GBK 系统上打开中文路径视频必现)。必须经 utf8ToPath 中转。
                    const fs::path warmFs = fcc::utf8ToPath(warmUtf8);
                    if (ImageList::isVideoFile(warmFs) ||
                        ImageList::isMusicFile(warmFs))
                        warmMusic = true;  // 音乐或视频首文件
                    break;                 // 首个文件参数即启动媒体
                }
                if (!warmUtf8.empty()) warmPath = warmUtf8.c_str();
            }
            if (warmPath && warmMusic) {
                g_bootWarmupGate = CreateEventW(nullptr, TRUE, FALSE, nullptr);
                bootMediaWarmupSetGate(g_bootWarmupGate, &g_bootWarmupAllow);
                std::string wp(warmPath);
                // #3115: 命名注册（媒体先行预热走插件 init；退出屏障有界回收）
                fcc::threads::spawn("media/boot-warmup", [wp] { bootMediaWarmup(wp, -1.0); });
                bootMark("#2431 媒体先行early-kick");
            }
        }
        if (!skipDevEarly) {
            // (#2345) WARP首图先行·阶段1(后台): 解码+建WARP设备+CPU合成(~50ms,
            // 与主链并行), 完成后由其kick NV设备创建(并发D3D创建互阻塞须串行
            // 发起)。图片路径=首个非--开头的静态图片参数; 无图/嵌入/gen场景不
            // 发起(NV kick归3463/3780兜底)。FCC_DEVCREATE_MODE=sync 诊断逃生门
            // 走旧main线程同步路径。
            const char* devMode = fcc::envGet("FCC_DEVCREATE_MODE");
            const char* warpImg = nullptr;
            // (#2345) VM/BasicRenderDriver(win10无GPU虚拟机等)不走WARP先行:
            // 其主设备本就是WARP(创建~10-20ms, 先行无收益)且先行会引入
            // 双WARP设备的串行创建时序 — 直接后台创建主设备即可。
            // (#2545) wine 同样不走: DXVK 无 D3D_DRIVER_TYPE_WARP(WARP 设备
            // 创建必败, 先行无收益), 纯 wined3d(GL) 亦然 — 直接后台创建主设备。
            const bool vmMachine = dx11IsBasicRenderDriver() || fccRunningUnderWine();
            // (#2345) WARP先行可显示的静态图(stbi可解) — 与文件级
            // kWarpStaticImgExt同源, 首图判断与WARP期换图共用
            if (!vmMachine)
                for (size_t i = 1; i < utf8Args.size() && !warpImg; i++) {
                    const std::string& a = utf8Args[i];
                    if (a.empty() || a[0] == '-') continue;
                    const char* dot = strrchr(a.c_str(), '.');
                    if (!dot) continue;
                    if (isWarpStaticImagePath(a.c_str())) warpImg = a.c_str();
                }
            if (devMode && !strcmp(devMode, "sync")) {
                dx11CreateDeviceSync();  // 诊断逃生门: 旧行为
            } else if (warpImg) {
                int sw, sh;                    // (#2560) 与主链fbW/fbH同源(物理分辨率)
                bootPrimaryPhysSize(&sw, &sh);
                warpboot::prepareAsyncKick(warpImg, sw, sh, sw, sh);
            } else if (argc == 1 && !vmMachine && !selfinst::isInstallerMode()) {
                // (#2560任务2) 无参双击启动出厂图 WARP 先行 — 显示内容=
                // embedded://fcc.jpg(出厂特效图), 原路径无先行: 出图=主设备
                // 创建(驱动级数百ms, UHD620 弱机更久)+首帧渲染, 远超 0.5s。
                // 参考带图参数启动的 WARP 首图先行(#2345, epyc 实证 0.2s):
                // factoryImagePath 幂等提取包内原图到 %TEMP% 磁盘路径后走
                // 同款先行(CPU合成~50ms)。fpk::init 幂等(1788 再调直接跳过);
                // 安装器已写 fpk_index → 有缓存快速路径, 无缓存极端场景的
                // ≤3s 扫描等待在此提前发生(总时线不变, 先行更早 kick)。
                // 判据维持 argc==1: AppX(MSIX)注入的 -ServerName 参数已在
                // mainImpl 开头从 argv/argc 剥离(#2523), 不会误判; 而 utf8Args
                // 含未剥离的全部 token(如 "--exit-sec 4" 的值 "4"), 用它判
                // "无文件参数"会把带参数启动误当无参启动(#2819实测)。
                // 排除: 安装程序版自身(argc==1=安装向导, 2779)/VM/分享程序
                // (isInstallerMode 分享程序恒 true)。
                fpk::init();
                std::string fp = fpk::factoryImagePath();
                std::error_code fpEc;
                bool fpOk = !fp.empty() && fs::exists(utf8ToPath(fp), fpEc);
                if (fpOk) {
                    int sw, sh;                // (#2560) 与主链fbW/fbH同源(物理分辨率)
                    bootPrimaryPhysSize(&sw, &sh);
                    dbgPrint("[fcc] #2560 无参启动出厂图WARP先行: %s\n", fp.c_str());
                    warpboot::prepareAsyncKick(fp.c_str(), sw, sh, sw, sh, true);
                } else {
                    dx11CreateDeviceAsync();  // 出厂图不可得: 原无图路径
                }
            } else {
                dx11CreateDeviceAsync();  // VM/无图场景直接kick(3463/3780幂等兜底)
            }
        }
    }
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
    g_fccBootT0 = platformGetTime();  // 启动计时基准(诊断/measure消费)
    // 设置 C locale 为 UTF-8，防止 fs::path::string() 等 codecvt 操作
    // 对中文路径抛 "No mapping for the Unicode character" 异常（每帧卡死UI）
    // MSVC 扩展: ".UTF-8" = C locale + code page 65001 (UTF-8)
#ifdef _WIN32
    setlocale(LC_ALL, ".UTF-8");
#endif

#ifdef _WIN32
    // 请求 1ms 系统定时器分辨率。
    // 帧率上限(fpsMode=1, customFpsCap)依赖 sleep_for 粗等待 + QPC 自旋精补；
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
        auto ns =
            std::chrono::duration_cast<std::chrono::nanoseconds>(now.time_since_epoch()).count();
        srand((unsigned int)(ns & 0xFFFFFFFFu));
        // #2595 Phase3金标准harness: FCC_PARTICLE_SEED钉定全局随机种子(跨进程逐帧可比);
        // 未设置=零影响。粒子域消费点见particles::particleRngSeedPin(纹理/发射种子)
        if (const char* ps = fcc::envGet("FCC_PARTICLE_SEED")) {
            long long v = atoll(ps);
            if (v) {
                srand((unsigned int)(unsigned long long)v);
                printf("[harness] FCC_PARTICLE_SEED=%lld 钉定全局随机种子\n", v);
            }
        }
    }

    // === D3D11设备异步创建 ===
    // 历史设计曾为"GL worker先拿锁建窗, D3D随后"避免互踢; #9640 起改为
    // D3D先行/GL排队(worker等d3dCreateDone事件), #2131 进一步把启动点
    // 提前到 tStart 后(多语言/配置初始化之前, 见该处注释),
    // 3535/4185两处幂等调用仅兜底。

    // Vectored Exception Handler: 捕获所有线程的崩溃（包括 mpv 内部线程）
    // 在崩溃时立即写入崩溃日志（backward 的 SetUnhandledExceptionFilter
    // 只截获主线程）
    // #3108 VEH风暴治理（实测 %TEMP%\fcc_crash.txt 49.5MB/31.17万条）:
    // (a) 过滤非致命异常族: COM/RPC 0x8001xxxx(RPC_S_CALLPENDING等套间
    //     投递)、单步 0x80000004;
    // (b) 全局时间限流: 同窗异常只计数不落盘 — SEH 吞掉驱动AV后上游
    //     0.5s重试环逐帧重抛(31.17万条中31.17万条=0xC0000005), 每条
    //     open/write/flush/close 磁盘IO不可持续; 500ms窗口+suppressed
    //     聚合计数把IO上界压到≤2次/秒, 计数随下次落盘不丢信息;
    // (c) 落盘改Win32原生句柄(VEH可在任意线程任意锁持有中触发, CRT
    //     FILE锁/堆锁有死锁与二次异常风险), 分段WriteFile;
    // (d) 按大小轮转: >4MB 转 fcc_crash.old 防无限膨胀。
    static auto s_vehHandler = [](PEXCEPTION_POINTERS ep) -> LONG {
        DWORD code = ep ? ep->ExceptionRecord->ExceptionCode : 0;
        // 只处理真正的致命异常（忽略 C++ 异常、断点等）
        if (code == 0xE06D7363 ||                 // C++ exception — 已有 try-catch
            code == 0x80000003 ||                 // breakpoint
            code == 0x80000004 ||                 // single-step(调试/采样, 非崩溃)
            code == 0x406D1388 ||                 // SetThreadName (MSVC线程命名，正常行为)
            code == DBG_PRINTEXCEPTION_C ||       // OutputDebugString
            (code & 0xFFFFFF00u) == 0xE24C4A00u ||// LuaJIT LJ_EXCODE(lua
                                                  // error()/运行时错误的SEH投递,
                                                  // lua_pcall一阶即捕获, 非崩溃)
            (code & 0xFFFF0000u) == 0x80010000u)  // RPC/COM 0x8001xxxx族
                                                  // (0x80010108 RPC_S_CALLPENDING
                                                  // 等套间跨线程, 非崩溃投递)
            return EXCEPTION_CONTINUE_SEARCH;

        // 限流: 500ms 窗口内重复异常(任意码)只计数, 不碰磁盘
        static std::atomic<ULONGLONG> s_nextWrite{0};
        static std::atomic<ULONGLONG> s_suppressed{0};
        ULONGLONG now = GetTickCount64();
        if (now < s_nextWrite.load(std::memory_order_relaxed)) {
            s_suppressed.fetch_add(1, std::memory_order_relaxed);
            return EXCEPTION_CONTINUE_SEARCH;
        }
        char tmp[512];
        DWORD len = GetTempPathA(sizeof(tmp), tmp);
        if (len > 0) {
            char path[MAX_PATH];
            snprintf(path, sizeof(path), "%sfcc_crash.txt", tmp);
            HANDLE f = CreateFileA(path, GENERIC_WRITE,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                   OPEN_ALWAYS, 0, nullptr);
            if (f != INVALID_HANDLE_VALUE) {
                // >4MB 轮转 .old (轮转后重开)
                LARGE_INTEGER sz{};
                if (GetFileSizeEx(f, &sz) && sz.QuadPart > 4ll * 1024 * 1024) {
                    CloseHandle(f);
                    char old[MAX_PATH];
                    snprintf(old, sizeof(old), "%sfcc_crash.old", tmp);
                    MoveFileExA(path, old, MOVEFILE_REPLACE_EXISTING);
                    f = CreateFileA(path, GENERIC_WRITE,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                    OPEN_ALWAYS, 0, nullptr);
                }
            }
            if (f != INVALID_HANDLE_VALUE) {
                LARGE_INTEGER zero{};
                SetFilePointerEx(f, zero, nullptr, FILE_END);
                char line[448];
                int n = snprintf(line, sizeof(line),
                                 "\n!!! VEH CAUGHT CRASH !!!\n"
                                 "ExceptionCode: 0x%08X\n"
                                 "ExceptionAddress: 0x%016llX\n",
                                 code,
                                 (unsigned long long)(ep ? (uintptr_t)ep->ExceptionRecord->ExceptionAddress
                                                         : 0));
                if (n < 0) n = 0;
                if ((size_t)n >= sizeof(line)) n = (int)sizeof(line) - 1;
                DWORD wrote = 0;
                WriteFile(f, line, (DWORD)n, &wrote, nullptr);
                if (code == 0xC0000005 && ep && ep->ExceptionRecord->NumberParameters >= 2) {
                    n = snprintf(line, sizeof(line),
                                 "Access type: %s, Address: 0x%016llX\n",
                                 ep->ExceptionRecord->ExceptionInformation[0] == 0   ? "READ"
                                 : ep->ExceptionRecord->ExceptionInformation[0] == 1 ? "WRITE"
                                                                                     : "EXECUTE",
                                 (unsigned long long)ep->ExceptionRecord->ExceptionInformation[1]);
                    if (n > 0) {
                        if ((size_t)n >= sizeof(line)) n = (int)sizeof(line) - 1;
                        WriteFile(f, line, (DWORD)n, &wrote, nullptr);
                    }
                }
                ULONGLONG supp = s_suppressed.exchange(0, std::memory_order_relaxed);
                if (supp > 0) {
                    n = snprintf(line, sizeof(line), "(%llu repeats suppressed)\n",
                                 (unsigned long long)supp);
                    if (n > 0) {
                        if ((size_t)n >= sizeof(line)) n = (int)sizeof(line) - 1;
                        WriteFile(f, line, (DWORD)n, &wrote, nullptr);
                    }
                }
                n = snprintf(line, sizeof(line), "Thread ID: %lu\n",
                             GetCurrentThreadId());
                if (n > 0) {
                    if ((size_t)n >= sizeof(line)) n = (int)sizeof(line) - 1;
                    WriteFile(f, line, (DWORD)n, &wrote, nullptr);
                }
                CloseHandle(f);
            }
            s_nextWrite.store(now + 500, std::memory_order_relaxed);
        }
        return EXCEPTION_CONTINUE_SEARCH;  // 让 backward/WER 继续处理
    };
    AddVectoredExceptionHandler(1, (PVECTORED_EXCEPTION_HANDLER)s_vehHandler);

    // 安装 GUI: 以 fcc.exe 映像名拉起, 命中已有 NV GLCache(按进程名分区)。
#ifdef _WIN32
    {
        int child = 0;
        if (selfinst::relaunchGuiAsFccExe(argc, argv, &child)) fccForceExitNow(child);
    }
#endif

    // CLI i18n: 尽早初始化I18n(系统UI语言检测+自定义翻译加载),
    // 随后若 fcc.json 中保存了用户语言则覆盖 → 所有CLI输出遵循用户选择。
    // GUI模式稍后 settingsInit/I18n::init 会再次设置, 互不影响。
    // FPK 必须先于 I18n 单例构造(initDefaults 读 res/i18n)。
    // --update-download 在 %TEMP% 副本运行, 禁止扫盘/等缓存。
    {
        bool skipFpk = false;
        for (int i = 1; i < argc; i++) {
            if (!strcmp(argv[i], "--update-download")) {
                skipFpk = true;
                break;
            }
        }
        if (!skipFpk) fpk::init();
    }
    I18n::instance().init();

    // ---- --i18n-dump <path> 导出运行期完整翻译表后退出 ----
    // (官方 res/i18n/*.json + 运行期注册合并结果; 外置化等价
    // 验证与翻译编辑工具用; 无参数默认输出 i18n_dump.json 到 cwd)
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--i18n-dump") != 0) continue;
        const char* out = (i + 1 < argc && argv[i + 1][0] != '-') ? argv[i + 1] : "i18n_dump.json";
        bool ok = I18n::instance().dumpAll(out);
        cliPrint(ok ? "i18n dump -> %s\n" : "i18n dump FAILED: %s\n", out);
        fccForceExitNow(ok ? 0 : 1);
    }

#ifdef _WIN32
    // ---- P5 自动更新: --update-download <plan> 独立下载 stage 进程 ----
    // 更新发起进程复制自身到 %TEMP% 并以本参数拉起（见 updater.h 文件头）。
    // 必须极早拦截：stage 以 %TEMP% 副本运行，无插件/shader/i18n 环境，
    // 仅做「下载→校验→/S 静默安装→校验版本→重启/回滚」纯 Win32 编排，
    // 不进任何 UI（父进程退出不影响下载，#13830）。
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--update-download") != 0) continue;
        const char* plan = (i + 1 < argc && argv[i + 1][0] != '-') ? argv[i + 1] : nullptr;
        if (!plan) {
            cliPrint("%s", _("错误: --update-download 需要计划文件路径\n"));
            fccForceExitNow(1);
        }
        fccForceExitNow(upd::runUpdateStage(plan));
    }

    // ---- 自安装: --installer <target> 生成安装程序版 ----
    // exe 尾部 ZIP 压缩附加需安装文件 + 文件表 + 标记, 再套自解压外壳; 生成后退出。
    // 安装版/已安装版均可执行(安装版会先剥离旧尾部取基础 exe)。
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--installer") != 0) continue;
        const char* target = (i + 1 < argc && argv[i + 1][0] != '-') ? argv[i + 1] : nullptr;
        if (!target) {
            // 管道(MSBuild 捕获)下 UTF-8 中文按 ACP 回打必乱码 → 英文
            cliPrint("%s", cliIsRealConsole() ? _("错误: --installer 需要指定目标路径\n")
                                              : "ERROR: --installer requires a target path\n");
            fccForceExitNow(1);
        }
        std::string err = selfinst::makeInstaller(target, {}, true);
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
#ifdef _WIN32
    // (#11317风主令) 安装/分享程序版非安装阶段仅在临时目录写文件:
    // shader 缓存写目录固定 %TEMP%\fcc_installer\.cache\shader_cache
    // (读取目录链仍含已安装预热缓存 — 读写分离, dx11 collectSearchDirs)。
    if (selfinst::g_installerMode) {
        std::string troot = selfinst::installerTempRoot();
        if (!troot.empty()) dx11SetShaderCacheWriteDir((troot + "\\.cache\\shader_cache").c_str());
    }
#endif

    // ---- 自安装: /S 静默安装(兼容旧安装器参数, install.bat 用) ----
    // 安装程序版: 无 UI 同步安装到 %LOCALAPPDATA%\fcc(默认全选项), 退出码=结果。
    // 处理点在下方 isCli AttachConsole 之后 — 保证静默安装的失败详情
    // (shader编译错误等)经cliPrint输出时console已挂接, build.bat 能看到原因。
    bool g_silentInstallRequested = false;
    bool g_fxUnlockRequested = false;
    if (selfinst::g_installerMode) {
        for (int i = 1; i < argc; i++) {
            if (_stricmp(argv[i], "/S") == 0 || _stricmp(argv[i], "-S") == 0) {
                g_silentInstallRequested = true;
            }
            // (#2354风主令) /FX = 等效向导"硬件性能不足"框勾选"开启特效":
            // 安装UI规则不变, 仅命令行注入同一选择(默认档无+解锁运行期切换权)
            if (_stricmp(argv[i], "/FX") == 0 || _stricmp(argv[i], "-FX") == 0) {
                g_fxUnlockRequested = true;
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
            // (#11317) 安装/分享程序版: exe 旁无配置(不写非临时目录) —
            // 回退 %TEMP%\fcc_installer(演示会话) 与已安装 %LOCALAPPDATA%\fcc
            std::error_code fecc;
            if (!std::filesystem::exists(jsonPath, fecc) && selfinst::g_installerMode) {
                std::string troot = selfinst::installerTempRoot();
                fs::path tmpJson = troot.empty() ? fs::path() : utf8ToPath(troot) / "fcc.json";
                if (!tmpJson.empty() && std::filesystem::exists(tmpJson, fecc)) {
                    jsonPath = tmpJson;
                } else {
                    wchar_t la[MAX_PATH] = {};
                    if (GetEnvironmentVariableW(L"LOCALAPPDATA", la, MAX_PATH) > 0)
                        jsonPath = fs::path(la) / L"fcc" / L"fcc.json";
                }
            }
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
            } catch (...) {
            }
        }
        g_config.debug = cliLog;
        setDebugEnabled(cliLog, "");
        dbgPrint("[fcc] main 入口, argc=%d\n", argc);
        for (int i = 0; i < argc; i++)
            dbgPrint("[fcc] argv[%d]=%s\n", i, argv[i]);
    }

    // (#2345) 设备创建耗时补打印 — main 首行的同步创建早于 logger 就绪，那条
    // dbgPrint 被 --debug 开关丢弃(历史实测无争用本底421ms, 他进程满载时
    // 1.4~9.1s)，导致"启动2秒"类投诉无据可查。logger 就绪后补一行。
    {
        extern double g_fccDevCreateMs, g_fccDevLockWaitMs, g_fccDevPickMs;
        if (g_fccDevCreateMs >= 0)
            dbgPrint("[启动] 设备创建(main首行): %.0fms (GPU锁等待%.0fms, 枚举%.0fms)\n",
                     g_fccDevCreateMs, g_fccDevLockWaitMs, g_fccDevPickMs);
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
        return (double)(now.QuadPart - s_mainEntry.QuadPart) * 1000.0 / (double)s_freq.QuadPart;
    };

#ifdef _WIN32
    // -mwindows (GUI 子系统)：无控制台窗口，Explorer 打开图片不闪黑窗。
    // CLI 模式时手动 AttachConsole 挂接父进程(cmd)的控制台使 WriteFile 可用。
    {
        bool isCli = false;
        for (int i = 1; i < argc && !isCli; i++) {
            if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help") ||
                !strncmp(argv[i], "--convert", 9) || !strcmp(argv[i], "--gen-shader-cache") ||
                !strcmp(argv[i], "--gen-gl-shader-cache") || !strcmp(argv[i], "--shader_cache") ||
                !strncmp(argv[i], "--associate_file_types", 22) ||
                !strcmp(argv[i], "--unassociate_file_types") || !strcmp(argv[i], "--screenshot") ||
                !strcmp(argv[i], "--installer") ||           // 生成安装程序(CLI)
                !strcmp(argv[i], "--i18n-dump") ||           // 导出翻译表(CLI)
                !strcmp(argv[i], "--update-download") ||    // 更新下载stage(CLI)
                !_stricmp(argv[i], "/S") ||                  // 静默安装 — 失败详情
                !_stricmp(argv[i], "-S") ||                  //   (shader编译错误等)必须打到
                                                             //   build.bat 控制台(AttachConsole)
                !strcmp(argv[i], "--log") || !strcmp(argv[i], "--debug") ||
                !strcmp(argv[i], "--lua") ||   // lua脚本执行(打印结果)
                !strcmp(argv[i], "--host")) {  // 远程调试客户端
                isCli = true;
            }
        }
        // CLI子命令模式: fcc convert/resize/rotate ... (argv[1]为内建子命令词,
        // 无路径分隔符/点 → 与下方插件子命令判定同一规则)
        if (argc >= 2 && argv[1][0] != '-' && !strchr(argv[1], '\\') && !strchr(argv[1], '/') &&
            !strchr(argv[1], '.')) {
            isCli = true;
        }
        if (isCli) {
            // -mwindows 程序无控制台：AttachConsole 挂接父进程(cmd)控制台
            // But only if stdout/stderr are not already valid (e.g. piped or redirected)
            HANDLE hStdOut = GetStdHandle(STD_OUTPUT_HANDLE);
            DWORD ft = hStdOut ? GetFileType(hStdOut) : FILE_TYPE_UNKNOWN;
            bool stdoutValid =
                (ft == FILE_TYPE_CHAR || ft == FILE_TYPE_PIPE || ft == FILE_TYPE_DISK);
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
                            setCliOutput((void*)(intptr_t)fdCon);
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
        fccForceExitNow(selfinst::silentInstall(g_fxUnlockRequested));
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

    // 安装/构建: 预编译全部 HLSL → DXBC 磁盘缓存（无需窗口/设备）
    // --shader_cache 是 --gen-shader-cache 的无参数别名（生成到 exe 旁 shader_cache）
    // (#2260-R2 修正) 安装期 gen 恒全量(57+38条) — 保证安装后首跑零编译
    // (含 sky/ocean/oceanfft/contour/照片编辑器/mesh粒子对); 安装程序预览
    // 运行期的"只编所需"由运行时域裁剪实现(见 main 预热段), 与 gen 无关。
    // `=core` 后缀=核心子集(7+34条, 调试/特殊裁剪用; 非安装默认)。
    for (int i = 1; i < argc; i++) {
        bool isAlias = false;
        bool genCore = false;
        if (strcmp(argv[i], "--gen-shader-cache") == 0) {
            // 下一参数为可选输出目录; `--gen-shader-cache core` / `=core`=核心子集
            if (i + 1 < argc && strcmp(argv[i + 1], "core") == 0) {
                genCore = true;
                i++;  // 消费掉 "core" (其后仍可跟输出目录)
            }
        } else if (strcmp(argv[i], "--gen-shader-cache=core") == 0) {
            genCore = true;
        } else if (strcmp(argv[i], "--gen-shader-cache=all") == 0) {
            // 兼容历史R1参数: 现默认即全量, no-op
        } else if (strcmp(argv[i], "--shader_cache") == 0) {
            isAlias = true;
        } else {
            continue;
        }
        const char* outDir = nullptr;
        if (!isAlias && i + 1 < argc && argv[i + 1][0] != '-') outDir = argv[i + 1];

        char bundled[MAX_PATH] = {};
        if (!outDir && dx11GetBundledShaderCacheDir(bundled, sizeof(bundled))) outDir = bundled;

        if (outDir && outDir[0]) dx11SetShaderCacheWriteDir(outDir);

        if (!dx11EnsureShaderCompiler()) {
            // ASCII-only CLI diagnostics: these messages flow through
            // MSBuild POST_BUILD pipes where the decoding code page is not
            // controllable — localized text renders as mojibake (same policy as
            // VSLANG=1033 / ASCII-only COMMENT in CMakeLists).
            cliPrint("Error: cannot load d3dcompiler (d3dcompiler_47.dll required)\n");
            fccForceExitNow(1);
        }

        // #2203 安装期全量暖机装载(settingsInit/shaderMgr/插件/无窗口设备+编译JIT
        // 钩子) — 先于编译段, 使全部条目建对象时收驱动 DXBC→ISA JIT 账;
        // 无 GPU = 返回2, 容错跳暖机(维持纯编译现状, #1708)。
        int warmRv = genwarm::setup(argc, argv);

        cliPrint("Building shader cache (%s set) -> %s\n", genCore ? "core" : "full",
                 outDir && outDir[0] ? outDir : ".cache\\shader_cache (next to exe)");
        double t0 = platformGetTime();
        // (#2424) 组内并行化: 各组 precompileShaders 内部经
        // dx11PrecompileTasksParallel 并行(单池≤min(hw-1,8)线程满载)。旧版
        // "9组各1线程、组内串行循环"的组间并行已无收益且线程超订(9×池),
        // 改为顺序派发 — 每组串行收集+并行编译, 冷编译临界路径从"最慢组
        // 串行总时长"降为"单条最慢编译"。
        dx11SetCompileNotifyHook(genCompileNotify);  // (#2219/#2424) 编译段+泵期全程
        s_genHlslPhase = 0;
        // 默认全量(安装期必须全量预热, 安装后首跑零编译); =core 裁剪惰性集
        // (sky/ocean/oceanfft/contour — 仅调试用)。
        int nRender = 0, nSoft = 0, nRipple = 0, nSway = 0, nOrn = 0;
        int nSky = 0, nOcean = 0, nFft = 0, nContour = 0;
        {
            nRender = dx11PrecompileRenderShaders(genCore);
            nSoft = sbgpu::precompileShaders();
            nRipple = dx11ripples::precompileShaders();
            nSway = dx11sway::precompileShaders();
            nOrn = dx11orn::precompileShaders();
            if (!genCore) {
                nSky = dx11sky::precompileShaders();
                nOcean = dx11ocean::precompileShaders();
                nFft = dx11oceanfft::precompileShaders();
                nContour = contourGpu::precompileShaders();
            }
        }
        double ms = (platformGetTime() - t0) * 1000.0;
        // (#2613) expect 硬编码计数退役 — 清单各域演进后静态期望必然漂移
        // (79/77 WARNING 即此类误报)。改为结构性校验: 全量模式编译总数为 0
        // 才是异常(组清单/源目录部署错误)。
        const int expect = 0;
        int got = nRender + nSoft + nRipple + nSway + nOrn + nSky + nOcean + nFft + nContour;
        cliPrint(
            "Done: render %d, softbody %d, ripples %d, sway %d, ornament %d, sky %d, ocean %d, oceanfft %d, contour %d  (total %d, %.0f ms)\n",
            nRender, nSoft, nRipple, nSway, nOrn, nSky, nOcean, nFft, nContour, got, ms);

        // 粒子域 HLSL 预热 — 纯D3DCompile批量(dx11CompileShader FNV-1a磁盘
        // 缓存; F#2173: GL程序缓存已随GL链移除)
        // (#2613) 枚举=组文件自动扫描(种子集; mesh对等懒登记文件由暖机链
        // 末尾 group_sweep 全集兜底); 进度计数自动钳制无硬编码依赖。
        // (#2260) parallel: 函数内部多线程编译(大文件并行收益显著)。
        s_genHlslPhase = 1;  // (#2219) 粒子域段
        s_genHlslTotalHlsl = genCore ? 23 : 53;   // (#2613) 仅进度显示基数(单调钳制), 非清单期望
        s_genHlslTotalPart = genCore ? 34 : 38;
        s_genHlslBase = dx11CompileProgressCount();  // 段内计数基线
        genwarm::genProgress(0.42, "particle_hlsl", 0, s_genHlslTotalPart);
        int partRv = fccPrecompileParticleHlsl(genCore, /*parallel=*/true,
                                               /*injected=*/false);  // (#2349)
        // gen编译段结束: 串行收取挂起的驱动 JIT(#2217: 并发建对象有NV驱动锁
        // 互踢风险)。编译通知钩子保持注册 — 泵期注入重建的 GENFILE 照常上报
        // (计数型 GENPROG 被 genProgress 单调保护丢弃, 无害)。
        int nPendingJit = dx11FlushParallelJit();
        if (nPendingJit > 0)
            cliPrint("Parallel compile done, driver JIT flushed: %d entries\n", nPendingJit);
        // #2203 粒子域暖机链: 设备上 init(建 GPU 对象=驱动 JIT) + lua 注入收敛泵 +
        // atlas/perlin/mesh 落盘 + LKG 快照推进; 无设备(warmRv=2)=容错跳过。
        int chainRv = genwarm::particleChain();
        genwarm::finish();
        // (#2235) 缓存自校验: 逐条核对本次落盘文件仍在(防并发安装清目录/写
        // 失败的"日志完成但文件缺失"半热缓存)。缺失=不打印终态done行+退出码4
        // → 安装器/build.bat 按不完备增量重试(缓存内容寻址, 已编条目秒级HIT)。
        int cacheMissing = dx11VerifyCacheFiles();
        dx11WriteCacheManifest();   // (#11678) 键清单: 安装器GC区分陈旧键/运行期变体键
        if (cacheMissing == 0) {
            genwarm::genProgress(1.0, "done");  // (#2219) 无设备/容错路径补终点(单调保护)
        } else {
            cliPrint("WARNING: %d shader cache file(s) missing after gen "
                     "(concurrent cache wipe or write failure)\n",
                     cacheMissing);
        }
        if (partRv == 3 || chainRv == 3) fccGracefulExitNow(3);  // 真实HLSL错误 → 阻断构建/安装
        // (#2613) 全自动发现 sweep — 各域 precompileShaders 的形态表是
        // "编译形态知识"(entry 约定/宏变体)但文件覆盖靠人肉清单必漂移。
        // fpk VFS 全量枚举 res/shaders/hlsl 下 .hlsl(磁盘优先+包内兜底):
        // 粒子组由组扫描全覆盖(跳过), 其余文件逐个先 peek 探测(已编键
        // 零成本跳过), MISS 才按前缀候选 entry 序尝试编译 — 新增 shader
        // 文件自动纳入安装缓存; 无入口的 include 片段/纯宏变体源(如
        // cs_ocean_fft 无宏版)全候选失败按正常跳过。零硬编码清单, 与域
        // 函数正交(域表条目此处必 HIT)。
        // 位置注意: 必须在暖机链 chainRv 判定之后 — 宏变体源的预期编译
        // 失败会计入全局 err 统计, 先于此处会让暖机链 errors>0 误判 rv=3。
        if (!genCore) {
            // 两阶段: ①forEachFile+peek探测(轻量)收集MISS任务 ②并行编译 —
            // 大CS的D3DCompile深递归须64MB编译线程(#2595), 主线程直编必栈
            // 溢出(8MB)。entry候选序[Main,main]两轮。
            int swCovered = 0, swNoEntry = 0, swSrcFail = 0, swCompiled = 0;
            struct SwItem { std::string rel, src; const char* target; };
            std::vector<SwItem> swItems;
            fpk::forEachFile([&](const fpk::FileInfo& fi) {
                if (fi.virt.size() < 23 ||
                    fi.virt.compare(fi.virt.size() - 5, 5, ".hlsl") != 0 ||
                    fi.virt.compare(0, 17, "res/shaders/hlsl/") != 0)
                    return;
                std::string rel = fi.virt.substr(11);   // "hlsl/..."
                // 规范化: virt 可能携带中缀双斜杠(vfsListDir 磁盘/包合并
                // 拼接产物) — 去前导杠+折叠双杠, 否则前缀排除失效会把
                // type/ 等纯 include 片段当独立 shader 编译(巨展开风险)
                while (!rel.empty() && rel[0] == '/') rel.erase(0, 1);
                for (size_t dd; (dd = rel.find("//")) != std::string::npos;)
                    rel.erase(dd, 1);
                if (rel.compare(0, 13, "hlsl/particle") == 0 &&
                    (rel.size() == 13 || rel[13] == '/'))
                    return;   // 粒子组全域(F4 组扫描全覆盖)
                size_t sl = rel.find_last_of('/');
                std::string base = (sl == std::string::npos) ? rel : rel.substr(sl + 1);
                const char *e1, *t1;
                if (base.rfind("vs_", 0) == 0) { e1 = "VSMain"; t1 = "vs_5_0"; }
                else if (base.rfind("fs_", 0) == 0 || base.rfind("ps_", 0) == 0) { e1 = "PSMain"; t1 = "ps_5_0"; }
                else if (base.rfind("cs_", 0) == 0) { e1 = "CSMain"; t1 = "cs_5_0"; }
                else { swNoEntry++; return; }   // 非 shader 形态命名(脚本/数据)
                // 组名=hlsl 一级子目录(backend/sky/...; 根下散文件统一
                // "gen-sweep") — 防把非粒子域文件拉进 particles 热重载组
                std::string grp = "gen-sweep";
                {
                    size_t g0 = rel.find('/');
                    size_t g1 = (g0 == std::string::npos)
                                    ? std::string::npos
                                    : rel.find('/', g0 + 1);
                    if (g1 != std::string::npos) grp = rel.substr(g0 + 1, g1 - g0 - 1);
                }
                std::string src;
                if (!shaderMgr::getSourceCopyBase(rel.c_str(), src, grp.c_str())) {
                    swSrcFail++;
                    return;
                }
                // 候选 entry 逐个探测: 命中即已覆盖; 全 MISS 收集待编
                const char* entries[2] = { e1, "main" };   // 粒子族 Main, render/backend 族 main
                for (int ei = 0; ei < 2; ei++) {
                    if (dx11ShaderCachePeek(src.c_str(), entries[ei], t1, 0)) {
                        swCovered++; return;   // 域函数已编/上轮已落盘
                    }
                }
                swItems.push_back({std::move(rel), std::move(src), t1});
            });
            // 两轮编译: 主候选失败再试副候选(main) — 并行(64MB栈线程)
            for (int round = 0; round < 2 && !swItems.empty(); round++) {
                std::vector<Dx11ShTask> swTasks;
                std::vector<SwItem> retry;
                for (auto& it : swItems) {
                    const char* entry =
                        (it.target[0] == 'v') ? (round == 0 ? "VSMain" : "main")
                        : (it.target[0] == 'p') ? (round == 0 ? "PSMain" : "main")
                                                : (round == 0 ? "CSMain" : "main");
                    Dx11ShTask t;
                    t.src = it.src;
                    t.entry = entry;
                    t.target = it.target;
                    t.flags = 0;
                    t.label = it.rel;   // (#2424) GENFILE 文件级标签
                    swTasks.push_back(std::move(t));
                }
                std::vector<ID3DBlob*> blobs;
                dx11CompileShadersParallel(swTasks, blobs);
                for (size_t i = 0; i < blobs.size(); i++) {
                    if (blobs[i]) { blobs[i]->Release(); swCompiled++; }
                    else if (round == 0) retry.push_back(swItems[i]);   // 主候选败→副候选轮
                }
                swItems = std::move(retry);
            }
            cliPrint("Auto sweep: %d covered, %d compiled, %d non-shader, %d srcfail\n",
                     swCovered, swCompiled, swNoEntry, swSrcFail);
            // (#2661) sweep 条目补录清单 — dx11WriteCacheManifest 在 Auto sweep
            // 之前执行(main 出口顺序), sweep 搬运/新编落盘条目漏出 gen_keys.txt
            // (xin 实测 scene 组 3 条) → 安装器 GC 的"上次清单"判据失准 + 下次
            // 升级增量判定看不到。幂等重写(含全部 s_cachePathsWritten)。
            dx11WriteCacheManifest();
        }
        if (got == expect)   // (#2613) expect=0: 全量模式零编译=部署/组清单异常
            cliPrint("WARNING: precompile count 0 (shader source dirs missing?)\n");
        // 退出码: 0=成功 | 2=容错(设备在但粒子 init 失败, 运行期按需现编, #1708)
        //          4=缓存不完备(#2235, 调用方应增量重试)
        fccGracefulExitNow(cacheMissing > 0 ? 4 : ((warmRv == 0 && chainRv == 2) ? 2 : 0));
    }

    // --gen-gl-shader-cache [目录]: 仅预编译粒子域 shader
    // (与 --gen-shader-cache 中的粒子段等价, 但跳过其它HLSL组, 用于单独刷新
    //  粒子缓存; F#2173 DX域: GL程序缓存已移除, 本开关语义=仅粒子HLSL预热)
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--gen-gl-shader-cache") != 0) continue;
        const char* outDir = nullptr;
        if (i + 1 < argc && argv[i + 1][0] != '-') outDir = argv[i + 1];
        char bundled[MAX_PATH] = {};
        if (!outDir && dx11GetBundledShaderCacheDir(bundled, sizeof(bundled))) outDir = bundled;
        if (outDir && outDir[0]) dx11SetShaderCacheWriteDir(outDir);
        if (!dx11EnsureShaderCompiler()) {
            cliPrint("Error: cannot load d3dcompiler (d3dcompiler_47.dll required)\n");
            fccForceExitNow(1);
        }
        // #2203 暖机链(装载→粒子HLSL→设备/JIT/泵/落盘/快照) — 与 --gen-shader-cache
        // 同款, 仅跳过其它 HLSL 组(本开关语义=只刷新粒子域)
        int warmRv = genwarm::setup(argc, argv);
        s_genHlslPhase = 1;                          // (#2219) 本开关=仅粒子域段
        s_genHlslBase = dx11CompileProgressCount();  // 段内计数基线
        genwarm::genProgress(0.42, "particle_hlsl", 0, 38);
        dx11SetCompileNotifyHook(genCompileNotify);
        int partRv = fccPrecompileParticleHlsl(false, true,
                                               /*injected=*/false);  // (#2349)
        int chainRv = genwarm::particleChain();
        genwarm::finish();
        // (#2235) 同 --gen-shader-cache: 自校验+不完备不打done+退出码4(增量重试语义)
        int cacheMissing = dx11VerifyCacheFiles();
        dx11WriteCacheManifest();   // (#11678) 键清单: 安装器GC区分陈旧键/运行期变体键
        if (cacheMissing == 0) {
            genwarm::genProgress(1.0, "done");  // (#2219) 容错路径补终点(单调保护)
        } else {
            cliPrint("WARNING: %d shader cache file(s) missing after gen\n", cacheMissing);
        }
        // 退出码: 3=HLSL错误(阻断) | 2=容错(设备在但粒子init失败) | 4=缓存不完备
        //          (#2235) | 0=成功
        fccGracefulExitNow(
            partRv == 3 ? 3 : (cacheMissing > 0 ? 4 : ((warmRv == 0 && chainRv == 2) ? 2 : 0)));
    }

    // 安装时使用: 注册媒体文件类型关联，然后退出
    // 支持 --associate_file_types（全部）或 --associate_file_types=jpg,png,...（指定）
    for (int i = 1; i < argc; i++) {
        if (strncmp(argv[i], "--associate_file_types", 22) != 0) continue;
        // 检查是否有 =ext1,ext2,... 参数
        const char* eq = strchr(argv[i], '=');
        std::string exePath = getFccExePath();
        cliPrint(_("注册文件类型关联...\n"));
        std::vector<std::string> regd;  // 本轮注册的扩展名(带点)
        if (eq) {
            // 选择性注册：解析逗号分隔的扩展名列表
            std::string extList(eq + 1);
            std::string cur;
            for (size_t j = 0; j <= extList.size(); j++) {
                if (j == extList.size() || extList[j] == ',') {
                    if (!cur.empty())
                        regd.push_back((cur[0] != '.') ? ("." + cur) : cur);
                    cur.clear();
                } else {
                    cur += extList[j];
                }
            }
        } else {
            // 全部注册
            regd.insert(regd.end(), getImageExts().begin(), getImageExts().end());
            regd.insert(regd.end(), getVideoExts().begin(), getVideoExts().end());
            regd.insert(regd.end(), getMusicExts().begin(), getMusicExts().end());
        }
        // 整批一次性写入 + 整批一次壳广播 + 闭环重写重试(修掉被系统自愈回系统默认
        // 的项)。旧逐项写入/逐项广播让 Explorer 关联监视器的自愈撞上我们的写入窗口，
        // 每次安装都有若干项被判为未生效 → 弹「系统设置→默认应用」页(根因)。
        // (#13455 复发根修) CLI 子进程是无人值守场景: 即使闭环后仍有真残余
        // (并发安装/多 fcc 实例活动时的竞态残余, 21:37 实测 pending=1)也
        // **绝不拉起系统设置页** — 无用户交互的进程不应弹系统窗口。残余交由
        // ①首启 ensureFileAssociations(非交互闭环)自动补全 ②设置面板关联区块
        // 显示状态并由用户主动引导(registerOneExtension interactive 路保留)。
        int pending = registerExtensionsForInstall(exePath, regd);
        // ASCII 观测行(安装器把本子进程 stdout 重定向到 assoc.log，供事后诊断)
        cliPrint("assoc: total=%u pending=%u guided=0\n",
                 (unsigned)regd.size(), (unsigned)pending);
        cliPrint(_("文件类型关联完成\n"));
        fccForceExitNow(0);
    }

    // 付费卸载事件（fcc_uninstaller RunCmd 触发；无 UI 无输出）：由 pay_core
    // （P2 起 *.cpp.enc 密文入库）写 unl=now、counter++ 并同步三副本后立即退出。
    // 明文侧仅此触发点，不含任何金额/资格语义（docs/pay.md §4.1.3）。
    // 注：声明而非 include pay_core.h —— 明文模块禁止触碰密文模块内部头（§3.1）。
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--pay-uninstall-event") != 0) continue;
        pay::notifyUninstallEvent();
        fccForceExitNow(0);
    }

    // 卸载时使用: 取消所有支持的媒体文件类型关联，然后退出
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--unassociate_file_types") != 0) continue;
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
        if (strncmp(argv[i], "--set-auto-associate=", 21) != 0) continue;
        bool enable = atoi(argv[i] + 21) != 0;
        wchar_t exePathBufW[MAX_PATH];
        if (GetModuleFileNameW(nullptr, exePathBufW, MAX_PATH) > 0) {
            fs::path exeDirPathW(exePathBufW);
            exeDirPathW = exeDirPathW.parent_path();
            std::wstring ws = exeDirPathW.wstring();
            int len = WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), -1, nullptr, 0, nullptr, nullptr);
            if (len > 0) {
                std::string exeDir(len - 1, '\0');
                WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), -1, exeDir.data(), len, nullptr,
                                    nullptr);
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
        if (strcmp(argv[i], "--desktop-wallpaper-off") != 0) continue;
        // 先加载配置（desktopWallpaperDisableForUninstall 依赖 fcc.json 中的 prev_* 字段）
        {
            wchar_t exePathBufW[MAX_PATH];
            if (GetModuleFileNameW(nullptr, exePathBufW, MAX_PATH) > 0) {
                fs::path exeDirW(exePathBufW);
                exeDirW = exeDirW.parent_path();
                std::wstring ws = exeDirW.wstring();
                int len =
                    WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), -1, nullptr, 0, nullptr, nullptr);
                if (len > 0) {
                    std::string exeDir(len - 1, '\0');
                    WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), -1, exeDir.data(), len, nullptr,
                                        nullptr);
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
                diagMode = true;
                break;
            }
        }
    }
    auto utf8Argv = getUtf8Argv();
    // (#2545) wine: unix 路径参数转换 — Linux 下 `wine fcc.exe ~/图.jpg` 传来
    // 的 "/home/u/图.jpg" Windows 文件 API 无法识别(wine 不做 argv 路径映射)。
    // 仅 wine 激活; 对以 '/' 开头的参数: ntdll!wine_get_dos_file_name 精确
    // 转换(UTF-8, 盘符路径形式, 返回缓冲为 wine 堆分配 — 进程启动一次性
    // 微量不释放, 避免 wine 堆/CRT 堆互访风险); 探测失败退化 "Z:"+斜杠翻转;
    // 再以 GetFileAttributesW 存在性验证, 不存在保留原样(防误伤非路径参数)。
    if (fccRunningUnderWine()) {
        dbgPrint("[fcc] Wine 环境: %s (dcomp 不可用, 呈现降级见 [DX11] 日志)\n",
                 fccWineVersion() ? fccWineVersion() : "(版本未知)");
        HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        typedef char* (CDECL *PFN_wine_get_dos_file_name)(const char*);
        PFN_wine_get_dos_file_name pDosName = ntdll
            ? (PFN_wine_get_dos_file_name)GetProcAddress(
                  ntdll, "wine_get_dos_file_name")
            : nullptr;
        for (auto& a : utf8Argv) {
            if (a.size() < 2 || a[0] != '/' || a[1] == '/') continue;
            std::string dos;
            if (pDosName) {
                char* p = pDosName(a.c_str());
                if (p && *p) dos = p;
            }
            if (dos.empty()) {
                dos = "Z:" + a;
                for (char& c : dos)
                    if (c == '/') c = '\\';
            }
            int wl = MultiByteToWideChar(CP_UTF8, 0, dos.c_str(), -1,
                                         nullptr, 0);
            if (wl <= 0) continue;
            std::wstring wd(wl - 1, 0);
            MultiByteToWideChar(CP_UTF8, 0, dos.c_str(), -1, wd.data(), wl);
            if (GetFileAttributesW(wd.c_str()) != INVALID_FILE_ATTRIBUTES) {
                dbgPrint("[fcc] wine 路径转换: %s -> %s\n", a.c_str(), dos.c_str());
                a = dos;
            }
        }
    }
    int realArgc = (int)utf8Argv.size();
    std::vector<char*> argvPtrs;
    for (auto& s : utf8Argv)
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
    static int s_dbgSrvPort = 0;  // >0 = 本进程开 debug-server
    // s_luaCode/s_luaIsFile 为文件级(pump/drain 函数共享)
    static std::string s_hostAddr;  // --host 目标(空=本地执行)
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
                        if (!isdigit((unsigned char)c)) {
                            num = false;
                            break;
                        }
                    if (num) {
                        s_dbgSrvPort = atoi(nx.c_str());
                        i++;
                    }
                }
            } else if (a.rfind("--debug-server=", 0) == 0) {
                s_dbgSrvPort = atoi(a.c_str() + 15);  // "--debug-server=" 恰 15 字符
                if (s_dbgSrvPort <= 0) s_dbgSrvPort = 8620;
            } else if (a == "--dx-debug") {
                // (#2354) D3D11 debug层诊断: 设备创建加DEBUG旗标+InfoQueue消息→dbgPrint
                extern bool g_dxDebugLayer;
                g_dxDebugLayer = true;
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
                s_cudaDevicesOverride = a.c_str() + 23;  // "--cuda-visible-devices=" 恰 23 字符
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
        static std::vector<char*> s_keptArgv;
        s_keptStrs = kept;
        s_keptArgv.clear();
        for (auto& s : s_keptStrs)
            s_keptArgv.push_back(s.data());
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
    auto luaArgResolveFile = [](std::string& code) -> bool {
        fs::path p = utf8ToPath(code);
        std::error_code ec;
        if (!code.empty() && fs::is_regular_file(p, ec)) return true;
        if (code.empty() || p.is_absolute()) return false;
        const char* cliCwd = fcc::envGet("FCC_CLI_CWD");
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
                code.assign((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
                s_luaIsFile = true;
            } else {
                cliPrint(_("错误: 无法读取 lua 文件: %s\n"), code.c_str());
                fccForceExitNow(1);
            }
        }
        std::string resp, err;
        cliPrint("[fcc] 远程执行: http://%s:%d/lua (%zu 字节)\n", s_hostAddr.c_str(), s_hostPort,
                 code.size());
        if (!debugServerHttpPost(s_hostAddr, s_hostPort, "/lua", code, 60000, resp, err)) {
            cliPrint(_("错误: 连接 %s:%d 失败: %s\n"), s_hostAddr.c_str(), s_hostPort, err.c_str());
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
            std::ifstream f(utf8ToPath(s_luaCode).wstring().c_str(), std::ios::binary);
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
    if (argc >= 2 && argv[1][0] != '-' && !strchr(argv[1], '\\') && !strchr(argv[1], '/') &&
        !strchr(argv[1], '.')) {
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

    ap.add_argument("path").help("图片路径或目录").nargs('?').default_value(std::string{});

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
        .help("自适应画质压测: 阶段1(前20s)强制逐档降至无, 阶段2强制逐档升至高, 验证档位切换全链");
#ifdef _WIN32
    ap.add_argument("--desktop-wallpaper").flag().help("以 桌面背景模式启动（登录恢复）");
#endif

    // 格式转换模式
    ap.add_argument("--convert").help("格式转换目标路径（无 UI，扩展名决定格式）");
    ap.add_argument("--quality").help("JPEG/WebP 质量 (1-100)").scan<'i', int>().default_value(0);
    ap.add_argument("--debug").help("强制开启调试日志").default_value(false).implicit_value(true);
    ap.add_argument("--log")
        .help("开启日志输出（console+文件，同 --debug）")
        .default_value(false)
        .implicit_value(true);
    ap.add_argument("--exit-sec").help("N秒后自动退出（调试用）").scan<'i', int>().default_value(0);
    ap.add_argument("--foreground").flag().help("前台启动(激活窗口; 供更新完成重启/看门狗重启/分享自重启等用户主动语义的间接启动显式请求)");
    ap.add_argument("--test-crash")
        .flag()
        .help("崩溃演练: 3个触发点(工作线程/渲染帧/主循环)轮流强制崩溃");

    try {
        ap.parse_args(argc, argv);
    } catch (const std::exception& e) {
        cliPrint(_("错误: %s\n"), e.what());
        fccForceExitNow(1);
    }

    std::string pathArg = ap.get<std::string>("path");
    dbgPrint("[fcc] 版本: %s 构建类型: %s 调试信息: %s 编译时间: %s %s\n", FCC_VERSION_STR,
             FCC_BUILD_TYPE, FCC_DEBUG_INFO, FCC_BUILD_DATE, FCC_BUILD_TIME);

    dbgPrint("[fcc] 输入=%s 索引=%d 来源=%s\n", pathArg.c_str(), 0, pathArg.c_str());
    bool noExit = ap.get<bool>("--no-exit");
    g_noExit = noExit;
    // 强制多开标志(单实例检查前消费, 见下方单实例块)
    bool allowMultiCli = ap.get<bool>("--allow-multi");
    int exitSec = ap.get<int>("--exit-sec");
    g_debugExitSec = exitSec;  // 调试/自动测试模式: input_handler驻留门旁路(允许后台键盘注入)
    // (#2925) 启动前台激活策略解析(STARTUPINFO/--foreground, 见 platform_win32.h)
    fccResolveLaunchShowCmd(ap.get<bool>("--foreground"));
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
    // ---- #2410 分享程序: 安装版无参数启动且尾部含 share/ 挂载数据 →
    // 提取到 %TEMP% 并重定向启动媒体(图片/音乐+特效照常加载)。
    // 须在 aq::init/插件加载门卫之前(g_shareMode/g_shareMusic 就绪)。----
    if (pathArg.empty() && selfinst::g_installerMode) {
        std::string shareMedia = shareprog::startupDetect();
        if (!shareMedia.empty()) {
            pathArg = shareMedia;
            dbgPrint("[share] 分享程序启动, 媒体重定向: %s\n", pathArg.c_str());
        }
    }
    // 弱GPU自适应画质 — 安装程序模式自动档从"低"起步(安装默认值检测,#2344);
    // 分享程序模式有明确演示意图, 同普通版高档试探(弱机由aq自动降级)
    aq::init(ap.get<bool>("--aq-stress"), selfinst::g_installerMode && !selfinst::g_shareMode);

#ifdef _WIN32
    // (#2655) GUI 冷缓存启动 → 后台 gen 子进程全量 shader 预热 + 特效抑制门
    // (aq::warmPending, 图片+UI先出, 编完特效自动渐现) — 根治 Intel/iGPU 老驱动
    // 冷编译大 shader 数十秒/条期间主线程每帧上屏等待 GPU 队列的启动卡死。
    // CLI(含 gen/screenshot/installer 打包等)不预热: 它们自管编译或早退。
    if ((selfinst::g_installerMode || pathArg.empty()) &&
        !selfinst::hasCliLikeArgs(argc, argv))
        selfinst::startupShaderWarm();
#endif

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
    {
        bool skipDeviceEarly = false;
        for (int i = 1; i < argc; i++) {
            if (!strcmp(argv[i], "--gen-shader-cache") ||
                !strcmp(argv[i], "--gen-gl-shader-cache")) {
                skipDeviceEarly = true;
                break;
            }
        }
        if (!skipDeviceEarly) {
            // (#2345) 设备创建发起权已移交: 图片输入=warpboot阶段1线程(WARP建好
            // 后kick, 并发D3D创建互阻塞须串行); 无图/嵌入=3463/3780的Async兜底。
            // 此处禁止任何Sync等待(等待会把后台并行变回串行阻塞)。
        }
        // #2233 物理GPU链预热·最前置 — precompileShaders 纯D3DCompile(内容
        // 寻址磁盘缓存), 无设备/无shaderMgr依赖 → 与 D3D 设备创建(驱动级
        // 200~1400ms窗口)完全并行, 热缓存下~30ms完成; initGPU 经
        // mainThreadPost 投递, 由启动等待循环的泵(或主循环帧首泵)执行,
        // 届时设备必已就绪。出图等待物理从"必超时500ms"恢复到历史~30ms。
        // (--cpu 已在上方解析; 幂等, 3445 处调用空跑)
        if (!skipDeviceEarly) initSoftBodyRender();
    }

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
        const std::string cvd =
            s_cudaDevicesOverride.empty() ? g_config.cudaVisibleDevices : s_cudaDevicesOverride;
        if (!cvd.empty()) {
            SetEnvironmentVariableA("CUDA_VISIBLE_DEVICES", cvd.c_str());
            dbgPrint("[CUDA设备] CUDA_VISIBLE_DEVICES=%s (%s)\n", cvd.c_str(),
                     s_cudaDevicesOverride.empty() ? "fcc.json display.cuda_visible_devices"
                                                   : "--cuda-visible-devices");
        }
    }
    // (#2283 C1) 无 NVIDIA CUDA 设备机器: SR 引擎(onnxruntime)默认锁 CUDA EP, 纯
    // Intel/AMD 上回退驱动路径实测随机崩溃(Intel UHD620 igc64.dll shader 编译器
    // 0xC0000005)+内存/VA 天量暴涨 → 启动强制禁 SR, 插件加载前生效(非功能倒退:
    // 该类机器 SR 默认锁 RTX2080Ti 本就无法用 CUDA)。
    if (!dx11HasNvidiaAdapter() && g_config.srEnabled) {
        g_config.srEnabled = false;
        dbgPrint("[启动] 无NVIDIA设备: 强制禁SR(防onnxruntime在非NVIDIA驱动上回退崩溃)\n");
    }
    // ---- audio域预热(主线程; #2077): XAudio2 首次创建所在线程决定 COM MTA
    // 生命周期 — 若惰性到 RPC/HTTP 线程创建, 该连接线程退出时隐式
    // CoUninitialize 拆 MTA → XAudio2 内部线程随后崩溃(0xC0000005
    // xaudio2_9.dll, 实测 audio.pos 后数秒必崩)。主线程启动即预热并永驻。
    // (#2233 A/B实测: XAudio2Create的audiodg握手无论窗口前kick还是
    //  ShowWindow后kick都会拖慢DWM窗口显示~900ms — 必须同步等它在窗口
    //  创建前完整结束, 26ms成本换窗口速度。)
    fccaudio::ensure();
    // 应用持久化的特效级别(默认自动; 固定档立即生效)。
    // 必须在 settingsInit 之后 — fxQuality 从 fcc.json 加载。
    dbgPrint("[自适应画质] 启动档位=%d (fx_quality)\n", g_config.fxQuality);
    aq::setMode(g_config.fxQuality);

    // 统一日志: 配置要求始终记录 → 直接开启(%TEMP%\fcc_log.txt)
    if (g_config.debugLogAlways && !logDebugEnabled()) setDebugEnabled(true);

    // ---- #11852(风主令): 安装程序启动直接进入安装向导(用户协议页) ----
    // 不停留在 fcc.jpg 主界面等待点击右下角"安装"入口; 分享程序模式
    // (#2410, 有明确演示意图)与带参启动(用户已指定打开内容)不自动弹。
    // (位于统一日志开启后 — installerAutoOpenWizard 的运行日志可落盘)
    if (selfinst::g_installerMode && !selfinst::g_shareMode && pathArg.empty())
        selfinst::installerAutoOpenWizard();

    // ---- (#12413 风主令) 活跃遥测: 正常播放器模式启动上报 active 事件 ----
    // 排除: 安装器模式(install/install_ok 由 installThread 埋点)、分享程序
    // (演示程序非安装存量)、VM/Wine(测试机污染统计)。detach 线程执行——
    // 注册表检查+网络超时全程离开主线程, 严禁拖慢主界面体验(风主令)。
    if (!selfinst::g_installerMode && !selfinst::g_shareMode &&
        !dx11IsBasicRenderDriver() && !fccRunningUnderWine()) {
        std::string langCode = I18n::instance().currentLanguageCode();
        pay::site::telemetryActiveAsync(FCC_VERSION_STR, langCode.c_str());
        // ---- (#13745 风主令) 愿望星/愿望树独立同步: 启动即拉取合并汇总（订单/分享/
        // uid/星数+树增量），与 GitHub 版本检查互不依赖——两个流程独立跑通。
        // detach 线程执行，不拖慢启动。
        pay::site::fetchSummaryAsync();
    }
    // ---- 加载插件 DLL（#2269 提前: 原在 DX11后端+shader预热后(~0.42s),
    // mpv函数表 ~0.5s 才就绪, 音乐封面先行管线被插件加载串行拖住 →
    // 出图慢。settingsInit 后立即启动异步扫描线程, DLL加载(含40MB
    // libmpv-2.dll)与窗口/DX11/shader初始化完全并行; shaderMgr::init()
    // 幂等(首次getSource/setLuaInject自动触发,线程安全), lua插件加载期
    // 的LUA_INJECT无需DX11 — 函数表可最早发布。(#2260-R2)安装程序模式
    // 跳过插件(预览纯内置特效, 零lua注入, 消灭inject-only重建风暴) ----
    double tPluginStart = platformGetTime();
    bootMark("插件段起点(load之前)");  // (#2345) 打点
    // #2410: 分享内容为音乐(g_shareMusic)时需 mpv 插件播放 — 正常加载
    if (selfinst::g_installerMode && !selfinst::g_shareMusic) {
        dbgPrint("[fcc] 安装程序模式: 跳过插件加载(预览纯内置特效, 零lua注入)\n");
    } else {
        plugins().setCommandLine(argc, argv);
        // #2410 音乐分享: %TEMP%\fcc_self\plugins(安装版插件提取目录)内
        // libmpv-2.dll.new 占位换名(下载时被占场景; 须在插件 DLL 加载前)
        if (selfinst::g_shareMusic) {
            wchar_t wt[MAX_PATH];
            DWORD tn = GetTempPathW(MAX_PATH, wt);
            if (tn > 0 && tn < MAX_PATH) {
                std::string dirUtf8 =
                    fcc::pathToUtf8(std::filesystem::path(wt) / L"fcc_self" / L"plugins");
                if (int nSw = mpvfetch::applyPendingSwaps(dirUtf8))
                    dbgPrint("[share] applied %d pending swap(s) in fcc_self\\plugins\n", nSw);
            }
        }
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
        bootMark("plugins.load已返回(应为µs级异步)");  // (#2345)
    }

    // ---- P5 自动更新接线（docs/pay.md §4.5）：settingsInit 之后（读 update
    // 配置与 last_check）、窗口创建之前；worker 纯事件驱动（#12500：用户
    // 打开文件异步检查/关于页手动按钮，无定时首检），全部网络在 worker
    // 线程，失败静默。----
    upd::init();

    // ---- P6 崩溃报告接线（docs/pay.md §4.6）：崩溃标记检测（有则 Toast +
    // 定位关于页反馈区块）/ MAP 符号化 / Env 注册 / 加星检测 worker（+5min 首检
    // 此后每 24h，有 token 才做）/ FCC_CRASH_TEST 与 FCC_CRASH_MOCK_ISSUE 演练钩子。
    // 全部网络在 worker 线程，无网/无 token 全静默。----
    crashrep::startup();
    bootMark("upd::init+crashrep::startup完成");  // (#2345) 打点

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
    // 引擎自举(refine-plan P0): ClassDB内建注册 + emit观察者(env桥/事件队列)
    // + 世界树root桥注册。在debug-server启动前——/env 即可见 node.* 字段。
    engine::engineBootstrap();
    if (s_dbgSrvPort > 0) {
        Env::instance().debugServerPort = s_dbgSrvPort;
        int got = debugServerStart(s_dbgSrvPort);
        bootMark("debug-server accept线程已kick");  // (#2345) 上屏路径归因
        if (got > 0) {
            Env::instance().debugServerPort = got;
            cliPrint("[fcc] debug-server: http://127.0.0.1:%d "
                     "(/health /env /lua /rpc)\n",
                     got);
        } else {
            cliPrint(_("错误: debug-server 启动失败(端口 %d 可能被占用)\n"), s_dbgSrvPort);
        }
    }

#ifdef _WIN32
    // ---- 截屏全局热键注册（配置已加载） ----
    registerScreenshotHotkeyFromConfig();
    bootMark("截屏热键注册完成");  // (#2345) 打点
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
        if (g_config.airwaveIdleMult < 1.0f) g_config.airwaveIdleMult = 1.0f;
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
    ImageList::setIncludeMusic(mpvPluginAvailable && inputIsMusic && !alwaysClothesCli);
    // 音乐独占模式：不添加图片/视频到列表
    // 仅当MPV可用时才启用音乐独占模式，否则会导致音乐文件无法播放却卡死
    ImageList::setMusicOnly(inputIsMusic && mpvPluginAvailable && !alwaysClothesCli);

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
    if (!mpvPluginAvailable && (ImageList::isVideoFile(utf8ToPath(pathArg)) || inputIsMusic)) {
        cliPrint(_("MPV插件不可用 (fcc_mpv_plugin.dll)，无法播放媒体: %s\n"
                   "请在设置中启用MPV插件后重启程序。\n"),
                 pathArg.c_str());
        fccForceExitNow(1);
    }

    // (#2930) 插件格式启动准入同步（通用机制，零格式硬编码）：
    // PluginHost::load() 的后台扫描线程对插件自声明格式(register_format →
    // isPluginImageFormat 运行期动态查询)的注册可能晚于 build() 的目录扫描，
    // 命令行/文件关联打开插件格式文件会被漏掉 → 列表空，误报"未找到图片"
    // 提前退出（主循环 addPluginFiles 补扫已到不了）。仅当列表为空且插件
    // 扫描仍在进行时同步等待（有界超时防插件装载挂死），注册完成后用同一
    // 输入重建列表；常规启动（列表非空/扫描已完/未请求装载）零等待。
    // 主体对格式的知识完全来自插件运行时自声明，任何插件格式通用受益。
    auto syncPluginFormatsForStartup = [](auto&& rebuild) {
        if (!g_viewer.images.empty() || g_viewer.embeddedDisplay)
            return;
        if (!plugins().isScanning())
            return;
        const double tSync = platformGetTime();
        while (plugins().isScanning() && platformGetTime() - tSync < 10.0)
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        if (plugins().pluginsScanned() && plugins().hasCustomFormats() &&
            g_viewer.images.empty()) {
            dbgPrint("[Startup] plugin formats registered (+%.0fms), rebuild image list\n",
                     (platformGetTime() - tSync) * 1000.0);
            rebuild();
        }
    };

    // ---- 图像列表 ----
    double tDirStart = platformGetTime();
#ifdef _WIN32
    {
        // 直接用宽字符API构造path，确保中文路径正确
        int wlen = MultiByteToWideChar(CP_UTF8, 0, pathArg.c_str(), -1, nullptr, 0);
        std::wstring wpath(wlen, 0);
        MultiByteToWideChar(CP_UTF8, 0, pathArg.c_str(), -1, wpath.data(), wlen);
        if (wlen > 0 && wpath.back() == L'\0') wpath.pop_back();
        // 无参数启动（内嵌图片）只加载单文件，不扫描临时目录
        if (g_viewer.embeddedDisplay)
            g_viewer.images.buildSingle(fs::path(wpath));
        else {
            g_viewer.images.build(fs::path(wpath));
            syncPluginFormatsForStartup(
                [&] { g_viewer.images.build(fs::path(wpath)); });
        }
    }
#else
    if (g_viewer.embeddedDisplay)
        g_viewer.images.buildSingle(utf8ToPath(pathArg));
    else {
        g_viewer.images.build(utf8ToPath(pathArg));
        syncPluginFormatsForStartup(
            [&] { g_viewer.images.build(utf8ToPath(pathArg)); });
    }
#endif
    double tDirEnd = platformGetTime();
    if (g_viewer.images.empty()) {
        // 如果输入是视频文件且MPV不可用，给出明确提示
        if (!mpvPluginAvailable && (ImageList::isVideoFile(utf8ToPath(pathArg)) ||
                                    ImageList::isMusicFile(utf8ToPath(pathArg))))
            cliPrint(_("MPV插件不可用 (fcc_mpv_plugin.dll)，无法播放媒体: %s\n"), pathArg.c_str());
        else if (alwaysClothesCli)
            cliPrint(_("错误: --always-clothes 未找到可做全图布料的静止图 "
                       "(已排除视频/音乐/GIF): %s\n"),
                     pathArg.c_str());
        else if (!s_luaCode.empty()) {
            // --lua 模式图片列表为空(路径无效/目录无图) → 回退内嵌图
            // 继续执行 lua(与无图启动一致, 显示 fcc.jpg), 不再静默退出
            cliPrint(_("[fcc] 未找到图片: %s — 回退内嵌图继续执行 --lua\n"), pathArg.c_str());
            g_viewer.embeddedDisplay = true;
            pathArg = fpk::factoryImagePath();
            g_viewer.images.buildSingle(utf8ToPath(pathArg));
        } else {
            dbgPrint("未找到图片\n");
            fccForceExitNow(1);
        }
    }
    dbgPrint("[fcc] 输入=%s 索引=%d 来源=%s\n", pathArg.c_str(), g_viewer.images.currentIndex(),
             g_viewer.images.empty()
                 ? "(无图)"
                 : g_viewer.images.source(g_viewer.images.currentIndex()).c_str());
    dbgPrint("[启动] 首图就绪: %.0fms (列表后台扫描中, 当前 %zu 项)\n",
             (tDirEnd - tDirStart) * 1000, g_viewer.images.size());

    // ---- (#3044) 打开的图片文件为0字节(如"新建..."未保存产物/外部空文件)
    // → 直接进入编辑模式(ensureEditorInitialized 新建 1920x1080 白画布);
    // 视频/音乐(即使0字节)非图片编辑对象, 不拦截 ----
    if (!g_viewer.embeddedDisplay && !g_viewer.images.empty()) {
        std::string src0 = g_viewer.images.source(g_viewer.images.currentIndex());
        std::error_code szEc;
        if (!src0.empty() && fs::is_regular_file(utf8ToPath(src0), szEc) && !szEc &&
            fs::file_size(utf8ToPath(src0), szEc) == 0 && !szEc &&
            !ImageList::isVideoFile(utf8ToPath(src0)) &&
            !ImageList::isMusicFile(utf8ToPath(src0))) {
            g_pendingEnterEditor = true;
            g_pendingEditorPath = src0;
            dbgPrint("[fcc] 0字节图片文件, 进入编辑模式: %s\n", src0.c_str());
        }
    }

    // ---- (#12500 风主令) 用户打开文件 → 异步触发更新检查 ----
    // 仅真实用户文件打开（双击关联/打开对话框新实例/带参启动；无参数启动的
    // 内嵌图 embeddedDisplay 不算）；后台进程（--desktop-wallpaper 登录自启
    // 壁纸工作进程等）不触发；--gen-thumb 等更早退出永不至此。worker 线程
    // 异步执行 + 24h 节流（一天最多一次，链接等失败不重试），不阻塞首帧。
    if (!g_viewer.embeddedDisplay && !desktopWallpaperCli && !g_viewer.images.empty())
        upd::notifyUserFileOpen();

    // ---- 获取屏幕尺寸 (粒子簇需要fbW/fbH且需在sidecar解析前kick) ----
    int fbW = GetSystemMetrics(SM_CXSCREEN);
    int fbH = GetSystemMetrics(SM_CYSCREEN);
    g_viewer.screenW = (float)fbW;
    g_viewer.screenH = (float)fbH;

    // ---- 粒子系统：全程异步（后台 init；主线程 DX 帧驱动+分帧收尾）----
    // 禁止在 Present 前/同帧同步 init（会卡 100ms+）。ImGui 面板仅主线程。
    // F#2173 DX域: 粒子update/render在主线程g_dx11即时context直跑(规范§5,
    // D3D11 dispatch间隐式排序, 无GL worker/interop/PBO像素通道), RT产出
    // =自持SRV直通合成(附录A#0零翻转零CPU回读)。
    // static — captureless lambda(热重载注册)要求
    static bool s_particleInitDone = false;
    // 主粒子层/鱼水下层/FS全屏层texId: 由粒子RT SRV经dx11AdoptExternalSrv
    // 登记而来(external条目 — SRV生命周期归粒子系统, RT重建时指针变化
    // → 重新adopt, destroy只摘登记不Release)
    static uint32_t s_particleTex = 0;
    static int s_particleTexW = 0, s_particleTexH = 0;
    // #9888 水下层纹理 (海洋折射源 t5): MRT attachment1;
    // 生命周期跟随 s_particleTex (rendered=false 时一并销毁)
    static uint32_t s_fishTex = 0;
    static int s_fishTexW = 0, s_fishTexH = 0;
    // 全屏粒子层纹理 — SRV直通后经DComp合成交换链GPU呈现
    // (dx11FsOverlayEnsure/Present), 零CPU拉伸零UPLW
    static uint32_t s_fsParticleTex = 0;
    static int s_fsParticleTexW = 0, s_fsParticleTexH = 0;
    // #2281 粒子层SRV adopt基线 — 任何销毁 s_particleTex/s_fishTex/
    // s_fsParticleTex 的路径必须同步清零对应基线: 否则恢复渲染时RT的SRV
    // 指针未变 → consume判定"已adopt"跳过重新adopt → 纹理恒0=粒子层永久
    // 隐形(经"特效:无"档再回高档粒子不显示的根因; 也覆盖无发射器清理路径)
    static ID3D11ShaderResourceView* s_mainSrvAdopted = nullptr;
    static ID3D11ShaderResourceView* s_fishSrvAdopted = nullptr;
    static ID3D11ShaderResourceView* s_fsSrvAdopted = nullptr;
    // DComp overlay创建失败(无DComp环境)→永久停用, 防每帧刷错误日志
    static bool s_fsOvlDead = false;
    // 0=idle 1=running 2=init_ready 3=failed
    static std::atomic<int> s_partAsync{0};
    static std::atomic<bool> s_partWantPanel{false};
    static std::atomic<bool> s_partWantWater{false};
    // (#3082) Z6c init线程水面mask同步进行中标志: 渲染循环mask消费块(下方7425)
    // 与 Z6c(水面mask提前同步) 并发 setWaterMask = waterMaskCpu_ 无锁双写UB +
    // 主线程 ~98ms 重复 rebuildWaterFieldLocked_ 重活(实测SLOW 102ms帧根因)。
    // 窗口内主线程跳过水面apply — Z6c完成后下帧 memcmp 同数据零成本早退。
    static std::atomic<bool> s_z6cWaterMaskInFlight{false};
    static int s_partAsyncFbW = 0, s_partAsyncFbH = 0;
    // 主线程收尾: 1=apply/warmUp 2=(保留) 3=water 35=atlas 36=ripple 4=done
    static int s_partFinishStage = 0;
    static std::atomic<bool> s_sidecarReady{
        false};  // setCurrentImage后置位(worker part1等待侧车解析)
    // 单帧产出(主线程直跑直消费, 无跨线程邮箱): SRV=本帧粒子系统RT产出
    struct PwResult {
        bool rendered = false;
        int w = 0, h = 0;
        ID3D11ShaderResourceView* mainSrv = nullptr;
        // #9888 水下层有效 (MRT attachment1; 仅海洋分层时非null)
        bool fishRendered = false;
        ID3D11ShaderResourceView* fishSrv = nullptr;
        // fsRendered/fsW/fsH/fsSrv=全屏粒子第二RT产出 (与图片RT独立 —
        // 全屏slot单独全屏显示, SRV直通DComp合成+鼠标穿透)
        bool fsRendered = false;
        int fsW = 0, fsH = 0;
        ID3D11ShaderResourceView* fsSrv = nullptr;
    };
    // (#2899) consume延迟槽: runParticleFrameDX产出存此, 主链Present后消费
    static PwResult s_pendConsume;
    static bool s_pendConsumeValid = false;
    // #9888 海洋折射分层: 主线程每帧更新 (runParticleFrameDX消费; 标量宽松一致)
    static bool s_oceanSplit = false;
    // 对齐参数 a=(enable,camH,k,0) b=(horizonV,fovV,aspect,waveH)
    //   d=(风向x,风向z,峰波相速m/s,0): 主线程合成段写 / 帧核心 setOceanAlign读
    //   (值平缓, 撕裂帧无感)
    static float s_oceanAlignParams[12] = {};
    // #10077 昼夜/天气光照色 (weather::state().partLight 快照): 天气帧推进段写 /
    //   帧核心 setWeatherLight读 (主+FS双粒子系统; 值平缓同oceanAlign模式)
    static float s_weatherLight[3] = {1.0f, 1.0f, 1.0f};
    // FS层快照桥像素buffer(debug-server诊断请求wantPx驱动的staging回读消费,
    // 零steady态回读; 顶行序附录A#4)
    static uint8_t* s_fsPwPx = nullptr;
    static int s_fsPwPxSize = 0;
    // 粒子系统就绪判定(分帧收尾完成)
    auto particlesReadyFlag = [&]() { return s_partFinishStage >= 4; };
    // 粒子热重载 (文件级桥接; registerGroup 需无捕获函数指针)
    // DX域 #2260: 主线程只做提交(reloadProgramsAsync: 激活集推导+后台线程
    // D3DCompile), 编译期间旧程序服役画面不冻结; 每帧runParticleFrameDX首部
    // ensureAdoptReloadProgs消费产物分帧换装。
    // 早退路径不消费 injectDirty(pollHotReload为延迟清除)
    // — 未就绪窗口期提交的注入保留 dirty 下轮重试;
    // 后台忙(上轮编译未完)同样保留 dirty(watchdog 500ms 重试, 天然退避)。
    // 实际提交成功后 clearInjectDirtyIfUnchanged 对账清除 — 编译失败亦不
    // 自动重试(防失败编译风暴卡死UI, 用户改文件保存自然再触发)。
    // 返回1=已提交后台, 0=未就绪/后台忙(热重载中心不发假"已重载"toast)
    static auto fccParticlesHotReloadImpl = []() -> int {
        if (!s_particleInitDone || s_partFinishStage < 4) return 0;
        if (!particles::g_particleSystem) return 0;
        // 激活集推导: 主+FS两系统发射器并集, 统一设置一次 — 分两次设置会让
        // 两系统后台build的getSourceCopy展开所用激活集中途切换(源码撕裂)。
        // 任一系统含动态注册类型(forceAll)⇒全包含(空集)。
        {
            particles::ActiveTypeSet act;
            if (particles::g_particleSystem)
                act.merge(particles::g_particleSystem->activeTypeFilesForEmitters());
            if (particles::g_particleSystemFS)
                act.merge(particles::g_particleSystemFS->activeTypeFilesForEmitters());
            shaderMgr::setActiveTypeFiles(act.forceAll ? std::set<std::string>{} : act.files);
        }
        unsigned gen = shaderMgr::injectGen();
        dbgPrint("[particles] 热重载提交后台编译 (via=dx async)\n");
        bool submitted = particles::g_particleSystem->reloadProgramsAsync();
        if (particles::g_particleSystemFS)  // FS系统同源热重载
            submitted = particles::g_particleSystemFS->reloadProgramsAsync() && submitted;
        if (!submitted) return 0;  // 后台忙: injectDirty保留, watchdog下轮重试
        shaderMgr::clearInjectDirtyIfUnchanged(gen);
        return 1;
    };
    // 粒子owner=主线程: lua worker线程的粒子RPC(particleRunOnOwner)经
    // mainThreadPost路由回主线程队列(主循环mainThreadPump逐帧泵) — 保守
    // 方案, 同线程路径(render/热重载)直接执行不走队列。
    particles::setParticleOwnerRoute(
        [](std::function<void()> j) { fcc::mainThreadPost(std::move(j)); });
    particles::enterParticleOwnerThread();

    // ---- 粒子帧核心 — 主线程g_dx11即时context直跑(规范§5) ----
    // update/render全DX11(dispatch间隐式排序), RT产出SRV随PwResult返回,
    // 由主线程consumeParticleFrameDX adopt进texId池合成; FS层staging回读
    // 仅debug-server快照请求(g_fsFrameWant)驱动的wantPx帧发生(零steady回读)。
    auto runParticleFrameDX = [&](int particleW, int particleH, float particleDt) -> PwResult {
        PwResult r;
        r.w = particleW;
        r.h = particleH;
        // #2217/#2228铁律: init线程只产blob — 主线程首帧在此换装
        // (blob→Create*Shader×23+swap, 一次性毫秒级; Create*Shader与Present
        // 并发在NVIDIA驱动有崩溃路径)。任一系统CS未就绪→本帧跳过粒子帧
        // (pending下帧继续, 换装完成后此处零成本查询)。
        // #2260: 热重载后台产物消费须在init消费之前(共享adopt_状态机,
        // 先入列reload产物再由下方同帧/后续帧分帧推进Create换装)。
        if (particles::g_particleSystem) particles::g_particleSystem->ensureAdoptReloadProgs();
        if (particles::g_particleSystemFS) particles::g_particleSystemFS->ensureAdoptReloadProgs();
        if (particles::g_particleSystem && !particles::g_particleSystem->ensureAdoptInitProgs())
            return r;
        if (particles::g_particleSystemFS && !particles::g_particleSystemFS->ensureAdoptInitProgs())
            return r;
        // 首次调用分段计时(一次性) — 定位首帧耗时构成
        static bool s_coreTimed = false;
        const bool coreTimed = !s_coreTimed;
        auto coreT0 = platformGetTime();
        auto coreTag = [&](const char* tag) {
            if (coreTimed)
                dbgPrint("[coreT] %s %.0fms (%dx%d)\n", tag, (platformGetTime() - coreT0) * 1000.0,
                         particleW, particleH);
        };
        // 世界屏幕尺寸=显示空间(粒子世界坐标域) — uCollision/mask采样
        // 消费; 与RT尺寸(图片AABB量化)分离(RT泄漏进物理=4K鱼速缩到27%)。
        if (particles::g_particleSystem && g_dx11.width > 0 && g_dx11.height > 0)
            particles::g_particleSystem->setWorldScreenSize(g_dx11.width, g_dx11.height);
        // #9888 海洋3D对齐注入: 主线程语义参数 + RT域→图片UV仿射
        // (粒子RT=图片AABB 1:1 → iuv.x=0.5+pos.x/Wrt, iuv.y=0.5-pos.y/Hrt)
        if (particles::g_particleSystem) {
            float c[4] = {1.0f / (std::max)(particleW, 1), -1.0f / (std::max)(particleH, 1), 0.5f,
                          0.5f};
            // #2990 复用 B.z(粒子shader未消费aspect槽)携带海洋清澈度 → mesh FS
            // 吃水段按 clarity 衰减直绘/折射alpha: 清澈度0时漂浮物水面下部分
            // 应被水完全遮挡(风主#15218)。非海洋帧=1(无水面, 不参与)。
            float b[4];
            memcpy(b, &s_oceanAlignParams[4], sizeof(b));
            b[2] = s_oceanSplit ? (std::max)(0.0f, (std::min)(1.0f, weather::params().clarity))
                                : 1.0f;
            particles::g_particleSystem->setOceanAlign(
                &s_oceanAlignParams[0], b, c, &s_oceanAlignParams[8]);
            // #10284 波面信息图 (真实波高/浮力方向/流速 — 浮叶贴波面随流漂移;
            // 海洋帧由 dx11ocean::frame 生成, 非海洋帧 null → 粒子端 D.w 门控)
            // #2795 性能: 无存活粒子时注入 false → ocean 帧跳过 surfmap 绘制
            // (~0.18ms/帧); 有粒子本帧恢复绘制, 绑定沿用旧纹理至下帧刷新
            bool surfWanted =
                s_oceanSplit && particles::g_particleSystem->hasRenderableParticles();
            dx11ocean::setSurfaceInfoWanted(surfWanted);
            particles::g_particleSystem->setOceanSurfSrv(surfWanted ? dx11ocean::surfaceInfoSrv()
                                                                    : nullptr);
            // #10287 海洋几何地平线 (与渲染水面同源; 非海洋帧 -1=回退解析天际线)
            particles::g_particleSystem->setOceanHorizon(s_oceanSplit ? dx11ocean::oceanHorizonV()
                                                                      : -1.0f);
            // #10077 昼夜/天气光照: 粒子受光通道相乘 (天空线框存在时 weather 派生,
            // 无=恒等 — 见 weather frameUpdate)
            // (#2367) 仅主粒子系统受光: 全屏发射(mode5→g_particleSystemFS)是
            // DComp 独立叠加层, 不在场景光照世界内 — 天空昼夜/天气光照不得压暗其
            // 粒子亮度 (FS 实例 weatherLight 恒为默认恒等 1,1,1)
            particles::g_particleSystem->setWeatherLight(s_weatherLight[0], s_weatherLight[1],
                                                         s_weatherLight[2]);
            // #2669+#2905 烟雾3D体积云光源派生(所有烟雾特效统一):
            // ── 有天空线框(skyEnabled=线框即开关#9750) → 太阳/月亮融合:
            //    直射色=太阳色+月光项(ps_clouds L529-530同式: 白天太阳
            //    主导/夜间月亮接管, 太阳落山后月光维持明暗立体感);
            //    方向=强度加权(主导光源方向, 黄昏平滑过渡);
            //    环境光=partLight(天空整体光照#10077)。
            // ── 无天空线框 → 环境参数光照(面板「环境参数」光照方向/强度/
            //    环境光系数): 光源默认在图片顶部(lightDirRoll=90°上亮,
            //    y主分量顶光od上亮下暗+z正面分量保前向散射亮环),
            //    环境光=图片平均色×环境光系数。
            // FS系统同设(#2367禁的是weatherLight压暗FS单粒子, smoke光照
            // 是独立CB直射/环境参数, 契合#2905"所有烟雾特效"诉求)。
            {
                const auto& st = weather::state();
                const bool skyOn = weather::params().skyEnabled;
                float sd[3], scol[3], sunI = 1.0f;
                float ambR = 1.0f, ambG = 1.0f, ambB = 1.0f;
                if (skyOn) {
                    const float sunUpC = st.sunColor[0] / 2.6f;  // 天气端sunUp曲线
                    const float moonW = st.moonI * 0.75f * (1.0f - sunUpC);
                    float dx = st.sunDir[0] * st.sunColor[0] + st.moonDir[0] * moonW;
                    float dy = st.sunDir[1] * st.sunColor[0] + st.moonDir[1] * moonW;
                    float dz = st.sunDir[2] * st.sunColor[0] + st.moonDir[2] * moonW;
                    float dLen = std::sqrt(dx * dx + dy * dy + dz * dz);
                    if (dLen < 1e-5f) {  // 日月皆落山: 用太阳方向(shader端sunUp=0直射归零)
                        dx = st.sunDir[0]; dy = st.sunDir[1]; dz = st.sunDir[2];
                        dLen = 1e-5f;
                    }
                    sd[0] = dx / dLen; sd[1] = dy / dLen; sd[2] = dz / dLen;
                    scol[0] = st.sunColor[0] + st.moonColor[0] * moonW;
                    scol[1] = st.sunColor[1] + st.moonColor[1] * moonW;
                    scol[2] = st.sunColor[2] + st.moonColor[2] * moonW;
                    ambR = st.partLight[0]; ambG = st.partLight[1]; ambB = st.partLight[2];
                } else {
                    // 环境参数光照(默认roll=90°=顶部光源/pitch=0/str=1)
                    float roll = 90.0f, pitch = 0.0f, lstr = 1.0f, acoef = 1.0f;
                    if (particles::g_particleUI) {
                        roll = particles::g_particleUI->getLightRoll();
                        pitch = particles::g_particleUI->getLightPitch();
                        lstr = particles::g_particleUI->getLightStr();
                        acoef = particles::g_particleUI->getAmbientCoef();
                    }
                    // roll光源方位(0°=左/90°=顶部/180°=右/270°=下);
                    // pitch 0°=正面全亮(z大)/90°=方向侧光(z→0)
                    const float rr = roll * 3.14159265f / 180.0f;
                    const float pr = pitch * 3.14159265f / 180.0f;
                    float lx = -cosf(rr), ly = sinf(rr);
                    float lz = cosf(pr) * 0.85f;
                    float lLen = std::sqrt(lx * lx + ly * ly + lz * lz);
                    if (lLen < 1e-5f) lLen = 1e-5f;
                    sd[0] = lx / lLen; sd[1] = ly / lLen; sd[2] = lz / lLen;
                    sunI = lstr;  // 0=纯环境光/1=默认/2=强(面板语义直映射)
                    scol[0] = scol[1] = scol[2] = 1.0f;
                    // 环境光=图片平均色×环境光系数(主系统envAmbient_;
                    // FS实例与主系统同源读)
                    float er = 0.15f, eg = 0.15f, eb = 0.15f;
                    if (particles::g_particleSystem) {
                        er = particles::g_particleSystem->envAmbientR();
                        eg = particles::g_particleSystem->envAmbientG();
                        eb = particles::g_particleSystem->envAmbientB();
                    }
                    ambR = er * acoef; ambG = eg * acoef; ambB = eb * acoef;
                }
                particles::g_particleSystem->setSmokeSkyLight(sd, sunI, scol,
                                                              st.dayF, st.flashScene);
                particles::g_particleSystem->setSmokeAmbient(ambR, ambG, ambB);
                if (particles::g_particleSystemFS) {
                    particles::g_particleSystemFS->setSmokeSkyLight(sd, sunI, scol,
                                                                    st.dayF,
                                                                    st.flashScene);
                    particles::g_particleSystemFS->setSmokeAmbient(ambR, ambG, ambB);
                }
            }
        }

        // 水波折射桥 — (1)一次性注册DX落点转发钩子(内部mutex线程
        // 安全) (2)每帧传风生微波/透视同源参数
        if (particles::g_particleSystem) {
            static bool s_fwdReg = false;
            if (!s_fwdReg) {
                s_fwdReg = true;
                dx11ripples::setGlDropForward(
                    [](float iu0, float iv0, float iu1, float iv1, float radiusPx, float strength) {
                        if (particles::g_particleSystem)
                            particles::g_particleSystem->rippleQueueDrop(iu0, iv0, iu1, iv1,
                                                                         radiusPx, strength);
                    });
            }
            auto wp = dx11ripples::getWindParams();
            particles::g_particleSystem->setRippleWindParams(
                wp.perspective, wp.perturbance, wp.windDirX, wp.windDirY, wp.windAmp, wp.turbAmp,
                wp.windPhase, wp.turbPhase, wp.gustAmp);
        }

        // FS全屏粒子pass 解耦于粒子面板开关 — 脚本/RPC 注册的
        // FS 发射器(extensions 注册的FS发射器)必须自行上屏。
        // 主系统pass由 hasMainEmitters 门控(含面板slot组 — 数据在场即激活,
        // #10227); FS pass 由
        // hasFsEmitters() 门控(含"FS系统有活跃发射器"与"面板slot组含FS id"
        // 两种来源)。
        const bool partVideoBlocked = (g_viewer.isVideo || g_viewer.isAnimatedGif);
        // hasMainEmitters: 主系统RPC直加发射器(lua扩展/脚本路径)与面板slot组
        const bool mainPassOn = !partVideoBlocked && particles::g_particleUI->hasMainEmitters();
        const bool fsPassOn = !partVideoBlocked && particles::g_particleUI->hasFsEmitters();
        if (fsPassOn || mainPassOn) {
            // ===== 全屏粒子pass — 先于图片RT渲染(D3D11同context隐式排序) =====
            // 发射位置=全屏(5)的slot的粒子在独立全屏RT渲染(物理域=RT px, 独立FS粒子
            // 系统), steady态SRV直通consume→DComp合成交换链GPU呈现(1:1像素零回读,
            // 附录A#0)。无FS emitter时函数内部早退(仍消费pendingKillAllFs_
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
                // 诊断快照请求(debug-server FS帧桥)驱动本帧staging回读+publish;
                // 无请求wantPixels=false → 零CPU回读纯SRV直通(规范§0)
                bool wantPx = g_fsFrameWant.exchange(false);
                r.fsRendered = particles::g_particleUI->renderFsToPixels(
                    s_fsPwPx, fsw, fsh, particleDt, g_dx11.width, g_dx11.height, wantPx);
                coreTag("fs-pass");
                if (r.fsRendered) {
                    if (particles::g_particleSystemFS) {
                        ID3D11ShaderResourceView* fsSrv = nullptr;
                        int rw2 = 0, rh2 = 0;
                        if (particles::g_particleSystemFS->queryRenderTargetDX(&fsSrv, nullptr,
                                                                               &rw2, &rh2) &&
                            fsSrv)
                            r.fsSrv = fsSrv;
                    }
                    if (wantPx) fsFramePublish(s_fsPwPx, fsw, fsh);  // FS层快照发布(顶行序)
                }
            }

            // 仅FS pass (面板未开) → 主系统pass整段跳过, 与整块早退同语义
            // (r.rendered=false 原样返回; 主系统粒子/水面波等零影响)
            if (!mainPassOn) {
                coreTag("core-end");
                s_coreTimed = true;
                return r;
            }

            // ---- 主pass: 渲染到粒子系统自持RT(renderToBoundFBO内含RTV绑定+
            // viewport+清屏, 返回=emitterCount>0), 取SRV直通(附录A#0: DX原生
            // 纹理行序=顶行在前, 合成无需任何flip) ----
            r.rendered =
                particles::g_particleUI->renderToBoundFBO(particleW, particleH, particleDt);
            coreTag("main-pass");
            if (r.rendered && particles::g_particleSystem) {
                ID3D11ShaderResourceView* mainSrv = nullptr;
                ID3D11ShaderResourceView* fishSrv = nullptr;
                int rw = 0, rh = 0;
                if (particles::g_particleSystem->queryRenderTargetDX(
                        &mainSrv, s_oceanSplit ? &fishSrv : nullptr, &rw, &rh) &&
                    mainSrv) {
                    r.mainSrv = mainSrv;
                    r.fishSrv = fishSrv;
                    r.fishRendered = s_oceanSplit && fishSrv != nullptr;
                    if (rw > 0 && rh > 0) {
                        r.w = rw;
                        r.h = rh;
                    }
                } else {
                    r.rendered = false;  // RT未建/查询失败 — 视为未渲染
                }
            }
        }
        coreTag("core-end");
        s_coreTimed = true;
        return r;  // rendered=false
    };

    // ---- 主线程消费本帧产出(SRV直通adopt) ----
    // RT SRV生命周期归粒子系统(RT重建时指针变化); adopt条目=external登记
    // (destroy只摘登记不Release) — 指针未变时零开销, 变化时destroy旧+re-adopt。
    auto consumeParticleFrameDX = [&](const PwResult& r) {
        static bool s_z6FirstConsume = false;
        if (!s_z6FirstConsume && r.rendered) {
            s_z6FirstConsume = true;
            dbgPrint("[Z6c t=%6.0fms] 主线程首次consume → 鱼上屏 %dx%d\n",
                     (platformGetTime() - g_fccBootT0) * 1000.0, r.w, r.h);
        }
        if (r.rendered && r.mainSrv) {
            if (r.mainSrv != s_mainSrvAdopted) {  // RT重建 → re-adopt
                dbgPrint("[particle_path] dx srv-adopt %dx%d\n", r.w, r.h);
                if (s_particleTex) dx11DestroyTexture(s_particleTex);
                s_mainSrvAdopted = r.mainSrv;
                s_particleTex = dx11AdoptExternalSrv(r.mainSrv, r.w, r.h);
                s_particleTexW = r.w;
                s_particleTexH = r.h;
            } else {
                s_particleTexW = r.w;
                s_particleTexH = r.h;
            }
            // #9888 水下层(MRT attachment1): 同款SRV adopt
            if (r.fishRendered && r.fishSrv) {
                if (r.fishSrv != s_fishSrvAdopted) {
                    if (s_fishTex) dx11DestroyTexture(s_fishTex);
                    s_fishSrvAdopted = r.fishSrv;
                    s_fishTex = dx11AdoptExternalSrv(r.fishSrv, r.w, r.h);
                    s_fishTexW = r.w;
                    s_fishTexH = r.h;
                } else {
                    s_fishTexW = r.w;
                    s_fishTexH = r.h;
                }
            } else if (s_fishTex) {
                // 分层关闭/鱼层无产出: 清除 (防旧鱼残影滞留折射)
                dx11DestroyTexture(s_fishTex);
                s_fishTex = 0;
                s_fishTexW = s_fishTexH = 0;
                s_fishSrvAdopted = nullptr;
            }
        } else {
            // 未渲染帧: 保帧(#9400自动消除UI闪烁修复) — 粒子层仍有内容
            // (发射器在场或有活粒子)时保留上帧纹理继续合成, 单帧渲染跳过
            // 不再整层闪黑; 层确已死亡才销毁(防死帧残留)。
            const bool layerAlive =
                particles::g_particleUI && particles::g_particleUI->hasMainEmitters();
            if (s_particleTex && !layerAlive) {
                dx11DestroyTexture(s_particleTex);
                s_particleTex = 0;
                s_particleTexW = 0;
                s_particleTexH = 0;
                s_mainSrvAdopted = nullptr;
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
                s_fishSrvAdopted = nullptr;
            }
        }
        // ===== 全屏粒子第二RT呈现 — DComp合成交换链 =====
        // FS层SRV(预乘RGBA, RT=窗口1:1)直通 → 全穿透overlay窗口上的
        // CreateSwapChainForComposition(PREMULTIPLIED) GPU呈现; 合成走DWM
        // GPU零CPU拉伸零回读。overlay整窗WS_EX_TRANSPARENT穿透, 鼠标交互走
        // GetCursorPos全局轮询不受影响。
        void captureSetFsSrv(ID3D11ShaderResourceView*);  // #10886 GPU直通录屏
        captureSetFsSrv((r.fsRendered && r.fsSrv) ? r.fsSrv : nullptr);
        if (!s_fsOvlDead && r.fsRendered && r.fsSrv && r.fsW > 0 && r.fsH > 0) {
            if (r.fsSrv != s_fsSrvAdopted) {
                if (s_fsParticleTex) dx11DestroyTexture(s_fsParticleTex);
                s_fsSrvAdopted = r.fsSrv;
                s_fsParticleTex = dx11AdoptExternalSrv(r.fsSrv, r.fsW, r.fsH);
                s_fsParticleTexW = r.fsW;
                s_fsParticleTexH = r.fsH;
            } else {
                s_fsParticleTexW = r.fsW;
                s_fsParticleTexH = r.fsH;
            }
            HWND ovl = platformFsOverlayAcquire();  // 壁纸模式/创建失败→nullptr(已隐藏)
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
                s_fsSrvAdopted = nullptr;
            }
            s_fsParticleTexW = 0;
            s_fsParticleTexH = 0;
            // 隐藏前把overlay交换链替换为全透明帧 — SW_HIDE
            // 不清除DComp visual最后呈现帧, 重显(SW_SHOWNA)时DWM先合成旧帧=
            // 闪现上次全屏粒子; 清空后重显瞬间零残留(幂等早退, 停用期零开销)
            dx11FsOverlayClearPresent();
            platformFsOverlayHide();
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
        // (#2517) WARP低性能机 + 3D查看器(WARP离屏PBR渲染) 不需要粒子链:
        // 粒子init在WARP上要冷编译整套CS/渲染程序(vCPU实测17s, 与查看器显示
        // 完全无关), 直接跳过 — 查看器已不依赖粒子管线(见fbx_player WARP分支)。
        if (dx11IsWarpSoftwareAdapter() && g_viewer.fbxPlayer.isWarpSceneMode()) {
            glWindowPhaseMarkDone();
            return;
        }
        // 快速渲染模式(无GPU/VM) — 粒子系统直接禁用(建了也跑不动)。
        // DX11水波依赖粒子系统, shouldRun 自动false。
        // (#2354) 终判改 dx11FastRenderModeEffective: kick时(3511)早于
        // dx11Init(3685)的标志置位点, 旧判据读 g_fastRenderMode 有232ms+
        // 竞态窗口(WARP VM粒子init抢跑=设备移除根因); 新判据设备+配置已载
        // 全可算, 无窗口。
        if (dx11FastRenderModeEffective()) {
            glWindowPhaseMarkDone();  // #9640: 粒子禁用 — 无窗口创建, 放行预读
            return;
        }
        if (s_particleInitDone && particles::g_particleUI) {
            glWindowPhaseMarkDone();  // #9640: 已初始化 — 放行预读
            if (openPanel) s_partWantPanel.store(true);
            if (wantWater) s_partWantWater.store(true);
            if (particlesReadyFlag()) {
                if (wantWater && particles::g_particleUI)
                    particles::g_particleUI->ensureWaterRippleParticle();  // 主线程=owner直跑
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
        if (st == 1 || st == 2) return;  // 已在飞/待收尾
        // st==3: 等 pump 回收失败状态后再踢; 勿叠建
        if (st == 3) return;

        s_partAsyncFbW = fbW;
        s_partAsyncFbH = fbH;
        s_partAsync.store(1);
        // #9621: 启动媒体判定快照(按值捕获进init线程) — 启动即视频时粒子init
        // 让路视频首帧(见init线程内让路块注释); isVideoFile纯视频容器表,
        // 图片/音乐/GIF恒false → 零等待零改变。
        bool bootVideo = false;
        if (!g_viewer.images.empty()) {
            bootVideo =
                ImageList::isVideoFile(g_viewer.images.entry(g_viewer.images.currentIndex()).path);
        }
        dbgPrint("[fcc] >>> 粒子系统异步初始化启动 (DX11 init线程, 帧驱动归主线程)\n");
        // #9640: D3D设备创建先于init线程(#2131已在main入口提前发起, 此处幂等
        // 跳过仅兜底; --gen-shader-cache等skip场景 15s事件超时照跑, 有界)
        dx11CreateDeviceAsync();
        dx11RunCompileThread(std::function<void()>([&, bootVideo]() {   // (#2595) 8MB栈(原std::thread默认1MB=fish深递归溢出)
            // (#2247) 存活标志RAII: 覆盖本lambda全部return路径(失败3127与正常
            // 收尾), 供drainParticleInitThread在退出前排空本线程。
            s_partThreadAlive.store(true);
            struct PartThreadAliveGuard {
                ~PartThreadAliveGuard() { s_partThreadAlive.store(false); }
            } partThreadAliveGuard;
            // (#11319) 分享程序: 粒子特效生成(冷缓存 D3DCompile)期间 busy
            // 提示"正在生成特效..." — RAII 覆盖全部 return 路径
            if (selfinst::g_shareMode) shareprog::fxGenBegin();
            struct FxGenGuard {
                ~FxGenGuard() { shareprog::fxGenEnd(); }
            } fxGenGuard;
            // #2108: 启动关键链提权 — init(shader D3DCompile+程序构建)在编译
            // 风暴(多python/cl满载)下按默认继承优先级可能被调度饿死。
            // 风主#9621b: 启动即视频时降为NORMAL — 视频模式不需要粒子特效,
            // 粒子链CPU让位视频软解(dav1d多线程)与mpv缓冲建立。
            SetThreadPriority(GetCurrentThread(),
                              bootVideo ? THREAD_PRIORITY_NORMAL : THREAD_PRIORITY_ABOVE_NORMAL);
            double t0 = platformGetTime();
            auto zms = [&]() {
                return (platformGetTime() - g_fccBootT0) * 1000.0;  // 绝对启动时刻
            };
            // base-first: init期抑制注入 — initParticleUI编基础版
            // (源码指纹恒定不随lua注入内容漂移, dx11CompileShader内容寻址磁盘
            // 缓存恒热), lua注入冷编译(改注入后全key失效)移到init完成后的
            // 热重载后台线程。
            // (#2547) 例外: 注入版程序集缓存全热时直达注入版(见serveLastGood
            // 后的探测决策), 抑制不再无条件engage — 未改代码的常规启动零
            // "已重载N个着色器"(base版编译→注入版重建换装的两阶段每次启动
            // 必发生, 即用户报告的"没改代码却每次热重载paper shader")。
            InjectSuppressGuard isup;
            // (#2547) 等lua启动脚本(lua/+scripts.txt+extensions/localDirs
            // 全部执行完=注入注册完成) — 直达探测的前提(注入集不完整则
            // 探测键缺owner必miss, 自动退回base-first)。plugins().load为
            // 异步扫描, 未扫完时luaBootDone恒true(无插件语义), 须先等
            // pluginsScanned。放视频让路前: 22s让路完全掩盖等待。
            {
                double lw0 = platformGetTime();
                while (platformGetTime() - lw0 < 3.0 &&
                       (!plugins().pluginsScanned() ||
                        !plugins().luaBootDone()))
                    std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
            // #9640: 等D3D设备创建结束再init(粒子DX11实现消费g_dx11设备;
            // init内D3D资源创建与设备创建并发=驱动级竞态)。15s兜底。
            dx11WaitD3dCreateDone(15000);
            // (#2354) 快速渲染模式二次门控(belt) — kick早于dx11Init时判据已在
            // kick门终审(R-C); 此处兜底拦截一切残余时序(kick前设备未建等):
            // 全量粒子GPU init(池+CS+热重载+killAll零填充)在WARP VM上=设备
            // 移除根因, 与kick早退同款干净放弃。
            if (dx11FastRenderModeEffective()) {
                dbgPrint("[fcc] 快速渲染模式(设备定案): 粒子系统禁用\n");
                glWindowPhaseMarkDone();  // 与kick门早退路径一致(此时尚未mark)
                s_partAsync.store(3);     // pump回收状态; 重踢被kick门拦截
                return;
            }
            // #9621: 启动即视频 → 粒子init让路视频首帧+10s播放稳定期
            // (mpv缓冲建立+软解全速+AO起播; 视频是启动核心体验, 粒子渐进
            // 出现晚数秒无感)。退出: 首帧已上屏/12s兜底(rc或装载异常不饿死)。
            // 图片/音乐/GIF启动: isVideoFile=false零等待零改变。
            if (bootVideo) {
                double wy0 = platformGetTime();
                while (platformGetTime() - wy0 < 12.0 &&
                       !g_videoFirstFrameShown.load(std::memory_order_acquire))
                    std::this_thread::sleep_for(std::chrono::milliseconds(50));
                const bool wyFf = g_videoFirstFrameShown.load(std::memory_order_relaxed);
                if (wyFf) {
                    double ws0 = platformGetTime();
                    while (platformGetTime() - ws0 < 10.0)
                        std::this_thread::sleep_for(std::chrono::milliseconds(50));
                }
                dbgPrint("[Z6c] #9621 视频优先让路%s → 粒子init开跑\n",
                         wyFf ? "完成(首帧已上屏)" : "12s兜底超时");
            }
            // #9640: DX域无隐藏窗口创建阶段 — 直接放行视频预读的mpv装载
            glWindowPhaseMarkDone();
            // last-good先行(启动显示必须≤2秒) —
            // 盘上粒子源码与上次成功构建快照不一致时, init期间getSource返回
            // 快照源码(磁盘缓存必热, 免冷编译卡关键路径), init成功后disengage
            // 切回真实源码(日志报精确变更数), 由热重载管线后台冷编新版无缝换装
            // (失败保留旧+报错)。
            shaderMgr::serveLastGood(true);
            // (#2547) 直达注入版决策 — 探测注入版程序集磁盘缓存(键与编译
            // 严格同源: psrcCopy注入拼接+物种宏+变体回退): 全热→不engage,
            // initParticleUI直接编注入版(缓存必热, 耗时与基础版相同, 且
            // 省去init后的注入版重建+adopt换装); 任一miss(改过注入/清过
            // 缓存/注入集不完整/首跑)→base-first两阶段(现状)。探测在
            // serveLastGood后(源码=快照态, 与init编译同源)且在engage前
            // (suppressed=false态psrcCopy才拼注入版)。
            bool directInject = particles::ParticleSystem::injectedSetCacheHot();
            if (directInject) {
                dbgPrint("[fcc] #2547 注入版程序集缓存全热: 直达注入版"
                         "(跳过base-first, 免注入版重建换装)\n");
            } else {
                isup.engage();
            }
            bool ok = particles::initParticleUI(s_partAsyncFbW, s_partAsyncFbH);
            if (!ok) {
                dbgPrint("[fcc] 粒子系统初始化失败（不影响主功能）\n");
                shaderMgr::serveLastGood(false);  // 恢复真实源码(pump重试不走快照)
                s_partAsync.store(3);             // pump见3回收状态允许重踢
                return;
            }
            s_particleInitDone = true;
            // (#3082) mask同步窗口开启: store(2)后主线程收尾stage机即开始推进
            // (最早4帧后渲染循环mask消费块可达), 全窗口内其水面apply须让路防并发
            s_z6cWaterMaskInFlight.store(true, std::memory_order_release);
            s_partAsync.store(2);
            if (directInject) {
                // (#2547) 直达路径无换装周期(不触发dispatchParticles的
                // armBaseSnapshot) — 此处显式arm: 空闲窗口补编把init未编
                // 到的程序键(mesh对等)落盘, 保证下次启动探测仍全热直达。
                hotreload::armBasePrecompile();
            }
            dbgPrint("[Z6c t=%6.0fms] DX就绪(initParticleUI完成, 耗%.0fms)\n", zms(),
                     (platformGetTime() - t0) * 1000.0);
            // ===== part1: 出鱼前置链(init线程仅CPU/资源部分; 渲染归主线程首帧
            //  直跑 — GL版的A/B哑帧对应"GL驱动懒编译JIT账", DX域无对应物
            //  (全部shader init期D3DCompile完成), 帧循环/part2一并移除) =====
            // JIT锁GPU期间延迟SetWindowRgn(DWM同步卡1.7s)
            setHitRgnDeferred(true);
            // 等sidecar解析完成(setCurrentImage填充imageParticles+curves, 启动早期必达)
            for (int i = 0; i < 100 && !s_sidecarReady.load(); i++)
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            bool wantWaterW = s_partWantWater.exchange(false);
            std::vector<particles::ParticleSettings> list;
            {
                const std::string& curPath = g_overlay.currentImage;
                std::lock_guard<std::recursive_mutex> lk(g_imgPartMtx);
                auto partIt = g_overlay.imageParticles.find(curPath);
                // (#2559) 3D模型查看器不自动套用per-image粒子配置
                if (partIt != g_overlay.imageParticles.end() &&
                    !ImageList::isFbxFile(curPath))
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
                // 数据在场即激活(#10227): 全部slot计入
                if (s.selectedType == (int)particles::ParticleType::Fish ||
                    (s.selectedType >= (int)particles::ParticleType::Count &&
                     particles::ParticleRegistry::instance().behaviorOf(s.selectedType) == 6)) {
                    hasFishSlot = true;
                    break;
                }
            }
            dbgPrint("[Z6c t=%6.0fms] part1-apply完成 slots=%zu water=%d fish=%d\n", zms(),
                     list.size(), (int)wantWaterW, (int)hasFishSlot);
            if (particles::g_particleSystem) {
                particles::g_particleSystem->setPhysDeferred(true);  // phys账延后(主线程warmup收)
                // emit不defer — emit CS编译仅ms级; 出生走GPU cs_emit单源 +
                // 水面sim init延后 — 主线程stage泵(stage36 ensureRippleSim)统一付账
                if (hasFishSlot) {
                    particles::g_particleSystem->setRippleSimDeferred(true);
                }
            }
            // FS系统(鱼缸发射器所在)phys同样延后(1秒出鱼) — warmup归主线程stage泵
            if (particles::g_particleSystemFS) {
                particles::g_particleSystemFS->setPhysDeferred(true);
            }
            // 鱼纹理先行上GPU — flushPendingUploads触碰g_dx11即时context
            // (非线程安全), init线程经owner路由转到主线程执行
            particles::particleRunOnOwner([] {
                particles::flushAtlasUploadsForFrame();   // #2654/2269 媒体期小预算流式
            });
            // ===== 水面mask提前同步 — 主循环的setWaterMask要等收尾stage太晚;
            // prebake(主线程物理预初始化, ~410ms完成)后fxcurvemask数据即可用。
            // mode3鱼群出生水域rejection采样 + 首帧emitterWaterFish水面鱼判定
            // (折射/俯视/变暗)都依赖mask就绪。(setWaterMask纯CPU+脏标记; 启动期
            // 无曲线编辑, cpuData读侧无竞争)
            if (wantWaterW && particles::g_particleSystem) {
                // 水面在路上 → 冻结鱼类(出生至mask激活帧)
                particles::g_particleSystem->setWaterMaskExpected(true);
                // FS全屏系统(mode5鱼)同源冻结 — mask存在=约束
                // (FS不设mask则全域洄游, mode5鱼出生无检测+物理无约束)。
                if (particles::g_particleSystemFS)
                    particles::g_particleSystemFS->setWaterMaskExpected(true);
                for (int i = 0; i < 200; i++) {
                    if (fxcurvemask::active(fxcurvemask::Slot::Ripple)) break;
                    std::this_thread::sleep_for(std::chrono::milliseconds(2));  // ≤400ms
                }
                if (fxcurvemask::active(fxcurvemask::Slot::Ripple)) {
                    auto map = fxcurvemask::currentImageMap(fxcurvemask::Slot::Ripple);
                    const bool uvL =
                        particles::g_particleUI && particles::g_particleUI->isImageAreaScope();
                    particles::g_particleSystem->setWaterMask(
                        fxcurvemask::cpuData(fxcurvemask::Slot::Ripple),
                        fxcurvemask::resolution(fxcurvemask::Slot::Ripple), map.centerX,
                        map.centerY, map.dispW, map.dispH, map.cosR, map.sinR, uvL);
                    // FS同步(uvLocal=false=世界坐标系; computeFishMaskRect
                    // FullScreen分支center/disp→鱼域换算现成) — 同一mask数据双系统
                    if (particles::g_particleSystemFS)
                        particles::g_particleSystemFS->setWaterMask(
                            fxcurvemask::cpuData(fxcurvemask::Slot::Ripple),
                            fxcurvemask::resolution(fxcurvemask::Slot::Ripple), map.centerX,
                            map.centerY, map.dispW, map.dispH, map.cosR, map.sinR, false);
                    dbgPrint("[Z6c t=%6.0fms] 水面mask已提前同步 res=%d\n", zms(),
                             fxcurvemask::resolution(fxcurvemask::Slot::Ripple));
                } else {
                    dbgPrint("[Z6c t=%6.0fms] 水面mask未就绪(prebake超时) — 鱼出生走盒回退\n",
                             zms());
                }
            }
            s_z6cWaterMaskInFlight.store(false, std::memory_order_release);   // (#3082) mask同步窗口关闭
            // 鱼群爆发置数(纯GPU) — 首帧update(dt)内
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
            // hit-rgn gate解除 — init链完成即恢复交互(拖图/区域更新)
            setHitRgnDeferred(false);
            invalidateHitRegionCache();  // gate期间漏设区域→下一帧补设
            dbgPrint("[Z6c t=%6.0fms] part1完成 → 首帧渲染归主循环(收尾stage泵)\n", zms());
            // 注入抑制解除/快照退役 — DX域无GL驱动懒编译账(全部init期
            // D3DCompile完成), 直接在此收尾: 安装模式保持抑制(预览只需基础版,
            // 注入换装冷编译占满GPU会让向导卡顿); 正常模式切回真实源码+标dirty
            // (静默派发), watcher收组后台编译adopt换装。
            if (selfinst::g_installerMode) {
                isup.disarm();
            } else {
                int nReal = shaderMgr::serveLastGood(false);
                if (nReal > 0) {
                    dbgPrint(
                        "[Z6c t=%6.0fms] #1960 last-good先行完成: %d个粒子shader已改(旧版秒显), 切回真实源码由热重载后台编译换装\n",
                        zms(), nReal);
                    // 显式告知当前是旧版、新版后台编译换装中(快照收敛后 nReal=0
                    // 不再弹, 仅真改后首次启动一次)
                    // (#2893) nReal计数动态 → 稳定身份键
                    g_viewer.showToast(
                        std::to_string(nReal) + _("个粒子shader已更新, 新版后台编译换装中"),
                        4.0, kToastColDefault, "粒子shader已更新");
                }
                isup.release();
            }
        }));   // (#2595) 8MB编译线程helper(堆fn线程尾自释放; drain经alive标志语义不变)
    };

    // ===== 早kick — 在sidecar解析(约+90ms)前发出, worker建窗/GL
    // 初始化/program加载与主线程D3D等待+sidecar解析并行; 首帧post到达时worker
    // 已完成part1(apply+emit JIT), 首帧渲染只付render JIT → 鱼与出图同屏(<800ms)。
    // 条件: 有图 && 非视频/GIF/音乐/FBX && sidecar快探测存在且含粒子/曲线(~5ms) =====
    if (!g_viewer.images.empty()) {
        const fs::path& e0p = g_viewer.images.entry(g_viewer.images.currentIndex()).path;
        std::string e0ext = pathToUtf8(e0p.extension());
        for (auto& c : e0ext)
            c = (char)tolower((unsigned char)c);
        bool skipEarly = ImageList::isVideoFile(e0p) || ImageList::isMusicFile(e0p) ||
                         e0ext == ".gif" || e0ext == ".webp" || e0ext == ".fcp" ||
                         e0ext == ".fbx" || e0ext == ".glb" ||
                         e0ext == ".gltf" ||  // 3D 模型同 FBX 排除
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
                std::string scPath =
                    (dir.empty() ? ".fcc_cache" : dir + "/.fcc_cache") + "/" + fname + ".fcc.json";
                std::vector<uint8_t> bytes;
                if (!fpk::vfsRead(scPath, bytes) || bytes.empty()) {
                    if (fname == "fcc.jpg") fpk::vfsRead("res/.fcc_cache/fcc.jpg.fcc.json", bytes);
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
    g_overlay.setCurrentImage(g_viewer.images.empty()
                                  ? std::string()
                                  : g_viewer.images.source(g_viewer.images.currentIndex()));
    s_sidecarReady.store(true);                    // worker part1可读imageParticles/curves
    bootMark("sidecar解析(setCurrentImage)完成");  // (#2345) 打点

    // (#11319风主令) 安装/分享程序版: 布料 shader 按需生成 — sidecar 解析
    // 后确认当前内容含布料特效才预热编译(全图布料默认开=几乎恒需; 用户
    // 全局/本图关闭布料则跳过), 与出图并行不卡启动; 其余 shader 域本就
    // 运行期按需编译(用哪个编哪个)。
#ifdef _WIN32
    if (selfinst::g_installerMode) {
        bool needCloth = false;
        {
            std::string curKey = g_overlay.currentImage;
            for (char& c : curKey)
                if (c == '\\') c = '/';
            auto pit = g_overlay.imagePhysics.find(curKey);
            if (pit != g_overlay.imagePhysics.end() && pit->second.swActive &&
                (pit->second.swCloth || pit->second.swSb))
                needCloth = true;  // 本图效果开关: 全图布料/柔体激活
            if (!needCloth && g_config.sbEnabled) {
                auto cit = g_overlay.imageCurves.find(curKey);
                bool hasCurves = cit != g_overlay.imageCurves.end() && !cit->second.empty();
                needCloth = g_config.clothEnabled || hasCurves;  // 全图布料/曲线柔体
            }
        }
        if (needCloth) {
            warmupSoftBodyIfDeferred();
        } else {
            dbgPrint("[布料渲染] 安装/分享程序版: 内容无布料特效, 跳过布料shader生成\n");
        }
    }
#endif

    // === D3D11设备异步创建(幂等; 通常已在粒子worker线程启动前提前发起) ===
    // #9640新时序: D3D先行/GL worker等d3dCreateDone事件后取锁(进程内严格
    // D3D先/GL后, 详见粒子worker链注释) — 出图链只等D3D不被GL拖累,
    // 且两者不再在NV驱动全局锁上互踢交错(旧"先GL后D3D"并发设计在AI推理
    // 负载下随机放大到十几秒+桌面忙碌)。
    // --gen-shader-cache / --gen-gl-shader-cache 不需要 DX11 设备
    {
        bool skipDevice = false;
        for (int i = 1; i < argc; i++) {
            if (!strcmp(argv[i], "--gen-shader-cache") ||
                !strcmp(argv[i], "--gen-gl-shader-cache")) {
                skipDevice = true;
                break;
            }
        }
        if (!skipDevice) dx11CreateDeviceAsync();
    }

    // 禁止Windows创建ghost窗口 — 必须在任何窗口创建之前调用
    // WS_EX_NOREDIRECTIONBITMAP + DComp窗口在SetWindowRgn后可能被DWM误判为"不响应"
    // 导致ghost窗口(半透明幽灵化)覆盖真实窗口 → 交互冻结
    {
        HMODULE hUser32 = GetModuleHandleW(L"user32.dll");
        if (hUser32) {
            typedef void(WINAPI * PFN_DisableProcessWindowsGhosting)(void);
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
    bootMark("avif hw预热kick(应异步)");  // (#2345) 打点

    // ---- 创建 Win32 窗口 ----
    double tWin32Start = platformGetTime();

    // D3D11设备已在main入口处异步创建，此处无需重复调用
    // 并行启动: 预加载器 + 后台解码首图（与窗口创建+DX11同时进行）
    bootMark("插件段前半结束(进窗口段)");  // (#2345) 打点
    startPreloader();
    bootMark("startPreloader完成");  // (#2345) 打点(此前段=单实例/热键/字体扫描启动等)
    // auto-test无图片时跳过首图解码 (空列表访问会崩溃)
    std::string firstImageSource = g_viewer.images.empty()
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
    // (#2431) 启动媒体先行 — 首文件是**音乐或视频**时early-kick线程(argv扫描后
    // 已起, 此处仅守卫评估): 预热与NV设备创建/rc创建并行(音乐实测首帧尾部
    // 440-900ms→60-90ms; 视频实测全程出图1767→~694ms)。守卫通过→放行装载;
    // 拒绝(壁纸/嵌入/设备已建)→线程经守恒点静默退出。
    if ((firstIsMusic || firstIsVideo) && !firstImageSource.empty() &&
        !desktopWallpaperIsActive() && !g_viewer.embeddedDisplay && !dx11DeviceCreated()) {
        g_bootWarmupAllow = true;
        bootMark("媒体先行守卫通过(#2431音乐/视频)");
    }
    if (g_bootWarmupGate) SetEvent(g_bootWarmupGate);  // 无early-kick=空操作

    const int iconPx = dpii(32);
    HICON hIcon = (HICON)LoadImageW(GetModuleHandle(nullptr), MAKEINTRESOURCEW(101), IMAGE_ICON,
                                    iconPx, iconPx, LR_SHARED);
    if (!hIcon)
        hIcon = (HICON)LoadImageW(GetModuleHandle(nullptr), MAKEINTRESOURCEW(101), IMAGE_ICON, 0, 0,
                                  LR_DEFAULTSIZE | LR_SHARED);

    // 注册窗口类（覆盖 WndProc 用于 ImGui）
    {
        // 设置 AppUserModelID
        HMODULE hShell = LoadLibraryW(L"shell32.dll");
        if (hShell) {
            typedef HRESULT(WINAPI * SetAppIDProc)(PCWSTR);
            auto pfn =
                (SetAppIDProc)GetProcAddress(hShell, "SetCurrentProcessExplicitAppUserModelID");
            if (pfn) pfn(L"Peng.fcc");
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

    // (#2220) fast 模式(纯VM/软件渲染)延迟显示窗口: ULW 层窗口的显示与鼠标
    // 命中都按已呈现位图的逐像素 alpha — ShowWindow 后首帧 UPLW 呈现完成
    // 前, 整窗全透明: 期间用户点击(双击图片打开=解码+回读+UPLW, 窗口期可
    // 达数秒)全部穿透到下层窗口(资源管理器/桌面) = "第一次点击无反应",
    // 且穿透点击会激活下层窗口盖到 fcc 之上(鼠标"卡死"感)。无参启动
    // (embedded 内嵌图首帧即就绪)与音乐/视频(持续呈现)无此暴露窗口。
    // (#2354风主令) 仅纯VM(WARP)保留此语义; 真GPU(含iGPU)恒 DComp 透明
    // 合成, SLWA(255) 整窗命中, 不受内容呈现时机影响, 照常显示。
    // 首帧内容由 presentFastUplw 首次成功提交时 ShowWindow 兜底(仅纯VM)。
    bool deferShow = false;
    deferShow = dx11IsWarpSoftwareAdapter() && !desktopWallpaperIsActive();
    // (#2595 Phase3) FCC_HEADLESS=1: 窗口不显示(金标准无人值守跑批) —
    // 渲染循环/物理/快照退出链零影响(隐藏窗口照常Present/UPLW), 无桌面干扰
    static const bool s_headless = [] { const char* e = fcc::envGet("FCC_HEADLESS"); return e && e[0] == '1'; }();
    // (#2925) 启动显示策略统一入口(风主令: 仅 explorer 双击/桌面图标/右键
    // 菜单/关联文件、cmd start 这类 ShellExecute 启动, 及显式 --foreground
    // 才激活抢前台; cmd 直接运行/脚本/守护进程/事务自动测试一律
    // SW_SHOWNOACTIVATE 不抢用户当前应用键盘焦点 — 抢焦点后用户继续打字
    // 的击键全部路由给本程序 = "后台实例响应其它应用输入"的根因)。
    // 自动测试注入(PostMessage WM_KEYDOWN)不依赖激活, 渲染/截图不依赖激活。
    if (!deferShow && !s_headless)
        ShowWindow(g_hwnd, fccLaunchShowCmd());

    // ---- (#2345) WARP首图先行·阶段2(窗口后上屏) ----
    // 阶段1(main首行后台)已就绪则上屏(~5ms) — 用户~0.3s看到图;
    // NV就绪后dx11Init无缝接管(DComp handoff / #2560 UPLW像素流覆盖)。
    // (#2560任务2) 移除 !g_viewer.embeddedDisplay 排除: 无参启动的图源
    // 已是 factoryImagePath 本地化真实路径(2918), 与kick阶段1同源, 先行
    // 图与接管帧同图零跳变; 移除 !dx11UplwActive() 排除: UPLW(Intel)由
    // warp_boot 内部走 UpdateLayeredWindow 同构上屏(DComp对UPLW无效)。
    // (#2678) UPLW机(Intel集显)先行上屏不受设备创建状态门限 — #2233已把
    // 设备创建提前到 main 第一行同步完成(弱机实测59ms), 旧门 !dx11DeviceCreated()
    // 恒false=本块整跳→presentWithHwnd从未调用→先行图永不上屏(xin实测视觉出图
    // 6.9s)。ULW贴屏(win32k)与DX11设备无关, 主链UPLW首帧物理覆盖=无缝接管。
    // DComp机(NV)保留原门: handoff语义要求 dx11Init 尚未创建自己的DComp target。
    if (!deferShow && !firstIsVideo && !firstIsMusic && !firstImageSource.empty() &&
        !desktopWallpaperIsActive() && !dx11IsBasicRenderDriver() &&
        (dx11UplwActive() || !dx11DeviceCreated())) {
        // (#2345) WARP期键盘动作回调(键位查表在warp_boot泵内, 沿用用户
        // keybinds设定): exit=主路径exit同款(requestAppExitConfirm→shouldExit,
        // 主循环起来后正常退出链); 换图=主路径showImageSkipSmall同款环形邻居
        // — setCurrentIndex同步(接管时下方showImage(currentIndex())加载同一
        // 张=接管一致) + WARP屏立即后台解码换图。
        warpboot::setKeyNavCallbacks(
            [](void*) {
                // WARP期主循环未起, shouldExit=true要等接管+主循环才检查
                // (实测延迟~0.7s, 用户连按以为无反应) — 直接立即退出; 启动期
                // 无待落盘状态, 下载确认语义与主路径一致
                if (!g_noExit && requestAppExitConfirm()) fccForceExitNow(0);
            },
            [](void*, int dir) {
                if (g_viewer.images.empty()) return;
                int n = (int)g_viewer.images.size();
                // (#2345) WARP boot仅能解码静态图(stbi): 沿方向找最近的静态图
                // 邻居(跳过视频/音乐/动画等), 否则目录混合媒体时换到mp4解码
                // 失败保持当前图=用户观感"无反应"。
                int cur = g_viewer.images.currentIndex();
                int nextIdx = -1;
                for (int k = 0; k < n; k++) {
                    cur = ((cur + dir) % n + n) % n;
                    if (isWarpStaticImagePath(g_viewer.images.source(cur).c_str())) {
                        nextIdx = cur;
                        break;
                    }
                }
                if (nextIdx < 0) return;  // 目录无静态图
                g_viewer.images.setCurrentIndex(nextIdx);
                std::string nextPath = g_viewer.images.source(nextIdx);
                // 换图目标同时入预加载队列: 接管时showImage(nextIdx)像素缓存命中
                // 同步上传(否则缓存miss走pending异步, NV首帧渲染旧纹理=接管闪
                // 一帧旧图)。预加载器8线程窗口创建前已启动, 解码~50ms << NV设备
                // 创建~1.1s, 接管时必命中。
                enqueuePreload(nextPath);
                warpboot::switchImage(nextPath.c_str());
            },
            nullptr);
        double tWarpBoot = platformGetTime();
        bool warpOk = warpboot::presentWithHwnd(g_hwnd);
        dbgPrint("[启动] WARP首图先行上屏: %s, 耗时%.0fms\n",
                 warpOk ? "成功"
                        : warpboot::started()
                              ? "挂起(大图解码中,泵将重试补屏)"
                              : "未启动(非静态图路径,无先行图)",
                 (platformGetTime() - tWarpBoot) * 1000);
        if (warpOk) bootMark("WARP首图先行上屏");  // (#2345) 打点
    }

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

    // 触摸/压感笔: 不注册 WM_TOUCH(传统路径), 统一走 WM_POINTER
    // (见 pointer_input.cpp; 触摸手势+笔压感+精密触摸板滚轮全支持)

    // ---- ImGui 上下文创建 + 字体加载 (不依赖DX11设备，提前与异步设备创建并行) ----
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    // UI 间距/边框按系统 DPI 缩放（字号在每帧按 dpi 乘算，见 renderer）
    ImGuiStyle& style = ImGui::GetStyle();
    if (dpiScale() != 1.0f) style.ScaleAllSizes(dpiScale());
    // 保存 ImGui 默认（Dark）主题样式快照 — "恢复默认"将恢复此样式
    saveDefaultUITheme();
    // 加载默认主字体（与截屏模式共用同一函数）
    loadDefaultFont();
    bootMark("loadDefaultFont完成");  // (#2345) 打点(主字体图集构建, 后台扫描另算)
    // 启动后台异步扫描系统字体（供歌词等功能选用）
    startFontScan();
    dbgPrint("[字体] FontLoaderName=%s FontLoaderFlags=0x%x dpi=%.2f\n",
             io.Fonts->FontLoaderName ? io.Fonts->FontLoaderName : "NULL",
             io.Fonts->FontLoaderFlags, dpiScale());

    // ---- DX11 初始化 ----
    double tDx11Start = platformGetTime();
    // (#3088) 天空早期资产派发: 云噪声 CPU 烘焙 + 天空 shader 首编在此 kick
    // (WARP 先行图期间, 与设备创建/解码并行)。二者不碰设备(上传/换装经
    // mainThreadPost, 设备未就绪时重投等待), 故无需等 DX11 完成 — 天空就绪
    // 不再串行排在 DX11+出图链之后 (旧 bake kick = sky链激活时, 实测晚 ~0.4s
    // 起步 + bake ~0.7s)。
    dx11sky::kickEarlyAssets();
    if (!dx11Init(g_hwnd, fbW, fbH)) {
        dbgPrint("DX11 初始化失败\n");
        // #2247 与其余退出路径统一走force-exit: return会进CRT静态析构, detach
        // 的粒子init线程与atexit锁三角死锁(窗口Not Responding永不退)。
        drainParticleInitThread("DX11初始化失败", 60.0);
        fccForceExitNow(-1);
    }
    double tDx11End = platformGetTime();
    bootMark("DX11初始化完成(交换链/DComp)");  // (#2345) 打点

    // 立即将交换链 buffer 初始化为全透明并 Present。
    // 原因：dcompDevice->Commit() 后 DWM 已开始合成交换链画面，
    // 但 FLIP_DISCARD 模型下 buffer 初始内容未定义，
    // 在主循环首次 Present 前会显示垃圾数据（小黑方块）。
    dx11BeginFrame();
    dx11Clear(0.0f, 0.0f, 0.0f, 0.0f);
    dx11Present(0);

    // 预初始化布料GPU渲染 — #2233 已提前至 main 入口(与D3D设备创建并行),
    // 此处幂等空跑兜底(--gen-shader-cache 等跳过提前调用的场景)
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
        // #2247 同上: 排空detach的粒子init线程后force-exit(冷缓存机上它正持
        // ShBuild锁编译程序集, 可能还要跑mesh生成, 60s排空+兜底强杀)。
        drainParticleInitThread("3D后端初始化失败", 60.0);
        fccForceExitNow(-1);
    }
    g_mesh = render::g_backend->createMesh();
    dbgPrint("[fcc] DX11 后端初始化: %dx%d 网格=%d\n", fbW, fbH, beCfg.meshDivisions);

    // 自适应画质降/恢复柔体渲染网格密度的重建钩子
    // (仅重建网格缓冲; 顶点数据由 checkSoftBodyRebuild 快照机制在
    //  g_config.sbMeshDivisions 变化时全量重写, 此处无需填顶点)
    aq::setMeshDivHook([](int div) {
        if (!render::g_backend) return;
        render::MeshHandle old = g_mesh;
        render::MeshHandle nm = render::g_backend->createMeshDiv(div);
        if (nm == render::INVALID_MESH) return;
        g_mesh = nm;
        if (old != render::INVALID_MESH && old != g_mesh) render::g_backend->destroyMesh(old);
        dbgPrint("[自适应画质] 渲染网格重建: div=%d\n", div);
    });

    // initSoftBodyRender() 已在 dx11Init 后调用（异步线程编译shader）

    auto pumpParticleAsync = [&]() {
        // 诊断: 每300帧输出粒子异步状态
        static int s_pumpDiagFrame = 0;
        s_pumpDiagFrame++;
        if (s_pumpDiagFrame % 300 == 0) {
            dbgPrint("[pumpDiag] frame=%d fno=%d async=%d initDone=%d stage=%d\n", s_pumpDiagFrame,
                     g_frameNo, s_partAsync.load(), (int)s_particleInitDone, s_partFinishStage);
        }
        // init 失败: 复位状态允许 kick 重试
        if (!s_particleInitDone && s_partAsync.load() == 3) {
            s_partAsync.store(0);
            dbgPrint("[fcc] 粒子系统异步初始化失败, 已回收\n");
            return;
        }
        // 视频/GIF: 粒子暂停
        if (g_viewer.isVideo || g_viewer.isAnimatedGif) return;
        // 采纳init线程产出 (本帧只接入, 下帧再分档收尾, 避免叠加重活)
        if (s_partAsync.load() == 2) {
            s_partAsync.store(0);
            // init线程part1(apply等)经owner路由已在主线程落地; 主线程pump
            // 逐帧驱动, 无JIT哑帧互踩窗口 — init完成即视为首帧就绪
            particles::setOwnerFirstFrameDone();
            s_partFinishStage = 1;
            dbgPrint("[fcc] 粒子系统接入主线程, 开始分帧收尾\n");
            return;
        }
        if (!s_particleInitDone || !particles::g_particleUI) return;
        if (s_partFinishStage <= 0 || s_partFinishStage == 4)
            return;  // 4=完成态; 1/3/35/36=分帧收尾步 (35=atlas上传 36=ripple)
        if (s_partFinishStage == 1) {
            double t0 = platformGetTime();
            // 兜底应用当前图粒子设置(init线程part1经owner路由已apply过一次,
            // 此处幂等重放) — applySettingsList 内部已 setPendingKillAll=true;
            // 首次应用时清掉它 (粒子系统刚 init, 缓冲已全零/全空闲, 无旧粒子可清)
            const std::string& curPath = g_overlay.currentImage;
            auto partIt = g_overlay.imageParticles.find(curPath);
            // (#2559) 3D模型查看器不自动套用per-image粒子配置
            if (partIt != g_overlay.imageParticles.end() && !partIt->second.empty() &&
                !ImageList::isFbxFile(curPath)) {
                particles::g_particleUI->applySettingsList(partIt->second);
                particles::g_particleUI->clearPendingKillAll();
                dbgPrint("[fcc] 异步收尾: 首次应用粒子设置 slots=%zu (%.1fms, 已跳过 killAll)\n",
                         partIt->second.size(), (platformGetTime() - t0) * 1000.0);
            } else {
                dbgPrint("[fcc] 异步收尾: 无预置粒子设置 (%.1fms)\n",
                         (platformGetTime() - t0) * 1000.0);
            }
            // warmup收phys deferred账(首dispatch; dx11Compile内容寻址缓存已热,
            // 实际开销=ms级dispatch, GL版~2s驱动JIT账在DX域无对应物)
            if (particles::g_particleSystem) {
                setHitRgnDeferred(true);  // warmup锁GPU期间延迟SetWindowRgn(DWM同步卡)
                particles::g_particleSystem->warmupCompute();
                // #2159: phys账收讫 — 恢复物理dispatch(Z6c置true后此前无清除点,
                // 粒子永久静止不老化; DX warmupCompute为空实现仅编译预热)
                particles::g_particleSystem->setPhysDeferred(false);
                setHitRgnDeferred(false);
                invalidateHitRegionCache();
            }
            if (particles::g_particleSystemFS)
                particles::g_particleSystemFS->setPhysDeferred(false);  // FS系统同收
            s_partFinishStage = 3;
        } else if (s_partFinishStage == 3) {
            double t0 = platformGetTime();
            const bool wantWater = s_partWantWater.exchange(false) || hasWaterSurfaceCurves();
            if (wantWater) particles::g_particleUI->ensureWaterRippleParticle();
            if (dx11ripples::shouldRun()) dx11ripples::warmUpForFirstFrame();
            if (s_partWantPanel.exchange(false) && particles::g_particleUI &&
                !particles::g_particleUI->isUIVisible())
                particles::g_particleUI->toggleUI();

            dbgPrint("[fcc] 异步收尾完成 (%.1fms)\n", (platformGetTime() - t0) * 1000.0);
            s_partFinishStage = 35;
        } else if (s_partFinishStage == 35) {
            // 分帧摊薄收尾重活: atlas上传每帧限量64slot(原200+slot单帧~350ms
            // 主线程冻结); 剩余保留本stage下帧继续, 全部完成才进36。
            // stage35/36期间 >=4 门控跳过粒子渲染。
            double t0 = platformGetTime();
            bool more = false;
            if (particles::g_particleTextures) {
                particles::flushAtlasUploadsForFrame();  // #2654 统一入口(此路径非媒体期=64槽快传)
                more = particles::g_particleTextures->hasPendingAtlasUploads();
            }
            if (more) {
                dbgPrint("[fcc] 异步收尾3.5a: atlas分帧上传批 (%.1fms, 还有剩余)\n",
                         (platformGetTime() - t0) * 1000.0);
            } else {
                dbgPrint("[fcc] 异步收尾3.5a: atlas全量上传完成 (%.1fms)\n",
                         (platformGetTime() - t0) * 1000.0);
                s_partFinishStage = 36;
            }
        } else if (s_partFinishStage == 36) {
            double t0 = platformGetTime();
            if (particles::g_particleSystem)
                particles::g_particleSystem->ensureRippleSim();  // 幂等(ready即return)
            dbgPrint("[fcc] 异步收尾3.5b: ripple预创建 (%.1fms)\n",
                     (platformGetTime() - t0) * 1000.0);
            s_partFinishStage = 4;
            // 启动早期(异步init期间) lua 提交的注入会被 fccParticlesHotReloadImpl
            // (finishStage<4 早退) 与 reloadPrograms(!initialized_ 早退) 双重静默
            // 丢弃, 而 injectDirty 已被 shaderMgr 清除 → 注入永不生效。
            // stage=4 时就绪, 主动补跑一次全组重建 — #2233: 改 markGroupDirty
            // 后台派发(旧 reloadPrograms 主线程直跑 D3DCompile, 双实例 ShBuild
            // 锁竞争时主线程与 GL 编译互锁 = 出图后 22s 冻结根因); watcher
            // 150ms 内 pollEvents 收集 → dispatchParticles → GL 后台编译 +
            // owner adopt 标准链, sig 比对保证内容未变时零成本, 幂等安全
            {
                int marked = shaderMgr::markGroupDirty("particles");
                dbgPrint("[particles] stage36注入补跑已转后台派发 (markGroupDirty=%d)\n", marked);
            }
        }
    };

    // ---- shader 热重载组注册 (res/shaders 运行期修改 → 自动重编) ----
    // pollHotReload 在主循环每帧调用 (内部节流500ms);
    // 回调在主线程执行: DX11组直接重建; particles组主线程直跑reloadPrograms。
    {
        shaderMgr::init();
        shaderMgr::registerGroup(
            "render",
            [](void*) {
                render::dx11ReloadRenderShaders();
                dx11HoldPipelineReload();
            },
            nullptr);
        shaderMgr::registerGroup("dx11-hold", [](void*) { dx11HoldPipelineReload(); }, nullptr);
        shaderMgr::registerGroup(
            "ripples",
            [](void*) {
                // ripples 无注册回调: ensureShaders() 每帧检查 shaderMgr::version() 自动重建
            },
            nullptr);
        shaderMgr::registerGroup(
            "sky",
            [](void*) {
                // sky 无注册回调: ensureShaders() 每帧检查 shaderMgr::version() 自动重建
            },
            nullptr);
        shaderMgr::registerGroup(
            "ocean",
            [](void*) {
                // ocean 无注册回调: ensureShaders() 每帧检查 shaderMgr::version() 自动重建
            },
            nullptr);
        shaderMgr::registerGroup(
            "oceanfft",
            [](void*) {
                // #10138: FFT 波场 CS 组(cs_ocean_fft.hlsl group="oceanfft") —
                // 原先从未注册 = 该文件改动不触发热重载派发(既有bug)。
                // 重建由热重载中心后台编译+换装(同 ocean 组)。
            },
            nullptr);
        shaderMgr::registerGroup(
            "sway",
            [](void*) {
                // sway 无注册回调: ensureShaders() 每帧检查 shaderMgr::version() 自动重建
            },
            nullptr);
        shaderMgr::registerGroup(
            "ornament",
            [](void*) {
                // ornament 无注册回调: ensureShaders() 每帧检查 shaderMgr::version() 自动重建
            },
            nullptr);
        // #2228 contour 组注册 — 原先从未注册: collectLocked 查不到组 →
        // 编辑 contour shader 弹假"已重载"toast 且无任何重建(首用才主线程
        // 懒编译=卡UI)。现在接入热重载中心(bg编译+主线程换装, 见 hot_reload)
        shaderMgr::registerGroup(
            "contour",
            [](void*) {
                // 重建由热重载中心后台编译+换装(同六特效组 #10138 模式)
            },
            nullptr);
        shaderMgr::registerGroup("softbody", [](void*) { sbgpu::reloadShadersGPU(); }, nullptr);
        // particles 组: GL context 需 MakeCurrent; 局部 static 变量经 lambda
        // 桥接 (无捕获 → 可转函数指针)
        shaderMgr::registerGroup("particles", [](void*) { fccParticlesHotReloadImpl(); }, nullptr);
    }

    // #2228 运行期主线程零编译预热线: hold/flip + render全族(overlay/cursor/
    // brush/adjust/beauty) 后台编译+主线程换装 — 首用零冷编零等锁(镜像blit/
    // 粒子overlay/照片编辑器首帧即就绪)。(纯D3DCompile产blob, bg零设备调用)
    // contour 不预热线: 其init要建独立D3D设备(重操作, 与启动期JIT风暴并发
    // 不妥), 留待照片编辑首次轮廓时 kickBgInit(fitContourGpu入口自带)
    {
        dx11HoldKickBgCompile();
        render::dx11KickRenderShadersBg();
    }

    // ---- SR 超分辨率引擎 ----
    double tBackendEnd = platformGetTime();

    // ---- 插件DLL加载已提前到 settingsInit 后(见 #2269) —
    // mpv函数表发布越早, 音乐封面先行管线(build+预热+推送)越早, 出图越早。
    // 此处原 load() 调用点在 DX11后端+shader预热 之后(~0.42s), 函数表
    // ~0.5s 才就绪 — 音乐模式出图被插件加载串行拖住。
    hotreload::setParticlesLegacyFallback([] { return fccParticlesHotReloadImpl(); });
    hotreload::init();
    bootMark("hotreload::init完成(插件段终点)");  // (#2345) 打点
    // (#3088) 天空 shader 首编随源注册即刻后台派发 (旧: frame() 首跑才发现无
    // shader → 换装晚 ~0.1-0.8s, 云层就绪被其拖住; 烘焙已更早在 DX11 前由
    // kickEarlyAssets 派发, 二者本应并行而非串在 sky链激活之后)。
    if (!aq::effectsDisabled()) dx11sky::kickBgCompile();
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
    if (inputIsMusic || (!g_config.defaultResidentMode && !g_viewer.embeddedDisplay)) {
        applyResidentMode(true);  // residentMode=true = 速退关闭
    }

    // 应用持久化的滚轮模式（音乐模式强制缩放）
    if (!inputIsMusic && g_config.defaultWheelMode == 1 && g_viewer.images.size() > 1) {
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
    inputcore::init();  // (#3049) 统一事件系统: 注册env桥(input.state/inject)+设备标记

    // ---- (#3036加密体验) gate前移: 首图为全加密档 → 此刻置密码弹框状态 ----
    // (主循环首帧即渲染弹框, 不再等 Shader/解码全链走完才由 showImage gate
    // 触发); 并跳过物理Shader等待 — 无图可显示的等待无意义, shader后台继续
    // 编译, 解锁收割重调 showImage 时照常就绪。与 showImage 内 gate 幂等共存
    // (openPwdDialog 同目标重复调用不清空用户输入)。
    bool firstImageLocked = false;
    {
        std::string docPath;
        int pgKey = -1;
        splitSourcePageKey(g_viewer.images.source(g_viewer.images.currentIndex()),
                           docPath, pgKey);
        if (fcp::crypto::needsPassword(docPath)) {
            firstImageLocked = true;
            fcpui::openPwdDialog(docPath, _("打开加密的fcc文件"), 0,
                                 fcpui::PwdMode::Unlock);
            dbgPrint("[启动] 首图为加密fcc: 前移弹密码框, 跳过Shader等待\n");
        }
    }

    // ---- 加载第一张图片（预加载器可能已解码完成） ----
    double tLoadStart = platformGetTime();

    // 等待物理GPU Shader编译完成（异步线程已启动; 出图带物理效果）
    // #2233: #2217 起 initGPU 经 mainThreadPost 投递主线程执行 — 等待中
    // 必须泵 mainThreadPump 让 initGPU 真正执行, 否则主循环前泵不转 =
    // 自锁死等(实测501ms+500ms双段白等, "首图+物理1004ms"全为超时等待);
    // 且物理链已提速(precompile NORMAL优先级+提前至设备创建窗口并行),
    // 热缓存下 precompile+initGPU ≈30ms, 等待实付极小。
    // --always-clothes: 禁止超时后“继续显示首图”(那是平面图掩盖)
    {
        double tWaitStart = platformGetTime();
        const double kGpuWait = firstImageLocked ? 0.0 : (alwaysClothes() ? 5.0 : 0.5);
        while (!isSoftBodyGPUReady()) {
            fcc::mainThreadPump();  // 泵投递任务: precompile 后的 initGPU 由此执行
            MSG msg;
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                if (msg.message == WM_QUIT) break;
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            double waited = platformGetTime() - tWaitStart;
            if (waited > kGpuWait) {
                if (alwaysClothes()) {
                    dbgPrint("[启动] --always-clothes: 等待物理Shader超时(%.0fs)\n", kGpuWait);
                } else {
                    dbgPrint("[启动] 等待物理Shader超时(500ms)，继续显示首图\n");
                }
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        double tGPUReady = platformGetTime();
        dbgPrint("[启动] 等待物理Shader: %.0fms ready=%d\n", (tGPUReady - tWaitStart) * 1000,
                 (int)isSoftBodyGPUReady());
    }

    showImage(g_viewer.images.currentIndex());  // 首图从像素缓存直接上传（预加载器已并行解码）
    double tLoadEnd = platformGetTime();

    // (#3088) sky 链激活提前: 曲线随 showImage 载入即 kick 预热(旧位置在
    // prepareFirstFramePhysics 之后, 天空链被物理 prepare 串行拖后 ~0.3-0.5s)。
    // warmUp 内部全为后台派发/主线程投递(烘焙#3088已改非阻塞), 与物理/粒子并行。
    if (g_viewer.dimsLoaded && !g_viewer.isVideo && !g_viewer.isAnimatedGif &&
        !g_viewer.isMusic && (hasSkySurfaceCurves() || weather::params().oceanEnabled))
        fcc::threads::spawn("dx11/sky-warmup", [] { dx11sky::warmUpForFirstFrame(); });   // #3115 命名注册（退出屏障有界回收）
    // (#3088) 泵一次: 烘焙上传/shader换装/RT投递不必等物理 prepare 阻塞结束
    fcc::mainThreadPump();

    // 先写入合法 currentTime，再 kick 物理 rebuild（与后续壁纸适应/粒子init并行）
    g_viewer.startTime = platformGetTime();
    g_viewer.currentTime = g_viewer.startTime;
    const bool canPrepPhys =
        g_viewer.dimsLoaded && !g_viewer.isVideo && !g_viewer.isAnimatedGif && !g_viewer.isMusic;
    if (alwaysClothes() && !canPrepPhys) {
        cliPrint(_("错误: --always-clothes 当前项无法做全图布料\n"));
        stopPreloader();
        fccForceExitNow(1);
    }
    if (canPrepPhys) kickFirstFramePhysics();

#ifdef _WIN32
    // 首图尺寸已就绪后再做一次全屏适应（启动早期 naturalW 可能为 0）
    if (desktopWallpaperIsActive()) desktopWallpaperApplyWindow();
#endif

    // 粒子: 仅异步 kick，绝不阻塞 Present / prepare
    // 粒子: 仅异步 kick，绝不阻塞 Present / prepare
    {
        bool needParticles = openParticle;
        if (!needParticles && g_viewer.dimsLoaded) {
            auto partIt = g_overlay.imageParticles.find(g_overlay.currentImage);
            needParticles = partIt != g_overlay.imageParticles.end() && !partIt->second.empty();
        }
        if (!needParticles && g_viewer.dimsLoaded && hasWaterSurfaceCurves()) needParticles = true;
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
        if (g_dx11.context) g_dx11.context->Flush();
        // DX 水波资源可与粒子并行预热 (不依赖粒子 GL 就绪; 用保守半径)
        if (hasWaterSurfaceCurves() || hasGroundSurfaceCurves()) dx11ripples::warmUpForFirstFrame();
        // 树林/草地摆动 shader 预热 (首帧 Present 前, 避免出图后编译卡顿)
        if (hasWindSwayCurves())
            dx11sway::shouldRun();  // 触发 ensureShaders 编译路径 (frame 内惰性编译)
        // 动态天空/体积云 + 海洋水体 shader 预热
        // (#3088) sky warmUp 已提前至 showImage 之后(曲线载入即 kick, 不再等本块
        // 的物理 prepare); 烘焙/shader首编更早在 DX11 初始化前 kickEarlyAssets。
        if (hasWaterSurfaceCurves() && weather::params().oceanEnabled)
            dx11ocean::warmUpForFirstFrame();
        // 挂饰摆动 shader 预热 (同样首帧前编译; 无独立预热入口,
        //         shouldRun 仅做曲线检查, 惰性编译由 frame() 首帧完成)
        // hold 帧已覆盖切换空洞; suppress 会让新纹理+旧 deform 短暂错配
        if (!g_config.clothEnabled && !alwaysClothes()) suppressTextureRebuildFrames(4);
    }

    double tTotalEnd = platformGetTime();
    dbgPrint("[启动] 窗口: %.0fms  DX11: %.0fms  ImGui+后端: %.0fms  插件+SR: "
             "%.0fms  首图+物理: %.0fms  总计: %.0fms\n",
             (tDx11Start - tWin32Start) * 1000, (tDx11End - tDx11Start) * 1000,
             (tBackendEnd - tDx11End) * 1000, (tPluginEnd - tPluginStart) * 1000,
             (tTotalEnd - tLoadStart) * 1000, (tTotalEnd - tStart) * 1000);

    if (!g_viewer.dimsLoaded && g_viewer.pendingImagePath.empty() && !g_viewer.isVideo &&
        !g_viewer.isAnimatedGif && !g_viewer.isMusic && !g_viewer.pendingGifLoad &&
        !g_viewer.pendingWebpLoad && !g_viewer.pendingCursorLoad && !g_viewer.pendingFcpLoad &&
        !g_viewer.pendingWebmLoad && !g_viewer.pendingFbxLoad &&
        !fcpui::pwdDialogActive()) {  // (#3038) 加密档待密码输入: 弹框中不得退出(解锁后自愈)
        dbgPrint("错误: 加载首张图片失败: %s\n", g_viewer.currentSource.c_str());
        stopPreloader();
        fccForceExitNow(1);
    }

    // startTime 已在 prepare 前设置
    if (!inputIsMusic) g_viewer.showInfoBar();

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
            fcc::threads::spawn("win/assoc", [fccExe, doAuto, mpvOk]() {
                SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
                cleanupLegacyAssociations();
                if (doAuto) ensureFileAssociations(fccExe, mpvOk);
            });   // #3115: 命名注册（注册表IO，退出屏障兜底回收）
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
    double tPump = 0, tInput = 0, tCursor = 0, tPre = 0, tPending = 0, tNav = 0, tDxBegin = 0;

    // 自适应物理步数：根据上一帧总耗时动态限制物理步数
    // 防止GPU管线饱和 → D3D11内部同步阻塞CPU → 死亡螺旋
    static double s_prevFrameTotal = 0;   // 上一帧总耗时（秒）
    static int s_physStepsThisFrame = 3;  // 本帧允许的物理步数
    // 首帧标志: 主循环前已等待物理就绪+预模拟, 首帧直接渲染布料形变,
    // 仅需修正 frameDt 避免首帧跳过物理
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
        sf.AddrPC.Offset = ctxCopy.Rip;
        sf.AddrStack.Offset = ctxCopy.Rsp;
        sf.AddrFrame.Offset = ctxCopy.Rbp;
#else
        sf.AddrPC.Offset = ctxCopy.Eip;
        sf.AddrStack.Offset = ctxCopy.Esp;
        sf.AddrFrame.Offset = ctxCopy.Ebp;
#endif
        char symBuf[sizeof(SYMBOL_INFOW) + 256 * sizeof(wchar_t)];
        SYMBOL_INFOW* sym = (SYMBOL_INFOW*)symBuf;
        sym->SizeOfStruct = sizeof(SYMBOL_INFOW);
        sym->MaxNameLen = 256;
        DWORD64 disp = 0;
        DWORD64 excModBase = SymGetModuleBase64(hProc, sf.AddrPC.Offset);
        cliPrint("[fcc][SEH #%d STACK] ---- modBase=%llX\n", sehNum,
                 (unsigned long long)excModBase);
        // 直接解析异常地址的符号
        if (SymFromAddrW(hProc, sf.AddrPC.Offset, &disp, sym)) {
            char narrow[256];
            int len = WideCharToMultiByte(CP_UTF8, 0, sym->Name, (int)sym->NameLen, narrow, 256,
                                          nullptr, nullptr);
            narrow[len < 0 ? 0 : len] = 0;
            DWORD lineDisp = 0;
            IMAGEHLP_LINEW64 line{};
            line.SizeOfStruct = sizeof(IMAGEHLP_LINEW64);
            BOOL gotLine = SymGetLineFromAddrW64(hProc, sf.AddrPC.Offset, (PDWORD)&lineDisp, &line);
            if (gotLine)
                cliPrint("  EXC %p %s  %s:%d\n", (void*)sf.AddrPC.Offset, narrow, line.FileName,
                         (int)line.LineNumber);
            else
                cliPrint("  EXC %p %s\n", (void*)sf.AddrPC.Offset, narrow);
        } else {
            DWORD le = GetLastError();
            cliPrint("  EXC %p (no sym) err=%lu\n", (void*)sf.AddrPC.Offset, le);
        }
        for (int i = 0; i < 12; ++i) {
            BOOL ok = StackWalk64(g_machineType, hProc, hThr, &sf, &ctxCopy, nullptr,
                                  SymFunctionTableAccess64, SymGetModuleBase64, nullptr);
            if (!ok) {
                DWORD le = GetLastError();
                cliPrint("  #%d StackWalk64 FAIL err=%lu rip=%p rsp=%p\n", i, le,
                         (void*)sf.AddrPC.Offset, (void*)sf.AddrStack.Offset);
                break;
            }
            DWORD lineDisp = 0;
            IMAGEHLP_LINEW64 line{};
            line.SizeOfStruct = sizeof(IMAGEHLP_LINEW64);
            bool gotLine =
                (SymGetLineFromAddrW64(hProc, sf.AddrPC.Offset, (PDWORD)&lineDisp, &line) == TRUE);
            DWORD64 modBase = SymGetModuleBase64(hProc, sf.AddrPC.Offset);
            DWORD64 rva =
                (modBase && sf.AddrPC.Offset >= modBase) ? (sf.AddrPC.Offset - modBase) : 0;
            if (SymFromAddrW(hProc, sf.AddrPC.Offset, &disp, sym)) {
                char narrow[256];
                int len = WideCharToMultiByte(CP_UTF8, 0, sym->Name, (int)sym->NameLen, narrow, 256,
                                              nullptr, nullptr);
                narrow[len < 0 ? 0 : len] = 0;
                if (gotLine)
                    dbgPrint("  #%d %p %s  %s:%d\n", i, (void*)sf.AddrPC.Offset, narrow,
                             line.FileName, (int)line.LineNumber);
                else
                    dbgPrint("  #%d %p %s rva=%llX\n", i, (void*)sf.AddrPC.Offset, narrow,
                             (unsigned long long)rva);
            } else {
                // (#15136) 无符号帧打印模块名+基址偏移(no sym时dbgHelp拿不到模块名)
                wchar_t modPath[MAX_PATH] = L"";
                if (modBase && GetModuleFileNameW((HMODULE)modBase, modPath, MAX_PATH) > 0) {
                    char mp[MAX_PATH];
                    int ml = WideCharToMultiByte(CP_UTF8, 0, modPath, -1, mp, MAX_PATH, nullptr, nullptr);
                    mp[ml < 0 ? 0 : ml] = 0;
                    const char* base = mp + strlen(mp);
                    while (base > mp && base[-1] != '\\' && base[-1] != '/') base--;
                    dbgPrint("  #%d %p mod=%s rva=%llX\n", i, (void*)sf.AddrPC.Offset,
                             base, (unsigned long long)rva);
                } else {
                    dbgPrint("  #%d %p rva=%llX (no sym)\n", i, (void*)sf.AddrPC.Offset,
                             (unsigned long long)rva);
                }
            }
        }
        dbgPrint("[fcc][SEH #%d STACK] ----\n", sehNum);
    };

    _set_se_translator([](unsigned int code, _EXCEPTION_POINTERS* ep) {
        const char* name = "未知SEH";
        switch (code) {
        case EXCEPTION_ACCESS_VIOLATION:
            name = "ACCESS_VIOLATION";
            break;
        case EXCEPTION_ARRAY_BOUNDS_EXCEEDED:
            name = "ARRAY_BOUNDS";
            break;
        case EXCEPTION_DATATYPE_MISALIGNMENT:
            name = "MISALIGNMENT";
            break;
        case EXCEPTION_ILLEGAL_INSTRUCTION:
            name = "ILLEGAL_INSTR";
            break;
        case EXCEPTION_INT_DIVIDE_BY_ZERO:
            name = "DIV_BY_ZERO";
            break;
        case EXCEPTION_PRIV_INSTRUCTION:
            name = "PRIV_INSTR";
            break;
        case EXCEPTION_STACK_OVERFLOW:
            name = "STACK_OVERFLOW";
            break;
        case EXCEPTION_FLT_DIVIDE_BY_ZERO:
            name = "FLT_DIV_ZERO";
            break;
        case EXCEPTION_FLT_INVALID_OPERATION:
            name = "FLT_INVALID";
            break;
        default:
            break;
        }
        void* addr = ep && ep->ExceptionRecord ? ep->ExceptionRecord->ExceptionAddress : nullptr;
        ULONG_PTR info0 = ep && ep->ExceptionRecord && ep->ExceptionRecord->NumberParameters >= 1
                              ? ep->ExceptionRecord->ExceptionInformation[0]
                              : 0;
        ULONG_PTR info1 = ep && ep->ExceptionRecord && ep->ExceptionRecord->NumberParameters >= 2
                              ? ep->ExceptionRecord->ExceptionInformation[1]
                              : 0;
        int n = g_sehCount.fetch_add(1) + 1;
        dbgPrint("[fcc][SEH #%d] %s code=0x%08X at %p rw=%llu faultAddr=0x%llX stage=%s\n", n, name,
                 code, addr, (unsigned long long)info0, (unsigned long long)info1,
                 g_curStageStr.c_str());
        cliPrint("[fcc][SEH #%d] %s at %p rw=%llu faultAddr=0x%llX stage=%s\n", n, name, addr,
                 (unsigned long long)info0, (unsigned long long)info1, g_curStageStr.c_str());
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
        s_wdMainSlot =
            watchdog::registerThread("main", "main/frame-loop", watchdog::kMainThreadTimeoutMs);
        watchdog::setMainThreadSlot(s_wdMainSlot);
        watchdog::setCurrentFileHook(wdCurrentFile);
        watchdog::setRestartHook(wdRestartWithFile);
        watchdog::setForceExitHook(wdForceExitNow);
        watchdog::setPopupAvoidRectHook(wdAvoidImageRect);
        watchdog::start();
    }

    // --exit-sec: N秒后自动退出（调试用）
    static double s_exitSecStart = 0;
    // #2228 主线程运行期禁同步编译闸: 此后 dx11CompileShaderEx 对主线程
    // cache-miss 立即失败(不等ShBuild锁不编译) — 编译一律后台, UI/图片
    // 显示交互永不因shader编译卡死; 启动期(上方init)保持原同步行为
    dx11MarkFrameLoopLive();
    while (running) {
        double frameStart = platformGetTime();
        // (#3082) 帧墙钟锚点: 开图冷启动期特效首draw的PSO/JIT与GPU积压
        // 探针回读在同帧堆叠→SLOW 50-60ms(前台卡顿)。供sky/粒子冷启动
        // 闸查询"本帧已耗墙钟", 帧首即设, 后段超22ms则顺延首批draw。
        dx11SetFrameWallStart(frameStart);
        g_frameNo++;                   // 主循环帧号(文件级定义见上方)
        // (#15140) 主循环迭代率喂入(每迭代, 含编辑器静止跳帧/看图休眠迭代)
        // — loopFps 口径从"渲染帧率"改为"主循环吞吐"(信息栏/日志/诊断同源)
        dx11LoopIterationTick();
        watchdog::beat(s_wdMainSlot);  // #9707 心跳(relaxed原子, 零成本)
        // (#2354) FCC_DBG_SKIP 调试跳段位掩码(仅诊断, 默认0=零行为变化; 120帧
        // 重读): 1=跳sky帧 2=跳ripples 4=跳sway 8=跳softbody step 16=跳ocean帧
        // — Intel单overlay地板22ms代码级二分定位用(三GPU对照实锤驱动特有)
        static unsigned s_dbgSkipBits = 0;
        static int s_dbgSkipFrame = -999999;
        if (g_frameNo - s_dbgSkipFrame >= 120) {
            s_dbgSkipFrame = g_frameNo;
            const char* e = fcc::envGet("FCC_DBG_SKIP");
            s_dbgSkipBits = e && *e ? (unsigned)strtoul(e, nullptr, 0) : 0;
        }
        const unsigned dbgSkip = s_dbgSkipBits;
        // --test-crash: 主循环触发点（每帧计数, 180帧≈3秒后强制崩溃）
        crashrep::testCrashMainTick();
        // %TEMP% 日志总量预算(500MB)定期清理(风主令#11045; 内部60s节流,
        // 与日志开关无关 — 旧会话/插件日志也要清理)
        logHousekeepingTick();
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
            // (#2654诊断) FCC_STALL_SNAP_MS env覆盖快照阈值(默认2000): 启动波
            // 100ms级尖峰也抓全线程RIP现场+打印上一帧段归属, 数据锁定阻塞源
            static double s_snapMs = [] {
                const char* e = fcc::envGet("FCC_STALL_SNAP_MS");
                return e ? atof(e) : 2000.0;
            }();
            if (s_lastFrameStart > 0) {
                double dtMs = (frameStart - s_lastFrameStart) * 1000.0;
                if (dtMs > 30.0) {
                    extern const char* g_uiStage;
                    dbgPrint("[帧间隔] dt=%.1fms stage=%s ui=%s prev(pre=%.1f pump=%.1f nav=%.1f "
                             "ui=%.1f hit=%.1f vid=%.1f plug=%.1f phys=%.1f mesh=%.1f part=%.1f "
                             "3d=%.1f pres=%.1f dxb=%.1f)\n",
                             dtMs, g_curStageStr.c_str(), g_uiStage,
                             tPre * 1000.0, tPump * 1000.0, tNav * 1000.0, tUI * 1000.0,
                             tHit * 1000.0, tVideo * 1000.0, tPlugin * 1000.0, tPhysics * 1000.0,
                             tMesh * 1000.0, tPart * 1000.0, t3D * 1000.0, tPresent * 1000.0,
                             tDxBegin * 1000.0);
                    if (dtMs > s_snapMs)
                        dumpStallThreadSnapshot(dtMs, s_snapMs < 1000.0);
                }
            }
            s_lastFrameStart = frameStart;
        }

        tPlugin = tPhysics = t3D = tPresent = tVideo = tUI = tHit = 0;
        tMesh = tPart = tImGui = 0;
        tPump = tInput = tCursor = tPre = tPending = tNav = tDxBegin = 0;

        // (#2557) DX域窗口阶段已随dx11Init结束; 无特效图不kick粒子init时
        // 该事件无人标记 → glStormActive恒真 → SetWindowRgn被永久跳过。
        {
            static bool s_winPhaseMarked = false;
            if (!s_winPhaseMarked) {
                s_winPhaseMarked = true;
                glWindowPhaseMarkDone();
            }
        }

        // 主线程任务泵 — 每帧顶部无条件执行(mainThreadSync等待者在此
        // 完成; 配套lua renderDrawCallback try_lock_for防互等死锁, 详见
        // main_dispatch.h)。必须在消息泵/插件/渲染等一切可能阻塞的阶段之前。
        fcc::mainThreadPump();
        g_overlay.pumpSidecarAsync();  // (#2345) 后台解析的sidecar结果在主线程落地

        // 引擎世界树步进(refine-plan P0): deferred应用→tick遍历→deferred应用。
        // dt 首帧 0; 异常不逃逸主循环(节点脚本回调异常仅记日志)。
        {
            static double s_engLastT = frameStart;
            float engDt = (float)(frameStart - s_engLastT);
            s_engLastT = frameStart;
            if (engDt < 0 || engDt > 10.f) engDt = 0.f;   // 时钟回拨/挂起保护
            try {
                engine::WorldTree::get().stepFrame(engDt, (int64_t)g_frameNo);
            } catch (const std::exception& e) {
                dbgPrint("engine stepFrame exc: %s\n", e.what());
            } catch (...) {
                dbgPrint("engine stepFrame unknown exc\n");
            }
        }

        // (#2354/#2361) gpuDbg 帧界+收割: 关上一帧 DISJOINT 窗, 收割最老
        // 已完成 entry (非阻塞) — 必须在本帧任何 gpuDbgBegin 之前
        gpuDbgPoll();

        // #2012变体补复活帧检查点(deadline到期restore, 零开销轮询) —
        // owner=主线程(DX域), 与粒子owner任务同泵次序消费; GL worker帧循环
        // 移植DX时此调用丢失(64c56ed88), 扩展变体注册晚于part1-apply时
        // variantDomainCount=0早退无发射器且永不重建(#2365)
        particles::varRevivePollStep();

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
            // (#2560) WARP先行图持有期(接管前) — 主循环泵也须把鼠标/键盘喂给
            // warpboot轻量交互: #2345该设施只挂在dx11WaitDevice泵上, 设备就绪后
            // 那个泵就退出了, 而先行图此时仍在屏上(xin实测先行~0.5s上屏, 主循环
            // 起来时无接管), 期间拖动/滚轮/按键全丢=风主反馈"完全无效"。
            // 返回true=已消费不再dispatch(防ImGui/键位二次处理跳变)。
            if (warpboot::holdsPresentation() && warpboot::pumpMessage(&msg))
                continue;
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
        // (#2573自锁根修) 安装向导勾选了清理→先关D3D设备再清(设备在世时
        // 驱动持有本映像名DXCache条目, 直接删必失败); 非向导场景秒回
        if (g_viewer.shouldExit) {
            selfinst::flushGpuCacheCleanOnExit();
            fccForceExitNow(0, 200);
        }

        double curTime = platformGetTime();

        // (#3049) 统一事件系统帧驱动: 电平对账(消息丢失兜底, 单向补抬起沿) →
        // frameBegin(待处理边沿转入本帧快照 + 点击/双击/长按/拖动/键敲击等手势
        // 判定 + 订阅分发)。之后整帧内 inputcore:: 查询恒一致。
        inputcore::reconcileMouseLevels(curTime);
        inputcore::frameBegin(curTime);

        // WM_POINTER手势帧驱动: 延迟按钮释放(tap点击边沿)/长按计时
        ptrinput::frameTick(curTime);

        // (#2703统一采样) 统一鼠标采样/平滑 — 固定频率(mouseFps,默认90Hz,
        // 每步直接GetCursorPos=真采样率)帧率无关推进。必须在 processWin32Input
        // (trackCursor) 之前: trackCursor 消费统一采样点(不再独立GetCursorPos),
        // 拖动offset/区域判定/水波轨迹/粒子交互/lastMouseX 全部同源同时刻。
        // (#3049) 光标真值由 mousesample 每个固定步喂入 input_core(同频同源),
        // 此处不再 pollCursor 重复采样。
        mousesample::update(curTime);

        // 更新窗口交互区域(在processWin32Input之前,确保WindowFromPoint使用当前区域)
        double _tHitStart = platformGetTime();
        updateWindowHitRegion();
        tHit = platformGetTime() - _tHitStart;

        Win32InputBreakdown inputBreak;
        processWin32Input(curTime, &inputBreak);
        tInput = inputBreak.kbMouseSec;
        tCursor = inputBreak.cursorSec;
        // Esc/菜单退出：绝不能再跑本帧物理/视频/Present（可卡数秒）
        // 此处退出由 g_fccPreExitHook 统一排水(fccForceExitNow内)
        // (#2573自锁根修) 安装向导勾选了清理→先关D3D设备再清(设备在世时
        // 驱动持有本映像名DXCache条目, 直接删必失败); 非向导场景秒回
        if (g_viewer.shouldExit) {
            selfinst::flushGpuCacheCleanOnExit();
            fccForceExitNow(0, 200);
        }

        // ── 剩余帧逻辑 (粒子/导航/渲染/物理/Present) ──
        try {
            g_curStageStr = "pre";
            double _tPreStart = platformGetTime();
            // pre阶段子段计时(SLOW定位)
            double _tSeg = platformGetTime();
            auto preSeg = [&](const char* tag) {
                double n = platformGetTime();
                if (n - _tSeg > 0.1)  // >100ms (platformGetTime单位=秒)
                    dbgPrint("[帧时序诊断] pre.%s %.0fms\n", tag, (n - _tSeg) * 1000.0);
                _tSeg = n;
            };
            // 目录列表后台排序完成：按路径保持当前项并刷新胶片条等
            if (g_viewer.images.pollAsyncSort()) {
                g_viewer.needsUpdate = true;
                // 关键: 异步扫描刚发现新文件 (如启动时只传入 A.jpg, 扫描后才发现 B.jpg).
                // showImage(A) 在扫描完成前执行, 当时列表只有 A, 无法预加载 B.
                // 这里列表刚更新, 立即预加载当前图的邻居 → 用户切到 B 时命中缓存秒切.
                // (#2606#12285) dynPreloadCount(): 随启动内存预算伸缩, 钳[2,32]
                auto preload = g_viewer.images.preloadOrder(dynPreloadCount());
                for (int pidx : preload)
                    enqueuePreload(g_viewer.images.source(pidx));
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
            // (#2550) fbx查看器豁免 — 查看器粒子化渲染是显示本体(非特效
            // 装饰): fx=0时泵被拦 → s_partFinishStage 恒0 → 
            // particlesReadyFlag()=false → 粒子块门死锁 → 查看器粒子永
            // 不出场(3D黑屏, yun UHD630 fx=0直启glb实测stage=0恒定)。
            // 与粒子块门/清场块(#2550)同款豁免。
            if ((!aq::effectsDisabled() || g_viewer.fbxPlayer.isLoaded() ||
                 g_viewer.pendingFbxLoad) &&
                !g_viewer.isVideo && !g_viewer.isAnimatedGif)
                pumpParticleAsync();
            preSeg("pumpParticleAsync");
            // #2233 grid分帧换装统一推进点(原dx11ocean::frame()内): 每帧恰好
            // 一次(主循环全帧覆盖, 含泵帧) — blob在帧顶mainThreadPump就绪后,
            // step1(VS+IL ~110ms Create)落进不Present的泵帧, 出图帧免这笔;
            // 无blob/已完成时零成本早退; 主线程且泵帧无Present=#2228铁律更稳
            dx11oceangrid::adoptGridStep();
            preSeg("gridAdoptStep");
            g_curStageStr = "pre2";

            // 延迟视频初始化（等待MPV插件异步加载完成）
            tryCompletePendingVideo();
            preSeg("tryCompletePendingVideo");
            // mpv就绪后重试挂起的fcp音频自动播放(首图秒开时序)
            imageOpsPollFcpAudio();
            preSeg("imageOpsPollFcpAudio");

            // MPV加载状态检测：MPV失败时自动取消视频/音乐关联
            static int s_mpvAssocState = 0;  // 0=未检测, 1=可用, 2=失败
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
                if (g_viewer.embeddedDisplay && !isAssocPromptOpen()) checkAssocPromptOnStartup();
                if (plugins().hasCustomFormats()) {
                    auto registeredExts = plugins().registeredExtensions();  // 锁内快照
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
                static int s_pluginErrPrinted = 0;  // 只打印前5次(避免刷屏)
                try {
                    plugins().update(curTime);
                } catch (const std::exception& e) {
                    if (s_pluginErrPrinted < 5) {
                        s_pluginErrPrinted++;
                        dbgPrint("[fcc#7433] plugin.update异常#%d: %s\n", s_pluginErrPrinted,
                                 e.what());
                    }
                    throw;  // 继续抛给外层统一处理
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
                        dbgPrint("[fcc#1626] airwave.update异常#%d: %s\n", s_airwaveErrPrinted,
                                 e.what());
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
                // (#2351) 分块上传在飞=正常等待(不触发同步兜底, 防止误判失败)
                if (curTime - g_viewer.pendingImageStartTime > 2.0 &&
                    (!quickDecodeInFlight(g_viewer.pendingImagePath) ||
                     quickDecodeStale(g_viewer.pendingImagePath, 8.0)) &&
                    (!chunkedUploadInFlight(g_viewer.pendingImagePath) ||
                     uploadJobStalled(g_viewer.pendingImagePath, 3.0))) {
                    dbgPrint("[异步] 挂起加载超时2s, 同步兜底解码: %s\n",
                             g_viewer.pendingImagePath.c_str());
                    // #2567: 兜底解码与上传路径同口径 — (#2678实测xin再收紧)
                    // uploadCapDim(4096)口径7008x4672 WIC解码实测1.66s主线程
                    // 巨慢帧(编辑器退出重载ui=1660ms铁证) → 兜底改用
                    // displayQuickDim()(屏幕短边×0.8≈1728, DCT 1/4档~300ms)
                    // 先行出图, 清晰度由缓存命中/hi-res升级补齐。
                    // embedded:/decodeFileQuick不支持, 保持全尺寸口径
                    bool _embFallback = g_viewer.pendingImagePath.rfind(
                                            "embedded:/", 0) == 0;
                    TexCacheEntry tex2 = loadTextureSync(
                        g_viewer.pendingImagePath,
                        _embFallback ? 0 : displayQuickDim());
                    if (tex2.id ||
                        chunkedUploadInFlight(g_viewer.pendingImagePath)) {
                        // 兜底成功: 像素已入缓存; 大图(>4MB)分块上传在飞时
                        // tex2.id=0, 由下帧 loadTexture 续传完成, 不算失败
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
                TexCacheEntry tex = loadTexture(g_viewer.pendingImagePath);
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
                    // (#2345) WARP先行期用户拖动/缩放/旋转注入 — 本帧渲染即含用户
                    // 几何, 与屏幕WARP最终视觉一致(NV接管root切换零跳变); 幂等仅首次
                    {
                        float ox = 0, oy = 0, sc = 1, rot = 0;
                        if (warpboot::consumeInteraction(&ox, &oy, &sc, &rot)) {
                            g_viewer.offsetX += ox;
                            g_viewer.offsetY += oy;
                            g_viewer.targetOffsetX = g_viewer.offsetX;
                            g_viewer.targetOffsetY = g_viewer.offsetY;
                            g_viewer.scale *= sc;
                            if (fabsf(rot) > 1e-4f) {
                                g_viewer.rotation =
                                    ((int)roundf(g_viewer.rotation + rot) % 360 + 360) % 360;
                                g_viewer.rotAnimTarget = (float)g_viewer.rotation;  // 立即到位无动画
                                g_viewer.rotAnimating = false;
                            }
                            g_viewer.needsUpdate = true;  // MVP/几何缓存失效
                            dbgPrint("[warpboot] 交互注入viewer: offset(%.0f,%.0f) "
                                     "scale×%.2f rot=%.0f°\n",
                                     ox, oy, sc, rot);
                        }
                    }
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
                    if (tex.origW > 0 && tex.origH > 0 && tex.origW <= 8 && tex.origH <= 8) {
                        static int s_deadImgHop = 0;
                        static double s_deadHopLastT = -100.0;
                        if (g_viewer.currentTime - s_deadHopLastT > 3.0) s_deadImgHop = 0;
                        s_deadHopLastT = g_viewer.currentTime;
                        g_viewer.images.entry(idx).loadFailed = true;
                        dbgPrint("[异步] 死小图(%dx%d)标记loadFailed: %s\n", tex.origW, tex.origH,
                                 g_viewer.currentSource.c_str());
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
                    if (tex.downsampled && (tex.origW > tex.w || tex.origH > tex.h)) {
                        enqueueHiResUpgrade(g_viewer.currentSource);
                    }
                    // displayMode 尺寸调整（与 showImage 中 skipVideoInit 后的逻辑一致）
                    if (g_viewer.displayMode == 1) {
                        float fbw, fbh;
                        g_viewer.computeFullscreenSize(fbw, fbh);
                        if (fbw > 0) {
                            g_viewer.baseW = fbw;
                            g_viewer.baseH = fbh;
                        }
                        g_viewer.scale = 1.0f;
                        g_viewer.targetScale = 1.0f;
                    } else if (g_viewer.displayMode == 2) {
                        float ow, oh;
                        g_viewer.computeOriginalSize(ow, oh);
                        if (ow > 0) {
                            g_viewer.baseW = ow;
                            g_viewer.baseH = oh;
                        }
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
                // (#2351 图片交互优先) 拖动/缩放/旋转期间闭闸：Intel 驱动队列归渲染
                // 独占，worker 的大纹理 DMA 排到松手后进行；消费/收养始终 µs 级每帧执行。
                setUploadWorkerGate(g_viewer.isDragging || g_viewer.zoomAnimating ||
                                    g_viewer.rotAnimating);
                pollChunkedTextureUploads();
                pollHiResUpgrade();
                tPending += platformGetTime() - _tHiResStart;
            }

            // GIF 异步加载完成检查
            if (g_viewer.pendingGifLoad && !g_viewer.gifPlayer.isLoading()) {
                g_viewer.pendingGifLoad = false;
                // 迟到结果防御 — 加载期间已切到别的文件，丢弃
                if (g_viewer.pendingGifPath != g_viewer.currentSource) {
                    dbgPrint("[显示图片] GIF 迟到结果丢弃: pending=%s cur=%s\n",
                             g_viewer.pendingGifPath.c_str(), g_viewer.currentSource.c_str());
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
                             g_viewer.pendingWebpPath.c_str(), g_viewer.currentSource.c_str());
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
                    // texture_cache.h 已声明; 本图=用户指向目标 → 交互优先解码
                    enqueueQuickDecode(savedSrc, 2048, true);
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
                        dx11UpdateTexture((unsigned int)(intptr_t)g_viewer.textureId, rgba, gifW,
                                          gifH);
                        g_viewer.needsUpdate = true;
                    }
                }
            }

            // (#3042 S3) SVG SMIL/CSS 动画看图播放: 文档时钟推进(dt 同 GIF 口径)。
            // active=矢量 overlay 解析发现轨道(drawViewerVectorOverlay 置位);
            // needsUpdate 逐帧=连续渲染(矢量RT按内容签名逐帧重建=动画显示)。
            // 编辑模式有独立播放时钟(editorSvgAnimTick), 看图时钟不推进。
            if (!editor::isEditorActive() && svganim::active()) {
                double dtSvg = curTime - g_viewer.currentTime;
                svganim::advanceClock(dtSvg);
                g_viewer.needsUpdate = true;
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
                        dx11UpdateTexture((unsigned int)(intptr_t)g_viewer.textureId, rgba, wpW,
                                          wpH);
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
                             g_viewer.pendingCursorPath.c_str(), g_viewer.currentSource.c_str());
                    g_viewer.pendingCursorPath.clear();
                } else if (g_viewer.cursorPlayer.isLoaded()) {
                    const uint8_t* rgba = g_viewer.cursorPlayer.getFrameRGBA();
                    int cW = g_viewer.cursorPlayer.getWidth();
                    int cH = g_viewer.cursorPlayer.getHeight();
                    if (rgba && cW > 0 && cH > 0) {
                        // 只销毁动画独占纹理
                        if (g_viewer.textureId && g_viewer.textureIsAnimOwned) {
                            dx11DestroyTexture((unsigned int)(intptr_t)g_viewer.textureId);
                        }
                        unsigned int tex = dx11CreateTexture(rgba, cW, cH);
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
                        dx11UpdateTexture((unsigned int)(intptr_t)g_viewer.textureId, rgba, cW, cH);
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
                             g_viewer.pendingFcpPath.c_str(), g_viewer.currentSource.c_str());
                    g_viewer.pendingFcpPath.clear();
                } else if (g_viewer.fcpPlayer.isLoaded() && g_viewer.fcpPlayer.isAnimated()) {
                    const uint8_t* rgba = g_viewer.fcpPlayer.getFrameRGBA();
                    int fpW = g_viewer.fcpPlayer.getWidth();
                    int fpH = g_viewer.fcpPlayer.getHeight();
                    if (rgba && fpW > 0 && fpH > 0) {
                        // 只销毁动画独占纹理
                        if (g_viewer.textureId && g_viewer.textureIsAnimOwned) {
                            dx11DestroyTexture((unsigned int)(intptr_t)g_viewer.textureId);
                        }
                        unsigned int tex = dx11CreateTexture(rgba, fpW, fpH);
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
                                         g_viewer.fcpPlayer.isProgressiveLoading() ? "是"
                                                                                   : "否(缓存)");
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
                    // texture_cache.h 已声明; 本图=用户指向目标 → 交互优先解码
                    enqueueQuickDecode(savedSrc, 2048, true);
                }
            }

            // FCP 动画帧更新 (编辑器激活时暂停 — 编辑器接管渲染)
            // 需anim-owned保护(视频接管后禁止偷换视频纹理)
            // 显示帧跟踪 — 面板seek/stepFrame(暂停态)也触发纹理重传
            if (g_viewer.fcpPlayer.isLoaded() && g_viewer.fcpPlayer.isAnimated() &&
                !editor::isEditorActive() && g_viewer.textureIsAnimOwned && g_viewer.textureId) {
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
                        dx11UpdateTexture((unsigned int)(intptr_t)g_viewer.textureId, rgba, fpW,
                                          fpH);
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
                             g_viewer.pendingWebmPath.c_str(), g_viewer.currentSource.c_str());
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
                        dx11UpdateTexture((unsigned int)(intptr_t)g_viewer.textureId, rgba, wmW,
                                          wmH);
                        g_viewer.needsUpdate = true;
                    }
                }
            }

            // FBX 3D 模型异步加载完成检查
            // #2343 粒子系统架构重构: 模型显示=粒子系统静态mesh域注入
            // (register_type+mesh/贴图+钉住粒子), 查看器视图=黑底图(1x1)当图片,
            // 模型粒子层由粒子RT直通叠加 — 原gpuscene直渲/adopt管线已删除。
            // #2343根修: 注入完成后的黑底纹理挂载(textureId唯一消费者) — 两处
            // update()调用点必须消费返回值: 粒子路由已就绪时inject在update(0)内
            // 联调完成并返回true, 丢弃该值=textureId永不挂载→display-gate死锁
            // (fish1热缓存黑屏/卡死根因)。
            auto mountFbxBg = []() {
                unsigned bt = g_viewer.fbxPlayer.backgroundTexId();
                if (!bt) return;
                int fbW = g_viewer.fbxPlayer.getWidth();
                int fbH = g_viewer.fbxPlayer.getHeight();
                // 只销毁动画独占纹理(黑底纹理归player, 双销毁防护)
                if (g_viewer.textureId && g_viewer.textureIsAnimOwned)
                    dx11DestroyTexture((unsigned int)(intptr_t)g_viewer.textureId);
                g_viewer.textureId = (ImTextureID)(intptr_t)bt;
                g_viewer.textureIsAnimOwned = false;
                g_viewer.currentTexW = fbW;
                g_viewer.currentTexH = fbH;
                int idx = g_viewer.images.currentIndex();
                g_viewer.images.setDimensions(idx, fbW, fbH);
                g_viewer.calcBaseSize(fbW, fbH);
                g_viewer.dimsLoaded = true;
                g_viewer.imageDownsampled = false;
                g_viewer.needsUpdate = true;
                // 布gate破环(与普通图showImage路径同构, 幂等)
                prepareFirstFramePhysics();
            };
            if (g_viewer.pendingFbxLoad && !g_viewer.fbxPlayer.isLoading()) {
                g_viewer.pendingFbxLoad = false;
                // 迟到结果防御 — 加载期间已切到别的文件，丢弃
                if (g_viewer.pendingFbxPath != g_viewer.currentSource) {
                    dbgPrint("[显示图片] FBX 迟到结果丢弃: pending=%s cur=%s\n",
                             g_viewer.pendingFbxPath.c_str(), g_viewer.currentSource.c_str());
                    g_viewer.pendingFbxPath.clear();
                    // (#2559) unload销毁player黑底纹理, 先摘除悬空挂载引用
                    // (同showImage统一清理: 防渲染已销毁纹理=花屏)
                    unsigned fbxBg = g_viewer.fbxPlayer.backgroundTexId();
                    g_viewer.fbxPlayer.unload();  // #2300 迟到场景一并释放(防面板残留)
                    if (fbxBg &&
                        g_viewer.textureId == (ImTextureID)(intptr_t)fbxBg) {
                        g_viewer.textureId = (ImTextureID)0;
                        g_viewer.needsUpdate = true;
                    }
                } else if (g_viewer.fbxPlayer.isLoaded()) {
                    // #2517: WARP低性能机查看器走 gpu_scene 轻量离屏渲染 —
                    // 不 kick 粒子链(粒子管线首帧要付15s+巨型shader WARP JIT,
                    // 与"快速出图/不卡死"直接冲突)。
                    const bool warpScene = g_viewer.fbxPlayer.isWarpSceneMode();
                    if (!warpScene) kickParticleInitAsync(false, false);
                    g_viewer.fbxPlayer.update(
                        0);  // 场景消费(WARP=起离屏渲染会话, 首帧异步出图)
                    if (g_viewer.fbxPlayer.backgroundTexId()) mountFbxBg();
                    dbgPrint("[显示图片] FBX 模型加载完成: 网格=%d 骨骼=%d "
                             "三角形=%d 动画=%d%s\n",
                             g_viewer.fbxPlayer.meshCount(), g_viewer.fbxPlayer.boneCount(),
                             g_viewer.fbxPlayer.triangleCount(), g_viewer.fbxPlayer.animCount(),
                             g_viewer.fbxPlayer.animCount() > 0 ? " GPU骨骼" : "");
                } else {
                    // #2517: 拒绝原因(无GPU环境等)非空时明确告知用户 — 单文件
                    // 打开只标loadFailed=纯黑无提示，用户无从得知原因
                    std::string fbxErr = g_viewer.fbxPlayer.loadErrorMessage();
                    // (#2893) 错误详情动态 → 稳定身份键「FBX加载失败」按类屏蔽
                    if (!fbxErr.empty())
                        g_viewer.showToast(fbxErr, 5.0, kToastColReloadFail,
                                           "FBX加载失败");
                    dbgPrint("[显示图片] FBX 加载失败%s%s\n",
                             fbxErr.empty() ? "" : " ", fbxErr.c_str());
                    g_viewer.images.entry(g_viewer.images.currentIndex()).loadFailed = true;
                }
            }

            // FBX 模型查看器帧驱动 (#2343 粒子架构): update推进自动旋转/相机
            // 并重发钉住粒子姿态(粒子系统统一渲染); 注入完成/背景重建时挂接
            // 黑底纹理(1x1 clearColor, 归player注销 — animOwned=false)。
            if (g_viewer.fbxPlayer.isLoaded()) {
                static double s_lastFbxWallFb = 0;
                double nowFb = platformGetTime();
                double dtFb = s_lastFbxWallFb > 0 ? nowFb - s_lastFbxWallFb : 0;
                s_lastFbxWallFb = nowFb;
                if (dtFb > 0 && dtFb < 1.0) {
                    if (g_viewer.fbxPlayer.update(dtFb)) {
                        mountFbxBg();
                    }
                }
            }

            // 编辑器预览模式动画推进 (帧变化触发重绘, 纹理更新在renderEditorLayers)
            if (editor::isEditorActive() && editor::editorIsPreviewMode()) {
                double dtEd = curTime - g_viewer.currentTime;
                if (dtEd > 0 && dtEd < 1.0) {
                    if (editor::editorPreviewUpdate(dtEd)) g_viewer.needsUpdate = true;
                }
                // 预览模式帧音频消费(帧切换换曲)
                editor::editorPreviewPollFrameAudio();
            }

            // (#3042 S3) SVG SMIL/CSS 动画播放时钟(编辑器独立时钟, 与预览
            // 同 dt 口径): svgAnimTime 前进 → needsUpdate → renderEditorLayers 的
            // ensureSvgAnimVectorDisplay 按新时间求值(动画值变=sig变=RT逐帧
            // 重建)。播放中 needsUpdate 恒真 → 不进编辑空转分支(连续渲染)。
            if (editor::isEditorActive() && editor::editorSvgAnimTick(curTime - g_viewer.currentTime))
                g_viewer.needsUpdate = true;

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
            bool frameContentChanged = false;  // (#2351) 主内容/交互变化帧→门控强制放行
            bool dirtyWasSet = false;          // (#2351) 本帧脏快照(门控跳过时归还,防吞脏)
            bool sceneSigStatic = false;       // (#2665) 提到作用域外: wid合成期doRender门引用
            static double s_widCompNextDueT = 0;  // (#2665) 合成期面板进度周期刷新下次渲染时刻
            {
                bool animating =
                    g_viewer.zoomAnimating || g_viewer.rotAnimating || g_viewer.isDragging;
                // (#2678) 编辑器画布交互/反色光标移动同属交互手势期: 拖动/缩放
                // 用外, 画笔/橡皮hover光标跟随鼠标也必须收缩呈现队列(latency=1+
                // 首帧RESTART清积压)。呈现管线恒2帧+DWM合成 = 屏幕显示的光标
                // 滞后硬件鼠标指针2-3帧(60Hz屏≈50ms) = "画笔光标不实时跟随鼠标"
                // 的根因; 收缩后显示端立即吃当前帧, 光标逐鼠标消息跟手。
                bool editorGesture =
                    editor::isEditorActive() &&
                    (editor::editorCanvasInteracting() || editor::editorCursorFollowing());
                dx11SetInteractiveDrag(animating || editorGesture);
                bool overlayActive = g_overlay.isDrawing || g_overlay.isDraggingPoint ||
                                     g_overlay.isDraggingCurve || g_overlay.hoverCurveIdx >= 0;
                bool hasVisibleCurves = hasSoftbodyCurves(g_overlay.currentCurves());
                bool softBodyActive = hasVisibleCurves || g_softbody.active;
                // 树林/草地摆动持续动画 (微风/声浪驱动) — 不可休眠
                // 挂饰摆动同理 — 不可休眠
                bool swayAnimating = hasWindSwayCurves() || dx11orn::shouldRun();
                // (#2665) 合成期动画不逐帧点亮信息栏: showInfoBar逐帧置needsUpdate=dirty恒真
                // (xin左键按住态实锤loopFps 10.7/逐帧渲染); vid窗跟窗独立于宿主渲染,
                // 松手后正常路径(贴顶/hover)补一次点亮。同#2642低性能硬件冻结语义。
                if (animating && !dx11WidCompositionActive()) g_viewer.showInfoBar();
                bool needsRefresh =
                    g_viewer.infoBarVisible ||
                    (!g_viewer.toastText.empty() &&
                     (g_viewer.currentTime < g_viewer.toastHideTime ||
                      g_viewer.toastHoverHold)) ||   // (#2868) 挂起挽留期照常渲染
                    (!g_viewer.hoverTipText.empty() &&
                     (g_viewer.currentTime < g_viewer.hoverTipHideTime ||
                      g_viewer.hoverTipHoverHold));   // (#2876) hover 提示面板显示期照常渲染
                bool pendingLoad = !g_viewer.pendingImagePath.empty();
                // (#2678) 预加载暂停门控: 首图/切图在飞期让出CPU给主链出图
                // (弱机解码风暴饿死主线程实锤); 落定后worker自动恢复预载。
                setPreloadPaused(pendingLoad);
                bool videoPlaying = g_viewer.isVideo || g_viewer.isAnimatedGif || g_viewer.isMusic;
                bool fbxPlaying = g_viewer.fbxPlayer.isLoaded() &&
                                  g_viewer.fbxPlayer.isAnimated() && !g_viewer.fbxPlayer.isPaused();
                bool uiActive = isSettingsOpen() || isPhysicsParamsOpen() || isCurvePhysicsOpen() ||
                                isAssocPromptOpen() || crashrep::isCrashReportWindowOpen() ||
                                hotreload::isErrorWindowOpen() ||  // 报错窗口打开期间不休眠
                                editor::isEditorActive() ||
                                (particles::g_particleUI &&
                                 (particles::g_particleUI->isPanelOpen() ||
                                  // RPC/扩展发射器/面板slot组在跑 — 数据在场即激活(#10227)
                                  particles::g_particleUI->hasMainEmitters() ||
                                  particles::g_particleUI->hasFsEmitters())) ||
                                plugins().hasDrawCallbacks() ||
                                // (#2220) ImGui 弹窗(右键菜单/下拉框/模态框)或独立
                                // 面板打开期间不休眠 — 弹窗是活动 UI, 其 hover/点击
                                // 依赖渲染帧消费 ImGui 事件队列(消息泵只入队); 休眠
                                // = NewFrame 停 = 事件停滞: 菜单点击无反应/迟一拍
                                // 执行/卡死感(键盘走 keybind 不受影响)。
                                anyPanelOrPopupOpen();
                // (#2678) 静态场景签名门 — UPLW(Intel集显)路径每帧 GPU 渲染+全帧
                // 回读(Map 4K 实测~300ms)+ULW, 信息栏常驻(cursorHideDelay=10=不
                // 隐藏)时 needsRefresh 恒true → 静止画面也逐帧重渲染 = fps 2.6 +
                // 消息泵积压丢鼠标消息(风主"卡死30秒/交互迟钝"真凶)。签名 = 可能
                // 改变下一帧输出的全部 CPU 侧状态(鼠标位置/按键/几何/纹理/信息栏
                // 与 toast 状态及到期/图片隐藏/UI 活动/角钮淡入淡出): 签名未变 +
                // 特效全禁(无连续动画源) + dx11ScreenStatic()(memcmp连续≥3帧零
                // 变化, 零漏检权威) → 屏幕必然与已呈现帧一致, 按休眠路径跳过渲染
                // 与回读; 任一真实变化签名翻转自动唤醒(hover/tooltip由鼠标位置
                // 驱动, 信息栏/toast到期由到期布尔驱动, 缩放/拖动/粒子/水波/摆动
                // 等连续动画由上方 animating/overlay/curves/sway/video 独立放行)。
                // (#2665) 合成期同样走签名门: vid窗自播满帧, 宿主UI按需渲染, 静态期零GPU
                if (dx11UplwActive() || dx11WidCompositionActive()) {
                    static uint64_t s_prevSig = 0;
                    static bool s_prevSigValid = false;
                    // (#2665风主实测) wid合成进入后2s内禁静态门: 装载(340ms)+vid窗SHOW
                    // +DWM首合成链完整建立前, 静态休眠会停主窗帧提交 → DWM不重合成
                    // vid层 = "直通默认无画面需点击"(点击→签名变→新帧→DWM醒)。
                    static double s_widCompEnterT = -1e9;
                    if (dx11WidCompositionActive() && !s_prevSigValid)
                        s_widCompEnterT = curTime;   // 合成期首个签名拍=进入时刻
                    const bool widCompGrace =
                        dx11WidCompositionActive() && curTime - s_widCompEnterT < 2.0;
                    uint64_t sig = 1469598103934665603ull;   // FNV-1a 基数
                    auto mix = [&sig](uint64_t v) {
                        sig ^= v;
                        sig *= 1099511628211ull;
                    };
                    // 鼠标位置用 viewer 侧采样(trackCursor每帧更新, 休眠路径
                    // 照常新鲜); ImGui io.MousePos 仅 NewFrame 才消费事件队列,
                    // 静态跳帧期间停更=不能作唤醒信号。按键/滚轮/点击由各自
                    // handler 置 needsUpdate/isDragging 独立唤醒, 不进签名。
                    mix((uint64_t)(int64_t)g_viewer.lastMouseX);
                    mix((uint64_t)(int64_t)g_viewer.lastMouseY);
                    const float geomF[4] = {g_viewer.offsetX, g_viewer.offsetY,
                                            g_viewer.scale,
                                            (float)g_viewer.rotation};
                    for (float f : geomF) {
                        uint32_t bits;
                        memcpy(&bits, &f, 4);
                        mix(bits);
                    }
                    mix((uint64_t)(intptr_t)g_viewer.textureId);
                    mix(std::hash<std::string>{}(g_viewer.currentSource));
                    mix(g_viewer.infoBarVisible ? 1ull : 0ull);
                    mix(g_viewer.currentTime > g_viewer.infoBarHideTime ? 1ull : 0ull);
                    mix((!g_viewer.toastText.empty() &&
                         (g_viewer.currentTime < g_viewer.toastHideTime ||
                          g_viewer.toastHoverHold)) ? 1ull : 0ull);   // (#2868) 含挂起态: 挽留/清理唤醒
                    mix((!g_viewer.hoverTipText.empty() &&
                         (g_viewer.currentTime < g_viewer.hoverTipHideTime ||
                          g_viewer.hoverTipHoverHold)) ? 1ull : 0ull);   // (#2876) hover 面板状态入签名(显示/挽留/清理唤醒)
                    mix(g_viewer.toastText.size());
                    mix(g_viewer.hoverTipText.size());   // (#2876) hover 文本变化驱动唤醒
                    mix(g_viewer.imageHidden ? 1ull : 0ull);
                    mix(aq::effectsDisabled() ? 1ull : 0ull);
                    mix(uiActive ? 1ull : 0ull);
                    mix(imgCornerFadeAnimating() ? 1ull : 0ull);
                    if (dx11WidCompositionActive()) {
                        // 合成期无UPLW回读镜像(dx11ScreenStatic恒false): 签名未变+特效全禁
                        // = 屏幕与已呈现帧一致(vid窗自播, UI静止) — 周期进度刷新由
                        // s_widCompNextDueT 驱动(休眠门与doRender两处), 不依赖回读memcmp
                        sceneSigStatic = !widCompGrace && s_prevSigValid && sig == s_prevSig &&
                                         aq::effectsDisabled();
                    } else {
                        sceneSigStatic = s_prevSigValid && sig == s_prevSig &&
                                         aq::effectsDisabled() && dx11ScreenStatic();
                    }
                    s_prevSig = sig;
                    s_prevSigValid = true;
                }
                // 签名静态时 needsRefresh(信息栏常驻)不再强制渲染 — 屏幕已正确
                const bool refreshGate = needsRefresh && !sceneSigStatic;
                // (#15140) 编辑器静止跳帧: editorFrameNeeded(自主判定鼠标/在飞管线/
                // 手势)=false 且无投递任务/截图/采集/待进入 → 跳过整帧(建帧/渲染/
                // present), 迭代率=空转率, 对齐看图静态休眠语义(风主令: 无变化时
                // 应 500+fps)。mainThreadPump 在循环顶先行, 同步rpc投递即醒不挂起;
                // pump 内 Post 的新任务(如 enter 完成回调)下迭代 hasPending 唤醒。
                // 每 0.5s 醒一帧走正常渲染: 刷新信息栏/perf 面板的 fps 数字显示
                // (edIdle 路径已把空转迭代率喂进 updateFramePerfStats, 醒帧把
                // ≈迭代率数字画上屏), 且 renderFrame 的 showInfoBar 刷新编辑器
                // 信息栏"持续显示"语义(翻转才置needsUpdate, 不再自锁)。
                const bool edIdle = editor::isEditorActive() && !editor::editorFrameNeeded();
                static double s_edIdleNextWake = 0;
                if (edIdle && curTime < s_edIdleNextWake &&
                    !g_viewer.needsUpdate && !s_imguiInputPending &&
                    !g_pendingEnterEditor && !s_shotReq.load(std::memory_order_acquire) &&
                    !debugServerCapturePending() &&
                    !capture::isThumbnailCapturePending()) {
                    // (#15140) 静止空转: 渲染帧率口径统一由 dx11LoopIterationTick
                    // (主循环每迭代计数)供给 loopFps → 渲染帧 v.fps=迭代率; 空转
                    // 迭代间隔喂 perf 统计(perf 面板 frameMs 口径含空转=真实吞吐),
                    // currentTime 推进使 fps bucket 闭合; mainThreadPump 在循环顶
                    // 已消费投递, 跳帧不丢任务(同步 rpc 必达)。
                    static double s_idleLastT = 0.0;
                    double _itNow = platformGetTime();
                    float _idleFrameMs = 0.f;
                    if (s_idleLastT > 0.0) {
                        double d = _itNow - s_idleLastT;
                        if (d > 1e-4)
                            _idleFrameMs = (float)d;   // perf 口径: 空转帧=迭代间隔
                    }
                    s_idleLastT = _itNow;
                    // (#15140) 高精度短睡眠: std::this_thread::sleep_for(500us) 经
                    // MSVC STL → Sleep(1) 实际睡 ~1.7ms(系统 tick 粒度, 实测跳帧
                    // 迭代率被压 415fps), Win10 1803+ HIGH_RESOLUTION waitable
                    // timer 精确百 us 级 — 静止空转达 500+fps(风主令)。
                    preciseSleepUs(500);
                    g_viewer.currentTime = platformGetTime();
                    FramePerfTimings idlePerf = {};
                    idlePerf.frameMs = _idleFrameMs;
                    updateFramePerfStats(idlePerf);
                    continue;
                }
                // (#15140) 到期醒帧(走正常渲染一帧)后跳帧: 醒帧刷新信息栏与 perf
                // 面板的 fps 数字(≈空转迭代率)上屏。仅"到期"才推进: needsUpdate 驱动
                // 帧不刷(收割完成后剩余跳帧窗口立即生效, 不空转渲染)。
                // (#2983-R7风主令) 编辑器静止跳帧窗口 0.5s → **30ms**: 编辑模式严禁
                // 超过 30ms 的无帧间隔(旧 0.5s 步进使待呈现内容[门控装配/底图补齐/
                // 合成脏]靠醒帧推进=风主实锤"进入编辑延迟数秒、鼠标一动就变快")。
                if (edIdle && curTime >= s_edIdleNextWake)
                    s_edIdleNextWake = curTime + (editor::isEditorActive() ? 0.030 : 0.5);
                // (#2678) 待进入编辑器必须唤醒: 静态场景休眠期pending无人消费=Ctrl+E无响应
                if (!g_viewer.needsUpdate && !animating && !overlayActive && !hasVisibleCurves &&
                    !refreshGate && !pendingLoad && !g_pendingEnterEditor &&
                    !swayAnimating && !softBodyActive &&
                    !(videoPlaying && !dx11WidCompositionActive()) && !fbxPlaying && !uiActive &&
                    (!dx11WidCompositionActive() ||
                     (sceneSigStatic && curTime < s_widCompNextDueT)) &&
                    // (#2665) wid合成期仅"签名静态且未到期"才允许休眠: 鼠标移动/悬停面板
                    // 签名翻转即时醒(逐圈doRender→hover/点击UI即时重绘, 风主实锤旧门
                    // 静态休眠期UI要等250ms到期才重绘=面板操作延迟巨大); 到期醒一帧刷进度。
                    !g_viewer.slideshowActive &&  // 幻灯片模式定时切图不可休眠
                    !dx11FastPresentOwed() &&  // (#2220) 欠屏禁止休眠: 有已变化内容被限频跳过未上屏
                    g_viewer.deferredNavigateDelta.load(std::memory_order_relaxed) == 0 &&
                    g_viewer.deferredNavigateAbs.load(std::memory_order_relaxed) < 0 &&
                    !s_shotReq.load(std::memory_order_acquire) &&  // 截图请求须醒着消费
                    !capture::isThumbnailCapturePending() &&       // (#13683) 缩略图采集防抖期须醒着: 静态休眠会让 pending 无人消费(=特效落盘后缩略图不刷新)
                    !debugServerCapturePending()) {
                    preciseSleepUs(500);   // (#15140) 高精度短睡眠(同 edIdle 门)
                    continue;
                }
                dirtyWasSet = g_viewer.needsUpdate;
                // (#2678) 编辑器光标移动=内容变化: 必须逐帧重绘+上屏, 否则反色光标
                // 停在旧位置(vsync静态门控跳帧 = 风主"画笔光标不实时跟随鼠标")
                frameContentChanged = dirtyWasSet || animating || overlayActive ||
                                      hasVisibleCurves || softBodyActive || videoPlaying ||
                                      fbxPlaying || pendingLoad ||
                                      capture::isThumbnailCapturePending() ||   // (#13683) 采集需渲染帧回读 → 防抖期强制渲染
                                      (editor::isEditorActive() &&
                                       editor::editorCursorFollowing());
                g_viewer.needsUpdate = false;
            }

            // 消费延迟删除（Del/菜单仅排队；此处再 stop/回收站/导航，避开按键回调撞 mpv）
            processPendingDelete();
            // 消费延迟改名（F2对话框确认后排队；同样避开渲染回调撞 mpv）
            processPendingRename();
            // (#2573自锁根修) 同上: 退出前关设备再清GPU缓存(勾选时)
            if (g_viewer.shouldExit) {
                selfinst::flushGpuCacheCleanOnExit();
                fccForceExitNow(0, 200);
            }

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
                    if (g_viewer.scale != s_savedScale || g_viewer.offsetX != s_savedOX ||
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
                int absIdx = g_viewer.deferredNavigateAbs.exchange(-1, std::memory_order_relaxed);
                int delta = 0;
                int navigateTarget = -1;
                if (absIdx >= 0) {
                    int n = (int)g_viewer.images.size();
                    if (n > 0 && absIdx < n) navigateTarget = absIdx;
                } else {
                    delta = g_viewer.deferredNavigateDelta.exchange(0, std::memory_order_relaxed);
                    if (delta != 0) {
                        int n = (int)g_viewer.images.size();
                        if (n > 0) {
                            int newIdx = g_viewer.images.currentIndex() + delta;
                            while (newIdx < 0)
                                newIdx += n;
                            while (newIdx >= n)
                                newIdx -= n;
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
                        dbgPrint("[DEFER] showImage(%d) took %.0fms (slow!)\n", navigateTarget,
                                 _navMs);
                }
            }

            double _tUIStart = platformGetTime();
            // 图片/Present 可不限帧；ImGui 建帧单独 ≤120fps 且 ≤主 FPS。
            // 跳过的帧复用上一帧 DrawData 做 Present。
            extern const char* g_uiStage;  // ui段细分标记(#9656卡顿定位,
            g_uiStage = "";                // 每帧重置; SLOW打印在帧尾读最后段值)
            clearPerfPanelDrawMs();
            static bool s_imguiEverBuilt = false;
            // 分段诊断标记
            g_curStageStr = "plugin.render";
            // 编辑器激活时：走正常renderFrame()（编辑器面板在renderFrame内渲染）;
            // 静止降频由上方 edIdle 跳帧门统一承担(跳帧迭代不进本段)。
            if (editor::isEditorActive() || g_pendingEnterEditor || !s_imguiEverBuilt ||
                s_imguiInputPending ||          // (#2665) 输入事件待消费: 绕过建帧
                                                // 限速立即NewFrame(修点击半秒延迟)
                shouldRebuildImGui(curTime)) {
                g_uiStage = "u.renderFrame";
                double _tRFS = platformGetTime();
                renderFrame();
                s_imguiInputPending = false;    // 事件已被本次NewFrame消费
                double _rfMs = (platformGetTime() - _tRFS) * 1000.0;
                if (_rfMs > 30.0) dbgPrint("[ui探针] renderFrame %.1fms\n", _rfMs);
                s_imguiEverBuilt = true;
                // 渲染完成后立即更新窗口命中区域：
                // 本帧新弹出的ImGui Popup（颜色调色板/下拉菜单等）此时已在g.Windows中，
                // 立即纳入命中区域，防止鼠标点击透穿到图片或桌面导致无法操作
                g_uiStage = "u.hitRegion";
                double _tHRS = platformGetTime();
                updateWindowHitRegion();
                double _hrMs = (platformGetTime() - _tHRS) * 1000.0;
                if (_hrMs > 30.0) dbgPrint("[ui探针] hitRegion %.1fms\n", _hrMs);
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
            if (editor::isEditorActive() || g_viewer.isVideo || g_viewer.isAnimatedGif) {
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
                    g_config.clothEnabled = true;  // 设置里关掉也不允许
                    if (g_config.airwaveIdleMult < 1.0f) g_config.airwaveIdleMult = 1.0f;
                }

                // 第一帧: 物理已在主循环前就绪, 继续跑物理;
                // 仅修正 frameDt 避免跳过本帧物理
                if (!s_firstFrameSkipped) {
                    s_firstFrameSkipped = true;
                    s_lastFrameTime = curTime - physicsFixedDt;
                }

                float frameDt =
                    (float)(curTime - (s_lastFrameTime > 0 ? s_lastFrameTime : curTime));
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
                        if (!(dbgSkip & 8)) {  // (#2354) FCC_DBG_SKIP bit3: 跳softbody step
                            if (!plugins().customPhysicsStep(curTime, (float)physicsFixedDt)) {
                                updateSoftBody((float)physicsFixedDt);
                            }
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

            // (#2354) 拖动延迟测量链②本帧渲染开始
            if (g_viewer.isDragging) g_dragRenderT = platformGetTime();

            // 媒体（视频/GIF）：先更新到纹理, 再判定是否可上屏。音乐画面由
            // display override（封面）提供，不消费 mpv 帧 → 直接跳过视频渲染
            bool skipVideoRender = displayOverridden || g_viewer.isMusic;
            if (!skipVideoRender && g_viewer.mediaInitialized &&
                (g_viewer.isVideo || g_viewer.isAnimatedGif || g_viewer.isMusic)) {
                double _tVideoStart = platformGetTime();
                renderVideoFrame();
                tVideo = platformGetTime() - _tVideoStart;
            }
            syncDisplayOverrideToViewer();

            const bool mediaNeedsFrame =
                g_viewer.isVideo || g_viewer.isAnimatedGif || g_viewer.isMusic;
            // (#2665 P1b) wid嵌入模式: 视频由插件窗自呈现(mpv wid), 宿主无
            // 纹理 textureId恒0 — 不得判未就绪(否则display-gate透明底=无效帧
            // →UPLW永不上屏新内容, 面板/菜单/信息栏不出现+交互卡死);
            // dimsLoaded(插件上报视频尺寸, renderVideoFrame wid分支置位)=就绪
            const bool mediaReady =
                !mediaNeedsFrame ||
                (g_viewer.dimsLoaded &&
                 (g_viewer.textureId != 0 ||
                  (g_viewer.isVideo && media::widEmbed())));
            // 编辑器模式: 跳过布料物理门禁, 直接渲染 (编辑器用简单quad网格, 不需要布料)
            // (#2847) 退出编辑交接期同样直通: 上屏内容=编辑器场景FB(drawExitHandoverFB),
            // 不依赖看图纹理/布料就绪 — 否则交接覆盖被门禁跳过=透明帧上屏露桌面
            const bool contentReady =
                mediaReady && (editor::isEditorActive() || editor::exitHandoverActive() ||
                               isFullClothDisplayReady());

            double t3DStart = platformGetTime();
            // #9656 渲染门控: 未到期帧跳过全部 GPU pass(pmode2), 主循环只跑逻辑
            // #2334 桌面壁纸全被应用窗口覆盖 → 跳过渲染(无可见输出, 省算力)
#ifdef _WIN32
            // (#2665) wid合成期按需渲染: 签名变化(鼠标/UI/几何/信息栏)→逐帧全速(交互即时),
            // 静态期仅到期(250ms)醒一帧刷面板进度 — vid窗自播满帧, 宿主静态期零GPU。
            const bool doRender = dx11WidCompositionActive()
                                      ? (!sceneSigStatic || dirtyWasSet || curTime >= s_widCompNextDueT)
                                      : (dx11RenderDue(frameContentChanged) && !desktopWallpaperFullyCovered());
#else
            const bool doRender = dx11WidCompositionActive()
                                      ? (!sceneSigStatic || dirtyWasSet || curTime >= s_widCompNextDueT)
                                      : dx11RenderDue(frameContentChanged);
#endif
            if (dx11WidCompositionActive() && doRender) s_widCompNextDueT = curTime + 0.001;   // (#2665风主令) 250ms狗屎长休眠删除: 静态到期1ms=面板/UI跟随无感延迟; 1ms与250ms省电无差
            // (#2354风主01:41令) 拖动冻结帧 — 上屏=CPU平移冻结帧(dx11Present UPLW
            // 分支), 但 GPU 渲染(图片/特效/UI)按平台分叉:
            // ①WARP: 软光栅4K海天≈900ms/帧, 拖动中必须整段跳过(否则平移帧节奏
            //   被拖死) — 松手后特效时基突进有跳变, 属软光栅极限(降档可缓)。
            // ②Intel真GPU: 渲染照跑(特效模拟/时基连续=松手零跳变, 风主实测
            //   "特效跳变"根因=模拟停摆+时基走), sceneTex 持续最新, 松手立即
            //   上屏最新特效; 拖动中上屏冻结平移帧(11.5ms节奏)不受影响。
            // (#2560) 冻结源有效性联动 — 源无效(先行图期间按住拖动, 主链
            // 首帧含图回读之前)时若跳过渲染: dx11Present 冻结分支不激活
            // (源无效)落入正常回读, 读回的却是未渲染的旧/空 sceneTex =
            // 垃圾帧上屏。放开一帧渲染保证回读源真实, 含图上屏后恢复冻结。
            // (#2642风主令#12468) 缩放动画并入交互冻结(复用全部跳过点):
            // 平移帧可模拟拖动, 缩放不能 → 冻结=整段跳过渲染+Present不上屏
            // (层窗口位图保持=缩放开始前最后一帧FB静止, 特效画面保留而非
            // 跳变消失), 动画结束下帧恢复渲染, 首帧即最终缩放状态。缩放
            // 不限WARP(回读墙上屏必冻结; 区别于拖动: Intel拖动上屏平移帧
            // 渲染照跑)。天气钟 wDt=0=时基冻结, 结束后零跳变(同拖动松手)。
            // (#2642) 缩放冻结帧同源判定 — dx11UplwZoomFreezeEval 每帧先算,
            // 渲染门与 dx11Present 消费同一结果(两侧独立判定会错位: 门跳渲染
            // 而 present 走回读=读未渲染旧 sceneTex=图片跳回旧缩放位=闪烁)。
            // 手势窗=zoomAnimating+结束后短窗: 连续滚轮期间 GPU 整段跳过且
            // 不与渲染帧交替(交替=特效静止↔活动+两种采样器=闪烁沸腾), 停顿
            // 后 eval 置 needsUpdate 补一帧锐化渲染。eval 同时负责手势/拖动
            // 期信息栏关闭(冻结快照无栏像素)。
            dx11UplwZoomFreezeEval();
            const bool zoomFreeze = dx11UplwZoomFreezeFrame();
            // (#2642) 拖动冻结源就绪门 — 屏幕==s_uplwBuf 且无栏才跳渲染; 未
            // 就绪(缩放合成期/栏刚关/先行图期)放行渲染, 一帧当前状态无栏
            // 渲染上屏后平移接管(替代旧版陈旧源冻结=拖动变小+擦带残缺)。
            const bool dragFreeze =
                g_viewer.isDragging && dx11IsWarpSoftwareAdapter() &&
                dx11UplwDragFreezeReady();
            // (#2665) wid合成期无CPU位图冻结帧(像素流GPU直呈) → 冻结门只认
            // 真实UPLW回读路径(dx11UplwPresentActive)。
            const bool uplwDragFreeze =
                dx11UplwPresentActive() && (zoomFreeze || dragFreeze);
            // (#2351) 门控跳过帧: 脏标记归还(不得吞脏 — 下帧重试渲染)
            if (dirtyWasSet && !doRender) g_viewer.needsUpdate = true;
            if (doRender) gpuprof::frameBegin(g_dx11.context);
            // (#2550诊断V2) 帧门全量采样(无条件区) — 旧gateDiag在粒子块内,
            // 块被任一条件跳过时诊断哑(盲区): yun fx=0直启glb六条件静态推理
            // 全true但块实测不执行(Pass0b/gateDiag双零), 需无条件观测点定位
            // 真实断链条件。空指针三目保护, 每360帧一次, 零成本。
            // (#2678) isDragging 物理键看门狗: WM_LBUTTONUP 丢失(消息泵过载/
            // 丢弃, xin 实锤)时 isDragging 卡 true → UPLW 每帧走 pan 平移分支
            // 全量 memset+memcpy+UPLW(~40ms/帧白耗)且绕过脏检测 → 静态场景门
            // 永不闭合 = 静止期持续高负载+交互迟钝。GetAsyncKeyState=物理权威
            // 源: 按住期恒 0x8000 不误伤; 仅物理已松且按下超 0.5s(点按竞态
            // 豁免)才复位 — UP 正常到达时本行先执行也无害(消息路径 no-op)。
            if (g_viewer.isDragging &&
                !inputcore::mouseDown(VK_LBUTTON) &&  // (#3049) 统一核心左键电平
                platformGetTime() - g_viewer.mouseDownTime > 0.5) {
                dbgPrint("[input] 拖动看门狗: 物理左键已松(UP丢失), 复位isDragging\n");
                g_viewer.isDragging = false;
            }
            {
                static int s_gateDiag2 = 0;
                if (++s_gateDiag2 >= 360) {
                    s_gateDiag2 = 0;
                    dbgPrint(
                        "[gateDiag2] mNF=%d mReady=%d cloth=%d editor=%d "
                        "content=%d fxDis=%d drag=%d sigStatic=%d scrSt=%d "
                        "fbxLoad=%d fbxPend=%d doR=%d "
                        "uplwFreeze=%d hidden=%d init=%d stage=%d ui=%d "
                        "mainEm=%d fsEm=%d actEm=%d emitN=%d active=%d\n",
                        (int)mediaNeedsFrame, (int)mediaReady,
                        (int)isFullClothDisplayReady(),
                        (int)editor::isEditorActive(), (int)contentReady,
                        (int)aq::effectsDisabled(),
                        (int)g_viewer.isDragging, (int)sceneSigStatic,
                        (int)dx11ScreenStatic(),
                        (int)g_viewer.fbxPlayer.isLoaded(),
                        (int)g_viewer.pendingFbxLoad, (int)doRender,
                        (int)uplwDragFreeze, (int)g_viewer.imageHidden,
                        (int)s_particleInitDone, (int)s_partFinishStage,
                        particles::g_particleUI ? 1 : 0,
                        particles::g_particleUI
                            ? (int)particles::g_particleUI->hasMainEmitters()
                            : -1,
                        particles::g_particleUI
                            ? (int)particles::g_particleUI->hasFsEmitters()
                            : -1,
                        particles::g_particleSystem
                            ? (int)particles::g_particleSystem
                                  ->hasActiveEmitters()
                            : -1,
                        particles::g_particleSystem
                            ? particles::g_particleSystem->getEmitterCount()
                            : -1,
                        particles::g_particleSystem
                            ? (int)particles::g_particleSystem->getStats()
                                  .activeParticles
                            : -1);
                }
            }
            // (#2560) display-gate 三分支本帧画面有效性 → UPLW 上屏门:
            // 图片渲染/隐藏模式清屏/hold铺底=有效; 未就绪且无hold的透明底
            // =无效(禁止上屏, 否则覆盖先行图=WARP→DX切换闪烁)。
            // uplwDragFreeze 帧三分支全跳过(sceneTex 保持旧有效帧),
            // 不写 → 保持上帧值。
            static bool s_gateContentValid = false;
            // (#2847风主令) 本帧是否真正绘制了可见内容(图片/编辑场景/退出交接):
            // 未绘制帧的后备缓冲=全透明, Present即"露出桌面"闪烁(实测看图缩放
            // 与退出编辑回看图偶发)。此类帧不上屏=保持上一已上屏画面。
            bool frameContentDrawn = true;
            bool pfxReplayThisFrame = false;   // (#2795) 本帧前缀缓存回放
            // (#2795) 静态前缀缓存 — 相机静止时 dx11Clear+图像渲染(img3d) 与
            // 天空链(dx11sky::frame: march+场景光照+天空合成)的输出仅随慢变
            // 参数演化 (云 crossfade/昼夜漂移/视差), 4K 全链 ~1.3ms/帧。
            // 每 kPfxRefresh 帧重渲染一次, 其余帧 CopySubresourceRegion 回放
            // 缓存 (~0.2ms 含快照 dirty)。march 块调度为 #2589 时间驱动制,
            // 跳帧自动累计补偿 (blocksPerFrame cap 8 内) — 云快照周期不变。
            // 失效: 视图(拖/缩/旋/翻)/图片/窗口尺寸/鼠标(视差+星座悬停) 变化
            // → 本帧重渲染; 周期刷新覆盖慢漂移 (闪电 ≤23ms 迟滞不可辨, 视频
            // 30fps < 刷新 44Hz)。sky 段自身的 editor/dbgSkip/dragFreeze 门控
            // 翻转时行为与逐帧渲染一致 (主 RT 保留上帧内容语义)。
            static ID3D11Texture2D* s_pfxTex = nullptr;
            static int s_pfxW = 0, s_pfxH = 0;
            static bool s_pfxValid = false;
            static bool s_pfxCapturePending = false;
            static unsigned s_pfxAge = 9999;
            static float s_pfxV[6] = {0, 0, 0, 0, 0, 0};   // ox oy scale rot bw bh
            static double s_pfxM[2] = {-1e9, -1e9};       // 鼠标 (视差+悬停, 与lastMouse同型)
            static std::string s_pfxImg;
            static bool s_pfxSkyOn = false;                // 捕获帧天空链是否执行
            // (#3024二轮) 上一帧图片 AABB — 快照声明并集用: 缩放/平移/旋转
            // 变化帧, 旧图片范围像素已被本帧清屏改写(旧图→letterbox), 只声明
            // 当前 imgBox 会把它们留在 SYNCED 快照里=陈旧带; ps_render/ps_sky
            // 全屏不透明写回消费 → 滚轮缩放图片外围嵌套残留(风主 msg#15346
            // 截图实证)。并集覆盖旧+新范围; 静止帧两框重合=#2795 增量语义不变
            static int s_prevImgBox[4] = {0, 0, 0, 0};
            static bool s_prevImgBoxValid = false;
            constexpr unsigned kPfxRefresh = 4;
            if (doRender && contentReady && !g_viewer.imageHidden &&
                !uplwDragFreeze) {
                // 视图6元组按值快照 (rotation为int, 统一转float比较)
                const float pfxVNow[6] = {g_viewer.offsetX, g_viewer.offsetY,
                                          g_viewer.scale, (float)g_viewer.rotation,
                                          g_viewer.baseW, g_viewer.baseH};
                // (#2795) 帧内容动态源守卫: 视频/GIF/音乐 (纹理帧持续更新) 与
                // 全图布料 deform (主图 VS 每帧读位移缓冲) 的画面变化不在视图
                // 6元组/鼠标快照内 — 回放旧帧=画面跳回; 编辑器 dirty 矩形合成
                // 同理。布料会话冷却: 布料休眠/唤醒抖动期 (s_gpuActive 帧间
                // 翻转) deformOn 抖 → 扭曲图帧与缓存帧交替 = 画面疯狂跳变;
                // 布料激活过则本图会话缓存永久禁用 (切图重置), 回退逐帧渲染。
                int pfxDv = 0;
                static bool s_pfxClothEver = false;
                static std::string s_pfxClothImg;
                if (g_overlay.currentImage != s_pfxClothImg) {
                    s_pfxClothImg = g_overlay.currentImage;
                    s_pfxClothEver = false;   // 切图重置布料冷却
                }
                const bool pfxClothNow =
                    getDeformFieldForPostFX(pfxDv) != nullptr;
                if (pfxClothNow) s_pfxClothEver = true;
                // (#2795风主实测黄昏图闪烁根修) 黄昏/夜间 ps_light 的 meanLum
                // 亮度自适应 (权重=nightF*0.85) 逐帧演化 + 加载期参数收敛 —
                // 回放帧冻结的是捕获帧光照, 与渲染帧新光照交替 = 颜色混乱疯狂
                // 闪烁。缓存仅对 dayF≈1 的纯白天 (自适应权重精确=0) 且越过
                // 5s 启动宽限 (加载期天气/纹理参数收敛中) 的静态图启用。
                static const double s_pfxBootT = platformGetTime();
                // (#2795二分诊断) FCC_PFX_OFF=1: 运行时禁用前缀缓存整块
                // (回退原 dx11Clear+img3d 逐帧直渲染) — 闪烁根源二分开关
                static const bool s_pfxOff =
                    [] {
                        const char* e = fcc::envGet("FCC_PFX_OFF");
                        return e && *e && *e != '0';
                    }();
                // (#3072② 风主#15520) 直渲(#2316 特效=无)帧禁用前缀缓存: 捕获源与回放目标
                // 都是 sceneTex, 而直渲帧内容在 backbuffer — 回放只写 sceneTex(不上屏),
                // backbuffer 仅剩清屏/DISCARD 未定义内容 → Present 即露出桌面; age 到期
                // (1真渲染+数次回放)交替 = 启动5秒后开始疯狂闪烁。直渲本就只剩清屏+图片
                // quad, 回放的全幅拷贝不比直画省, 停用零代价。
                // FCC_PFX_ALLOW_DIRECT=1: A/B 回退开关(直渲也启用回放, 复现闪烁)
                static const bool s_pfxAllowDirect = [] {
                    const char* e = fcc::envGet("FCC_PFX_ALLOW_DIRECT");
                    return e && *e && *e != '0';
                }();
                const bool pfxStaticScene =
                    !s_pfxOff &&
                    weather::state().dayF >= 0.999f &&
                    (!dx11FrameDirectBackbuf() || s_pfxAllowDirect) &&
                    platformGetTime() - s_pfxBootT >= 5.0;
                // (#2946根修) 交互手势期禁用前缀缓存回放: 渲染段拖拽位置
                // 即时重算(#2703)只在真实渲染帧执行 — 回放帧不重算=图片冻结
                // 在缓存位置, 下一渲染帧跳到实时位置; 快速来回拖拽时光标位置
                // 反复重访(90Hz采样vs渲染125fps+人手抖动) → 视图元组周期性
                // 命中缓存(age<4) → 渲染帧(实时位置)与回放帧(缓存旧位置)
                // 交替上屏(实测机主真实拖拽 presSrcDiag alt/s=55-64, pfx=28-38)
                // = "疯狂闪烁原页面图片内容"(所有无布料活动图片均现, 与格式
                // 无关)。手势期逐帧渲染 = 拖拽位置更新率恒等于渲染提交率
                // (#2703设计原义); 松手静止后缓存自动重建, 静态省电语义不变。
                const bool pfxGesture = g_viewer.isDragging ||
                                        g_viewer.zoomAnimating ||
                                        g_viewer.rotAnimating ||
                                        g_viewer.offsetAnimating;
                // (#2959风主令#15084) 动态特效在场守卫: 回放帧只跳 img3d(+天空链),
                // 海洋/水波/摆动/挂饰/粒子等 pass 照常执行 — 其底图与场景快照取自
                // 缓存冻结帧, 与相邻真实渲染帧不同源 → 特效输出逐帧交替上屏 = 频闪
                // (实测黄昏图海洋水面 mask 内亮度 ±40 跳变, FCC_PFX_OFF=1 归零)。
                // 特效在场=画面本就逐帧变化, 回放省下的 img3d 换来错帧合成,
                // 语义不成立 → 缓存整体失效, 逐帧真实渲染。
                // 不含 dx11sky: 天空链本就在前缀缓存内(#2795 设计目标, 回放帧
                // 与之同步跳过, 冻结与新鲜同域), 实测闪烁期天空区 range=0.21
                // = 非闪烁源; 把它纳入守卫会让所有白天+天空特效图失去省电。
                const bool pfxFxDynamic =
                    dx11ocean::shouldRun() || dx11ripples::shouldRun() ||
                    dx11sway::shouldRun() || dx11orn::shouldRun() ||
                    weather::params().lightning > 0.001f ||
                    (particles::g_particleSystem &&
                     particles::g_particleSystem->lastRenderHadContent()) ||
                    (particles::g_particleSystemFS &&
                     particles::g_particleSystemFS->lastRenderHadContent());
                const bool pfxDynamicContent =
                    editor::isEditorActive() ||
                    g_viewer.isVideo || g_viewer.isAnimatedGif ||
                    g_viewer.isMusic || s_pfxClothEver || !pfxStaticScene ||
                    pfxGesture || pfxFxDynamic;
                bool pfxViewSame = !pfxDynamicContent && g_viewer.dimsLoaded &&
                                   s_pfxValid &&
                                   s_pfxW == g_dx11.width && s_pfxH == g_dx11.height &&
                                   s_pfxImg == g_overlay.currentImage &&
                                   s_pfxM[0] == g_viewer.lastMouseX &&
                                   s_pfxM[1] == g_viewer.lastMouseY &&
                                   s_pfxAge < kPfxRefresh;
                for (int i = 0; i < 6 && pfxViewSame; i++)
                    pfxViewSame = s_pfxV[i] == pfxVNow[i];
                const bool pfxHit = pfxViewSame && s_pfxTex && g_dx11.sceneTex &&
                                    g_dx11.context;
                // 图片屏幕 AABB (+32px 旋转包围): pfx 回放拷贝与重渲染帧
                // scenesnap dirty 共用域 (特效 pass scissor/写域均在其内)
                float psx = (float)g_dx11.width /
                            (float)(g_viewer.screenW > 0 ? g_viewer.screenW : 1);
                float psy = (float)g_dx11.height /
                            (float)(g_viewer.screenH > 0 ? g_viewer.screenH : 1);
                float pcx = (g_viewer.screenW * 0.5f + g_viewer.offsetX) * psx;
                float pcy = (g_viewer.screenH * 0.5f + g_viewer.offsetY) * psy;
                float phw = (std::max)(1.0f, g_viewer.baseW * g_viewer.scale * psx) * 0.5f + 32.0f;
                float phh = (std::max)(1.0f, g_viewer.baseH * g_viewer.scale * psy) * 0.5f + 32.0f;
                float prad = g_viewer.rotation * 3.14159265f / 180.0f;
                float pcR = cosf(prad), psR = sinf(prad);
                float pex[4] = {pcR * phw - psR * phh, pcR * phw + psR * phh,
                                -pcR * phw - psR * phh, -pcR * phw + psR * phh};
                float pey[4] = {psR * phw + pcR * phh, psR * phw - pcR * phh,
                                -psR * phw + pcR * phh, -psR * phw - pcR * phh};
                float px0 = 1e30f, px1 = -1e30f, py0 = 1e30f, py1 = -1e30f;
                for (int i = 0; i < 4; i++) {
                    px0 = (std::min)(px0, pcx + pex[i]);
                    px1 = (std::max)(px1, pcx + pex[i]);
                    py0 = (std::min)(py0, pcy + pey[i]);
                    py1 = (std::max)(py1, pcy + pey[i]);
                }
                D3D11_BOX imgBox = {};
                imgBox.left = (UINT)(std::max)(0.0f, std::floor(px0));
                imgBox.top = (UINT)(std::max)(0.0f, std::floor(py0));
                imgBox.right = (UINT)(std::min)((float)g_dx11.width, std::ceil(px1));
                imgBox.bottom = (UINT)(std::min)((float)g_dx11.height, std::ceil(py1));
                imgBox.front = 0;
                imgBox.back = 1;
                const bool imgBoxValid =
                    imgBox.right > imgBox.left && imgBox.bottom > imgBox.top;
                if (pfxHit) {
                    // 回放缓存: 图片 AABB (+32px) 拷回主 RT; letterbox 无动态
                    // 写入者 (特效 pass 全部 scissor 于图片域) 保持上帧=清屏色
                    if (imgBoxValid) {
                        g_dx11.context->CopySubresourceRegion(
                            g_dx11.sceneTex, 0, imgBox.left, imgBox.top, 0,
                            s_pfxTex, 0, &imgBox);
                        // (#2804) 快照恢复域=上帧特效写域(pollution tracking)
                        // — 快照仅在海面bbox/天空bbox/sway域等特效写域偏离
                        // 底图, 按域重拷恢复; 其余域快照≡主RT(底图)零拷贝
                        // (原整 imgBox 全量重拷 4K ≈33MB → 域内 ~40%)
                        int pd[16][4];
                        int pdN = scenesnap::takeRecentDirty(pd, 16);
                        if (pdN <= 0) {
                            // 无污染记录(首帧/无特效): 保守全量(维持旧协议)
                            int rect[4] = {(int)imgBox.left, (int)imgBox.top,
                                           (int)imgBox.right, (int)imgBox.bottom};
                            scenesnap::dirty(rect);
                        } else {
                            for (int pi = 0; pi < pdN; pi++) {
                                if (pd[pi][2] < 0) {   // dirtyAll 哨兵
                                    int rect[4] = {(int)imgBox.left,
                                                   (int)imgBox.top,
                                                   (int)imgBox.right,
                                                   (int)imgBox.bottom};
                                    scenesnap::dirty(rect);
                                    break;
                                }
                                scenesnap::dirty(pd[pi]);
                            }
                        }
                    }
                    s_gateContentValid = true;
                    s_pfxAge++;
                    pfxReplayThisFrame = true;
                    // (#3024二轮) 回放帧=视图静止(前置条件), 回放域=imgBox:
                    // 本帧屏幕内容=回放域内缓存帧+域外上帧内容 — 与上帧同视图
                    // 同底图 → 快照按域声明已覆盖变化; 记录回放域为"上帧 AABB"
                    if (imgBoxValid) {
                        s_prevImgBox[0] = (int)imgBox.left;
                        s_prevImgBox[1] = (int)imgBox.top;
                        s_prevImgBox[2] = (int)imgBox.right;
                        s_prevImgBox[3] = (int)imgBox.bottom;
                        s_prevImgBoxValid = true;
                    } else {
                        s_prevImgBoxValid = false;
                    }
                } else {
#ifdef _WIN32
                    if (desktopWallpaperIsActive())
                        dx11Clear(0.0f, 0.0f, 0.0f, 1.0f);
                    else
#endif
                        dx11Clear(0.0f, 0.0f, 0.0f, 0.0f);
                    frameContentDrawn =
                        renderImage3D_Dynamic(0, 0, g_dx11.width, g_dx11.height);
                    // (#2847) 有效性=真绘制了内容(旧版恒true: 早退空帧也上屏=露桌面)
                    s_gateContentValid = frameContentDrawn;
                    // (#2795修色乱根源) 重渲染帧写主 RT (清屏+图片 quad) 后
                    // 必须声明 dirty: 帧首 dirtyAll 已免除 (增量协议), 快照
                    // SYNCED 时 ps_light 的 scenesnap::srv() 零拷贝 → 读到上
                    // 帧[光照后]内容 → sceneLight 在已光照图像上迭代叠加
                    // (dusk tint 滚雪球) = 山体鲜红/色乱/闪烁。
                    // (#3024二轮) "letterbox 恒=清屏色陈旧不可观测"假设只在
                    // 视图静止帧成立 — 缩放/平移/旋转帧旧图片范围(上帧 AABB)
                    // 被清屏改写为 letterbox, 只声明当前 imgBox=漏标陈旧带;
                    // 全屏消费 pass (ps_render/ps_sky 不透明写回) 把陈旧带整
                    // 屏写回 = 图片外围嵌套残留。声明 上一帧∪当前帧 imgBox
                    // 并集(全屏写已发生, 并集内全部可能改变; 静止帧=同框,
                    // #2795 增量优化保持)。
                    if (imgBoxValid) {
                        int rect[4] = {(int)imgBox.left, (int)imgBox.top,
                                       (int)imgBox.right, (int)imgBox.bottom};
                        if (s_prevImgBoxValid) {
                            int uni[4] = {
                                (std::min)(rect[0], s_prevImgBox[0]),
                                (std::min)(rect[1], s_prevImgBox[1]),
                                (std::max)(rect[2], s_prevImgBox[2]),
                                (std::max)(rect[3], s_prevImgBox[3])};
                            scenesnap::dirty(uni);
                        } else {
                            scenesnap::dirty(rect);
                        }
                        s_prevImgBox[0] = rect[0];
                        s_prevImgBox[1] = rect[1];
                        s_prevImgBox[2] = rect[2];
                        s_prevImgBox[3] = rect[3];
                        s_prevImgBoxValid = true;
                    } else {
                        scenesnap::dirtyAll();
                        s_prevImgBoxValid = false;
                    }
                    // 动态内容帧不捕获, 并持续失效 (防动态源停止后回放旧帧)
                    // (#2847) 空帧(未绘制图片)不得入前缀缓存 — 否则空白被反复
                    // 回放=连续露桌面
                    s_pfxCapturePending = !pfxDynamicContent && frameContentDrawn;
                    s_pfxValid &= !pfxDynamicContent;
                }
            } else if (g_viewer.imageHidden && !uplwDragFreeze) {
                // 图片隐藏模式 — 图片/阴影不渲染，清成全透明
                // （ImGui 信息栏等 UI 照常叠加；全屏粒子在独立 overlay 窗口不受影响）。
                // 不走 hold 路径：hold 帧含旧图片会被铺回造成"隐藏失败"。
                dx11Clear(0.0f, 0.0f, 0.0f, 0.0f);
                // (#3024二轮) 整屏清空=全屏写, 必须声明快照全量失效 — 原漏标:
                // SYNCED 快照留旧图 → 档位恢复后 ps_render/ps_sky 全屏写回
                // = 隐藏后仍残留旧图
                scenesnap::dirtyAll();
                s_prevImgBoxValid = false;
                s_gateContentValid = true;   // 隐藏=语义正确, 透明帧应上屏
                frameContentDrawn = true;    // (#2847) 语义透明帧可Present
            } else if (!uplwDragFreeze) {
                // 未就绪: 铺上一帧 (hold); 尚无 hold 时用透明底 (与 contentReady 路径一致)。
                // 桌面壁纸模式例外: 用不透明黑底 (壁纸必须满屏)。
                if (dx11HoldFrameValid()) {
                    dx11HoldFrameBlit();
                    s_gateContentValid = true;   // hold=上一有效画面
                    frameContentDrawn = true;    // (#2847) hold铺底=有效画面
                    // (#3024二轮) hold=整幅旧帧铺底(全屏写, 内部已 dirtyAll) —
                    // 上一帧 AABB 语义失效, 下帧重渲染按无历史并集声明
                    s_prevImgBoxValid = false;
                } else {
#ifdef _WIN32
                    if (desktopWallpaperIsActive()) {
                        dx11Clear(0.0f, 0.0f, 0.0f, 1.0f);
                        s_gateContentValid = true;   // 壁纸黑底=有效满屏
                        frameContentDrawn = true;    // (#2847)
                        // (#3024二轮) 整屏清写 — 快照全量失效(同上漏标修复)
                        scenesnap::dirtyAll();
                        s_prevImgBoxValid = false;
                    } else
#endif
                    {
                        dx11Clear(0.0f, 0.0f, 0.0f, 0.0f);
                        // (#3036加密弹框卡死根修) 密码框显示中=本帧有必须上屏
                        // 的UI内容(透明底承载): 旧逻辑 frameContentDrawn=false
                        // 跳过Present(#2847) → 弹框渲染了却永不上屏 = 全屏黑窗
                        // 挂起+吞鼠标键盘("打开加密fcc卡死无法操作电脑")。
                        // (#15427) 取消密码框=直接退出程序(renderer 收割 WM_CLOSE),
                        // 锁定态无弹框的驻留帧已不存在, 仅判 pwdDialogActive。
                        // s_gateContentValid=true 同时放行 UPLW 上屏门(#2560)。
                        if (fcpui::pwdDialogActive()) {
                            s_gateContentValid = true;
                            frameContentDrawn = true;
                        } else {
                            s_gateContentValid = false;  // 无hold透明底=无效(勿覆盖先行图)
                            frameContentDrawn = false;   // (#2847) 无画面可上屏→跳过Present
                        }
                        // (#3024二轮) 整屏清写 — 快照全量失效(同上漏标修复)
                        scenesnap::dirtyAll();
                        s_prevImgBoxValid = false;
                    }
                }
                static int s_holdGateLog = 0;
                if (s_holdGateLog < 6) {
                    SoftBodyDebugState sb = getSoftBodyDebugState();
                    dbgPrint("[display-gate] hold/transparent: mediaReady=%d clothReady=%d "
                             "active=%d gpuActive=%d deformCD=%d awaitRb=%d tex=%d\n",
                             (int)mediaReady, (int)isFullClothDisplayReady(), (int)sb.active,
                             (int)sb.gpuActive, sb.deformCountdown, (int)sb.awaitingRebuild,
                             (int)(g_viewer.textureId != 0));
                    s_holdGateLog++;
                }
            }
            // (#2560) 每帧(非freeze)同步给 UPLW 上屏门 — textureId 只证明图已
            // 加载, 本标志证明"本帧画了有效画面"(闪烁根修权威信号)
            if (!uplwDragFreeze) dx11UplwSetFrameContentValid(s_gateContentValid);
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

                struct MaskJob {
                    fxcurvemask::Slot slot;
                    bool en;
                    int res;
                };
                // Forest/Grass = sway 识别槽: 512² (窄条草叶/树冠凸起几何精度;
                //   其余特效槽 256² 默认)
                // Sky 1024²: 锐角AA基底1.28px (#9656); 扫描线栅格化后单次~几ms
                // 交互中(拖控制点/拖整框/手绘)锚点每帧变化 → 所属槽每帧重栅格化,
                // 交互分辨率摊薄单帧成本(Sky 1024→256), 松手后 res 恢复触发
                // 一次全精度重建 (res 参与 sync 缓存键, 自动失效重建)
                const bool curveInteract =
                    g_overlay.isDraggingPoint || g_overlay.isDraggingCurve || g_overlay.isDrawing;
                const MaskJob jobs[] = {
                    // #10112三轮: 水面槽 1024² (同 Sky) — 256² 在 2000px 图上
                    // 1 texel≈7.8px, 岸检测/折射门控的 mask tap 与边缘光栅化在该
                    // 粒度量化跳变 = 交界带横向红黑交替条纹; 1024² (≈2px) 亚像素级
                    {fxcurvemask::Slot::Ripple, anyWater, curveInteract ? 256 : 1024},
                    {fxcurvemask::Slot::Ground, anyGround, 256},
                    {fxcurvemask::Slot::Sky, anySky, curveInteract ? 256 : 1024},
                    {fxcurvemask::Slot::Obstacle, anyObstacle, 256},
                    {fxcurvemask::Slot::Forest, anyForest,
                     curveInteract ? 256 : swayrecog::kMaskRes},
                    {fxcurvemask::Slot::Grass, anyGrass, curveInteract ? 256 : swayrecog::kMaskRes},
                };
                if (!allowHeavy) {
                    // 安静期: 禁止 wouldRasterize/curveSignature (扫全曲线也很贵); 已 prebake
                    // 的保留
                    for (const auto& j : jobs) {
                        if (!j.en) fxcurvemask::sync(j.slot, false);
                    }
                } else {
                    int heavyLeft = 1;
                    for (const auto& j : jobs) {
                        if (!j.en) {
                            fxcurvemask::sync(j.slot, false);
                            continue;
                        }
                        const bool heavy = fxcurvemask::wouldRasterize(j.slot, true, j.res);
                        if (heavy && heavyLeft <= 0) continue;
                        if (heavy) heavyLeft--;
                        fxcurvemask::sync(j.slot, true, j.res);
                    }
                }
                // 水面水波粒子: 异步收尾完成后再 ensure; 未就绪则只排队
                if (anyWater) {
                    if (particles::g_particleSystem)
                        particles::g_particleSystem->setWaterMaskExpected(
                            true);                      // 冻结鱼出生至mask激活
                    if (particles::g_particleSystemFS)  // FS(mode5鱼)同源冻结
                        particles::g_particleSystemFS->setWaterMaskExpected(true);
                    if (particles::g_particleUI && particlesReadyFlag())
                        particles::g_particleUI->ensureWaterRippleParticle();  // 自动路由
                    else {
                        s_partWantWater.store(true);
                        if (!particles::g_particleUI) g_viewer.requestParticleInit = true;
                    }
                }
                // 同步地面/水面 mask → GL 雨帘
                // 假水花: 非水面区域保留; 水面区域避开 (DX 真水波), 两套可同屏共存
                const bool uvLocal =
                    particles::g_particleUI && particles::g_particleUI->isImageAreaScope();
                if (particles::g_particleSystem && particlesReadyFlag()) {
                    if (fxcurvemask::active(fxcurvemask::Slot::Ground)) {
                        auto map = fxcurvemask::currentImageMap(fxcurvemask::Slot::Ground);
                        particles::g_particleSystem->setGroundMask(
                            fxcurvemask::cpuData(fxcurvemask::Slot::Ground),
                            fxcurvemask::resolution(fxcurvemask::Slot::Ground), map.centerX,
                            map.centerY, map.dispW, map.dispH, map.cosR, map.sinR, uvLocal);
                    } else {
                        particles::g_particleSystem->clearGroundMask();
                    }
                    const bool rippleMaskReady =
                        fxcurvemask::active(fxcurvemask::Slot::Ripple);
                    // (#3082) Z6c init线程水面mask同步窗口内跳过apply: 并发
                    // setWaterMask = waterMaskCpu_ 无锁双写UB + 主线程 ~98ms
                    // 重复 rebuildWaterField (SLOW 102ms帧根因); 窗口关后本块
                    // memcmp 同数据零成本早退。窗口内也不走 clear 分支 (防清掉
                    // Z6c 正在写入的 mask)。
                    if (rippleMaskReady &&
                        !s_z6cWaterMaskInFlight.load(std::memory_order_acquire)) {
                        auto map = fxcurvemask::currentImageMap(fxcurvemask::Slot::Ripple);
                        particles::g_particleSystem->setWaterMask(
                            fxcurvemask::cpuData(fxcurvemask::Slot::Ripple),
                            fxcurvemask::resolution(fxcurvemask::Slot::Ripple), map.centerX,
                            map.centerY, map.dispW, map.dispH, map.cosR, map.sinR, uvLocal);
                        // FS全屏系统同源mask
                        // (uvLocal=false=世界系) — mode5鱼出生rejection+物理水域约束
                        // 全链生效(FS不设mask则出生水外且不回归)
                        if (particles::g_particleSystemFS)
                            particles::g_particleSystemFS->setWaterMask(
                                fxcurvemask::cpuData(fxcurvemask::Slot::Ripple),
                                fxcurvemask::resolution(fxcurvemask::Slot::Ripple), map.centerX,
                                map.centerY, map.dispW, map.dispH, map.cosR, map.sinR, false);
                    } else if (!rippleMaskReady) {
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
                            1,  // sky mode
                            map.centerX, map.centerY, map.dispW, map.dispH, map.cosR, map.sinR,
                            uvLocal);
                    } else if (fxcurvemask::active(fxcurvemask::Slot::Obstacle)) {
                        auto map = fxcurvemask::currentImageMap(fxcurvemask::Slot::Obstacle);
                        particles::g_particleSystem->setAtmosMask(
                            fxcurvemask::cpuData(fxcurvemask::Slot::Obstacle),
                            fxcurvemask::resolution(fxcurvemask::Slot::Obstacle),
                            2,  // obstacle mode
                            map.centerX, map.centerY, map.dispW, map.dispH, map.cosR, map.sinR,
                            uvLocal);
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
                // (#2354风主令) UPLW拖动冻结期(WARP跳过全部特效渲染pass): 天气钟
                // 同步冻结 — 渲染停+时钟走 = 松手相位突进跳变(风主实测"拖到新位置
                // 特效跳变"根因; 天空/海洋时基 st.timeSec 全由此钟驱动)。冻结后
                // 松手后特效从拖动前相位无缝继续 = 零跳变。
                if (uplwDragFreeze) wDt = 0.0f;
                weather::frameUpdate(wDt);
                weather::syncWeatherParticles(wDt);  // 天气→雨/雪/冰雹/闪电发射器 (#9632)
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
            // (#2354风主20:36令) 交互优先: 拖动中跳过(见ocean段注)
            // (#2795) 前缀缓存回放帧且缓存含天空输出时跳过整链 (march 由
            // #2589 时间驱动块调度在下个渲染帧自动累计补偿); 捕获时天空被
            // 门控关闭 (缓存=纯图像) 而当前门控开启 → 本帧照常渲染覆盖
            const bool skyGate = doRender && contentReady && !editor::isEditorActive() &&
                                 !g_viewer.imageHidden && !(dbgSkip & 1) &&
                                 !uplwDragFreeze && dx11sky::shouldRun();
            if (skyGate && !(pfxReplayThisFrame && s_pfxSkyOn)) {
                g_curStageStr = "sky";
                dx11sky::frame();
            }
            if (s_pfxCapturePending) {
                // (#2795) 前缀捕获: 本帧重渲染了 img3d(+天空链) — 拷贝主 RT
                // 全量入缓存 + 视图/鼠标/图片快照 (下轮失效判定基准)
                s_pfxCapturePending = false;
                if (g_dx11.device && g_dx11.context && g_dx11.sceneTex) {
                    if (!s_pfxTex || s_pfxW != g_dx11.width ||
                        s_pfxH != g_dx11.height) {
                        if (s_pfxTex) s_pfxTex->Release();
                        s_pfxTex = nullptr;
                        D3D11_TEXTURE2D_DESC td = {};
                        g_dx11.sceneTex->GetDesc(&td);
                        td.BindFlags = 0;
                        td.MiscFlags = 0;
                        td.CPUAccessFlags = 0;
                        if (SUCCEEDED(g_dx11.device->CreateTexture2D(
                                &td, nullptr, &s_pfxTex))) {
                            s_pfxW = g_dx11.width;
                            s_pfxH = g_dx11.height;
                        }
                    }
                    if (s_pfxTex) {
                        g_dx11.context->CopyResource(s_pfxTex, g_dx11.sceneTex);
                        s_pfxValid = true;
                        s_pfxAge = 0;
                        s_pfxV[0] = g_viewer.offsetX;
                        s_pfxV[1] = g_viewer.offsetY;
                        s_pfxV[2] = g_viewer.scale;
                        s_pfxV[3] = (float)g_viewer.rotation;
                        s_pfxV[4] = g_viewer.baseW;
                        s_pfxV[5] = g_viewer.baseH;
                        s_pfxM[0] = g_viewer.lastMouseX;
                        s_pfxM[1] = g_viewer.lastMouseY;
                        s_pfxImg = g_overlay.currentImage;
                        s_pfxSkyOn = skyGate;   // 捕获帧非回放帧, 天空是否入缓存即skyGate
                    }
                }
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
                plugins().consumeSoundFieldImpacts();  // 编辑期间持续排空(丢弃), 防退出爆发
            }
            s_ripplePrevEditorActive = rippleEditorActive;
            // (#2425) 粒子系统被快速渲染模式禁用(VM/无GPU, kick 早退两指针恒
            // null)时水波照跑: 2D 水波是轻量后处理不依赖粒子(shouldRun 同判据);
            // 粒子系统存在时仍等分帧收尾完成(半初始化状态不消费)。
            const bool particlesReadyOrDisabled =
                particlesReadyFlag() || (!particles::g_particleUI && !particles::g_particleSystem);
            const bool rippleRun =
                doRender && contentReady && particlesReadyOrDisabled && !rippleEditorActive &&
                !(dbgSkip & 2) &&         // (#2354) FCC_DBG_SKIP bit1: 跳ripples
                !g_viewer.imageHidden &&  // 隐藏图片时水波后处理不绘制(暂停)
                !uplwDragFreeze &&        // (#2354) 手势冻结: 特效整段跳过
                dx11ripples::shouldRun();
            // #10446: 水波不跑(无水面线框等)时持续排空声场冲击队列(丢弃),
            // 防airwave仍分析(音乐模式/柔体在场)时 PluginHost 队列无限累积
            if (!rippleRun && !rippleEditorActive) plugins().consumeSoundFieldImpacts();
            if (rippleRun) {
                g_curStageStr = "ripples";  // 异常定位标记
                dx11ripples::Params rp;
                rp.perspective =
                    0.0f;  // 初始化为0, 由emitter vfxE取max覆盖 (默认值1.0会导致透视永远固定)
                bool hasRippleEmitter = false;
                // #10446 风主令: 无水面线框(水面mask未激活) → 残留水波slot不算
                // 有效发射器: 不驱动鼠标轨迹/声浪/声场水波(否则在地面mask或
                // 默认区域内产生本应删除的水波特效)
                const bool rippleMaskOn = fxcurvemask::active(fxcurvemask::Slot::Ripple);
                if (particles::g_particleSystem) {
                    for (int i = 0; i < particles::g_particleSystem->getEmitterCount(); i++) {
                        const auto& e = particles::g_particleSystem->getEmitter(i);
                        if (e.type != (int)particles::ParticleType::Ripple || e.emitRate <= 0.0f)
                            continue;
                        if (!rippleMaskOn) continue;
                        hasRippleEmitter = true;
                        // vfxA=水面远近(dropRadiusPx=波纹视觉大小), vfxB=折射幅度(perturbance),
                        // vfxC=涟漪强度(strengthScale) vfxA=0代表水面无穷远→波纹小到不可见;
                        // vfxA范围0~1, 默认0.3 效果×0.34(减小66%): 原 20*(vfxA/0.5)=40*vfxA →
                        // 现 6.8*vfxA
                        rp.dropRadiusPx = 6.8f * e.vfxA;
                        rp.perturbance = 0.03f * (e.vfxB / 0.50f);
                        rp.strengthScale = e.vfxC / 0.30f;
                        // 水面远近(vfxA)作为全局缩放: vfxA<1时, 折射幅度和涟漪强度也按比例缩减
                        {
                            float vfxA_clamped = std::clamp(e.vfxA, 0.0f, 1.0f);
                            float distScale =
                                std::clamp(vfxA_clamped, 0.0f, 1.0f);  // 0=无穷远(不可见), 1=全尺寸
                            rp.perturbance *= distScale;
                            rp.strengthScale *= distScale;
                        }
                        // 衰减速度 vfxD: 0=永不衰减(damp=1.0); 0.60→0.995; 1.5(顶)→0.92
                        // ≈1秒平复(@60Hz)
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
                        // (须扫完全部 emitter — 只取首个会在多 slot 时 UI 改了当前槽但渲染仍读到
                        // vfxE=0)
                        if (e.vfxE > rp.perspective) rp.perspective = e.vfxE;
                        if (e.vfxF > 0.01f) rp.waveSpeed = e.vfxF * 2.5f;  // 实际波速 = vfxF×2.5
                        // 注意: 不 break, 扫完全部 Ripple
                    }
                }
                // 注: 面板滑条值已在 particle_ui.cpp 的slider回调中实时写入emitter数据,
                // 渲染时无需用面板数据覆盖rp — emitter即真值

                // (#2532) VM快速渲染旁路(BRD/WARP+Auto档): kickParticleInitAsync 被
                // dx11FastRenderModeEffective 门早退 → 粒子系统永不存在(pumpDiag铁证
                // async=0 initDone=0) → type15环境涟漪环发射器缺席 → 除鼠标轨迹外
                // 高度场零波源 = 安装器UI水面死寂(真机常驻1个椭圆环循环换位)。
                // 此处从当前图独立"ripple"节(sidecar)构建rp — 鼠标波获得图片真实
                // vfx参数(透视=椭圆环, 旧默认perspective=0+dropRadiusPx=20=大正圆即
                // "完全的圆形且过于巨大"残因), 并按发射器节奏向高度场直供环境波。
                // 真机(FL>=11_0非BRD)恒false; VM授权档(低/中/高)粒子照常init →
                // hasRippleEmitter=true 同样不进 — 零真机行为变化。
                if (!hasRippleEmitter && rippleMaskOn && !weather::params().oceanEnabled &&
                    dx11FastRenderModeEffective()) {
                    particles::ParticleSettings ambSet;
                    bool hasAmbSet = false;
                    {
                        std::lock_guard<std::recursive_mutex> ambLk(g_imgPartMtx);
                        auto ambIt = g_overlay.imageRipple.find(g_overlay.currentImage);
                        if (ambIt != g_overlay.imageRipple.end()) {
                            ambSet = ambIt->second;
                            hasAmbSet = true;
                        }
                    }
                    // 无"ripple"节回退默认值域(与 defaultRippleSettings 等价:
                    // vfx 0.30/0.50/0.30 D=0.6 E=0.8 F=0.6 rate=12 life=1.15)
                    auto ambApplyVfx = [&rp](float vA, float vB, float vC, float vD,
                                             float vE, float vF) {
                        // 与上方发射器扫描逐式同源(L6163-6202)
                        rp.dropRadiusPx = 6.8f * vA;
                        rp.perturbance = 0.03f * (vB / 0.50f);
                        rp.strengthScale = vC / 0.30f;
                        float distScale = std::clamp(vA, 0.0f, 1.0f);
                        rp.perturbance *= distScale;
                        rp.strengthScale *= distScale;
                        float x = std::clamp(vD, 0.0f, 1.5f);
                        if (x <= 0.60f) {
                            rp.damp = 1.0f + (0.995f - 1.0f) * (x / 0.60f);
                        } else {
                            rp.damp = 0.995f + (0.92f - 0.995f) * ((x - 0.60f) / 0.90f);
                        }
                        if (rp.perspective < vE) rp.perspective = vE;
                        if (vF > 0.01f) rp.waveSpeed = vF * 2.5f;
                    };
                    if (hasAmbSet) {
                        ambApplyVfx(ambSet.vfxA, ambSet.vfxB, ambSet.vfxC, ambSet.vfxD,
                                    ambSet.vfxE, ambSet.vfxF);
                    } else {
                        ambApplyVfx(0.30f, 0.50f, 0.30f, 0.60f, 0.80f, 0.60f);
                    }
                    if (rp.dropRadiusPx < 0.0f) rp.dropRadiusPx = 0.0f;
                    if (rp.perturbance < 0.0f) rp.perturbance = 0.0f;
                    if (rp.strengthScale < 0.0f) rp.strengthScale = 0.0f;
                    if (rp.damp < 0.90f) rp.damp = 0.90f;
                    if (rp.damp > 1.0f) rp.damp = 1.0f;
                    // 环境波直供: 节奏=精灵环寿命(真机 type15 max=1 语义: 一环 fade
                    // 后下一环新位置), 并发≤4门(envPoolCount, 环寿命4.4s/间隔1.15s
                    // 稳态3-4环=一环醒目+余波淡出); 强度/半径=雹波镜像click
                    // (#2527风主令标定 rad=baseRad×2, str=0.14×baseStr) — 落点
                    // mask内随机(injectRandomDrops), 低档波池/准入链原样生效
                    if (rp.dropRadiusPx >= 0.05f && rp.strengthScale >= 1e-4f) {
                        const float ambRate =
                            hasAmbSet ? (std::max)(ambSet.paramEmitRate, 0.0f) : 12.0f;
                        const float ambLife =
                            hasAmbSet ? (std::max)(ambSet.paramLife, 0.25f) : 1.15f;
                        // 有效节奏: 一环 per max(寿命, 1/rate)
                        const float ambHz = 1.0f / (std::max)(ambLife, 1.0f / (std::max)(ambRate, 0.01f));
                        static double s_ambLastT = -1.0;
                        static double s_ambAccum = 0.0;
                        const double ambNow = platformGetTime();
                        double ambDt =
                            (s_ambLastT > 0.0) ? (ambNow - s_ambLastT) : 0.0;
                        s_ambLastT = ambNow;
                        if (ambDt < 0.0) ambDt = 0.0;
                        if (ambDt > 0.25) ambDt = 0.25;
                        s_ambAccum += (double)ambHz * ambDt;
                        if (s_ambAccum >= 1.0 && dx11ripples::envPoolCount() < 4) {
                            s_ambAccum = 0.0;
                            dx11ripples::injectRandomDrops(
                                1, rp.dropRadiusPx * 2.0f, 0.14f * rp.strengthScale,
                                fxcurvemask::Slot::Ripple, false);
                        }
                        if (s_ambAccum > 4.0f) s_ambAccum = 4.0f;  // 长休眠后不补发
                    }
                }

                if (rp.perspective < 0.0f) rp.perspective = 0.0f;
                if (rp.perspective > 1.0f) rp.perspective = 1.0f;
                // 屏幕 → 客户区 → DX backbuffer 像素 (统一实现, 与高度场
                // 顶左原点一致; #2663 风主令#12566 抽为共享函数)
                float mx = 0.0f, my = 0.0f;
                if (!mouseScreenToDxPx(mx, my)) { mx = my = 0.0f; }
                // 鼠标轨迹水波: 水波粒子在跑 或 海洋水体模式 (#9656三轮: 海洋
                // 开启+水面mask时鼠标交互同样驱动高度场 — 无水波发射器时旧版
                // inside=false = 鼠标波纹无响应) (与面板当前选中类型无关)
                // (#2425) 粒子系统禁用(VM)的 2D 模式: 水面 mask 激活即鼠标交互
                // 可用 (hasRippleEmitter/oceanRipple 在无粒子系统下均恒 false,
                // 不补此分支则高度场无任何落点源 = 水波依旧"毫无效果")
                bool inside = false;
                bool down = false;
                const bool oceanRipple = weather::params().oceanEnabled &&
                                         fxcurvemask::active(fxcurvemask::Slot::Ripple);
                const bool maskRippleNoParticles = !hasRippleEmitter && !oceanRipple &&
                                                   fxcurvemask::active(fxcurvemask::Slot::Ripple);
                if (hasRippleEmitter || oceanRipple || maskRippleNoParticles) {
                    inside = (mx >= 0.0f && my >= 0.0f && mx < (float)g_dx11.width &&
                              my < (float)g_dx11.height);
                    if (particles::g_particleUI && particles::g_particleUI->isImageAreaScope())
                        inside = inside && g_viewer.mouseOnImage;
                    if (inside && fxcurvemask::active(fxcurvemask::Slot::Ripple)) {
                        inside =
                            fxcurvemask::containsScreenPixel(fxcurvemask::Slot::Ripple, mx, my);
                    }
                    down = mousesample::get().leftDown;  // 统一按钮读取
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
                // (声场冲击的延迟落点最多360ms, 加上传播消散约1s, 3秒覆盖完整周期)
                static double s_soundRippleLastT = 0.0;
                // 声场模式冲击: 从 PluginHost 消费声场事件 → 水波/粒子/柔体
                // (水波冲击统一归声场开关管理: 声场关=无音乐驱动水波,
                //  bassBurst重低音水波旧路径已移除 — 与"只允许声场对水波冲击"原则一致)
                {
                    auto sfImpacts = plugins().consumeSoundFieldImpacts();
                    if (!sfImpacts.empty()) {
                        const float strScale = rp.strengthScale >= 0.0f ? rp.strengthScale : 0.0f;

                        // 水波边界: 根据水面线框mask或默认下半部分
                        // sx: -1(全左)~+1(全右), sy: -1(低频/底部)~+1(高频/顶部)
                        float boundUMin = 0.0f, boundUMax = 1.0f;
                        float boundVMin = 0.0f, boundVMax = 1.0f;  // V空间: 0=顶部, 1=底部
                        bool hasWaterBounds = false;
                        if (fxcurvemask::active(fxcurvemask::Slot::Ripple)) {
                            hasWaterBounds =
                                fxcurvemask::getBoundsUV(fxcurvemask::Slot::Ripple, boundUMin,
                                                         boundVMin, boundUMax, boundVMax);
                        }
                        if (!hasWaterBounds) {
                            // 无水面线框: 默认图片下半部分
                            boundUMin = 0.0f;
                            boundUMax = 1.0f;
                            boundVMin = 0.5f;  // 下半部分: V=0.5~1.0
                            boundVMax = 1.0f;
                        }

                        // 不使用内缩: 声场定位(含最边缘sx/sy=±1)必须映射到真实bounds
                        // 保持完整的水波显示与冲击触发范围 (bounds即mask包围盒, 边缘像素在mask内)

                        // mask内clamp(兜底): 仅当落点不在mask内时,
                        // 沿bounds中心方向二分搜索最近有效点 确保落点一定在水面可见区域, 否则render
                        // shader会用mask裁剪掉水波 正常落点(映射到bounds内)时直接返回原位置,
                        // 不缩小触发范围
                        const float boundsCx = (boundUMin + boundUMax) * 0.5f;
                        const float boundsCy = (boundVMin + boundVMax) * 0.5f;
                        auto clampDropToMask = [&](float& u, float& v) -> bool {
                            u = std::clamp(u, 0.0f, 1.0f);
                            v = std::clamp(v, 0.0f, 1.0f);
                            if (!fxcurvemask::active(fxcurvemask::Slot::Ripple)) return true;
                            if (fxcurvemask::containsUV(fxcurvemask::Slot::Ripple, u, v))
                                return true;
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

                        bool sfAnyRippleHit = false;  // 本帧声场是否有效触发了水波
                        for (const auto& [sx, sy, sforce] : sfImpacts) {
                            bool sfRippleHit = false;  // 本轮声场是否有效触发了水波
                            // --- 水面冲击 ---
                            // force(=ratio归一化能量)范围0~1
                            if (hasRippleEmitter) {
                                // sy(-1~+1): -1=低频→水面底部(boundVMax),
                                // +1=高频→水面顶部(boundVMin) 直接映射到真实bounds:
                                // 高频定位到水面顶部边缘, 低频定位到底部边缘
                                float v = boundVMin + (1.0f - sy) * 0.5f * (boundVMax - boundVMin);

                                // 半径: 与鼠标交互统一 (radiusPx×2.0, #9656十一轮标定)
                                float rad = rp.dropRadiusPx * 2.0f;
                                if (rad < 0.05f) rad = 0.05f;
                                // 强度: force映射到水波强度, 乘以声浪系数(per-emitter)
                                float awScale = (rippleAirwave / 30000.0f) * 2.0f;
                                if (awScale > 2.0f) awScale = 2.0f;
                                // 低音力度过渡: 从低音阈值(~250Hz, sy≈-0.1)开始系数1.0,
                                // 到最低频(sy=-1)系数2.0 sy > -0.1 → 系数1.0; sy = -1 → 系数2.0;
                                // 中间线性过渡
                                float bassBoost =
                                    1.0f + std::clamp((-sy - 0.1f) / 0.9f, 0.0f, 1.0f);
                                // #10288 风主令: 标准音量强度=鼠标交互 (鼠标=0.14·strengthScale)
                                // sforce 重映射: 标准音量典型能量~0.35→倍率0.88≈鼠标, 峰值→1.2略强
                                float sfE = std::clamp(sforce * 2.5f, 0.0f, 1.2f);
                                float str = 0.14f * strScale * sfE * bassBoost *
                                            g_config.airwaveVolume * awScale;

                                // 超低音特殊处理: 120Hz以下(band 0~7, bassSpread>0.5)
                                // 超低音难以区分左右, 在识别位置基础上叠加频率偏移, 对称触发2个水波
                                float bassSpread = std::max(0.0f, -sy);  // 0~1, 越低越大
                                if (bassSpread > 0.5f && str > 1e-6f && v >= 0.0f && v <= 1.0f) {
                                    // 基础位置: 使用立体声识别结果 sx (映射到真实bounds,
                                    // 保留边缘定位)
                                    float uBase =
                                        boundUMin + (sx + 1.0f) * 0.5f * (boundUMax - boundUMin);
                                    float uHalfRange = (boundUMax - boundUMin) * 0.5f;
                                    // 频率越低偏移越大: 120Hz→0.5倍半宽, 30Hz→0.85倍半宽
                                    // bassSpread范围 0.5~1.0, 映射到偏移 0.3~0.85
                                    float t = (bassSpread - 0.5f) / 0.5f;  // 0~1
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
                                    float u =
                                        boundUMin + (sx + 1.0f) * 0.5f * (boundUMax - boundUMin);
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
                        if (sfAnyRippleHit) s_soundRippleLastT = curTime;
                        // --- 粒子散开冲量 ---
                        // 声场不再直接触发粒子散开冲量(避免低音持续驱散昆虫)
                        // 散开冲量只由鼠标左键点击触发(particle_ui.cpp中处理)
                        // 声场对粒子的影响完全通过 breezeWind/airwaveWind 风力通道
                    }
                }
                // 微风触发水波: 微风系数控制触发频率 (效果减半); 低特效跳过
                {
                    static double s_breezeDropAccum = 0.0;
                    static double s_breezeDropLastT = 0.0;
                    if (aq::effectiveMode() != (int)aq::Mode::Low && hasRippleEmitter &&
                        rippleBreeze > 0.0f &&
                        (fxcurvemask::active(fxcurvemask::Slot::Ripple) ||
                         fxcurvemask::active(fxcurvemask::Slot::Ground))) {
                        double dtBreeze = (s_breezeDropLastT > 0.0) ? (curTime - s_breezeDropLastT)
                                                                    : (1.0 / 60.0);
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
                            const float strScale =
                                rp.strengthScale >= 0.0f ? rp.strengthScale : 0.0f;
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
                    // 仅地面 → 冠花落点用地面; 有水面 → 用水面 (与 render 裁剪一致)。
                    // (#2520: 2D高度场注入已删, weatherSlot现仅服务冠花落点采样/海洋注入)
                    const fxcurvemask::Slot weatherSlot = (groundMaskOn && !waterMaskOn)
                                                              ? fxcurvemask::Slot::Ground
                                                              : fxcurvemask::Slot::Ripple;
                    const float baseRad = rp.dropRadiusPx > 0.0f ? rp.dropRadiusPx : 0.0f;
                    const float baseStr = rp.strengthScale > 0.0f ? rp.strengthScale : 0.0f;
                    const float kRainStr = 0.14f;         // #2527风主令: 雨波=鼠标同级(微弱波禁止)
                    const float kHailStr = 0.14f;         // #2527风主令: 雹波=鼠标click同参(kClickStrength)
                    const float kWeatherRadMul = 0.3f;     // 雨水面水花大小 ×0.3(雨滴细密小环)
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
                    // #10268: 发射器扫描不再被mask/声浪抑制门死 — 水花冠独立于
                    // 波纹高度场(声浪抑制只让波纹避让, 冠花照常; 无mask场景冠花
                    // 走底部带回落 = 旧"雨有花雹无花"根因之一)
                    if (rippleDriveOn && particles::g_particleSystem) {
                        for (int i = 0; i < particles::g_particleSystem->getEmitterCount(); i++) {
                            const auto& e = particles::g_particleSystem->getEmitter(i);
                            if (e.emitRate <= 0.0f) continue;
                            if (e.type == (int)particles::ParticleType::Rain) {
                                float dens = e.vfxA;
                                if (dens < 0.0f) dens = 0.0f;
                                if (dens > 1.5f) dens = 1.5f;
                                // 密度=0 → 不触发水面水波; 拉满相对旧满密度数量 ×5
                                if (dens < 1e-4f) continue;
                                const float densN = dens / 1.5f;  // 0..1
                                const float kOldFull = 0.7f + 0.8f * (1.5f / 0.85f);
                                rainRate += e.emitRate * densN * kOldFull * 5.0f;
                                rainVfxCSum += e.vfxC;
                                rainN++;
                            } else if (e.type == (int)particles::ParticleType::SnowHail) {
                                // 雪花(hv0-3)不触发水波 —
                                // emitter.textureIndex=相对变体号: 0-3=雪flake/4-5=冰雹/6-9=陨石/
                                // -1=随机(可能落flake→也禁)。只有实心冰雹/陨石冲击水面触发水波
                                if (e.textureIndex <= 3) continue;  // 含-1(随机,可能落flake)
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
                        double dtDrop = (s_weatherDropLastT > 0.0) ? (curTime - s_weatherDropLastT)
                                                                   : (1.0 / 60.0);
                        s_weatherDropLastT = curTime;
                        if (dtDrop < 0.0) dtDrop = 0.0;
                        if (dtDrop > 0.25) dtDrop = 0.25;
                        // #10268风主令: 雨/雹·所有水面随机水花冠 — 与波纹落点同位, 经
                        // lua_spawn通道出生type14独立水花(程序化冠, 钉发射高度, 不占
                        // 发射器配额); 冠径(1080基准px)由调用方按降水强度给出。
                        // 自选落点UV(不动高度场只出冠花): 有mask=mask内采样;
                        // 无mask=底部带(v0.88~0.985, 对齐雨FS假水花落域)
                        auto pickCrownUVs = [&](float* cu, float* cv, int want) {
                            const bool slotOn = fxcurvemask::active(weatherSlot);
                            int got = 0;
                            for (int t = 0; t < want * 32 && got < want; t++) {
                                float u = (float)(rand() % 10000) / 9999.0f;
                                float v = (float)(rand() % 10000) / 9999.0f;
                                if (slotOn) {
                                    if (!fxcurvemask::containsUV(weatherSlot, u, v)) continue;
                                } else {
                                    v = 0.88f + v * 0.105f;  // 底部带回落
                                }
                                cu[got] = u;
                                cv[got] = v;
                                got++;
                            }
                            return got;
                        };
                        auto spawnWaterCrowns = [&](const float* cu, const float* cv, int queued,
                                                    float crownBase, float lifeLo, float lifeHi) {
                            if (queued <= 0) return;
                            particles::ParticleSystem* ps = particles::g_particleSystem;
                            if (!ps) return;
                            const float* icr = ps->imgContentRect();
                            if (icr[2] <= 1.0f || icr[3] <= 1.0f) return;
                            std::vector<float> items;
                            items.reserve((size_t)queued * 20);
                            for (int k = 0; k < queued; k++) {
                                // 图片UV → 居中世界系(粒子池同域); z小负值=微远层次
                                const float wx = icr[0] + cu[k] * icr[2];
                                const float wy = icr[1] + (1.0f - cv[k]) * icr[3];
                                const float wz = -(float)(rand() % 41);
                                const float r1 = (float)(rand() % 1000) / 999.0f;
                                const float r2 = (float)(rand() % 1000) / 999.0f;
                                // {pos.xyz,size, vel.xyz,life, type,variant,emitter,tag,
                                //  pin,hue,light,alpha, fx4}
                                float it[20] = {wx,    wy,   wz,    crownBase * (0.8f + 0.4f * r1),
                                                0,     0,    0,     lifeLo + (lifeHi - lifeLo) * r2,
                                                14.0f, 0.0f, -1.0f, 0.0f,
                                                0.0f,  0.0f, 0.0f,  0.85f,
                                                0,     0,    0,     0};
                                items.insert(items.end(), it, it + 20);
                            }
                            ps->setLuaSpawnBatch(items);
                        };
                        // #2527风主令: 开雨/雹时按降水强度在全水面激发水波 —
                        // 海洋模式(ps_ocean 3D真波)与2D水面(ps_render扭曲)同源
                        // 高度场统一注入(#2520的2D禁注反转, 强度/密度∝降水强度)。
                        // 门控不越权: 注入经 pendingDrops→dropSegAtImageUV 既有
                        // 链(低特效波池60/环境48/FIFO窗口限流原样生效)。
                        // rp参数仅在有Ripple mask的路径上有效(hasRippleEmitter/
                        // oceanRipple), 故 rippleDriveOn+Ripple mask=水面确在。
                        const bool oceanWater =
                            weather::params().oceanEnabled &&
                            fxcurvemask::active(fxcurvemask::Slot::Ripple);
                        const bool waterInject =
                            oceanWater ||
                            (rippleDriveOn &&
                             fxcurvemask::active(fxcurvemask::Slot::Ripple));
                        // #2527: 低特效波池(48环境/3s窗)协调标记 — 雨/雹注入率
                        // 在低档统一整形到池稳态进出率, 高档海洋沿用#10268原率
                        const bool lowFx =
                            aq::effectiveMode() == (int)aq::Mode::Low;
                        if (rainN > 0 && rainRate > 0.0f) {
                            // #10268风主令: 水花/波纹密度×3 (60→180/s, 每帧≤3落点;
                            // 环径已×0.3缩放, 叠加干涉风险低) — 海洋模式沿用。
                            if (rainRate > 180.0f) rainRate = 180.0f;
                            // #2527修正: 低特效波池(48环境/3s窗)协调 — 稳态进出
                            // 率=16/s; #10268原率(180/s)灌低档 48 池会 0.26s 内同批
                            // 占满→3s 后同批死亡同批补充 = 呼吸振荡 (实测 pass=0↔51
                            // 剧烈摆动)。**仅低特效整形** — 中高档无池限流(模拟
                            // 容量自然覆盖更新), 沿用#10268原率不限16/s (风主令)
                            const float rainRate2d = 16.0f * std::clamp(
                                weather::params().precipIntensity, 0.0f, 1.5f);
                            const float rainGated = lowFx ? rainRate2d : rainRate;
                            // 水花大小随降水强度 (#9656: 0.5×~1×, I=1与旧观感一致)
                            float rad = baseRad * kWeatherRadMul *
                                        std::clamp(weather::params().precipIntensity, 0.4f, 1.0f);
                            float str = kRainStr * baseStr * rainSplashCoef;
                            s_rainDropAccum += (double)rainGated * dtDrop;
                            int n = (int)s_rainDropAccum;
                            if (n > 3) n = 3;
                            if (n > 0) {
                                s_rainDropAccum -= (double)n;
                                float cu[3] = {}, cv[3] = {};
                                int queued = 0;
                                if (waterInject && !soundRippleSuppress) {
                                    // 波纹高度场注入(#2527: 海洋3D真波+2D水面
                                    // 统一; 落点限水面mask, 冠花与落点同位)
                                    queued = dx11ripples::injectRandomDropsUV(
                                        n, rad, str, weatherSlot,
                                        true, cu, cv, 3);
                                } else {
                                    // 声浪抑制(波纹避让)或无水面mask: 只出冠花
                                    // (无mask回落底部带, #10268语义保留)
                                    queued = pickCrownUVs(cu, cv, n);
                                }
                                // #10268: 雨·水花冠(小; 大小∝水花滑条vfxC∝降水强度)
                                const float sizeN = std::clamp(rainSplashCoef / 1.5f, 0.0f, 1.0f);
                                spawnWaterCrowns(cu, cv, queued, 22.0f + 34.0f * sizeN, 0.30f,
                                                 0.50f);
                            }
                        } else {
                            s_rainDropAccum = 0.0;
                        }
                        if (hailN > 0 && hailRate > 0.0f) {
                            // #10268风主令: 密度×3 (24→72/s, 每帧≤3落点) — 海洋沿用
                            if (hailRate > 72.0f) hailRate = 72.0f;
                            // #2527修正: 低特效=池协调率(48池/3s窗稳态进出16/s,
                            // 雨雹同级 — 雹径大但密度一致, 避免 6/s 稀疏感);
                            // 中高档不限16/s 沿用#10268原率(风主令)
                            const float hailRate2d = 16.0f * std::clamp(
                                weather::params().precipIntensity, 0.0f, 1.5f);
                            const float hailGated = lowFx ? hailRate2d : hailRate;
                            // #2527风主令: 雹波=鼠标click逐参数镜像 —
                            // rad=baseRad×2.0 (同L2406 radiusPx×2.0),
                            // str=0.14×baseStr (同kClickStrength×strengthMul);
                            // 密度16×I随强度联动, 强度/大小不打折不增量
                            float rad = baseRad * 2.0f;
                            float str = kHailStr * baseStr;
                            s_hailDropAccum += (double)hailGated * dtDrop;
                            int n = (int)s_hailDropAccum;
                            if (n > 3) n = 3;  // 每帧≤3 (环径小, 干涉风险低)
                            if (n > 0) {
                                s_hailDropAccum -= (double)n;
                                // #2527风主令: 删除冰雹落地附带的水花/水雾等所有
                                // 额外特效 — CPU冠花(66+102·I)/GPU落水冠(c2_life_
                                // ground)/waterEvent全删; 全水面水波统一按降水
                                // 强度激发(强度=click量级×0.33档, 海洋+2D同源)
                                if (waterInject && !soundRippleSuppress) {
                                    dx11ripples::injectRandomDropsUV(
                                        n, rad, str, weatherSlot,
                                        true, nullptr, nullptr, 0);
                                }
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
                // #10112: 水波模式同用"水面线框边缘融合"滑条 (海洋/水波同参数)
                rp.edgeFade = weather::params().edgeFadeWater;
                if (particles::g_particleSystem) {
                    // 全图平均亮度: envAmbient RGB → 灰度
                    float ar = particles::g_particleSystem->envAmbientR();
                    float ag = particles::g_particleSystem->envAmbientG();
                    float ab = particles::g_particleSystem->envAmbientB();
                    rp.ambientLum = 0.299f * ar + 0.587f * ag + 0.114f * ab;
                }
                // 风生微波 (#2518R3): 全水面涟漪层 = 全局微风链的**恒定风**驱动
                //   (恒定风 + 风向 + 湍流); 间歇风/声浪一律不进涟漪 —
                //   风主令: 间歇风脉动=涟漪抖动, 声浪不影响涟漪。
                //   量纲链 (生产者 softbody_render): 导出力 = 面板力(N) × forceFactor,
                //   面板力(N) = 风速(米/秒) × kWindForcePerMps(0.1) ⇒
                //   v = bMag/(kWindForcePerMps×forceFactor) = 真实恒定风速(米/秒)。
                //   响应曲线 (风主令: 恒定风调节全程可感):
                //     ampN = (v/36)^0.30 × 系数增益, windAmp = 0.9·ampN
                //   感知幂曲线替代 tanh — 双 tanh(R1)/单 tanh(R2) 在 v≥3米/秒 饱和,
                //   滑条大半行程无感; 幂曲线每档翻倍风都有一致可见增量:
                //   v=0.6→0.26, 2→0.38, 5→0.50, 10→0.61, 20→0.75, 36→0.90
                //   (shader 内波长随 ampN 110→28 周期同步拉长, 微波→涌浪)
                //   微风系数: 20000=标准响应(gain 1), 80000=×4 带内增强, 0=不受影响
                {
                    float effTurb = g_config.windEnabled ? g_config.windTurbulence
                                                         : 0.0f;  // 全局湍流 + 微波脉动贡献
                    bool hasSteadyDir = false;  // 恒定风已设风向 (声浪块判定)
                    // 微风系数 (0=不受影响): rippleWindScale 已取水波 slot 值, /80000 → 档位
                    float brScale = (rippleBreeze > 0.0f) ? (rippleBreeze / 80000.0f) : 0.0f;
                    if (brScale > 1.0f) brScale = 1.0f;
                    if (brScale > 1e-4f) {
                        // 恒定风真值 (生产者独立导出, 含风向; 无消费者门限制)
                        float bx = getBreezeSteadyForceX(), bz = getBreezeSteadyForceZ();
                        float bMag = sqrtf(bx * bx + bz * bz);
                        float kNps = FccConfig::kWindForcePerMps * g_config.forceFactor;
                        if (bMag > 1e-9f && kNps > 1e-9f) {
                            float v = bMag / kNps;         // 真实恒定风速 (米/秒, 面板0~36)
                            float t = v / 36.0f;           // 满量程=36米/秒 (12级飓风)
                            if (t > 1.0f) t = 1.0f;
                            float lvl = powf(t, 0.30f);    // 感知幂曲线 (全区间可感)
                            float gain = brScale / 0.25f;  // 系数增益 (20000=标准)
                            float ampN = lvl * gain;
                            if (ampN > 1.0f) ampN = 1.0f;
                            // 顺风分量 (Z=北 → UV v=-Z; 与旧2D语义全角度数值恒等)
                            rp.windDirX = bx / bMag;
                            rp.windDirY = -bz / bMag;
                            hasSteadyDir = true;
                            rp.windAmp = 0.9f * ampN;
                            // 微波区域不均匀度随幅值 (湍流空间调幅, shader fbm)
                            effTurb = (std::max)(effTurb, 0.35f * ampN);
                        }
                    }
                    // 声浪→微波涌动 (#2518R4 恢复, 修中高档单调): 音乐声浪包络
                    // 调制全水面微波幅度+波浪推进加速(gustAmp) — 中高档水面
                    // 涌动感来源; R3 全剔除后仅剩恒定风静态幅值=水面死寂
                    // (风主 2026-10-30 报告"和低特效一样单调")。防抖三原则:
                    // ①包络低通 τ=0.8s (节拍级 0.5~2Hz 波动→秒级缓涌)
                    // ②只用幅度调制, 风向不受声浪跳变 (无恒定风时风向低通
                    // τ=2s 缓随声浪合力向) ③间歇风脉动保持剔除 (风主令:
                    // 脉动=抖动)。归一同旧版: tanh(力×2.5)×声浪系数档位。
                    float awScale = (rippleAirwave > 0.0f) ? (rippleAirwave / 30000.0f) : 0.0f;
                    if (awScale > 1.0f) awScale = 1.0f;
                    rp.gustAmp = 0.0f;
                    if (awScale > 1e-4f) {
                        float ax = getDirectWindForceX() + getClothWindForceX();
                        float az = getDirectWindForceZ() + getClothWindForceZ();
                        float aMag = sqrtf(ax * ax + az * az);
                        // 帧率无关包络低通 (τ=0.8s)
                        double awNow = platformGetTime();
                        static double s_awEnvT = -1.0;
                        static float s_awEnv = 0.0f;
                        float awDt = (s_awEnvT > 0.0) ? (float)(awNow - s_awEnvT) : 0.016f;
                        s_awEnvT = awNow;
                        if (awDt < 0.0f || awDt > 0.5f) awDt = 0.016f;
                        s_awEnv += (aMag - s_awEnv) * (1.0f - expf(-awDt / 0.8f));
                        float aN = tanhf(s_awEnv * 2.5f) * awScale;   // 0~1 声浪涌动档
                        if (aN > 1e-4f) {
                            // 幅度涌动: 声浪满档 +0.30 叠加于恒定风电平 (上限 0.9)
                            rp.windAmp = (std::min)(rp.windAmp + 0.30f * aN, 0.9f);
                            // 波浪推进加速+区域增强 (shader: amp×(1+gust×0.5)+相位加速)
                            rp.gustAmp = 1.2f * aN;
                            effTurb = (std::max)(effTurb, 0.5f * aN);
                            // 无恒定风时: 风向 τ=2s 低通缓随声浪合力向
                            if (!hasSteadyDir && aMag > 1e-7f) {
                                static float s_awDirX = 0.0f, s_awDirZ = 1.0f;
                                float dA = 1.0f - expf(-awDt / 2.0f);
                                s_awDirX += (ax / aMag - s_awDirX) * dA;
                                s_awDirZ += (az / aMag - s_awDirZ) * dA;
                                float dLen = sqrtf(s_awDirX * s_awDirX + s_awDirZ * s_awDirZ);
                                if (dLen > 1e-6f) {
                                    rp.windDirX = s_awDirX / dLen;
                                    rp.windDirY = -s_awDirZ / dLen;
                                }
                            }
                        }
                    }
                    if (effTurb > 2.0f) effTurb = 2.0f;
                    rp.windTurb = effTurb;
                    // 低特效: 风微波参数全清零 (微波层不渲染不烘焙)
                    if (aq::effectiveMode() == (int)aq::Mode::Low) {
                        rp.windDirX = 0.0f;
                        rp.windDirY = 0.0f;
                        rp.windAmp = 0.0f;
                        rp.windTurb = 0.0f;
                        rp.gustAmp = 0.0f;
                    }
                }
                // 海洋水体模式: 水波渲染抑制 — 仿真继续 (交互波高度场供海洋采样),
                // 水面像素渲染由 dx11ocean 接管 (Gerstner 波面+反射/折射)。
                // (#2281 I3a') 海洋真会渲染才抑制: 低档海洋禁用时 ripples 渲染
                // 接管水面 = 2D水波替代。原条件(oceanEnabled)在海洋不跑的档位
                // (低档/特效none)仍抑制 = 水面死图(ripples仿真相位但从不渲染)。
                dx11ripples::setRenderSuppressed(dx11ocean::shouldRun());
                // #3016 粒子链水面锚定单一权威: 海洋几何地平线 (与网格VS投影/
                // 渲染rd/波面信息图同源, dx11_ocean cb.oceanHorizon); 海洋帧未
                // 产出时回退天气天际线。旧锚=天气 horizonV 在无天空线框图比渲染
                // 锚低 vMin-(vMin-0.07)=0.07·H(≈150px@2160) → 漂浮物水线整体偏低,
                // 近场跌破屏底 → overWater=false → 地面链钉在图片底部(风主#15337)。
                const float oceanAnchorV = (std::max)(0.0f, (std::min)(0.92f,
                    dx11ocean::oceanHorizonV() >= 0.0f ? dx11ocean::oceanHorizonV()
                                                        : weather::state().horizonV));
                dx11ripples::WaterEvtPolicy ep;
                ep.dropRadiusPx = rp.dropRadiusPx > 0.0f ? rp.dropRadiusPx : 8.0f;
                ep.strengthScale = rp.strengthScale;
                ep.perspective = rp.perspective;
                ep.oceanOn = weather::params().oceanEnabled;
                ep.oceanWorld = dx11ripples::renderSuppressed();
                ep.fovV = weather::params().fovVRad();
                ep.horizonV = oceanAnchorV;
                ep.camH = (std::max)(weather::params().camHeight,
                                     weather::Params::kCamHeightMin);
                // #9888/#3016 粒子触水事件纯GPU注入 (浮叶涟漪/器物升沉波/陨石爆):
                // physics CS 写的 waterEvents SRV + kind策略交给 ripples, frame()
                // 内 cs_drop_events GPU 展开 → 与 CPU 落点合并单次全幅批注入。
                // 免 staging Copy+Query+Map/CPU队列/drain/逐落点全幅 pass
                // (海洋档旧=每落点一次 RG32F 全屏 draw, 最多6/帧)。
                if (s_oceanSplit && particles::g_particleSystem &&
                    particles::g_particleSystem->hasRenderableParticles()) {
                    dx11ripples::setParticleWaterEvents(
                        particles::g_particleSystem->waterEventsSrv(), ep);
                } else {
                    dx11ripples::setParticleWaterEvents(nullptr, ep);
                }
                dx11ripples::frame(mx, my, inside, down, rp);
            }

            // ── #9888 海洋3D对齐: 粒子水下判定参数计算 (worker下一帧GL消费) ──
            //    对齐: P=(0,camH,0)+rd·(viewZ·k); k=水域mask中心 z=0 粒子沉水下1m
            //    d组(#9964 浮叶随波漂移): 云风向(单位向量)+峰波相速
            s_oceanSplit = dx11ocean::shouldRun();
            // #15669 诊断: shouldRun 逐因子取证 (2s节流)
            static double s_oaDiagT2 = 0.0;
            {
                double tD = platformGetTime();
                if (logDebugEnabled() && tD - s_oaDiagT2 > 2.0) {
                    s_oaDiagT2 = tD;
                    dbgPrint("[oaDiag2#15669] split=%d effDis=%d oceanEn=%d "
                             "mode=%d maskAct=%d horizon=%0.3f\n",
                             s_oceanSplit ? 1 : 0,
                             aq::effectsDisabled() ? 1 : 0,
                             weather::params().oceanEnabled ? 1 : 0,
                             (int)aq::effectiveMode(),
                             fxcurvemask::active(fxcurvemask::Slot::Ripple) ? 1 : 0,
                             dx11ocean::oceanHorizonV());
                }
            }
            {
                float oa[12] = {};
                if (s_oceanSplit) {
                    const weather::Params& wp = weather::params();
                    const weather::State& wst = weather::state();
                    const float fovV = wp.fovVRad();  // #2412 相机视角滑条(ocean CB 同源)
                    float uMin, vMin, uMax, vMax;
                    float vC = 0.75f;  // mask不可用兜底: 水域典型中带
                    if (fxcurvemask::getBoundsUV(fxcurvemask::Slot::Ripple, uMin, vMin, uMax, vMax))
                        vC = (vMin + vMax) * 0.5f;
                    // #3016 锚定单一权威: 海洋几何地平线 cb.oceanHorizon (渲染网格
                    // VS/rd/波面信息图同源), 海洋帧未产出回退天气天际线 — 旧用
                    // wst.horizonV 在无天空线框图比渲染锚低 0.07·H → 粒子水线偏低,
                    // 近场跌破屏底钉在图片底部 (风主#15337)。k/sinWm 同锚自洽。
                    const float anchorV = (std::max)(0.0f, (std::min)(0.92f,
                        dx11ocean::oceanHorizonV() >= 0.0f ? dx11ocean::oceanHorizonV()
                                                           : wst.horizonV));
                    const float sinWm = sinf((anchorV - vC) * fovV);
                    // #15669 诊断: 鱼水下分流判定链 (2s节流) — A0=0 时鱼全部
                    // 进 main 层被海洋覆盖 = "鱼群完全不显示"根因取证
                    static double s_oaDiagT = 0.0;
                    {
                        double tD = platformGetTime();
                        if (logDebugEnabled() && tD - s_oaDiagT > 2.0) {
                            s_oaDiagT = tD;
                            dbgPrint("[oaDiag#15669] split=%d anchorV=%.3f vC=%.3f "
                                     "fovV=%.3f sinWm=%.4f h=%d\n",
                                     s_oceanSplit ? 1 : 0, anchorV, vC, fovV,
                                     sinWm, g_dx11.height);
                        }
                    }
                    float aspect =
                        g_viewer.isRotated90()
                            ? (float)g_viewer.baseH / (std::max)((float)g_viewer.baseW, 1.0f)
                            : (float)g_viewer.baseW / (std::max)((float)g_viewer.baseH, 1.0f);
                    // 水域中心在地平线下足够深才启用 (否则全水上=现状折射关闭)
                    if (sinWm < -0.05f && g_dx11.height > 16) {
                        float cPx = 2.0f * (float)g_dx11.height;  // 粒子相机距离(显示域高×2)
                        // 锚定: 贴屏浅层最近端 z=+0.14C 恰在水面 (y=0), 浅层主体(z≤0)
                        // 沉水下~0.16·camH — 鱼域整体水下✓, 比例与分辨率无关
                        oa[0] = 1.0f;
                        // 视高下限2m, 与海洋渲染同源
                        float camH = (std::max)(wp.camHeight, weather::Params::kCamHeightMin);
                        oa[1] = camH;
                        oa[2] = camH / (cPx * 0.86f * (-sinWm));  // k m/px
                        oa[3] = cPx;  // #9888 A.w=相机距离px(oceanSurfPx水面投影线消费)
                        oa[4] = anchorV;   // #3016 粒子水线锚=海洋几何地平线(与渲染同源)
                        oa[5] = fovV;
                        oa[6] = aspect;
                        // B.w=波高软过渡带m单一语义 (#9888 VS vUnder 水下混合消费;
                        // #10287 海洋地平线锚改走粒子 b1 uOceanHorizon 独立槽)
                        oa[7] = (std::max)(wp.waveHeight, 0.05f);
                        // #9964 浮叶随波漂移: 主波涌向 #2293 = 水流方向 flowDir (与
                        // FFT 谱主向/dx11_ocean CB 同源) + 峰波相速
                        // c=√(g·λ/2π)·waveSpeed (λ=级联0峰波长, FFT 同源)
                        // #10284 水流双模式: flowSpeed>0 → D=(流向单位, 流速, mode=1)
                        //   (浮叶随流漂移全速 + 波面信息图真实波高贴面, 见 c2_life_ground)
                        {
                            float fd = wp.flowDir * 3.14159265f / 180.0f;
                            oa[8] = sinf(fd);
                            oa[9] = cosf(fd);
                            float peakLen = (std::max)(wp.waveLength, 4.0f);
                            oa[10] = sqrtf(9.81f * peakLen / 6.2831853f) * wp.waveSpeed;
                            oa[11] = 0.0f;
                            if (wp.flowSpeed > 0.001f) {
                                oa[10] = wp.flowSpeed;
                                oa[11] = 1.0f;  // mode=水流
                            }
                        }
                    }
                }
                for (int i = 0; i < 12; i++)
                    s_oceanAlignParams[i] = oa[i];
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
                partOX = 0;
                partOY = 0;
                partOW = g_dx11.width;
                partOH = g_dx11.height;
            }
            if (contentReady && s_particleTex && !g_viewer.imageHidden &&
                !uplwDragFreeze &&          // (#2354) 手势冻结: 粒子不上sceneTex
                !g_viewer.isVideo && !g_viewer.isAnimatedGif &&
                // (#2804) 空载帧门控: render()无内容(雨未画+零活粒子+无lua
                // 管线)=RT全透明, 全屏blit纯浪费; 60Hz节流跳帧保帧语义一致
                (!particles::g_particleSystem ||
                 particles::g_particleSystem->lastRenderHadContent())) {
                // (#2559) 视频/MPV-GIF模式粒子更新已冻结(下方粒子块同款门控),
                // 冻结的最后帧=上一内容的特效/FBX模型残影, 不得合成到视频画面
                float map8[8] = {};
                ID3D11ShaderResourceView* msrv = nullptr;
                // flipY=true: DX RT直通行序=顶行在前(附录A#0), overlay_vs需按
                // 顶行数据语义采样(与GL底行数据的flipY=false互为镜像)
                dx11DrawTexturedRectMasked(s_particleTex, partOX, partOY, partOW, partOH, true,
                                           true, msrv, msrv ? map8 : nullptr);
                // #2420 流光点光resolve: 能量RT(全屏)乘法blend直合成到当前
                // 场景RT — 光照不受ImageArea粒子RT/overlay矩形裁剪, 无scene
                // 快照依赖(当帧dst); 函数内部自判Spark链路在场
                if (particles::g_particleSystem)
                    particles::g_particleSystem->resolveLightToSceneDX();
            }
            if (doRender) gpuprof::mark("ripple");

            // 海洋折射底部注入粒子overlay (#9657/#9660: 不用后台缓冲重捕获 —
            // 图片模式基图非每帧重绘, 重捕会把上一帧海洋输出引入折射=反馈
            // 累积颗粒化; 直接传SRV给shader在折射采样处按overlay矩形合成)
            // #9888 3D判定: t5=水下层(s_fishTex, MRT分层) — 只有3D位置在水面
            // 之下的粒子进入折射 (鱼群水下/雨滴入水); 水上粒子海洋后直绘。
            // DX域鱼层=RT SRV直通(顶行在前, 附录A#0) → partFlip=false
            // (ps_ocean按GL底行数据flip; DX直通无需翻转)。
            // FCC_OCEAN_NO_PART=1: 诊断开关 — 禁用t5粒子注入定位水下合成问题
            if (dx11ocean::shouldRun()) {
                static int s_noPart = -1;
                if (s_noPart < 0) {
                    s_noPart = 0;
                    if (const char* e = fcc::envGet("FCC_OCEAN_NO_PART"))
                        if (*e) s_noPart = atoi(e);
                }
                dx11ocean::setParticleOverlay(
                    (s_fishTex && !s_noPart) ? dx11GetTextureSRV(s_fishTex) : nullptr, false,
                    partOX, partOY, partOW, partOH);
            }

            // 海洋/湖泊水体 (水波特效进阶版) — 水面 mask 内以 3A 海洋渲染替换:
            // Gerstner 多向波 + 交互波(鼠标/雨/声浪) + 平面反射(含天空) + 折射/泡沫
            // (在 ripples 之后: 仿真已推进, 高度场本帧最新; scene 含天空 pass 输出)
            // (#2354风主00:28令) 特效冻结仅限UPLW平台(回读墙下GPU必须整段跳过);
            // DComp平台拖动时特效照常渲染(帧率足够, 特效消失/冻结都是倒退)。
            if (doRender && contentReady && !rippleEditorActive && !g_viewer.imageHidden &&
                !(dbgSkip & 16) &&  // (#2354) FCC_DBG_SKIP bit4
                !uplwDragFreeze &&  // (#2354) 手势冻结: 特效整段跳过
                dx11ocean::shouldRun()) {
                g_curStageStr = "ocean";
                dx11ocean::frame();
                // 海洋帧后水面mask内直绘粒子层 (#9656五轮 → #9888 3D判定重构):
                // 海洋pass重绘水面mask区域覆盖先行overlay合成 → 在水面mask内再
                // 直绘恢复。直绘内容=水上层 (海洋模式MRT分流, 鱼已进折射层t5,
                // 不在此直绘=无重影); 非海洋帧不走此路径(单层=全部粒子)。
                // map8=图片放置 (与makeImageXform同公式)。
                // (#2804) 空载帧门控: 同涟漪后blit — RT全透明时跳过水面mask
                // 内重绘(4K masked blit); 有内容立即恢复(发射帧同帧rtContent)
                if (s_particleTex &&
                    (!particles::g_particleSystem ||
                     particles::g_particleSystem->lastRenderHadContent())) {
                    if (ID3D11ShaderResourceView* wmask =
                            fxcurvemask::srv(fxcurvemask::Slot::Ripple)) {
                        float scX2 = (float)g_dx11.width /
                                     (float)(g_viewer.screenW > 0 ? g_viewer.screenW : 1);
                        float scY2 = (float)g_dx11.height /
                                     (float)(g_viewer.screenH > 0 ? g_viewer.screenH : 1);
                        float rotRad = g_viewer.rotation * 3.14159265f / 180.0f;
                        float mapRow8[8] = {
                            1.0f,
                            0.0f,
                            (g_viewer.screenW * 0.5f + g_viewer.offsetX) * scX2,
                            (g_viewer.screenH * 0.5f + g_viewer.offsetY) * scY2,
                            (std::max)(1.0f, g_viewer.baseW * g_viewer.scale * scX2),
                            (std::max)(1.0f, g_viewer.baseH * g_viewer.scale * scY2),
                            cosf(rotRad),
                            sinf(rotRad)};
                        dx11DrawTexturedRectMasked(s_particleTex, partOX, partOY, partOW, partOH,
                                                   true, true, wmask, mapRow8);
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
                                !g_viewer.imageHidden &&  // 隐藏图片时挂饰不绘制
                                dx11orn::shouldRun();
            // 摆动与粒子stage解耦 (同挂饰gate — 摆动是纯DX11
            //   后处理, 不依赖GL粒子系统; 无粒子配置的图 kickParticleInitAsync
            //   无人调用 → s_partFinishStage 恒0 → 识别/摆动会被永久拦截)
            if (doRender && contentReady && !editor::isEditorActive() &&
                !g_viewer.imageHidden &&  // 隐藏图片时摆动后处理不绘制(暂停)
                !(dbgSkip & 4) &&         // (#2354) FCC_DBG_SKIP bit2: 跳sway
                !uplwDragFreeze &&        // (#2354) 手势冻结: 特效整段跳过
                dx11sway::shouldRun()) {
                g_curStageStr = "sway";  // 临时异常定位标记
                dx11sway::Params sp;
                {
                    g_curStageStr = "sway-params";  // 临时: sp构造力源定位
                    float wx = 0.0f, wy = 0.0f;     // 合成风矢量 (图片UV空间: +u=右, +v=下)
                    float effTurb = 0.0f;           // 湍流 (微风/声浪脉动贡献)
                    bool hasWind = false;
                    float gustNorm = 0.0f;
                    {
                        // 1) sway 专用微风发生器 — 不用 getBreezeForce(其发生器 tick
                        //   挂在柔体物理步进 updateSoftBody 里, 柔体门控 GPU 积压
                        //   >150ms 时 0 步跳过 → 微风停发 → windAmp 衰减 → 树 θ 自由
                        //   衰减 3s 停; sway 每帧跑, 自带发生器不断供)。摆动不应用微风
                        //   "持续时间/间隔"阵发参数 — 幅度=档位区间 [min,max] 缓慢随机
                        //   游走 + 1s 平滑 (无 sin(πt) 包络无间歇), 方向每 2s 缓选交由
                        //   内部旋转低通; windEnabled=false → 目标归 0 平滑停风。
                        //   #2486恒定风: 稳定分量(无包络)与间歇风矢量叠加为微风目标 —
                        //   阵风停歇期恒定风持续驱动, 树草不再完全静止。
                        // 方向公式(sinθ,-cosθ)=3D风向(#11549: 0=北+Z深处)的2D投影UV=(X,-Z),
                        // 数值与旧2D语义全角度恒等 — 北风→树冠向上(深处)倾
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
                                float lo = (std::min)(g_config.windForceMin, g_config.windForceMax);
                                float hi = (std::max)(g_config.windForceMin, g_config.windForceMax);
                                // 间歇风: 阵风幅度 = 力度min/max随机域 × forceFactor × 间歇风档位
                                float gAmp = (lo + (hi - lo) * ((float)rand() / (float)RAND_MAX)) *
                                             g_config.forceFactor * g_config.windStrength;
                                float gDx = s_bzDx, gDy = s_bzDy;
                                if (g_config.windDirection < 0.0f) {
                                    float ang = (float)rand() / (float)RAND_MAX * 6.2831853f;
                                    gDx = sinf(ang);
                                    gDy = cosf(ang);
                                } else {
                                    float ang = g_config.windDirection * 3.14159265f / 180.0f;
                                    gDx = sinf(ang);
                                    gDy = -cosf(ang);
                                }
                                // 恒定风 (#2486): 稳定分量 = 米/秒 × kWindForcePerMps ×
                                // forceFactor, 随机风向独立掷向; 与间歇风矢量叠加为微风目标
                                float cAmp = g_config.windConstant * FccConfig::kWindForcePerMps *
                                             g_config.forceFactor;
                                float cDx = 0.0f, cDy = 0.0f;
                                if (cAmp > 1e-9f) {
                                    if (g_config.windDirection < 0.0f) {
                                        float ang = (float)rand() / (float)RAND_MAX * 6.2831853f;
                                        cDx = sinf(ang);
                                        cDy = cosf(ang);
                                    } else {
                                        cDx = gDx;
                                        cDy = gDy;
                                    }
                                }
                                float vx = gDx * gAmp + cDx * cAmp;
                                float vy = gDy * gAmp + cDy * cAmp;
                                float vm = sqrtf(vx * vx + vy * vy);
                                s_bzAmpTgt = vm;
                                if (vm > 1e-9f) {
                                    s_bzDx = vx / vm;
                                    s_bzDy = vy / vm;
                                }
                            } else {
                                s_bzAmpTgt = 0.0f;  // 微风关 → 平滑停风
                            }
                        }
                        s_bzAmpSm += (s_bzAmpTgt - s_bzAmpSm) * (1.0f - expf(-bDt / 1.0f));
                        float bx = s_bzDx * s_bzAmpSm;
                        float by = s_bzDy * s_bzAmpSm;
                        float bMagInst = s_bzAmpSm;  // 已平滑, 无需再低通
                        // 2) 声浪 (direct+cloth): 量级 ~1e-4N → ×2.5 归一; 同时作阵风 gustAmp
                        //    3D风(#11549): Z=北(深处) → 2D投影 UV v=-Z (数值与旧Y全角度恒等)
                        float ax = getDirectWindForceX() + getClothWindForceX();
                        float az = getDirectWindForceZ() + getClothWindForceZ();
                        // 归一参考 = 滑条满量程 1 牛顿 ×forceFactor —
                        //   若 bMax=windForceMax*forceFactor 分子分母同随档位缩放,
                        //   bNorm 恒满档, 档位信息全丢; 固定量程后 bNorm=用户档位
                        //   幅度 ∈[0,1] 线性可视
                        float bMax = 1.0f * g_config.forceFactor;
                        float bNorm = (bMax > 1e-9f) ? (std::min)(bMagInst / bMax, 1.0f)
                                                     : (bMagInst > 1e-7f ? 1.0f : 0.0f);
                        // 幅度线性跟随风力档位 — 0.001档≈静止,
                        //   1档满摆, 全程单调可辨(无可见性底线)。
                        if (bNorm > 1e-4f && bMagInst > 1e-9f) {
                            wx += s_bzDx * bNorm * 6.0f;  // 微风满档 ≈ 6m/s 等效
                            wy += s_bzDy * bNorm * 6.0f;
                            hasWind = true;
                        }
                        effTurb = (std::max)(effTurb, 0.35f * bNorm);
                        float aMag = sqrtf(ax * ax + az * az);
                        float aNorm = tanhf(aMag * 2.5f);
                        if (aMag > 1e-7f) {
                            wx += (ax / aMag) * aNorm * 10.0f;   // 声浪满档 ≈ 10m/s 等效
                            wy += (-az / aMag) * aNorm * 10.0f;  // Z=北 → v=-Z 向上
                            hasWind = true;
                        }
                        gustNorm = aNorm;  // 声浪→阵风增强
                        effTurb = (std::max)(effTurb, 0.5f * aNorm);
                    }
                    if (hasWind) {
                        float wlen = sqrtf(wx * wx + wy * wy);
                        if (wlen > 1e-6f) {
                            sp.windDirX = wx / wlen;
                            sp.windDirY = wy / wlen;
                        }
                    } else {
                        sp.windDirX = 0.0f;  // 无风源时默认风向向上(底部固定摆)
                        sp.windDirY = -1.0f;
                    }
                    // 无假风幅底线 — 树=有状态弹簧,
                    //   风停(amp=0)后靠惯性继续摆动慢慢停; 假底线使树永不受"失去
                    //   外力"(永被强制驱动), 且声浪幅值波动直接调制树摆幅=抽搐。
                    //   草的常在活感由 shader bladeTheta 呼吸底噪提供(不乘风幅)。
                    float wAbs = sqrtf(wx * wx + wy * wy);
                    sp.windAmp = (wAbs > 1e-6f) ? tanhf(0.25f * wAbs) : 0.0f;
                    sp.windSpeed = wAbs;  // 草频率档位判据 (等效风速)
                    if (effTurb > 2.0f) effTurb = 2.0f;
                    sp.windTurb = effTurb;
                    sp.gustAmp = 1.5f * gustNorm;
                }
                // 诊断: FCC_WIND_AMP=<0~1> 无音频环境注常值测试风
                //   (摆动带风的帧率剖析用)
                {
                    char wb[16] = {};
                    if (GetEnvironmentVariableA("FCC_WIND_AMP", wb, sizeof(wb)) && wb[0]) {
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
                g_curStageStr = "sway-frame";  // 临时: frame定位
                dx11sway::frame(sp);
                g_curStageStr = "sway-done";  // 临时: frame后
            }
            // 挂饰 GPU 摆动 — 独立于 sway (树林/草地与挂饰可不同时存在):
            // 力源: 柔体最终合成风(微风+声浪direct, per-image参数,
            // 已含sin包络 — 与柔体取同一份输出!) + 图片拖动惯性(柔体imageVel同源)
            if (ornRun) {
                g_curStageStr = "ornament";  // 临时异常定位标记
                dx11orn::Params op;
                {
                    float wx = 0.0f, wy = 0.0f;  // 合成力矢量 (图片UV空间: +u=右, +v=下)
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
                                // 归一参考 = 间歇风峰值 + 恒定风 (#2486: 柔体合成力已含两者)
                                float bMax = g_config.windForceMax * g_config.forceFactor *
                                                 g_config.windStrength +
                                             g_config.windConstant * FccConfig::kWindForcePerMps *
                                                 g_config.forceFactor;
                                float fNorm = (bMax > 1e-9f) ? (std::min)(fMag / bMax, 1.0f) : 1.0f;
                                wx += (fx / fMag) * fNorm * 6.0f;  // 满档 ≈ 6m/s 等效
                                wy += (fy / fMag) * fNorm * 6.0f;
                                hasF = true;
                                effTurb = (std::max)(effTurb, 0.35f * fNorm);
                            }
                        }
                        // 2) 声浪阵风口径 (cloth通道不进主风 — 已含在柔体合成力内; 仅作阵风)
                        //    3D风(#11549): 幅值=√(X²+Z²), 方向不用于2D挂饰
                        float ax = getClothWindForceX();
                        float az = getClothWindForceZ();
                        float aMag = sqrtf(ax * ax + az * az);
                        float aNorm = tanhf(aMag * 2.5f);
                        gustNorm =
                            (std::max)(aNorm, isSoftBodyWindActive()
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
                            wx -= (ivx / ivMag) * iNorm * 18.0f;  // 反向=惯性甩动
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
                            op.windAmp = tanhf(0.25f * flen);  // 0~1 力度归一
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

            // 粒子系统渲染 (异步收尾完成前不碰粒子D3D, 避免出图后卡顿)
            g_curStageStr = "particle";
            double _tPartStart = platformGetTime();
            // (s_overlayX/Y/W/H 已提升至涟漪后合成点之前 — #9657 粒子合成前移海洋下)
            // F#2173 DX域: 帧核心=主线程g_dx11直跑, RT产出SRV直通合成(附录A#0,
            // 零回读零interop)
            // 特效级别=无 — 粒子渲染全跳过; 但需执行一次 killAll
            // (清空活跃粒子+清掉 overlay 纹理, 否则残影冻结在屏上)
            // (#2550) fbx查看器豁免 — 查看器粒子是显示主体(非特效装饰),
            // fx=0清场块每帧 killAll+销毁RT 会把刚出生的查看器粒子杀掉
            // (出生-清场乒乓, 模型永黑), 与粒子块门(#2550修复C)同款豁免
            if (aq::effectsDisabled() &&
                !(g_viewer.fbxPlayer.isLoaded() || g_viewer.pendingFbxLoad) &&
                s_particleInitDone && particles::g_particleSystem &&
                s_particleTex && !g_viewer.isVideo && !g_viewer.isAnimatedGif) {
                // 主线程=owner直跑 ([&]捕获main域static, 生存期=进程)
                particles::g_particleSystem->killAllParticles();
                if (particles::g_particleSystemFS)  // FS粒子一并清场
                    particles::g_particleSystemFS->killAllParticles();
                dx11DestroyTexture(s_particleTex);
                s_particleTex = 0;
                s_particleTexW = 0;
                s_particleTexH = 0;
                s_mainSrvAdopted =
                    nullptr;      // #2281 清adopt基线,否则RT未重建时回档永不重adopt=粒子永久隐形
                if (s_fishTex) {  // 水下层一并清理 (#9888)
                    dx11DestroyTexture(s_fishTex);
                    s_fishTex = 0;
                    s_fishTexW = s_fishTexH = 0;
                    s_fishSrvAdopted = nullptr;  // #2281 同上
                }
                if (s_fsParticleTex) {  // FS纹理一并清理
                    dx11DestroyTexture(s_fsParticleTex);
                    s_fsParticleTex = 0;
                    s_fsParticleTexW = s_fsParticleTexH = 0;
                    s_fsSrvAdopted = nullptr;  // #2281 同上
                }
                dx11FsOverlayClearPresent();  // 隐藏前清空交换链(防重显闪旧帧)
                platformFsOverlayHide();      // overlay隐藏
            }
            // (#2559) 进入视频/MPV-GIF模式 — 粒子更新被粒子块门控冻结
            // (!isVideo&&!isAnimatedGif), 合成门控已同步禁显(残影不可见)。
            // 清场只排队标志(零开销): 离开视频后首个粒子帧由renderToBoundFBO
            // 在正确GPU时机执行killAll — 不在视频首帧主线程直跑170MB级GPU
            // 清零/FS overlay Present(与mpv视频init叠加=驱动阻塞/TDR卡死,
            // 风主实测birds.glb→mt.mp4卡死根因)。RT销毁由无发射器清理块
            // (hasMainEmitters=false后)自然接管(#2281 adopt基线同步清)。
            {
                static bool s_videoPartClearQueued = false;
                const bool videoMode =
                    g_viewer.isVideo || g_viewer.isAnimatedGif;
                if (videoMode && !s_videoPartClearQueued) {
                    if (s_particleInitDone && particles::g_particleUI)
                        particles::g_particleUI->requestKillAll();
                    if (s_fsParticleTex)  // FS overlay窗口隐藏(仅ShowWindow,无Present)
                        platformFsOverlayHide();
                    s_videoPartClearQueued = true;
                } else if (!videoMode) {
                    s_videoPartClearQueued = false;
                }
            }

            // ===== FCC_MESH_CUT_TEST GPU mesh任意切割模块自测(#2605#12343) =====
            // 用法: set FCC_MESH_CUT_TEST=1 & fcc.exe --log --no-exit --exit-sec 10
            // (无需图片; 设备就绪即跑: 正确性A/B + 5000面单刀0.03ms基准)
            {
                static bool s_mcDone = false;
                if (!s_mcDone && g_dx11.device && g_dx11.context) {
                    const char* e = fcc::envGet("FCC_MESH_CUT_TEST");
                    if (e && *e) {
                        s_mcDone = true;
                        particles::meshcut::selfTest();
                    }
                }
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
                static int s_fsMode = -2;  // -2=env未读, -1=未设置, >0=场景号
                static bool s_fsDone = false;
                static int s_fsFrame = 0;  // 漂移诊断帧计数(60fps)
                if (s_fsMode == -2) {
                    s_fsMode = -1;
                    if (const char* e = fcc::envGet("FCC_FISHSCENE"))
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
                        rc.vfxA = 0.30f;
                        rc.vfxB = 0.50f;
                        rc.vfxC = 0.30f;  // getDefaultVfx(Ripple)同值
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
                        ec.textureIndex = fsv;  // 相对变体索引 (upload加TEX_FISH基)
                        ec.maxParticles = count;
                        ec.emitRate = particles::getFishEmitRate(fsv);
                        ec.sizeOverride = 10.0f;  // getFishSizeBase统一=10
                        ec.speedOverride = -1.0f;
                        ec.massOverride = 0.0f;
                        float dA, dB, dC;
                        particles::getDefaultVfx(particles::ParticleType::Fish, dA, dB, dC);
                        ec.vfxA = particles::getFishSwimHz(fsv);  // 尾摆频率(物种表)
                        ec.vfxB = dB;
                        ec.vfxC = dC;
                        ec.vfxD = particles::getDefaultVfxD(particles::ParticleType::Fish);
                        ec.vfxE = particles::getDefaultVfxE(particles::ParticleType::Fish);
                        ec.vfxF = particles::getDefaultVfxF(particles::ParticleType::Fish);
                        ec.emitPositionMode = 0;
                        ec.posX = 0.0f;
                        ec.posY = 0.0f;
                        ec.posZ = 0.0f;
                        float sw = (float)(g_viewer.screenW > 0 ? g_viewer.screenW : g_dx11.width);
                        float sh = (float)(g_viewer.screenH > 0 ? g_viewer.screenH : g_dx11.height);
                        ec.sizeX = sw * 0.30f;
                        ec.sizeY = sh * 0.30f;
                        ec.sizeZ = 40.0f;
                        particles::g_particleSystem->addEmitter(ec);
                    };
                    // 诊断: mode4固定位置/任意模式鱼注入 (透视跳变复现: 上部圆盘锦鲤群+洄游群)
                    auto addFishAt = [&](int fsv, int count, int mode, float px, float py, float sx,
                                         float sy) {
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
                        ec.vfxB = dB;
                        ec.vfxC = dC;
                        ec.vfxD = particles::getDefaultVfxD(particles::ParticleType::Fish);
                        ec.vfxE = particles::getDefaultVfxE(particles::ParticleType::Fish);
                        ec.vfxF = particles::getDefaultVfxF(particles::ParticleType::Fish);
                        ec.emitPositionMode = mode;
                        ec.posX = px;
                        ec.posY = py;
                        ec.posZ = 0.0f;
                        ec.sizeX = sx;
                        ec.sizeY = sy;
                        ec.sizeZ = 40.0f;
                        particles::g_particleSystem->addEmitter(ec);
                    };
                    if (s_fsMode == 1 || s_fsMode == 3) addFishSchool(8, 60);
                    if (s_fsMode == 4) {
                        addFishSchool(7, 26);
                        addFishSchool(8, 60);
                    }
                    // 5=mode4上部圆盘锦鲤群+洄游群(UI mode4/物理mode3)+水波+全屏mask
                    // (透视上小下大复现: 群锚Lissajous纵向游走→尺寸连续缩放, 观测跳变)
                    if (s_fsMode == 5) {
                        float sw5 = (float)(g_viewer.screenW > 0 ? g_viewer.screenW : g_dx11.width);
                        float sh5 =
                            (float)(g_viewer.screenH > 0 ? g_viewer.screenH : g_dx11.height);
                        addFishAt(7, 24, 4, 0.0f, sh5 * 0.18f, sw5 * 0.16f, sh5 * 0.12f);
                        addFishAt(9, 30, 4, 0.0f, 0.0f, sw5 * 0.30f, sh5 * 0.30f);
                    }
                    dbgPrint(
                        "[fishscene] mode=%d injected (1=鱼+水 2=仅水 3=仅鱼 4=双群+水 5=mode4透视repro)\n",
                        s_fsMode);
                }
                // 漂移诊断: 每300帧输出鱼群质心/平均
                // 速度/散布 — 质心持续单向移动=整体漂移; FCC_FISHDRIFT=1独立门控
                // (不注入场景 → 配合用户图+.fcc_cache自动加载=复现真实用户配置)
                static int s_fdMode = -2;  // -2=env未读, 0=off, 1=on
                if (s_fdMode == -2) {
                    s_fdMode = 0;
                    if (const char* e = fcc::envGet("FCC_FISHDRIFT"))
                        if (*e) s_fdMode = (atoi(e) > 0) ? 1 : 0;
                }
                static double s_fdT0 = -1.0;
                if (s_fdMode > 0 && contentReady && s_particleInitDone && s_partFinishStage >= 4 &&
                    particles::g_particleSystem && (s_fsFrame % 300) == 0) {
                    std::vector<float> fs;
                    int nF = particles::g_particleSystem->readFishStates(fs, 512);
                    if (nF > 0) {
                        if (s_fdT0 < 0) s_fdT0 = platformGetTime();
                        double cx = 0, cy = 0, cz = 0, mvx = 0, mvy = 0, mvz = 0;
                        for (int i = 0; i < nF; i++) {
                            cx += fs[i * 8 + 0];
                            cy += fs[i * 8 + 1];
                            cz += fs[i * 8 + 2];
                            mvx += fs[i * 8 + 3];
                            mvy += fs[i * 8 + 4];
                            mvz += fs[i * 8 + 5];
                        }
                        cx /= nF;
                        cy /= nF;
                        cz /= nF;
                        mvx /= nF;
                        mvy /= nF;
                        mvz /= nF;
                        double rad = 0;
                        for (int i = 0; i < nF; i++) {
                            double dx = fs[i * 8 + 0] - cx, dy = fs[i * 8 + 1] - cy;
                            rad += sqrt(dx * dx + dy * dy);
                        }
                        rad /= nF;
                        dbgPrint(
                            "[fishdrift] t=%.1fs n=%d centroid=(%.0f,%.0f,%.0f) meanVel=(%.0f,%.0f,%.0f) |meanVel|=%.0f meanR=%.0f\n",
                            platformGetTime() - s_fdT0, nF, cx, cy, cz, mvx, mvy, mvz,
                            sqrt(mvx * mvx + mvy * mvy + mvz * mvz), rad);
                    }
                }
                s_fsFrame++;
            }
            // gate: 收尾完成(stage>=4)后粒子帧驱动开跑 — 主线程直跑直消费,
            // 首帧即正确scope尺寸+场景路径, 鱼与出图同屏
            // 粒子帧门控 = 发射器在场(数据在场即激活, #10227) — hasFsEmitters()/
            // hasMainEmitters()覆盖脚本/RPC直加发射器与面板slot组两种来源；
            // 无发射器无粒子时门控关(update不跑)语义不变。
            const bool particleGate =
                particles::g_particleUI && (particles::g_particleUI->hasFsEmitters() ||
                                            particles::g_particleUI->hasMainEmitters());
            // #2229: 贴图上传泵无条件每帧执行(0发射器/视频/编辑器暂停也泵) —
            // set_pixels/setSlotPixelsAsync 的 pending 队列只由渲染线程 flush
            // 消费, 下方 particleGate 在0发射器时整块跳过 → 热重载后扩展 m2p
            // 重传贴图永不上传 → 槽收敛 uploaded 永 false → 扩展资源管线死锁
            // (出生门永闭=按钮永"安装中")。空队列零开销; 队列 swap 一次性
            // 消费, 与块内渲染路径(updateAndRender/FS泵)天然幂等去重。
            if (s_particleInitDone)
                particles::flushAtlasUploadsForFrame();  // #2654 媒体期2槽/256KB行带流式
            // (#2654) 媒体前台期延后的粒子重活在媒体空闲帧统一付账:
            // 先执行让路队列(mesh库写入/骨骼上传), 再合并重传VB与morph缓冲。
            particles::pumpParticleIdleJobs();
            particles::flushDeferredMeshUpload();
            if (particles::g_particleSystem) particles::g_particleSystem->flushDeferredMorph();
            if (particles::g_particleSystemFS) particles::g_particleSystemFS->flushDeferredMorph();
            // (#2550) 程序集换装推进无条件每帧执行 — 旧位置仅在下方粒子渲染块
            // 首部(runParticleFrameDX), 块被任一门控跳过(特效档=无/contentReady
            // 布料门/视频让路)时换装永不推进(ensureAdoptInitProgs 唯一消费点)
            // → CS恒null死锁: init线程"程序集blob待主线程换装"永悬, fbx查看器
            // 粒子批次永不出场(spawnDiag csReady=0洪流), 3D模型黑屏(yun UHD630
            // fx=0直启glb实测20377帧恒0)。换装=程序集装载(每帧限额Create分帧),
            // 与本帧是否渲染粒子无关; 空查询零成本(原子读)。#2229贴图泵同款
            // "无条件推进"模式。
            // (#2654) 媒体前台期让路: 视频/动图播放时粒子渲染已被门控暂停,
            // shader换装(Create*Shader×N+驱动编译)是纯后台准备 → 不占前台帧。
            if (!mediaForegroundBusy()) {
                if (particles::g_particleSystem)
                    particles::g_particleSystem->ensureAdoptReloadProgs();
                if (particles::g_particleSystemFS)
                    particles::g_particleSystemFS->ensureAdoptReloadProgs();
                if (particles::g_particleSystem)
                    particles::g_particleSystem->ensureAdoptInitProgs();
                if (particles::g_particleSystemFS)
                    particles::g_particleSystemFS->ensureAdoptInitProgs();
            }
            // (#2550) fbx查看器豁免特效档门 — 3D模型查看器的粒子化渲染是查看
            // 功能本体(非特效装饰): fx=无(用户显式设无特效档)时开3D模型仍须
            // 显示模型。查看器粒子与发射器粒子共用主pass管线, 查看器在场恒放行。
            const bool fbxViewerActive =
                g_viewer.fbxPlayer.isLoaded() || g_viewer.pendingFbxLoad;
            if (contentReady && s_particleInitDone && particlesReadyFlag() &&
                particles::g_particleUI && particleGate &&
                (!aq::effectsDisabled() || fbxViewerActive) &&
                !g_viewer.isVideo && !g_viewer.isAnimatedGif) {
                int particleW = g_dx11.width;
                int particleH = g_dx11.height;
                if (particleW < 1) particleW = 1;
                if (particleH < 1) particleH = 1;

                // ImageArea: 粒子 RT = 图片在屏幕上的实际像素矩形 (拖动/缩放每帧更新)
                s_overlayX = 0;
                s_overlayY = 0;
                s_overlayW = particleW;
                s_overlayH = particleH;
                bool imgAreaRT = false;  // ImageArea: 帧末按最终FBO推imgContentRect
                if (particles::g_particleUI->isImageAreaScope() && g_viewer.dimsLoaded) {
                    float l, t, r, b;
                    particles::g_particleUI->getScopeRect(l, t, r, b);
                    float vsx =
                        (float)g_dx11.width / (float)(g_viewer.screenW > 0 ? g_viewer.screenW : 1);
                    float vsy =
                        (float)g_dx11.height / (float)(g_viewer.screenH > 0 ? g_viewer.screenH : 1);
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
                    // 宽256px块, 高64px块(高度等比含小数抖动±1px → 量化吸收);
                    // 保持AABB宽高比(失真<1%)
                    {
                        const int kBlockW = 256, kBlockH = 64;
                        int qw = ((particleW + kBlockW - 1) / kBlockW) * kBlockW;
                        int qh = ((particleH + kBlockH - 1) / kBlockH) * kBlockH;
                        static int s_rtAllocW = 0, s_rtAllocH = 0;
                        if (s_rtAllocW > 0 && s_rtAllocH > 0) {
                            bool grow = (qw > s_rtAllocW || qh > s_rtAllocH);
                            bool shrinkOk = (qw * 2 <= s_rtAllocW && qh * 2 <= s_rtAllocH);
                            if (!grow && !shrinkOk) {
                                qw = s_rtAllocW;
                                qh = s_rtAllocH;
                            }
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
                        // (#2669)烟雾(12)移出: 已改全屏3D体积云管线, volRT自带
                        // 档位分辨率(aq 25/58%), 旧1/4 RT降采样=二次模糊不可取;
                        // 仅云雾(11)/水波(15)维持低频降采样
                        bool isCloudFog = (et == 11 || et == 15);
                        // 有活跃发射的低频体积(云雾/烟雾/水波)算一个; 其它类型出现则不降采样
                        if (em.maxParticles > 0 && em.emitRate > 0.0f) {
                            if (isCloudFog)
                                activeVolEmitters++;
                            else {
                                activeVolEmitters = -1;
                                break;
                            }
                        }
                    }
                    onlyCloudFog = (activeVolEmitters > 0);
                    // 迟滞防抖: slot开关/发射率调整会让低频类型瞬时消失/重现,
                    // 降采样状态每帧翻转 → interop RT 重建(300MB级)每帧一次 → 卡顿。
                    // 开启立即生效(性能收益即时); 关闭需低频类型连续缺席2秒。
                    // 滞回仅适用于"低频缺席且无任何高频内容"的空窗 —
                    // 高频类型(烟花/雨/流光等)在场时必须立即恢复全分辨率RT, 否则从
                    // 云雾/水波切到烟花后前2秒烟花以1/4分辨率渲染再4x拉伸(前几秒烟花
                    // 分辨率非常低)。高频在场→立即关, RT重建一次性成本可接受。
                    static bool s_lowFreqDownsample = false;
                    static double s_lastLowFreqSeen = 0.0;
                    if (onlyCloudFog) {
                        s_lowFreqDownsample = true;
                        s_lastLowFreqSeen = curTime;
                    } else if (s_lowFreqDownsample &&
                               (activeVolEmitters < 0 || curTime - s_lastLowFreqSeen > 2.0)) {
                        // activeVolEmitters==-1: 有活跃高频发射器(需像素清晰度) → 立即恢复
                        // ==0: 无任何活跃发射(空窗) → 保留2秒滞回防slot开关抖动重建
                        s_lowFreqDownsample = false;
                    }
                    onlyCloudFog = s_lowFreqDownsample;
                    bool cloudRtQuartered = false;
                    if (onlyCloudFog && particleW >= 200 && particleH >= 200) {
                        // 自适应降采样: 云雾低频程序化内容, RT 降到 overlay 的 1/4 (800→200)
                        // 4× 线性上采样对柔和云絮视觉无损; fragment 数降 ~16×
                        // 仅云/雾场景启用; 雨雪/火花等需像素清晰度, 不降采样
                        particleW = (particleW + 3) / 4;
                        particleH = (particleH + 3) / 4;
                        cloudRtQuartered = true;
                    }
                }
                // #2420/#2422 全屏光照域: 能量RT=全屏, 光照quad NDC 全屏重映射 —
                // 图片域(粒子RT=图片AABB)→屏幕域完整仿射: 平移(图片中心-屏幕中心)
                // +缩放(AABB_px/RT_px — RT量化/cap/云雾降采样后拉伸还原), 光照圈
                // 贴图片内容: 拖动/缩放图片光照圈精确跟随(与overlay本体同域)。
                // ⚠ #2422符号勘误: 屏幕px=(pos·k)+图片中心px → offX=图片中心-屏幕
                // 中心(旧=屏幕中心-图片中心, 图片右移光照圈左移=x轴反向根因;
                // y因NDC-y向上翻转offY取屏中-图中恰好正确 — 上下原本就跟随)。
                // 必须在 RT 最终尺寸确定后(cap/量化/云雾降采样全部生效)推送。
                // 全屏scope: s_overlay=窗口整幅且粒子RT=同尺寸 → off=(0,0) k=(1,1)。
                if (particles::g_particleSystem && g_dx11.width > 0 && g_dx11.height > 0)
                    particles::g_particleSystem->setLightDomain(
                        g_dx11.width, g_dx11.height,
                        (s_overlayX + s_overlayW * 0.5f) - g_dx11.width * 0.5f,
                        g_dx11.height * 0.5f - (s_overlayY + s_overlayH * 0.5f),
                        s_overlayW / (float)(std::max)(1, particleW),
                        s_overlayH / (float)(std::max)(1, particleH));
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
                        -(float)particleW * 0.5f, -(float)particleH * 0.5f, (float)particleW,
                        (float)particleH);
                    // #2327 v18d: FS第二系统**不**推图片rect — 全屏模式活动域=整屏
                    // (env回退=FS世界盒); 推rect会把FS鸟格/出图销毁钳到图片框=活动范围
                    // 只比图片大一点点的根因(风主钦定: 全屏=满屏)
                }
                // #2720 世界尺度: 图片渲染高(实时, 不受RT量化滞回影响)推双系统 —
                // 重力/坠速按"图片高=100m"缩放(坠速∝渲染高, 下落穿越图片时间与
                // 缩放/图片大小无关)。主系统世界=屏幕px直传; FS系统世界=窗口px×vsy。
                if (particles::g_particleSystem || particles::g_particleSystemFS) {
                    const float vsyW = (float)g_dx11.height /
                                       (float)(g_viewer.screenH > 0 ? g_viewer.screenH : 1);
                    // 图片AABB高(屏幕px, env.cpp viewer.imgRect同源公式无clamp)
                    const float rRadW = g_viewer.rotation * 3.14159265f / 180.0f;
                    const float imgHScr = g_viewer.dimsLoaded
                        ? g_viewer.scale * (g_viewer.baseW * fabsf(sinf(rRadW)) +
                                            g_viewer.baseH * fabsf(cosf(rRadW)))
                        : 0.0f;
                    if (particles::g_particleSystem)
                        particles::g_particleSystem->setWorldImgH(imgHScr);
                    if (particles::g_particleSystemFS)
                        particles::g_particleSystemFS->setWorldImgH(imgHScr * vsyW);
                }

                // 60Hz 粒子更新足够; 240Hz 上下文切换会拖垮展示帧率
                static double s_particleBudget = 0;
                static double s_particleStamp = 0;
                if (s_particleStamp <= 0) s_particleStamp = curTime;
                s_particleBudget += curTime - s_particleStamp;
                s_particleStamp = curTime;
                // (#3074) 慢帧EMA恒更新: dx11SlowGpuAdapt() 原唯一每帧调用点
                // 是本处粒子频率判定(已改 severe 分级) — 海洋未激活期/
                // GPU冻结期(presentedFps<0.5 不采样) EMA 停更 → 锁存永不评估。
                // 主循环每帧调用保 EMA 收敛与锁存/解除判定恒活。
                dx11SlowGpuAdapt();
                // (#2354修正) 粒子更新频率: 常规 60Hz(好GPU动效不倒退); 仅严重慢
                // GPU(dx11SlowGpuAdaptSevere, EMA<30)时 30Hz(慢核显60Hz粒子链
                // 拖垮帧率; 30Hz+dt积分物理语义不变)。旧版无条件30Hz=全部机器粒子
                // 动效减半(风主否决)。(#3074) 95级慢帧锁存(渲染降分)不牵连粒子
                // 频率 — 90fps 级真 GPU 场景 150fps 达标后粒子仍全速动效。
                const double kParticleInterval = dx11SlowGpuAdaptSevere() ? (1.0 / 30.0) : (1.0 / 60.0);
                // 无纹理旁路仅用于bootstrap(首帧强制产纹理)。FS-only场景
                // (直接开鱼缸图)主系统纹理s_particleTex恒0, 若按纹理存在判定,
                // 高帧率下每渲染帧都跑 → 模拟时间∝主循环帧率。FS纹理存在后
                // 同样回落60Hz节流。
                bool runParticleFrame =
                    (s_particleBudget >= kParticleInterval) || (!s_particleTex && !s_fsParticleTex);

                // 编辑器激活时: 暂停粒子效果
                if (editor::isEditorActive()) {
                    runParticleFrame = false;
                    s_particleBudget = 0;
                    s_pendConsumeValid = false;  // (#2899) 丢弃延迟consume槽: 帧末消费会重现overlay
                    // FS粒子overlay是DComp顶层叠加窗(悬浮于编辑器之上), 粒子帧
                    // 冻结后残留最后呈现帧=全屏粒子不隐藏(#2584)。复用else分支
                    // (consumeParticleFrameDX尾部)的隐藏序列: 清纹理+全透明帧
                    // +隐藏窗口; 退出编辑后FS pass恢复渲染自动重显。
                    if (s_fsParticleTex) {
                        dx11DestroyTexture(s_fsParticleTex);
                        s_fsParticleTex = 0;
                        s_fsSrvAdopted = nullptr;
                    }
                    s_fsParticleTexW = 0;
                    s_fsParticleTexH = 0;
                    dx11FsOverlayClearPresent();
                    platformFsOverlayHide();
                    // 主层纹理不清理时blit残留最后帧继续叠加=粒子特效没全部
                    // 隐藏(#2824)。一并销毁主纹理+水下层(含SRV adopt基线#2281,
                    // 同无发射器清理路径); blit门控因s_particleTex==0自然跳过;
                    // 退出编辑后两纹理皆空→bootstrap强制跑帧重建恢复。
                    if (s_particleTex) {
                        dx11DestroyTexture(s_particleTex);  // external条目=只摘登记
                        s_particleTex = 0;
                        s_particleTexW = s_particleTexH = 0;
                        s_mainSrvAdopted = nullptr;
                        if (s_fishTex) {  // 水下层一并清理 (#9888)
                            dx11DestroyTexture(s_fishTex);
                            s_fishTex = 0;
                            s_fishTexW = s_fishTexH = 0;
                            s_fishSrvAdopted = nullptr;
                        }
                    }
                }

                if (runParticleFrame) {
                    float particleDt = (float)s_particleBudget;
                    if (particleDt <= 0.0f || particleDt > 0.25f)
                        particleDt = (float)kParticleInterval;
                    s_particleBudget = 0;

                    // ===== 主线程直跑DX帧核心+立即消费(规范§5; D3D11 dispatch间
                    // 隐式排序, 与本帧后续海洋/合成pass天然顺序一致) =====
                    // 场景同步快照 (music display override像素桥; 同线程读快照路径
                    // 与直读等价, 保留与GL链一致的覆盖切换语义)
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
                    if (doRender) {  // 粒子帧核心(跳帧迭代不跑帧核心)
                        static bool s_z6FirstPost = false;
                        if (!s_z6FirstPost) {
                            s_z6FirstPost = true;
                            dbgPrint("[Z6c t=%6.0fms] 主循环首帧DX直跑 %dx%d\n",
                                     (platformGetTime() - g_fccBootT0) * 1000.0, particleW,
                                     particleH);
                        }
                        PwResult r = runParticleFrameDX(particleW, particleH, particleDt);
                        // (#2899) consume延迟到主链Present后: consume内的FS overlay
                        // Present(0)触发DXGI隐式flush, 帧中部flush切断CPU-GPU流水线
                        // (CPU等GPU完成已提交命令→GPU等CPU提交后续→双向空转)。
                        // 后移到主链Present后=两次Present的flush点合并到帧末,
                        // CPU全帧连续提交,GPU连续执行。纹理叠加(#9657涟漪后/海洋前)
                        // 本就用上帧adopt的纹理, 零时序影响; FS overlay与主链均为
                        // DComp排队, 同帧提交先后与合成无关。
                        s_pendConsume = r;
                        s_pendConsumeValid = true;
                        // (#3119) mark(part)与pupd/prnd严格同频(仅粒子帧核心
                        // 运行时发出): 原L9467处if(doRender)在非粒子doRender帧
                        // 也发 → 频率失配使part段吸收非粒子帧整帧前缀(实测
                        // 虚高~2.5ms)。置于帧核心返回点(其后清理代码无GPU
                        // 命令, 段GPU时间戳语义与原位等价) → part=粒子帧
                        // render段真实GPU(每帧摊销口径, 与prnd同)。
                        gpuprof::mark("part");
                    } else {
                        // #9882: 跳帧迭代未跑帧核心 — dt退还budget守恒(mode2下模拟
                        // 时间不随渲染门控丢帧而变慢)
                        s_particleBudget = particleDt;
                    }
                }  // runParticleFrame — 跳过的帧复用上一张粒子纹理叠加
            }  // particles active

            // 粒子未激活时清理残留纹理
            // FS纹理清理+overlay隐藏
            // 无发射器(数据在场即激活, #10227)时才清理/隐藏 — 有FS发射器禁止
            if (particles::g_particleUI && !particles::g_particleUI->hasMainEmitters() &&
                !particles::g_particleUI->hasFsEmitters()) {
                s_pendConsumeValid = false;  // (#2899) 丢弃延迟consume槽: 与overlay清理同步
                if (s_fsParticleTex) {
                    dx11DestroyTexture(s_fsParticleTex);
                    s_fsParticleTex = 0;
                    s_fsParticleTexW = s_fsParticleTexH = 0;
                    s_fsSrvAdopted = nullptr;  // #2281 清adopt基线
                }
                dx11FsOverlayClearPresent();  // 隐藏前清空交换链(防重显闪旧帧)
                platformFsOverlayHide();
            }
            if (particles::g_particleUI && !particles::g_particleUI->hasMainEmitters() &&
                !particles::g_particleUI->hasFsEmitters() && s_particleTex) {
                dx11DestroyTexture(s_particleTex);  // external条目=只摘登记
                s_particleTex = 0;
                s_particleTexW = 0;
                s_particleTexH = 0;
                s_mainSrvAdopted = nullptr;  // #2281 清adopt基线
                if (s_fishTex) {             // 水下层一并清理 (#9888)
                    dx11DestroyTexture(s_fishTex);
                    s_fishTex = 0;
                    s_fishTexW = s_fishTexH = 0;
                    s_fishSrvAdopted = nullptr;  // #2281 清adopt基线
                }
            }

            // 粒子纹理叠加已前移至涟漪后/海洋前 (#9657 鱼群水下: 海洋折射底部
            // 含粒子overlay; 旧位置=海洋之上会让鱼群"飘在海面上")
            // 全屏粒子不进主swapchain合成 — DComp合成交换链overlay呈现
            // (见consumeParticleFrameDX内dx11FsOverlayPresent)

            double _tAfterPart = platformGetTime();
            // (#3119) gpuprof::mark("part")已移入帧核心块内(L9429, 与
            // pupd/prnd严格同频发出) — 见该处注释。
            tPart = _tAfterPart - _tPartStart;
            // 诊断: FCC_PARTDBG=1时逐帧记录partMs, 每秒汇总(均值/最大/尖峰计数)
            // 性能面板"Particles now"列=本帧tPart; SLOW日志阈值30ms会掩盖尖峰
            // (尖峰帧总长~16ms), 此处无阈值全量统计。
            {
                static bool s_pdInit = false;
                static bool s_pdOn = false;
                static double s_pdSum = 0;
                static int s_pdN = 0;
                static double s_pdMax = 0;
                static int s_pdSpikes = 0;
                static double s_pdStamp = 0;
                if (!s_pdInit) {
                    s_pdInit = true;
                    const char* e = fcc::envGet("FCC_PARTDBG");
                    s_pdOn = (e && e[0] == '1');
                    s_pdStamp = curTime;
                }
                if (s_pdOn) {
                    double ms = tPart * 1000.0;
                    s_pdSum += ms;
                    s_pdN++;
                    if (ms > s_pdMax) s_pdMax = ms;
                    if (ms > 4.0) s_pdSpikes++;
                    if (curTime - s_pdStamp >= 1.0) {
                        // F#2173 DX域: 帧直跑直消费无邮箱节律, 仅part耗时统计
                        printf("[partPerf] avg=%.2fms max=%.2fms spikes4ms=%d/%d frames\n",
                               s_pdSum / std::max(s_pdN, 1), s_pdMax, s_pdSpikes, s_pdN);
                        fflush(stdout);
                        s_pdSum = 0;
                        s_pdN = 0;
                        s_pdMax = 0;
                        s_pdSpikes = 0;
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
                !editor::isEditorActive() && !uplwDragFreeze) {
                float sxScale =
                    (g_viewer.screenW > 0.0f) ? (float)g_dx11.width / g_viewer.screenW : 1.0f;
                float cxPx = (g_viewer.screenW * 0.5f + g_viewer.offsetX) * sxScale;
                if (doRender) dx11FlipFrameH(cxPx / (float)g_dx11.width);
            }

            // 成功画出本帧内容后抓 hold, 供切图/rebuild 期间铺底 (ImGui 不入 hold)
            // 编辑器模式: 不需要hold frame (无切图/rebuild), 跳过CopyResource避免GPU管线同步
            g_curStageStr = "holdCapture";

            if (doRender && contentReady && !editor::isEditorActive() && !g_viewer.imageHidden &&
                !uplwDragFreeze && frameContentDrawn)  // 隐藏帧(全透明)不入hold; (#2847)空帧不入hold(否则透明被铺回=露桌面)
            {
                gpuDbgRegister(kGpuDbgHoldCap, "holdCap");
                GPU_DBG_SCOPE(kGpuDbgHoldCap);   // (#2727诊断) hold抓帧子段
                dx11HoldFrameCapture();
            }

            // ImGui 渲染（最上层）
            // #9656三改: 合成(sceneTex→后备缓冲 DLSS/直拷)与UI绘制分离;
            // composite 完成后后备缓冲 RTV 保持绑定 (ImGui backend 需非null RT,
            // 否则 NVIDIA 驱动 RenderDrawData 内 access violation);
            // WARP 模式 composite 绑回 sceneTex RTV (UI 画 sceneTex 随回读)。
            // #9656 渲染门控: 跳帧时跳过 composite+UI(无新内容); ImGui 帧
            // 数据由 renderFrame ≤120Hz 独立维护, 跳帧不影响 UI 状态推进。
            // (#2354) UPLW拖动: 跳过 composite+UI — sceneTex 保持冻结帧
            // (UI 快照含在冻结帧内, 拖动中不刷新=正确语义)。
            // (#2564) HDR 模式时序反转: ImGui 先画离屏 uiTex
            // (dx11UiFrameBegin), composite 出口 blit 场景+UI → 10bit PQ
            // 后备缓冲 (UI 文本恒参考白, 不进 ACES 再分级);
            // LDR 模式保持现时序: composite(出口blit) → ImGui 直绘后备缓冲。
            if (doRender && !uplwDragFreeze) {
                gpuDbgRegister(kGpuDbgComposite, "composite");
                GPU_DBG_SCOPE(kGpuDbgComposite);   // (#2727诊断) composite子段
                if (dx11HdrOut()) {
                    dx11UiFrameBegin();
                    ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
                    // (#2571) HDR: 反色光标画 uiTex(sRGB 显示域, blend 反色才有
                    // 意义), 须在 composite 前落笔, 出口 blit 随 UI 上屏
                    if (editor::isEditorActive()) editor::drawEditorCursorGPU();
                    dx11CompositeScene();
                } else {
                    dx11CompositeScene();
                    {
                        gpuDbgRegister(kGpuDbgImgui, "imgui");
                        GPU_DBG_SCOPE(kGpuDbgImgui);   // (#2727诊断) ImGui子段
                        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
                    }
                    // (#2571) LDR: 光标画呈现目标(backbuffer; UPLW/WARP 为
                    // sceneTex, 由 dx11CursorTargetRtv 权威判定)
                    if (editor::isEditorActive()) editor::drawEditorCursorGPU();
                }
                gpuprof::mark("composite");
                g_curStageStr = "imgui";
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
            // #2304: 录屏帧采集/收尾结果轮询 — 同一完整帧时点(仅渲染帧)
            if (doRender) {
                capture::tickRecording();
                capture::tickPoll();
            }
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
            if (doRender && !uplwDragFreeze) dx11ocean::updateHistory();
            // (#2361) 门控跳帧期跳过 Present — doRender=false 帧渲染段走 hold 铺底
            // 分支(hold 帧不含 ImGui, 见 holdCapture 处"ImGui 不入 hold"), fast(WARP/
            // UPLW)路径若照常 Present 会把"hold 覆盖 sceneTex 抹掉 UI"的帧读回上屏,
            // 与渲染帧(含 UI)交替 = 全部 ImGui UI 疯狂闪烁(fx=0 轻载槽位门控高频跳帧
            // 必现; fx=1 特效档恒渲染不现 — 与实测吻合); hold 帧旧图片残影 alpha>0
            // 同步上屏还造成"图片外一大圈鼠标不穿透"(残影区命中)。跳过 = 屏幕保持
            // 上次上屏帧(跳帧帧无新内容, 语义正确)。swapchain 路径 doRender=false 帧
            // backbuffer 未更新, Present(0) 本就无新帧可取, 跳过仅省一次空调用。
            // (#2654风主令) 视频节拍门: 播放期只有"本迭代消费到新解码帧"才Present —
            // 旧实现每迭代都Present(实测 presented=61次/s > 刷新60Hz), FLIP_DISCARD 把
            // 还没上屏的解码帧挤掉 → 画面更新率被压到58~59(满帧率不达标真凶)。无新帧
            // 迭代屏幕保持上次上屏画面(UI随下一个新帧一并上屏, 60fps下延迟≤16ms);
            // 暂停期门不生效(UI需持续上屏)。
            // (#2654满帧率根修) 本迭代是否消费到新解码帧 — 记录上屏时刻供节流派生，
            // 无新帧迭代不Present(旧每迭代Present=61次/s>刷新60，FLIP挤掉未上屏帧)。
            static double s_mediaFrameRenderT = 0.0;
            const bool newMediaFrame = consumeVideoFrameFlag();
            if (newMediaFrame) s_mediaFrameRenderT = platformGetTime();
            // (#2665) wid合成期视频由vid窗自呈, 宿主渲染帧(UI刷新)必须即时flip,
            // 不受视频pacing门控(否则菜单/面板上屏等"新媒体帧"而滞后)
            const bool presSkip = !dx11WidCompositionActive() && videoPacingGateActive() && !newMediaFrame;
            // (#2847风主令) 未绘制可见内容的帧不上屏 — 后备缓冲=全透明, Present
            // 即"露出桌面"(看图缩放/退出编辑回看图偶发闪烁); 跳过=屏幕保持上一
            // 已上屏画面(该帧无新内容, 语义正确, 同#2361跳帧不Present原则)
            if (doRender && !presSkip && frameContentDrawn) dx11Present(syncInterval);
            // (#2972) 环未随本帧上屏(跳Present/冻结帧不含环) → 撤销"环在屏"标记,
            // 帧钩子据此交还系统箭头, 避免画布上无任何光标
            else if (doRender) editor::g_cursorState.painted = false;
            if (uplwDragFreeze) editor::g_cursorState.painted = false;
            // (#2899) 消费延迟的粒子帧: FS overlay Present(flush点)与主链Present
            // 合并到帧末 — 消除帧中部flush对CPU-GPU流水线的切断(双向空转)。
            // 无条件消费(粒子FS层内容不受presSkip/frameContentDrawn门控,
            // 与旧时序等价: consume原本在粒子块内无条件跑)。
            if (s_pendConsumeValid) {
                s_pendConsumeValid = false;
                consumeParticleFrameDX(s_pendConsume);
                s_pendConsume = PwResult{};
            }
            // (#2665根修) vid窗跟随改主线程每帧一次(插件内矩形去抖+层序维护):
            // 旧版由插件泵线程~1kHz移动vid窗(=主窗owner) → WM_WINDOWPOSCHANGED同步
            // SendMessage给正卡在Present的主线程(互相序列化)+owned主窗被连带挪位
            // → xin拖动迭代掉3Hz、面板不跟手。Present后移动=宿主洞矩形与vid窗
            // 矩形同帧就位, 每帧最多一次窗口重定位。
            // (#2665无缝切换) 视频期恒调(插件内部自门控: wid激活期/退役wid期
            // 才动窗) — 装载期也同步=vid窗提前SHOW就位(DWM重定向早建立,
            // 交接帧透出零黑帧); 旧门"合成激活才调"漏装载期=首次SHOW闪黑帧
            if (g_viewer.isVideo) media::widSyncWindow();
            // (#2345) 视觉出图时刻一次性打点: 本帧画了图片纹理且真正Present
            // (#2560) UPLW 机加严: 须含图帧已真实 UPLW 上屏(dx11UplwContent
            // Shown) — present 被调用≠像素已物理覆盖先行图(拖动冻结分支/
            // 无图帧/回读弃帧都不上屏), 据此打点会过早拆卸 warpboot 先行图
            // 资源("拖住WARP图不松开, DX图不显示"消失放大器)。
            // (#2604) DComp 机同修: 打点须 s_gateContentValid(本帧画了有效
            // 画面) — textureId 只证明图已加载, 4K 大图布料 mesh 未建窗口
            // (纹理就绪→contentReady)远长于倒数 N 帧, 期间 display-gate 无
            // hold 透明帧照常 Present 进 NV 交换链; 旧判定在首个透明帧即打
            // 点, 倒数结束切 root 时前台仍是透明帧 = DWM 合成透明物理覆盖
            // 先行图 → 露桌面 N 帧(闪烁)。含图/hold/语义帧才打点, 确保切
            // root 时含图帧已稳定占前台。
            static bool s_firstContentMarked = false;
            if (doRender && !s_firstContentMarked && g_viewer.textureId &&
                s_gateContentValid &&
                (!dx11UplwPresentActive() || dx11UplwContentShown())) {
                s_firstContentMarked = true;
                bootMark("首帧呈现含图片(视觉出图)");
            }
            // (#2345无缝接管) 首个含图NV帧present后**再等N帧**才切DComp root:
            // 帧k的present返回≠已到swapchain前台(FLIP管线异步) — 立即SetRoot+
            // Commit, DWM可能取到gate期透明帧k-1 = 露桌面一帧(实测闪烁根因)。
            // 延后N帧(FCC_WARP_OVERLAP_FRAMES, 默认3)让含图帧稳定占前台。
            static int s_warpSwitchN = -1;
            if (s_firstContentMarked && s_warpSwitchN < 0)
                s_warpSwitchN = ([] {
                                    const char* e = fcc::envGet("FCC_WARP_OVERLAP_FRAMES");
                                    return e ? atoi(e) : 3;
                                })() +
                                1;
            if (s_warpSwitchN > 0 && doRender) {
                s_warpSwitchN--;
                if (s_warpSwitchN == 0 && warpboot::holdsPresentation()) {
                    if (g_dx11.dcompVisual) {
                        warpboot::switchRootAndTeardown((void*)g_dx11.dcompVisual);
                        // (#2557) WARP期直设Rgn未更新s_lastSetRgn缓存, 失效防EqualRgn误跳过
                        invalidateHitRegionCache();
                        dbgPrint("[warpboot] switch延后N帧完成, 前台已稳定含图帧\n");
                    } else {
                        // (#2560) UPLW(hwndSwapChain)接管: 与先行图同为
                        // LAYERED像素流呈现, 首个含图帧已物理覆盖先行图 →
                        // 直接拆卸WARP资源(无DComp root切换语义)
                        warpboot::teardown();
                        invalidateHitRegionCache();
                        dbgPrint("[warpboot] UPLW含图帧已覆盖先行图, WARP资源拆卸\n");
                    }
                    // (#2785) WARP期延迟操作(右键菜单/Ctrl+E等键位动作) —
                    // 此刻DX正式图已接管前台, 实际执行。右键菜单经
                    // g_contextMenuTriggered 下一渲染帧 OpenPopup 弹出;
                    // 键位动作走 queueUIAction 主路径同分发链(下一帧
                    // processKeyboard 顶部 pump 消费)。needsUpdate 唤醒
                    // 静止期渲染帧(250ms节拍)立即呈现。
                    warpboot::PendingOp op;
                    if (warpboot::consumePendingOp(&op)) {
                        if (op.kind == warpboot::PendingOp::ContextMenu) {
                            extern bool g_contextMenuTriggered;
                            extern float g_contextMenuX, g_contextMenuY;
                            extern bool g_contextMenuAtFixedPos;  // settings_ui.cpp
                            g_contextMenuTriggered = true;
                            g_contextMenuX = op.menuX;
                            g_contextMenuY = op.menuY;
                            g_contextMenuAtFixedPos = true;   // 菜单弹在右键点击位置
                            g_viewer.needsUpdate = true;
                            dbgPrint("[warpboot] 延迟右键菜单执行 @(%.0f,%.0f)\n",
                                     op.menuX, op.menuY);
                        } else if (op.kind == warpboot::PendingOp::Action) {
                            queueUIAction(op.action);
                            g_viewer.needsUpdate = true;
                            dbgPrint("[warpboot] 延迟键位动作执行: %s\n",
                                     op.action.c_str());
                        }
                    }
                }
            }
            // (#2345) WARP资源拆卸 — 必须等root已切换到NV后才开始倒计时:
            // 否则visual被释放而DComp root仍指向它=画面冻结卡死。
            static int s_warpTeardown = -1;
            if (s_warpTeardown < 0 && warpboot::rootSwitched()) s_warpTeardown = 4;
            if (s_warpTeardown > 0 && --s_warpTeardown == 0) {
                warpboot::teardown();
                invalidateHitRegionCache();  // (#2557) WARP/DX交班完成, Rgn缓存失效重设
            }
            if (doRender) gpuprof::frameEnd();
            tPresent = platformGetTime() - _tPresStart;

            // 帧时序诊断 + 记录本帧总耗时供下一帧自适应使用
            {
                double frameEnd = platformGetTime();
                s_prevFrameTotal = frameEnd - frameStart;
                double frameMs = s_prevFrameTotal * 1000.0;

                // 弱GPU自适应画质 — 每帧评估(EMA+冷却, 内部幂等)
                aq::tick(s_prevFrameTotal, frameEnd);

                // (#13768风主令) 帧率事件广播: x=frameMs(μs) y=(render3d+present)
                // (μs) mods=云轨迹本帧stamp数 — lua on("frame_slow",fn,
                // {thresholdMs=3}) 订阅(未订阅时插件侧O(1)返回零成本)
                plugins().broadcastInputEvent(10, 0, (int)(frameMs * 1000.0),
                                              (int)((t3D + tPresent) * 1000.0),
                                              dx11sky::cloudTrailStampCount());

#ifdef _WIN32
                // (#2655) miss 风暴兜底: gen 清单在位但条目冷(升级后源码变更)
                // 或启动判据未触发的场景 — 累计冷编 miss>60 条(大 shader iGPU
                // 上数十秒/条=上屏等待风暴)且无预热在跑 → force 增量续编,
                // 特效暂抑直至编完(已编条目内容寻址 HIT 秒过)。幂等(CAS)。
                if (!aq::warmPending()) {
                    int missN = 0;
                    dx11CompileStats(nullptr, &missN, nullptr);
                    if (missN > 60) selfinst::startupShaderWarm(true);
                }
#endif

                // (#2354) 设备TDR死亡自愈 — 每秒检测GetDeviceRemovedReason;
                // 死设备Present假成功(画面冻结/presentedFps假60), 唯一可靠恢复=
                // 重建全部GPU资源 → 自重启进程(桌面壁纸应用标准做法)。
                // 防风暴: 60s窗口内>3次放弃重启保持运行(由用户/看门狗处理)。
                {
                    static double s_devChkT = 0;
                    if (frameEnd - s_devChkT > 1.0) {
                        s_devChkT = frameEnd;
                        if (g_dx11.device) {
                            HRESULT rrg = g_dx11.device->GetDeviceRemovedReason();
                            if (FAILED(rrg)) {
                                static int s_rsN = 0;
                                static double s_rsT0 = 0;
                                if (frameEnd - s_rsT0 > 60.0) {
                                    s_rsN = 0;
                                    s_rsT0 = frameEnd;
                                }
                                dbgPrint("[deviceGuard] 设备移除 hr=0x%08lX — %s\n",
                                         (unsigned long)rrg,
                                         (s_rsN >= 3) ? "重启风暴保护, 保持运行" : "自动重启进程");
                                if (s_rsN < 3) {
                                    s_rsN++;
                                    const wchar_t* cl = GetCommandLineW();
                                    if (cl && *cl) {
                                        wchar_t clBuf[2048];
                                        size_t clLen = wcslen(cl);
                                        if (clLen >= 2047) clLen = 2046;
                                        memcpy(clBuf, cl, clLen * sizeof(wchar_t));
                                        clBuf[clLen] = 0;
                                        STARTUPINFOW si = {};
                                        si.cb = sizeof(si);
                                        PROCESS_INFORMATION pi = {};
                                        if (CreateProcessW(nullptr, clBuf, nullptr, nullptr, FALSE,
                                                           0, nullptr, nullptr, &si, &pi)) {
                                            CloseHandle(pi.hProcess);
                                            CloseHandle(pi.hThread);
                                            fccForceExitNow(0);
                                        }
                                    }
                                }
                            }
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
                if (perf.uiMs < 0.f) perf.uiMs = 0.f;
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
                // (#3082 P0验收设施) SLOW 阈值 100→50ms: 风主硬指标#15624
                // "开图期任何帧≤50ms" — 稳态帧 4-7ms 零误报, >50ms 即违规帧
                if (frameMs > 50.0) {
                    s_slowFrameCount++;
                    extern const char* g_rfStage;  // renderer.cpp renderFrame 分段标记(#9656)
                    extern const char* g_uiStage;  // ui段细分标记(#9656)
                    dbgPrint(
                        "[帧时序] SLOW %.0fms fno=%d rf=%s ui=%s (ui=%.1f hit=%.1f vid=%.1f plug=%.1f phys=%.1f mesh=%.1f part=%.1f 3d=%.1f pres=%.1f pump=%.1f input=%.1f cur=%.1f pre=%.1f pend=%.1f nav=%.1f dxb=%.1f 其它=%.1f) #%d\n",
                        frameMs, g_frameNo, (g_rfStage && *g_rfStage) ? g_rfStage : "-",
                        (g_uiStage && *g_uiStage) ? g_uiStage : "-", tUI * 1000.0, tHit * 1000.0,
                        tVideo * 1000.0, tPlugin * 1000.0, tPhysics * 1000.0, tMesh * 1000.0,
                        tPart * 1000.0, t3D * 1000.0, tPresent * 1000.0, tPump * 1000.0,
                        tInput * 1000.0, tCursor * 1000.0, tPre * 1000.0, tPending * 1000.0,
                        tNav * 1000.0, tDxBegin * 1000.0,
                        frameMs - (tUI + tHit + tVideo + tPlugin + tPhysics + tMesh + tPart + t3D +
                                   tPresent + tPump + tInput + tCursor + tPre + tPending + tNav +
                                   tDxBegin) *
                                      1000.0,
                        s_slowFrameCount);
                }
                // 3秒窗口累加均值（单帧常因精度显示成 0.0，掩盖音乐路径真实开销）
                static double s_fpsLogTime = 0;
                static double s_sumFrame = 0, s_sumUI = 0, s_sumHit = 0, s_sumVid = 0;
                static double s_sumPlug = 0, s_sumPhys = 0, s_sum3D = 0, s_sumPres = 0;
                static double s_sumMesh = 0, s_sumPart = 0, s_sumImGui = 0;
                static int s_sumN = 0;
                s_sumFrame += s_prevFrameTotal;
                s_sumUI += tUI;
                s_sumHit += tHit;
                s_sumVid += tVideo;
                s_sumPlug += tPlugin;
                s_sumPhys += tPhysics;
                s_sum3D += t3D;
                s_sumPres += tPresent;
                s_sumMesh += tMesh;
                s_sumPart += tPart;
                s_sumImGui += tImGui;
                s_sumN++;
                if ((frameEnd - s_fpsLogTime) > 3.0 && s_sumN > 0) {
                    s_fpsLogTime = frameEnd;
                    double inv = 1000.0 / (double)s_sumN;
                    const char* mode = g_viewer.isMusic                               ? "music"
                                       : (g_viewer.isVideo || g_viewer.isAnimatedGif) ? "video"
                                                                                      : "image";
                     SoftBodyDebugState sb = getSoftBodyDebugState();
                     const char* sbBackend = sb.forceCPU ? "CPU" : (sb.gpuInited ? "GPU" : "NONE");
                     extern double renderVideoShownFps();  // (#2654) 画面真实上屏率(1s窗)
                     dbgPrint("[帧率] mode=%s fps=%.0f avgMs=%.3f "
                              "(ui=%.3f hit=%.3f vid=%.3f plug=%.3f phys=%.3f "
                              "mesh=%.3f part=%.3f imgui=%.3f 3d=%.3f pres=%.3f n=%d) "
                              "presFps=%.0f shown=%.1f "
                              "sb(backend=%s forceCPU=%d gpuInit=%d cpuSteps=%llu gpuSteps=%llu "
                              "active=%d hybrid=%d div=%d particles=%d forceDis=%d gpuActive=%d) "
                              "wind(br=%.4f/%.4f aw=%.4f/%.4f cl=%.4f/%.4f)\n",
                              mode, g_viewer.fps, s_sumFrame * inv, s_sumUI * inv, s_sumHit * inv,
                              s_sumVid * inv, s_sumPlug * inv, s_sumPhys * inv, s_sumMesh * inv,
                              s_sumPart * inv, s_sumImGui * inv, s_sum3D * inv, s_sumPres * inv,
                              s_sumN, dx11GetPresentedFps(), renderVideoShownFps(), sbBackend,
                              (int)sb.forceCPU, (int)sb.gpuInited, (unsigned long long)sb.cpuSteps,
                              (unsigned long long)sb.gpuSteps, (int)sb.active, (int)sb.hybridMode,
                              sb.physDiv, sb.particleCount, (int)sb.clothForceDisable,
                              (int)sb.gpuActive, getBreezeForceX(), getBreezeForceZ(),
                              getDirectWindForceX(), getDirectWindForceZ(), getClothWindForceX(),
                              getClothWindForceZ());
                     s_sumFrame = s_sumUI = s_sumHit = s_sumVid = 0;
                     s_sumPlug = s_sumPhys = s_sum3D = s_sumPres = 0;
                     s_sumMesh = s_sumPart = s_sumImGui = 0;
                     s_sumN = 0;
                }
            }

            // 帧率限制 (第二层): maxFps始终生效, 与VSync叠加
            // 桌面背景进程硬上限 120fps
            // vsync=true + maxFps=60: Present(1)锁定到刷新率, sleep进一步限制到60fps
            // vsync=true + maxFps=1000(哨兵不限): 仅Present(1), 不额外sleep
            // vsync=false + maxFps=60: 仅sleep限制
            // vsync=false + maxFps=1000(哨兵不限): 无限制
            // 视频/动图再以内容自身fps为上限(取更严者); 音乐/图片无额外上限按fpsMode
            {
                int fpsCap = g_config.maxFps;
                // 视频/动图不强制锁60 — 帧率上限按 fpsMode 用户设置:
                // 视频帧消费路径全部版本门控(acquireGpuFrame/acquireNewSWFrame/
                // renderToSW 先比对 m_frameVersion==m_consumedVersion, 无新帧快速
                // 返回false, 不做重活), UI帧率提高不放大解码/渲染成本;
                // (#2560清晰度优先) 弱机 SW 渲染能力不足时以跳帧保原生分辨率
                // (渲染缩放降档已移除)。音乐封面走布料/粒子本就不锁。
#ifdef _WIN32
                if (desktopWallpaperIsActive()) {
                    if (fpsCap <= 0 || fpsCap >= 1000 || fpsCap > 120) fpsCap = 120;
                    // #2334 窗口覆盖率分档: >50%→≤20fps, >75%→≤10fps (降档带迟滞)
                    int covCap = desktopWallpaperFpsCap();
                    if (covCap > 0 && (fpsCap <= 0 || fpsCap > covCap)) fpsCap = covCap;
                }
#endif
                // vsync(Present(0)+预睡)时按刷新率帧步进 — 防双核占满:
                // 主循环满速 Present 会把 GPU 帧延迟管线(3帧)灌满; 粒子系统 GL↔DX 混合
                // 渲染的 GL 提交被队列反压阻塞 → 主线程+GL驱动线程双核占满(150%)。
                // 方案: vsync 时预睡到 [本帧开始 + 刷新率周期 - 2ms 余量] —
                //   hpWaitUntil 高精度定时器真休眠(末段<0.3ms自旋精补);
                //   GPU 队列浅, GL/DX 提交即时; DWM 在合成周期取帧(无撕裂);
                //   maxFps<1000 时取更严的 maxFps 限制(如 vsync+60=锁60)。
                // 刷新率查询条件含媒体模式 — 媒体内容更新率 ≤ 视频帧率 ≤ 刷新率,
                // 任何超出刷新率的主循环重绘都是纯浪费(DWM 只按刷新率合成), 且 4K 下
                // Present(0) 本身 ~3.7ms GPU 时间, 无限制重绘会把 GPU 灌满(4090D
                // 100%/221W), mpv GL 渲染的 fence 永远排队超时 → 视频帧全丢(4K60
                // 无画面只有声音; 详见下方封顶注释)。
                // 帧率治理分治 — ①视频/动图: 主循环刷新率上限=内容自身fps
                // (内容帧到达率=内容fps, 超出的循环只是重复Present同一帧; 见下方封顶),
                // 内容fps未知回落刷新率封顶兜底。②音乐/图片等其他模式: 不设任何
                // 额外帧率上限, 完全按 fpsMode 用户设置(vsync=锁刷新率绿/自定义FPS上限蓝/
                // 无限全速橙)。媒体封顶作用域仅视频/动图 — 封顶动机(Present GPU饱和→
                // mpv fence超时)全部与mpv视频相关, 音乐封面=静态图+布料/粒子不经mpv,
                // 恒锁刷新率会覆盖fpsMode属误伤。
                const bool mediaMode =
                    !desktopWallpaperIsActive() && (g_viewer.isVideo || g_viewer.isAnimatedGif);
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
                        // maxFps<1000 时再取更严的 maxFps 限制(60=锁60)
                        targetFrameTime = vsyncFrameTime * 0.98;
                        if (fpsCap > 0 && fpsCap < 1000) {
                            double capT = 1.0 / (double)fpsCap;
                            if (capT > targetFrameTime) targetFrameTime = capT;
                        }
                    } else if (fpsCap > 0 && fpsCap < 1000) {
                        targetFrameTime = 1.0 / (double)fpsCap;
                    }
                    // 视频/动图主循环上限=内容自身fps。内容帧到达率=内容fps,
                    // 更快的循环只是重复 Present 同一帧白烧 GPU(4K Present 饱和
                    // → mpv fence 超时问题同样被本封顶解决, 且比刷新率封顶更省: 24fps
                    // 视频@60Hz屏 Present 60→24次/s)。取值(#2654): 视频用
                    // media::contentFps() = container-fps优先(标称帧率, 稳定不
                    // 含解码掉帧; 容器未知回落estimated-vf-fps) — 旧取纯
                    // estimated-vf-fps(解码产出节奏, 含掉帧)时, 后台负载引发
                    // 解码抖动→估计跌到45/30→显示帧率被锁到解码低谷, 卡顿
                    // 持续远超诱因时长; 信息栏#12283显示实测上屏率
                    // videoShownFps, 与本节流不同源。内置
                    // 动画(GIF/WebP/光标/FCP/WebM)用 总帧数/总时长。仅放缓不加速(取更大
                    // 周期): vsync/180fps 更严时自然保留其约束。估计不可用(加载中/异常值)
                    // 回落刷新率封顶兜底, GPU 保护不缺位。
                    double contentFps = 0.0;
                    // 暂停期不封顶：无新内容帧到达，UI/交互按刷新率重绘(前台最高优先级)
                    if (mediaMode && !mediaPlaybackPaused()) {
                        if (g_viewer.isVideo) {
                            double ef = media::contentFps();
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
                        // (#2654) 内容fps≈刷新率时不让节流严于vsync节奏: 按
                        // 1/60=16.67ms sleep 会跨 vsync 边界抖动(实测偶发59fps),
                        // 取 vsync 周期×0.98 让 Present 自身按刷新率对齐。
                        if (vsyncFrameTime > 0.0 && capT < vsyncFrameTime * 1.06)
                            capT = vsyncFrameTime * 0.98;
                        if (capT > targetFrameTime) targetFrameTime = capT;
                    } else if (mediaMode && vsyncFrameTime > 0.0 &&
                               (targetFrameTime <= 0.0 || vsyncFrameTime * 0.98 > targetFrameTime))
                        targetFrameTime = vsyncFrameTime * 0.98;  // 兜底(内容fps未知)
                    // (#2678E风主令) 交互手势期解除帧率上限(预睡): 拖动/缩放/旋转/
                    // 线框拖动期间消息泵必须达鼠标硬件更新频率上限(≥125Hz), 旧版被
                    // vsync/自定义上限钳制到 60~120Hz → 鼠标消息积压+图片追赶延迟
                    // (xin实锤"鼠标帧率极低/大量丢失")。媒体模式保留内容帧节律门控。
                    // (#2678风主令·实时显示) ①编辑器画布按住(画笔/橡皮/渐变/选区)
                    // 同属手势期 → 解除上限，光标与描边逐鼠标消息跟手；
                    // ②切图 pending 在飞期不被自定义上限钳制(至多 vsync 周期)，
                    // 像素一到位即时上屏 = 用户指向的最新内容即时可见。
                    const bool gesturePacingFree =
                        g_viewer.isDragging || g_viewer.zoomAnimating ||
                        g_viewer.rotAnimating || g_overlay.isDraggingPoint ||
                        g_overlay.isDraggingCurve || g_overlay.skyLineDragging ||
                        (editor::isEditorActive() &&
                         (editor::editorCanvasInteracting() ||
                          editor::editorCursorFollowing()));
                    if (gesturePacingFree && !mediaMode) targetFrameTime = 0.0;
                    else if (gesturePacingFree && mediaMode && vsyncFrameTime > 0.0) {
                        // (#2665) 媒体模式手势期同需跟手: 拖动/缩放/旋转中 UI 跟随
                        // 被内容fps节律(如29.97→33ms)钳到~30Hz, 面板/画面跟随迟滞
                        // 巨大(风主"拖动视频面板不实时跟随"实锤)。放宽到 vsync 节律:
                        // wid 模式 vid 窗自播与宿主节律无关; SW 纹理路径有新帧
                        // hpWaitUntil 即时醒零漏帧, 无新帧按 vsync 重绘 = 60Hz 跟手。
                        // 保持 vsync 上限不归零: 媒体模式全速空转烧 CPU + Present
                        // GPU 饱和(见 8935 注释), vsync 足够且省电。
                        targetFrameTime = vsyncFrameTime * 0.98;
                    }
                    if (!mediaMode && !g_viewer.pendingImagePath.empty() &&
                        vsyncFrameTime > 0.0 && targetFrameTime > vsyncFrameTime * 0.98)
                        targetFrameTime = vsyncFrameTime * 0.98;  // 切图期最多等一个刷新周期
                    // #9656→(#2727实测根修) 非渲染迭代改为**精确睡到下次渲染放行时刻**:
                    // 旧版恒睡 1/900=1.1ms, 使 渲染帧(0.35ms)+空转帧(1.1ms) 周期被抬到
                    // 2.7ms → GPU明明只花1.05ms(w3)/0.2ms(t.jpg) 却只有370/770真实渲染fps。
                    // 门控已放行(remain=0)时仍保留900fps空转上限防全速烧一核。
                    if (!doRender) {
                        double dueIn = dx11RenderDueRemainSec();
                        if (dueIn > 0.0) {
                            double want = dueIn < 0.05 ? dueIn : 0.05;
                            if (targetFrameTime < want) targetFrameTime = want;
                        } else if (targetFrameTime < 1.0 / 900.0) {
                            targetFrameTime = 1.0 / 900.0;
                        }
                    }
                    // (#2654) 节流上限镜像给自适应画质: 内容被节流到30fps时
                    // 1秒平均30fps是节流结果而非过载, 降档阈值须感知上限
                    // (aq内部收紧为 min(kDownFps, cap×0.9))。每帧更新, 无节流
                    // (targetFrameTime=0)自动复位为无上限。
                    aq::setContentCapFps(targetFrameTime > 0.0 ? 1.0 / targetFrameTime : 0.0);
                    if (targetFrameTime > 0.0) {
                        // (#2654满帧率根修) mpv 播放期节律 = 内容帧到达节律，而不是
                        // 固定 sleep。旧纯 deadline 睡眠被定时器超调(~1ms)支配 →
                        // loop=57.4 < 内容到达60 → 每次缺口漏一个已解码帧(shown=56.6)。
                        //   有未消费新帧 → 到 wakeAt(合并下限)即醒立刻渲染，绝不睡过货；
                        //   无新帧     → 睡到 deadline，期间发布事件先到且已过合并点即醒。
                        // 合并下限 mediaMerge = 刷新周期*0.92：内容fps>刷新率时多余帧
                        // 按刷新率合并(迭代率≤~65/s，不超额烧CPU/GPU)。
                        double deadline = frameStart + targetFrameTime;
                        HANDLE mediaEvt = nullptr;
                        if (g_viewer.isVideo && !mediaPlaybackPaused()) {
                            mediaEvt = (HANDLE)media::frameEvent();
                            double mediaMerge = vsyncFrameTime > 0.0 ? vsyncFrameTime * 0.92
                                                                      : targetFrameTime * 0.92;
                            // 合并点只看「上次内容帧上屏时刻」(s_mediaFrameRenderT)，绝不用
                            // frameStart 推导 —— 用 frameStart 会把刚到达的解码帧压到下个
                            // deadline 之后，两次到达被合并成一次消费，旧帧从未上屏
                            // (实测 pace s≈176/186次·3s、shown=57~59 的真凶)。
                            double mergeAt = s_mediaFrameRenderT + mediaMerge;
                            if (media::hasNewFrame()) {
                                // 有货：合并点一到就渲染(下限1ms防无谓空转)
                                hpWaitUntil(std::max(mergeAt, frameStart + 0.001),
                                            mediaEvt, mergeAt);
                            } else if (mediaEvt) {
                                // 无货：睡到 deadline，期间新帧发布且已过合并点 → 立即醒渲染
                                hpWaitUntil(deadline, mediaEvt, mergeAt);
                            } else {
                                hpWaitUntil(deadline);  // 老DLL无导出 → 原纯deadline
                            }
                        } else {
                            hpWaitUntil(deadline);
                        }
                    } else if (mediaMode) {
                        // 媒体模式 + 无节流配置(fpsMode=无限制, fpsCap>=1000哨兵)时
                        // 主循环全速空转(5000+fps)——视频帧由 mpv 解码节奏发布（如
                        // 29.97fps），空转迭代绝大多数走"无新帧快速返回"路径，纯烧 CPU。
                        // Sleep(1) 把空转迭代率压到 ~1000fps（交互延迟 +1ms 无感，空转
                        // CPU 约 -80%）；有新帧/交互时渲染工作先于本节流完成，节奏不受影响。
                        // (内容fps估计与刷新率查询双双失败才落到这里)
                        Sleep(1);
                }
            }
        }
        } catch (const std::exception& e) {
            dbgPrint(
                "[fcc] 主循环异常: %s (阶段=%s 时序 pre=%.1f plug=%.1f phys=%.1f mesh=%.1f part=%.1f imgui=%.1f)\n",
                e.what(), g_curStageStr.c_str(), tPre * 1000.0, tPlugin * 1000.0, tPhysics * 1000.0,
                tMesh * 1000.0, tPart * 1000.0, tImGui * 1000.0);
            {  // stdout 显形(dbgPrint可能吞异常)
                static int s_excN = 0;
                if (s_excN++ < 20)
                    cliPrint("[fcc] 主循环异常#%d: %s (阶段=%s)\n", s_excN, e.what(),
                             g_curStageStr.c_str());
            }
            g_viewer.needsUpdate = true;
        } catch (...) {
            dbgPrint("[fcc] 主循环未知异常 (阶段=%s)\n", g_curStageStr.c_str());
            {  // stdout 显形
                static int s_excU = 0;
                if (s_excU++ < 20)
                    cliPrint("[fcc] 主循环未知异常#%d (阶段=%s)\n", s_excU, g_curStageStr.c_str());
            }
            g_viewer.needsUpdate = true;
        }
    }

    // 兜底（正常路径已在 WM_CLOSE / WM_QUIT 里 ExitProcess）
    capture::shutdownIfRecording();  // #2304: 录制中退出=同步收尾(排空+封装), 避免半截MP4
    watchdog::stop();                // #9707 停看门狗线程(join≤1s; 此后主线程不再beat也不误报)
    drainParticleInitThread("main兜底退出", 30.0);  // #2247 排空后force-exit
    hotreload::shutdown();                          // 停watcher/GL后台线程(先于粒子GL worker销毁)
    fpk::shutdown();
    platformFsOverlayShutdown();  // 销毁FS全穿透overlay窗口(DComp交换链已由dx11Shutdown释放)
    llm::shutdown();              // AI助手agent worker取消+join(先于debug-server停止)
    debugServerStop();            // 关闭调试服务socket+线程(优雅退出)
    fccForceExitNow(0, 200);
}

// (#2635) 顶层异常诊断: 未捕获 C++ 异常先打印 what() 再原样重抛
// (保留 backward 栈打印路径), 修复竖屏4K视频打开即崩的诊断盲区。
int main(int argc, char** argv) {
    try {
        return mainImpl(argc, argv);
    } catch (const std::exception& e) {
        cliPrint("[fcc] 顶层未捕获异常: %s\n", e.what());
        dbgPrint("[fcc] 顶层未捕获异常: %s\n", e.what());
        throw;
    } catch (...) {
        cliPrint("[fcc] 顶层未捕获异常(非std::exception)\n");
        dbgPrint("[fcc] 顶层未捕获异常(非std::exception)\n");
        throw;
    }
}

// ── #10886 GPU直通录屏: 主帧+FS粒子层 GPU合成到NV12纹理(零CPU回读) ──
// 供 capture_recorder tickRecording 采集帧调用(主线程, Present前):
// 渲染两次(先Y后UV, 同PS经CB.pass切换)到NV12纹理ring下一格,
// 返回纹理(已AddRef)+subresource索引, 宿主直投MF硬件编码器
// (IMFDXGIBuffer, 纹理须创建于编码器共享的同一D3D device)。
// 注: NVIDIA驱动不支持NV12纹理数组(ArraySize>1, 实测E_INVALIDARG),
// 故ring用8个独立ArraySize=1纹理。
static ID3D11ShaderResourceView* s_capFsSrv = nullptr;       // FS层RT最新SRV(FS pass渲染后更新)
static ID3D11ShaderResourceView* s_capFsSrvStale = nullptr;  // 已被FS释放的旧指针待清
void captureSetFsSrv(ID3D11ShaderResourceView* srv) {
    s_capFsSrv = srv;  // FS pass每渲染帧调用(nullptr=FS未渲染)
}
struct CapNv12 {
    ID3D11Texture2D* tex[8] = {0};           // 独立NV12纹理ring(BIND_RENDER_TARGET)
    ID3D11RenderTargetView* yRtv[8] = {0};   // Y平面 view (R8)
    ID3D11RenderTargetView* uvRtv[8] = {0};  // UV平面 view (R8G8)
    int w = 0, h = 0, ring = 8, next = 0;
    ID3D11VertexShader* vs = nullptr;
    ID3D11PixelShader* ps = nullptr;
    ID3D11Buffer* cb = nullptr;
    ID3D11SamplerState* samp = nullptr;
} s_capNv12;

static void capNv12Release() {
    for (int i = 0; i < 8; i++) {
        if (s_capNv12.tex[i]) s_capNv12.tex[i]->Release();
        if (s_capNv12.yRtv[i]) s_capNv12.yRtv[i]->Release();
        if (s_capNv12.uvRtv[i]) s_capNv12.uvRtv[i]->Release();
    }
    if (s_capNv12.vs) s_capNv12.vs->Release();
    if (s_capNv12.ps) s_capNv12.ps->Release();
    if (s_capNv12.cb) s_capNv12.cb->Release();
    if (s_capNv12.samp) s_capNv12.samp->Release();
    s_capNv12 = {};
}

static bool capNv12Ensure(int w, int h) {
    if (!g_dx11.device || !g_dx11.context || w <= 0 || h <= 0) return false;
    if (s_capNv12.tex[0] && s_capNv12.w == w && s_capNv12.h == h && s_capNv12.ps) return true;
    capNv12Release();
    // 独立NV12纹理×8(帧ring): RT绑定渲染, MF编码器经DXGIBuffer消费
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = (UINT)w;
    td.Height = (UINT)h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_NV12;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET;
    bool ok = true;
    for (int i = 0; i < 8 && ok; i++) {
        if (FAILED(g_dx11.device->CreateTexture2D(&td, nullptr, &s_capNv12.tex[i]))) {
            dbgPrint("[capture][gpu] NV12纹理创建失败(需VIDEO_SUPPORT设备)\n");
            ok = false;
            break;
        }
        D3D11_RENDER_TARGET_VIEW_DESC rd = {};
        rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
        rd.Texture2D.MipSlice = 0;
        rd.Format = DXGI_FORMAT_R8_UNORM;
        ok = SUCCEEDED(
            g_dx11.device->CreateRenderTargetView(s_capNv12.tex[i], &rd, &s_capNv12.yRtv[i]));
        if (ok) {
            rd.Format = DXGI_FORMAT_R8G8_UNORM;
            ok = SUCCEEDED(
                g_dx11.device->CreateRenderTargetView(s_capNv12.tex[i], &rd, &s_capNv12.uvRtv[i]));
        }
    }
    if (!ok) {
        capNv12Release();
        return false;
    }
    // VS: shaderMgr文件(与PS同, gen暖机预编译→运行期磁盘缓存命中;
    // 内联串运行期首编会被#2228闸拒绝)
    std::string vsSrc;
    if (!shaderMgr::getSourceCopy("hlsl/backend/capture_compose_vs.hlsl", "dx11-capture", vsSrc))
        return false;
    ID3DBlob* vb = nullptr;
    if (!dx11CompileShader(vsSrc.c_str(), "main", "vs_5_0", &vb) || !vb) return false;
    HRESULT hr = g_dx11.device->CreateVertexShader(vb->GetBufferPointer(), vb->GetBufferSize(),
                                                   nullptr, &s_capNv12.vs);
    vb->Release();
    if (FAILED(hr) || !s_capNv12.vs) {
        capNv12Release();
        return false;
    }
    // PS: shaderMgr热重载体系加载
    std::string psSrc;
    if (!shaderMgr::getSourceCopy("hlsl/backend/capture_compose_ps.hlsl", "dx11-capture", psSrc))
        return false;
    ID3DBlob* pb = nullptr;
    if (!dx11CompileShader(psSrc.c_str(), "main", "ps_5_0", &pb) || !pb) return false;
    hr = g_dx11.device->CreatePixelShader(pb->GetBufferPointer(), pb->GetBufferSize(), nullptr,
                                          &s_capNv12.ps);
    pb->Release();
    if (FAILED(hr) || !s_capNv12.ps) {
        capNv12Release();
        return false;
    }
    D3D11_BUFFER_DESC cbd = {};
    cbd.ByteWidth = 32;  // float4×2 (srcRect, opts)
    cbd.Usage = D3D11_USAGE_DYNAMIC;
    cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(g_dx11.device->CreateBuffer(&cbd, nullptr, &s_capNv12.cb))) {
        capNv12Release();
        return false;
    }
    D3D11_SAMPLER_DESC sd = {};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    g_dx11.device->CreateSamplerState(&sd, &s_capNv12.samp);
    if (!s_capNv12.samp) {
        capNv12Release();
        return false;
    }
    s_capNv12.w = w;
    s_capNv12.h = h;
    return true;
}

// GPU合成一帧到NV12 ring: 源矩形(sx,sy,sw,sh)=主FB内裁剪区(全屏=0,0,FB);
// 信箱fit到ow×oh。输出纹理(已AddRef)+subresource索引; false=管线不可用。
bool captureComposeNV12GPU(int ow, int oh, int sx, int sy, int sw, int sh, bool includeUI,
                           void** outTex, int* outSubres) {
    if (!capNv12Ensure(ow, oh)) return false;
    // 源纹理: 含UI=当前backbuffer(渲染目标); 否则=sceneSrv(渲染FB)
    ID3D11ShaderResourceView* mainSrv = g_dx11.sceneSrv;
    ID3D11Texture2D* bbTex = nullptr;
    if (includeUI) {
        ID3D11RenderTargetView* curRtv = nullptr;
        g_dx11.context->OMGetRenderTargets(1, &curRtv, nullptr);
        if (curRtv) {
            ID3D11Resource* res = nullptr;
            curRtv->GetResource(&res);
            curRtv->Release();
            if (res) {
                bbTex = (ID3D11Texture2D*)res;  // 引用由res持有
                ID3D11ShaderResourceView* srv = nullptr;
                if (SUCCEEDED(g_dx11.device->CreateShaderResourceView(res, nullptr, &srv)))
                    mainSrv = srv;
                else {
                    bbTex->Release();
                    bbTex = nullptr;
                }
            }
        }
    }
    if (!mainSrv) {
        if (bbTex) bbTex->Release();
        return false;
    }
    // 信箱fit: 源矩形→输出(宽高比保持, 居中, 外=黑=NV12 Y=16/UV=128)
    float su = 1.0f / (float)g_dx11.width;
    float sv = 1.0f / (float)g_dx11.height;
    float srcAr = (float)sw / (float)sh;
    float outAr = (float)ow / (float)oh;
    float fu0, fv0, fu1, fv1;  // 输出uv内源内容区(信箱内矩形)
    if (srcAr > outAr) {       // 源更宽: 上下黑边
        float vh = outAr / srcAr;
        fu0 = 0;
        fu1 = 1;
        fv0 = (1 - vh) * 0.5f;
        fv1 = fv0 + vh;
    } else {  // 源更高: 左右黑边
        float uw = srcAr / outAr;
        fu0 = (1 - uw) * 0.5f;
        fu1 = fu0 + uw;
        fv0 = 0;
        fv1 = 1;
    }
    // 信箱边清屏: NV12黑电平(Y=16, UV=128)
    int idx = s_capNv12.next;
    s_capNv12.next = (s_capNv12.next + 1) % s_capNv12.ring;
    float clrY[4] = {16.0f / 255.0f, 0, 0, 0};
    float clrUV[4] = {128.0f / 255.0f, 128.0f / 255.0f, 0, 0};
    // 常量: pass0=Y, pass1=UV; srcRect=内容区映射到源uv
    // (#2311修复) v翻转: VS的全屏quad在输出顶行处uv.y=1, 而srcRect.y=源顶行
    // — 交换v0/v1使输出顶行采样源顶行(否则视频上下颠倒; white居中对称图
    // 曾掩盖此bug, 风主风景图实测暴露)。FS层与主帧同uv采样, 一并翻正。
    struct {
        float srcRect[4];
        float opts[4];
    } cbData;
    cbData.srcRect[0] = (sx + 0.5f) * su;
    cbData.srcRect[1] = (sy + (float)sh - 0.5f) * sv;
    cbData.srcRect[2] = (sx + (float)sw - 0.5f) * su;
    cbData.srcRect[3] = (sy + 0.5f) * sv;
    ID3D11ShaderResourceView* fsSrv = s_capFsSrv;
    bool hasFs = fsSrv && g_config.captureFullscreen;
    // 保存/恢复渲染状态
    ID3D11RenderTargetView* prevRtv = nullptr;
    ID3D11DepthStencilView* prevDsv = nullptr;
    g_dx11.context->OMGetRenderTargets(1, &prevRtv, &prevDsv);
    D3D11_VIEWPORT prevVp[D3D11_VIEWPORT_AND_SCISSORRECT_MAX_INDEX + 1];
    UINT prevVpN = 0;
    g_dx11.context->RSGetViewports(&prevVpN, prevVp);
    ID3D11VertexShader* prevVs = nullptr;
    ID3D11PixelShader* prevPs = nullptr;
    g_dx11.context->VSGetShader(&prevVs, nullptr, 0);
    g_dx11.context->PSGetShader(&prevPs, nullptr, 0);
    ID3D11SamplerState* prevSamp = nullptr;
    g_dx11.context->PSGetSamplers(0, 1, &prevSamp);
    ID3D11Buffer* prevCb = nullptr;
    g_dx11.context->PSGetConstantBuffers(0, 1, &prevCb);
    ID3D11ShaderResourceView* prevSrv[2] = {0, 0};
    g_dx11.context->PSGetShaderResources(0, 2, prevSrv);
    ID3D11InputLayout* prevIl = nullptr;
    g_dx11.context->IAGetInputLayout(&prevIl);
    D3D11_PRIMITIVE_TOPOLOGY prevTopo = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
    g_dx11.context->IAGetPrimitiveTopology(&prevTopo);
    // (#2311根因修复) 隔离混合/模板/裁剪状态: compose在应用帧中途执行,
    // 残留的预乘混合状态会使色度平面被错混合(U'=u+128*(1-v)→U≈V≈191,
    // 白图偏粉/天空紫的证据链), scissor残留会裁掉绘制区。
    ID3D11BlendState* prevBlend = nullptr;
    FLOAT prevBlendFactor[4] = {0, 0, 0, 0};
    UINT prevSampleMask = 0xFFFFFFFF;
    g_dx11.context->OMGetBlendState(&prevBlend, prevBlendFactor, &prevSampleMask);
    ID3D11DepthStencilState* prevDs = nullptr;
    UINT prevStencilRef = 0;
    g_dx11.context->OMGetDepthStencilState(&prevDs, &prevStencilRef);
    UINT prevScissorN = 0;
    D3D11_RECT prevScissor[D3D11_VIEWPORT_AND_SCISSORRECT_MAX_INDEX + 1];
    g_dx11.context->RSGetScissorRects(&prevScissorN, prevScissor);
    g_dx11.context->OMSetBlendState(nullptr, prevBlendFactor, 0xFFFFFFFF);
    g_dx11.context->OMSetDepthStencilState(nullptr, 0);
    g_dx11.context->RSSetScissorRects(0, nullptr);
    // 绘制 pass: 0=Y(全分辨率), 1=UV(半分辨率)
    g_dx11.context->IASetInputLayout(nullptr);
    g_dx11.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    g_dx11.context->VSSetShader(s_capNv12.vs, nullptr, 0);
    g_dx11.context->PSSetShader(s_capNv12.ps, nullptr, 0);
    g_dx11.context->PSSetSamplers(0, 1, &s_capNv12.samp);
    g_dx11.context->PSSetConstantBuffers(0, 1, &s_capNv12.cb);
    ID3D11ShaderResourceView* srvs[2] = {mainSrv, hasFs ? fsSrv : nullptr};
    g_dx11.context->PSSetShaderResources(0, 2, srvs);
    // 信箱黑边: 先清屏两平面
    g_dx11.context->ClearRenderTargetView(s_capNv12.yRtv[idx], clrY);
    g_dx11.context->ClearRenderTargetView(s_capNv12.uvRtv[idx], clrUV);
    for (int pass = 0; pass < 2; pass++) {
        // 信箱内容区=viewport矩形(Y全幅; UV减半) — quad覆盖viewport, 黑边已清屏
        float vx = fu0 * (float)ow, vy = fv0 * (float)oh;
        float vw = (fu1 - fu0) * (float)ow, vh = (fv1 - fv0) * (float)oh;
        if (pass == 1) {
            vx *= 0.5f;
            vy *= 0.5f;
            vw *= 0.5f;
            vh *= 0.5f;
        }
        g_dx11.context->OMSetRenderTargets(
            1, pass == 0 ? &s_capNv12.yRtv[idx] : &s_capNv12.uvRtv[idx], nullptr);
        D3D11_VIEWPORT vp = {vx, vy, vw, vh, 0, 1};
        g_dx11.context->RSSetViewports(1, &vp);
        // pass切换
        cbData.opts[0] = hasFs ? 1.0f : 0.0f;
        cbData.opts[1] = (float)pass;
        D3D11_MAPPED_SUBRESOURCE m = {};
        if (SUCCEEDED(g_dx11.context->Map(s_capNv12.cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
            memcpy(m.pData, &cbData, sizeof(cbData));
            g_dx11.context->Unmap(s_capNv12.cb, 0);
        }
        g_dx11.context->Draw(4, 0);
    }
    // 恢复状态
    g_dx11.context->OMSetRenderTargets(1, &prevRtv, prevDsv);
    g_dx11.context->RSSetViewports(prevVpN, prevVp);
    g_dx11.context->VSSetShader(prevVs, nullptr, 0);
    g_dx11.context->PSSetShader(prevPs, nullptr, 0);
    g_dx11.context->PSSetSamplers(0, 1, &prevSamp);
    g_dx11.context->PSSetConstantBuffers(0, 1, &prevCb);
    g_dx11.context->PSSetShaderResources(0, 2, prevSrv);
    g_dx11.context->IASetInputLayout(prevIl);
    g_dx11.context->IASetPrimitiveTopology(prevTopo);
    g_dx11.context->OMSetBlendState(prevBlend, prevBlendFactor, prevSampleMask);
    g_dx11.context->OMSetDepthStencilState(prevDs, prevStencilRef);
    g_dx11.context->RSSetScissorRects(prevScissorN, prevScissorN ? prevScissor : nullptr);
    for (auto& p : prevSrv)
        if (p) p->Release();
    if (prevVs) prevVs->Release();
    if (prevPs) prevPs->Release();
    if (prevSamp) prevSamp->Release();
    if (prevCb) prevCb->Release();
    if (prevIl) prevIl->Release();
    if (prevRtv) prevRtv->Release();
    if (prevDsv) prevDsv->Release();
    if (prevBlend) prevBlend->Release();
    if (prevDs) prevDs->Release();
    if (mainSrv != g_dx11.sceneSrv) mainSrv->Release();
    if (bbTex) bbTex->Release();
    s_capNv12.tex[idx]->AddRef();
    *outTex = s_capNv12.tex[idx];
    *outSubres = 0;  // 独立纹理恒为0
    return true;
}
