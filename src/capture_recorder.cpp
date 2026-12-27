// ============================================================================
// capture_recorder.cpp — 截屏录屏宿主门面实现 (#2304)
// 插件懒加载(仿 webm_facade) + 截图(渲染FB) + 录屏状态机(MP4/AAC 硬件编码)
// ============================================================================
#include "crt_safe.h"
#include "capture_recorder.h"

#include "config.h"
#include "dx11_context.h"  // g_dx11 + dx11ReadbackFresh/dx11ReadbackUI
#include "file_write_guard.h"
#include "i18n.h"
#include "log.h"
#include "worker_pool.h"   // #3115 命名线程生命周期（插件调用线程→卸载/退出前有界回收）
#include "wake_registry.h"   // 序16: 唤醒源注册表(采集条件注册+notify)
#include "platform_time.h"
#include "plugins/fcc_videoenc_api.h"
#include "plugins/plugin_host.h"  // (#13677) pluginsDropThumbnailCache 预览条失效重排
#include "self_installer.h"  // 安装程序版插件目录钩子
#include "vendored_stb_write.h"
#include "str_convert.h"  // fcc::utf8ToWide / wideToUtf8
#include "thumb_gen_cli.h"  // (#13677) writeThumbCache/invalidateThumbFile 磁盘缓存规则
#include "thumb_guard.h"    // (#15378) 加密fcc禁止GPU采集(缩略图恒占位/排除加密层)
#include "viewer.h"
#include <imgui_internal.h>  // #16987 包含UI扩展: ImGuiContext::Windows/ImGuiWindow完整定义
#include <windows.h>   // #16988 包含桌面: GDI BitBlt屏幕合成

namespace editor { bool isEditorActive(); }  // 编辑器模式判定(photo_editor/editor.cpp)

#include <algorithm>
#include <atomic>
#include <cmath>  // imageArea: cosf/sinf/fabsf(旋转包围盒)
#include <condition_variable>  // #13708-2 缩略图异步 worker
#include <cstdio>
#include <cstdlib>  // getenv(探针/调试环境变量)
#include <cstring>
#include <ctime>
#include <filesystem>
#include <mutex>
#include <thread>
#include <vector>

// FS全屏粒子层帧桥(main_dx11.cpp, #10886): 勾"全屏"时截屏/录屏连同全屏粒子
void captureRequestFsFrame();  // 请求下一帧 FS pass staging 回读+发布
bool fccFsFrameLatest(std::vector<uint8_t>& out, int& w, int& h, int reqX,
                      int reqY, int reqW, int reqH);  // 最近帧(预乘RGBA, 顶行序)
// #10886 GPU直通: 主帧+FS层GPU合成NV12(main_dx11.cpp), 零CPU回读
bool captureComposeNV12GPU(int ow, int oh, int sx, int sy, int sw, int sh,
                           bool includeUI, void** outTex, int* outSubres);

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <objbase.h>  // CoInitializeEx(LEAN_AND_MEAN 排除 ole2)
#include <shlobj.h>

namespace fs = std::filesystem;

namespace capture {
namespace {

// ── 插件门面 ──
const FccVideoEncApi* s_api = nullptr;
std::once_flag s_once;

const FccVideoEncApi* api() {
    std::call_once(s_once, [] {
#ifdef _WIN32
        wchar_t exeW[MAX_PATH] = {};
        GetModuleFileNameW(nullptr, exeW, MAX_PATH);
        fs::path exeDir = fs::path(exeW).parent_path();
        std::vector<fs::path> candidates = {
            exeDir / "plugins" / "fcc_videoenc_plugin.dll",
            exeDir / "fcc_videoenc_plugin.dll",
        };
        std::string hooked = selfinst::hookPluginsDir();
        if (!hooked.empty())
            candidates.insert(candidates.begin(),
                              fs::path(fcc::utf8ToWide(hooked)) / L"plugins" /
                                  L"fcc_videoenc_plugin.dll");
        for (auto& p : candidates) {
            if (!fs::exists(p)) continue;
            HMODULE h = LoadLibraryW(p.wstring().c_str());
            if (!h) continue;
            auto getApi = (const FccVideoEncApi * (*)())GetProcAddress(
                h, "fcc_videoenc_get_api");
            if (!getApi) {
                FreeLibrary(h);
                continue;
            }
            const FccVideoEncApi* a = getApi();
            if (!a || a->version != FCC_VIDEOENC_API_VERSION) {
                dbgPrint("[capture] videoenc 插件 ABI 版本不符(v=%u 期望=%u)\n",
                         a ? a->version : 0, FCC_VIDEOENC_API_VERSION);
                FreeLibrary(h);
                continue;
            }
            s_api = a;  // 常驻不 FreeLibrary(会话存活期模块须有效)
            // #10886 GPU直通: 传宿主D3D11设备给MF(纹理直投硬件编码器)
            if (a->version >= 2 && a->set_d3d_device) {
                if (a->set_d3d_device(g_dx11.device) != 1)
                    dbgPrint("[capture] videoenc set_d3d_device 失败"
                             "(GPU直通不可用)\n");
            }
            dbgPrint("[capture] videoenc 插件已加载: %s\n",
                     p.string().c_str());
            break;
        }
#endif
    });
    return s_api;
}

// ── 录制状态 ──
void* s_session = nullptr;      // 插件会话句柄(单实例)
bool s_recording = false;       // 录制中(tick 提交帧)
bool s_stopping = false;        // 后台收尾进行中
double s_t0 = 0;                // 开始时刻(platformGetTime, 秒)
int s_fps = 30;                 // 本次会话帧率
int s_maxDur = 30;              // 本次会话最大时长(秒)
int s_gridN = 0;                // 帧率网格计数(第 N 帧的采集时刻 = t0 + N/fps)
int s_lockedW = 0, s_lockedH = 0;  // 启动锁定分辨率(诊断/面板显示)
int s_outW = 0, s_outH = 0;        // #10886 输出尺寸(presetOut, GPU直通NV12)
std::vector<uint8_t> s_buf;     // 回读缓冲(BGRA 内存序, 按当前 FB 尺寸)
std::vector<uint8_t> s_crop;    // 图片区域裁剪缓冲(截图/录屏提交源, #2304)
std::string s_outPathUtf8;      // 输出路径(UTF-8)

// 后台收尾结果(stop_session 阻塞, 见头文件线程契约)
std::mutex s_resMtx;
bool s_resReady = false;
bool s_resOk = false;
std::string s_resErr, s_resPath;
bool s_autoStopToastPending = false;

// ── 面板状态(B3 capture_panel.cpp 渲染) ──
bool s_panelOpen = false;
std::string s_lastShotPathUtf8;  // 最近一次截图输出(rpc查询; 主线程读写)

// ── 工具 ──
std::string picturesDir() {
    PWSTR path = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Pictures, 0, nullptr, &path))) {
        std::wstring ws(path);
        CoTaskMemFree(path);
        return fcc::wideToUtf8(ws);
    }
    const char* up = fcc::envGet("USERPROFILE");
    return std::string(up ? up : ".") + "\\Pictures";
}

std::string saveDir() {
    if (!g_config.captureSaveDir.empty() &&
        fs::exists(fcc::utf8ToWide(g_config.captureSaveDir)))
        return g_config.captureSaveDir;
    return picturesDir();
}

std::string sanitizeStem(std::string s) {
    for (char& c : s) {
        if (c == '/' || c == '\\' || c == ':' || c == '*' || c == '?' ||
            c == '"' || c == '<' || c == '>' || c == '|')
            c = '_';
    }
    while (!s.empty() && (s.back() == ' ' || s.back() == '.')) s.pop_back();
    return s.empty() ? "capture" : s;
}

// 当前展示图文件名词干(仿 input_handler::saveVideoFrame)
std::string currentStem() {
    auto& v = g_viewer;
    std::string src = v.images.source(v.images.currentIndex());
    if (src.empty()) src = v.currentSource;
    if (src.empty()) return "capture";
    std::wstring w = fs::path(fcc::utf8ToWide(src)).stem().wstring();
    return sanitizeStem(fcc::wideToUtf8(w));
}

std::string timeHMS() {
    SYSTEMTIME st;
    GetLocalTime(&st);
    char buf[16];
    snprintf(buf, sizeof(buf), "%02d-%02d-%02d", st.wHour, st.wMinute,
             st.wSecond);
    return buf;
}

// 目录+词干+时间.扩展名, 重名自动加序号(返回宽路径)
fs::path uniquePath(const std::string& dir, const std::string& stem,
                    const std::string& ext) {
    fs::path wDir = fcc::utf8ToWide(dir);
    std::error_code ec;
    fs::create_directories(wDir, ec);
    std::string name = sanitizeStem(stem) + "_" + timeHMS() + ext;
    fs::path p = wDir / fcc::utf8ToWide(name);
    int dup = 1;
    while (fs::exists(p, ec)) {
        name = sanitizeStem(stem) + "_" + timeHMS() + "_" + std::to_string(dup++) + ext;
        p = wDir / fcc::utf8ToWide(name);
    }
    return p;
}

void stbiWriteCb(void* context, void* data, int size) {
    fwrite(data, 1, size, (FILE*)context);
}

// DX11 回读是 BGRA 内存序; stb 按 RGBA 解释(comp=4) → 交换 B/R
// (与 screenshot_tool.cpp::bgraToRgba 约定一致)
void swapBGRAtoRGBA(uint8_t* d, size_t n) {
    for (size_t i = 0; i < n; i++) std::swap(d[i * 4], d[i * 4 + 2]);
}

// 图片显示区域(屏幕像素, 左上原点, clamp屏内) — (#2957 #15089) 统一走
// viewerImageAreaScreen(viewer.h): 编辑器态=画布屏幕rect(含文档画布旋转/翻转标记),
// 看图态=viewer旋转包围盒。原自带公式只读 v.rotation(编辑态恒0, 标记在
// ctx.canvasRot) → 旋转文档 F11截屏/录屏帧/缩略图按未旋转矩形裁切=残缺。
bool imageArea(int& x, int& y, int& w, int& h) {
    auto& v = g_viewer;
    float l, t, r, b;
    if (!viewerImageAreaScreen(l, t, r, b)) return false;
    float x1 = l, y1 = t, fw2 = r - l, fh2 = b - t;
    if (x1 < 0.0f) { fw2 += x1; x1 = 0.0f; }
    if (y1 < 0.0f) { fh2 += y1; y1 = 0.0f; }
    if (x1 + fw2 > v.screenW) fw2 = v.screenW - x1;
    if (y1 + fh2 > v.screenH) fh2 = v.screenH - y1;
    x = (int)(x1 + 0.5f);
    y = (int)(y1 + 0.5f);
    w = (int)(fw2 + 0.5f);
    h = (int)(fh2 + 0.5f);
    return w >= 2 && h >= 2;
}

// 从全屏回读缓冲(BGRA, top-left原点)裁剪区域 → dst
void cropBGRA(const uint8_t* src, int srcW, int x, int y, int w, int h,
              std::vector<uint8_t>& dst) {
    dst.resize((size_t)w * h * 4);
    for (int r = 0; r < h; r++)
        memcpy(dst.data() + (size_t)r * w * 4,
               src + ((size_t)(y + r) * srcW + x) * 4, (size_t)w * 4);
}

// 最终编码分辨率 = 启动锁定图片区域尺寸 × 缩放比例(0.1~2, 默认1; 风主指示)
// srcW/H 保持=锁定原始尺寸(每帧回缩放基准 #10869), outW/H=缩放后编码画布(偶数)。
// 过小分辨率(如小图区域×1=128x100)低于硬件编码器下限(NVENC H264≈145x49,
// 实测SetOutputType 0xC00D6D76) → 等比抬升至安全下限(保比例)
void presetOut(int& ow, int& oh) {
    if (g_config.videoRecResPreset > 0) {
        // #10884: 固定高度预设 — 宽按锁定基准宽高比推导(偶数对齐)
        oh = g_config.videoRecResPreset;
        ow = (int)((double)oh * s_lockedW / (double)s_lockedH + 0.5) & ~1;
    } else {
        double sc = std::clamp(g_config.videoRecScale, 0.1, 2.0);
        ow = (int)((double)s_lockedW * sc + 0.5) & ~1;
        oh = (int)((double)s_lockedH * sc + 0.5) & ~1;
    }
    const int MINW = 160, MINH = 96;  // 常见硬编(NVENC/QSV/AMF)安全下限
    if (ow < MINW || oh < MINH) {
        double k = (std::max)((double)MINW / ow, (double)MINH / oh);
        ow = (std::max)((int)((double)ow * k + 0.5) & ~1, MINW);
        oh = (std::max)((int)((double)oh * k + 0.5) & ~1, MINH);
    }
}

void toast(const std::string& s) { g_viewer.showToast(s); }
// (#2893) 动态文本 toast(文件名/错误详情拼接, 每次内容变化): 稳定身份键,
// 点「不再提示」按类屏蔽(全文哈希随内容漂移=屏蔽失效反复弹)
void toast(const std::string& s, const char* tipKey) {
    g_viewer.showToast(s, g_config.toastDuration, kToastColDefault, tipKey);
}
// #16987: 包含UI时扩展裁剪区域到覆盖所有可见ImGui窗口(图片外UI不被裁掉)
void expandRectToUI(int& x, int& y, int& w, int& h) {
    ImGuiContext* ctx = ImGui::GetCurrentContext();
    if (!ctx) return;
    int ux = x, uy = y, ur = x + w, ub = y + h;
    for (ImGuiWindow* win : ctx->Windows) {
        if (win->Hidden || !win->Active) continue;
        if (strcmp(win->Name, "##fcc") == 0) continue;  // 全屏宿主窗口(renderer.cpp), 非UI面板
        int wx = (int)win->Pos.x, wy = (int)win->Pos.y;
        int ww = (int)win->Size.x, wh = (int)win->Size.y;
        if (wx < ux) ux = wx;
        if (wy < uy) uy = wy;
        if (wx + ww > ur) ur = wx + ww;
        if (wy + wh > ub) ub = wy + wh;
    }
    x = ux; y = uy; w = ur - ux; h = ub - uy;
}

// #16988: GDI BitBlt截取虚拟桌面(桌面+其他应用+fcc合成画面) → BGRA缓冲
bool screenCaptureBGRA(std::vector<uint8_t>& buf, int& vw, int& vh) {
    vw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
    vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    int vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
    int vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
    if (vw <= 0 || vh <= 0) return false;
    HDC hdcSrc = GetDC(nullptr);
    if (!hdcSrc) return false;
    HDC hdcMem = CreateCompatibleDC(hdcSrc);
    HBITMAP hbm = CreateCompatibleBitmap(hdcSrc, vw, vh);
    HGDIOBJ oldObj = SelectObject(hdcMem, hbm);
    BitBlt(hdcMem, 0, 0, vw, vh, hdcSrc, vx, vy, SRCCOPY);
    BITMAPINFO bi = {};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = vw;
    bi.bmiHeader.biHeight = -vh;  // top-down
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    buf.resize((size_t)vw * vh * 4);
    GetDIBits(hdcMem, hbm, 0, vh, buf.data(), (BITMAPINFO*)&bi, DIB_RGB_COLORS);
    SelectObject(hdcMem, oldObj);
    DeleteObject(hbm);
    DeleteDC(hdcMem);
    ReleaseDC(nullptr, hdcSrc);
    // GDI 32bit输出第4字节X=0 → 强制alpha=255(防PNG透明)
    for (size_t i = 3; i < buf.size(); i += 4) buf[i] = 255;
    return true;
}

}  // namespace

// ── 面板状态(B3 用) ──
bool pluginAvailable() { return api() != nullptr; }
bool isPanelOpen() { return s_panelOpen; }
void togglePanel() {
    s_panelOpen = !s_panelOpen;
    g_viewer.needsUpdate = true;  // 唤醒渲染帧(节流休眠时保证面板立即可见)
}

// 默认保存目录(面板hint/rpc; 主线程)
std::string defaultSaveDir() { return picturesDir(); }
// 最近一次截图输出路径(空=无; 主线程)
std::string lastScreenshotPath() { return s_lastShotPathUtf8; }
void noteLastShotPath(const std::string& utf8) { s_lastShotPathUtf8 = utf8; }

bool hwAvailable(int codec) {
    const FccVideoEncApi* a = api();
    return a && a->hw_available(codec) == 1;
}

std::string hwEncoderName(int codec) {
    const FccVideoEncApi* a = api();
    if (!a) return "";
    const char* n = a->hw_encoder_name(codec);
    return n ? n : "";
}

// ── 截图: 非视频模式截取图片显示区域(env imgRect 同源, #2304 风主指示) ──
// #10879: 只支持PNG; "包含UI"决定回读源; "全屏"=跳过图片区域裁剪
// #10881: 含UI回读须在 ImGui RenderDrawData 之后 Present 之前(完整帧时点,
// dx11ReadbackUI 契约) — 动作入口仅置请求+唤醒渲染, 实际执行在 tickRecording
// 同一帧时点(主循环 present 阶段), 与录屏帧采集同条件。
static std::atomic<bool> s_pendingShot{false};

void screenshotFB() {  // 请求入口(动作/按钮/rpc; 主线程)
    s_pendingShot.store(true);
    g_viewer.needsUpdate = true;  // 唤醒渲染帧(节流休眠时保证下一帧消费请求)
    // #10886: 勾"全屏"时驱动下一帧 FS 层回读(present 前执行体取同帧快照)
    if (g_config.captureFullscreen) captureRequestFsFrame();
}

bool isScreenshotPending() { return s_pendingShot.load(); }

// ── 缩略图 GPU 采集(#13677) ──
// 特效(调色/滤镜/美颜 sidecar、粒子、线框 overlay)只在 GPU 合成帧里，CPU 解码管线
// 看不到 → 持久化后按当前帧采集写磁盘缓存。请求可来自工作线程(编辑器保存钩子)，
// 路径由互斥保护；消费在主循环 tickRecording(Present 前完整帧时点)。
static std::atomic<bool> s_pendingThumb{false};
static std::atomic<bool> s_thumbForce{false};  // (#2830) 保存钩子强制采集(绕过#2797静默)
static std::atomic<double> s_thumbLastUpdate{-1e9};  // 上次实际采集时刻(节流基准, #2797)
static std::mutex s_thumbMtx;
static std::string s_thumbPath;                 // 目标图片(UTF-8)

void requestThumbnailUpdate(const std::string& pathUtf8, bool force) {
    if (pathUtf8.empty()) return;
    // (#2797 风主令) 编辑模式的过程编辑不更新缩略图 — 编辑器激活期间各类
    // 持久化(粒子/天气/物理/参数面板防抖落盘)一律静默; force=保存成功钩子
    // (editorRefreshThumbnail)显式触发, 绕过守卫从FB直写(#2830: 矢量线框/
    // 粒子/特效只在渲染帧里, CPU重解码重建看不到)。
    if (!force && editor::isEditorActive()) return;
    {
        std::lock_guard<std::mutex> lk(s_thumbMtx);
        s_thumbPath = pathUtf8;
    }
    s_thumbForce.store(force);
    s_pendingThumb.store(true);
    g_viewer.needsUpdate = true;   // 渲染节流休眠时唤醒下一帧消费
    wake::notify();                // 序14/16: 异线程请求 → 休眠门即时醒(不等轮询)
}
// isThumbnailCapturePending 定义在 s_thumbRead 声明之后(#2797: 语义含回读挂起)

// FB 无法出图(非当前图/尺寸未就绪/回读超时/签发失败/落盘失败)：只失效内存预览条，
// 磁盘缓存(.fcc_cache/{fn}.jpg)原样保留 — 它可能是此前 FB 写出的带特效帧(GPU 合成
// 效果只在帧里, CPU 链重建不出来)，删掉即被 CPU 链/WIC 直解的无特效图覆盖(#4024)。
// 缓存新鲜度由 cacheFileValid(mtime ≥ max(源,sidecar)) 守卫：sidecar 更新而缓存过期
// 时预览线程/资源管理器派生重建(此时确无更好来源)；未过期直接命中。
void thumbFallback(const std::string& pathUtf8) {
    pluginsDropThumbnailCache(pathUtf8);
}

// 加密 fcc：缩略图必须重建为占位图/排除加密层(风主令#15438 不得泄露加密内容)，
// 唯一仍需删除磁盘缓存的场景。
void thumbFallbackDropDisk(const std::string& pathUtf8) {
    thumbgen::invalidateThumbFile(pathUtf8);
    pluginsDropThumbnailCache(pathUtf8);
}

// BGRA(top-left 序) → RGBA 等比缩放(双线性, 中心采样)
void scaleBgraToRgba(const uint8_t* src, int sw, int sh, int dw, int dh,
                     std::vector<uint8_t>& dst) {
    dst.resize((size_t)dw * dh * 4);
    for (int y = 0; y < dh; y++) {
        float fy = (float)(y + 0.5f) * (float)sh / (float)dh;
        int y0 = (int)fy;
        if (y0 >= sh) y0 = sh - 1;
        int y1 = std::min(y0 + 1, sh - 1);
        float ty = fy - (float)y0;
        for (int x = 0; x < dw; x++) {
            float fx = (float)(x + 0.5f) * (float)sw / (float)dw;
            int x0 = (int)fx;
            if (x0 >= sw) x0 = sw - 1;
            int x1 = std::min(x0 + 1, sw - 1);
            float tx = fx - (float)x0;
            const uint8_t* p00 = src + ((size_t)y0 * sw + x0) * 4;
            const uint8_t* p10 = src + ((size_t)y0 * sw + x1) * 4;
            const uint8_t* p01 = src + ((size_t)y1 * sw + x0) * 4;
            const uint8_t* p11 = src + ((size_t)y1 * sw + x1) * 4;
            uint8_t* o = dst.data() + (size_t)y * dw * 4 + (size_t)x * 4;
            for (int c = 0; c < 3; c++) {
                int sc = (c == 0) ? 2 : (c == 2) ? 0 : 1;   // 输出R←源B, G←G, B←R
                float top = p00[sc] * (1.f - tx) + p10[sc] * tx;
                float bot = p01[sc] * (1.f - tx) + p11[sc] * tx;
                o[c] = (uint8_t)(top * (1.f - ty) + bot * ty + 0.5f);
            }
            o[3] = 255;   // 缩略图统一不透明(JPEG)
        }
    }
}

// ── #13708-2 缩略图完全异步 (风主令: 更新缩略图应该完全异步执行):
//    主线程: 签发(CopyResource µs级) + 逐帧非阻塞轮询 Map(DO_NOT_WAIT,
//    GPU 深队列等待摊到帧间, 永不阻塞); Map 完成后像素移交 worker 线程
//    做裁剪/缩放/编码/落盘/Shell失效 — 旧同步回读 Map 阻塞等待
//    = 拖动结束卡死十几秒的根源 ──
struct ThumbRead {                    // 主线程未完成回读 (单飞)
    ID3D11Texture2D* stg = nullptr;
    int w = 0, h = 0;
    int cx = 0, cy = 0, cw = 0, ch = 0;
    bool full = true;
    std::string path;
    double t0 = 0.0;
};
static ThumbRead s_thumbRead;

// (#2797) 采集未完成 = 防抖 pending 或回读挂起(stg 已签发未 Map 完成)。
// 旧语义只看 s_pendingThumb: 3s 门控消费后主循环保活条件(休眠门/
// frameContentChanged)随即失效 → 静止画面 doRender=false → pollThumbReadback
// 无人调用 → 回读永不完成 = 特效落盘后系统缩略图完全不更新(87eeca22b
// 同步回读异步化后的回归)。s_thumbRead 仅主线程读写(签发/轮询/本查询
// 调用方 main_dx11 主循环均同线程), 无竞态。
bool isThumbnailCapturePending() {
    return s_pendingThumb.load() || s_thumbRead.stg != nullptr;
}
static std::vector<uint8_t> s_thumbFb;   // 主线程 Map 输出 (移交 worker)
struct ThumbWork {                    // worker CPU 重活作业
    std::vector<uint8_t> px;          // BGRA 全帧
    int w = 0, h = 0;
    int cx = 0, cy = 0, cw = 0, ch = 0;
    bool full = true;
    std::string path;
};
static std::mutex s_thumbJobMtx;
static ThumbWork s_thumbJob;          // 待处理 (单飞)
static std::atomic<bool> s_thumbJobBusy{false};
static std::string s_thumbRetry;      // 忙期间的新请求 (worker空闲后重发)

// #3115: 命名常驻 worker（旧版 for(++) + detach = 无主线程，退出期访问已析构
// 静态 s_thumbJob/互斥 = use-after-free）；停旗由退出屏障置位。
static fcc::threads::LoopThread s_thumbWorker;

static void thumbWorkerLoop(fcc::threads::LoopThread& self) {
    for (;;) {
        ThumbWork job;
        {
            std::unique_lock<std::mutex> lk(s_thumbJobMtx);
            self.wait(lk, [] { return !s_thumbJob.px.empty(); });
            if (self.stopped()) return;   // 退出：不再处理缩略图作业
            job = std::move(s_thumbJob);
            s_thumbJob = ThumbWork{};
        }
        const uint8_t* px = job.px.data();
        int cw = job.w, ch = job.h;
        std::vector<uint8_t> crop;
        if (!job.full && job.cw > 0 && job.ch > 0) {   // 图片区裁剪
            cropBGRA(job.px.data(), job.w, job.cx, job.cy, job.cw, job.ch, crop);
            px = crop.data();
            cw = job.cw; ch = job.ch;
        }
        const int MAXDIM = 256;
        int dw = cw, dh = ch;
        if (cw > MAXDIM || ch > MAXDIM) {
            double k = (double)MAXDIM / (double)std::max(cw, ch);
            dw = std::max(1, (int)((double)cw * k + 0.5));
            dh = std::max(1, (int)((double)ch * k + 0.5));
        }
        std::vector<uint8_t> out;
        scaleBgraToRgba(px, cw, ch, dw, dh, out);
        if (thumbgen::writeThumbCache(job.path, out.data(), dw, dh))
            pluginsDropThumbnailCache(job.path);   // 线程安全队列 (预览条重取)
        else
            thumbFallback(job.path);
        s_thumbJobBusy.store(false);
        // (refine3#2) s_thumbRetry 与主线程 issueThumbnailCapture 的写入构成
        // 跨线程 std::string 并发读写(UB) → 两侧并入 s_thumbMtx: 空判/取走/回填同锁
        bool relaunch = false;
        {
            std::lock_guard<std::mutex> lk(s_thumbMtx);
            if (!s_thumbRetry.empty()) {   // 忙期间的新请求: 重新排队走主线程签发链
                s_thumbPath = std::move(s_thumbRetry);
                relaunch = true;
            }
        }
        if (relaunch) {
            s_pendingThumb.store(true);   // main_dx11 醒着条件 → 下一帧消费
            wake::notify();               // worker线程置位 → 休眠门即时醒
        }
    }
}

// 主线程逐帧轮询 (tickRecording): GPU 拷贝完成则移交 worker
// (#2797 风主令: 最后一次更新落实不被跳过) 未落实路径(丢帧/超时)重排:
// path 回填单槽(新冲老) + pending=true → 下轮门控(距上次实际采集 ≥1s)再执行
static void requeueThumbUpdate(const std::string& path) {
    if (path.empty()) return;
    {
        std::lock_guard<std::mutex> lk(s_thumbMtx);
        s_thumbPath = path;
    }
    s_pendingThumb.store(true);
    wake::notify();   // 序14/16: 防抖重排须醒着消费(#13683)
}

// 序16: 缩略图采集域唤醒源注册（防抖期/回读挂起须醒着，#13683）— 状态归本模块。
void captureRegisterWakeSources() {
    wake::add("capture.thumbnail(#13683)", wake::kCatThumb, wake::kAll,
              [](const wake::FrameCtx&) { return isThumbnailCapturePending(); });
}

static void pollThumbReadback() {
    if (!s_thumbRead.stg) return;
    s_thumbFb.resize((size_t)s_thumbRead.w * s_thumbRead.h * 4);
    bool done = dx11TryFinishReadbackAsync(s_thumbRead.stg, s_thumbFb.data(),
                                           s_thumbRead.w, s_thumbRead.h);
    if (!done) {
        // (#2797) Map(DO_NOT_WAIT) 未就绪: 保留同一 staging 下帧再试。
        // 签发时已 Flush, 该 CopyResource 是引用此 staging 的唯一命令,
        // GPU 执行完 Map 即成功。旧实现每帧重签发 CopyResource(同一静态
        // staging) → 新 pending 命令恒引用 staging → Map 永远
        // WAS_STILL_DRAWING → 3s 超时删缓存不重建(缩略图"不稳定/被删
        // 没重建"根源)。TryFinish 失败不 Release(引用仍由 s_thumbRead
        // 持有, 无泄漏)。
        if (platformGetTime() - s_thumbRead.t0 >= 3.0) {
            static int s_thumbTimeouts = 0;   // 连续超时上限(防设备异常死循环)
            s_thumbRead.stg->Release();   // 超时兜底: 归还 Begin 的引用
            std::string p = s_thumbRead.path;
            thumbFallback(s_thumbRead.path);
            s_thumbRead = ThumbRead{};
            if (s_thumbTimeouts++ < 3)
                requeueThumbUpdate(p);   // 本次未落实 → 重排再试
        }
        return;   // 未超时: 下帧继续 Map 同一 staging
    }
    s_thumbRead.stg = nullptr;   // Map 成功: TryFinish 内已 Release
    // 完成: worker 忙则丢本帧 — 但(#2797)重排保证最后一次更新落实
    if (s_thumbJobBusy.load()) {
        std::string p = s_thumbRead.path;
        s_thumbRead = ThumbRead{};
        requeueThumbUpdate(p);
        return;
    }
    ThumbWork jb;
    jb.px = std::move(s_thumbFb);
    jb.w = s_thumbRead.w; jb.h = s_thumbRead.h;
    jb.cx = s_thumbRead.cx; jb.cy = s_thumbRead.cy;
    jb.cw = s_thumbRead.cw; jb.ch = s_thumbRead.ch;
    jb.full = s_thumbRead.full;
    jb.path = s_thumbRead.path;
    s_thumbRead = ThumbRead{};
    s_thumbJobBusy.store(true);
    s_thumbWorker.start("capture/thumb", thumbWorkerLoop);   // #3115: 幂等启动（命名生命周期）
    {
        std::lock_guard<std::mutex> lk(s_thumbJobMtx);
        s_thumbJob = std::move(jb);
    }
    s_thumbWorker.notify();   // #3115: 唤醒 LoopThread（原 s_thumbJobCv 已删）
}

static void issueThumbnailCapture() {  // 主线程, Present 前完整帧时点
    std::string path;
    {
        std::lock_guard<std::mutex> lk(s_thumbMtx);
        path = s_thumbPath;
        s_thumbPath.clear();
    }
    if (path.empty()) return;

    // (#15378风主令) 加密fcc: GPU帧含解锁后解密内容, 禁止采集写缩略图缓存
    // (预览图/系统缩略图恒=占位图或排除加密层的CPU合成); 删缓存+touch →
    // Explorer失效重取, 预览条重入队 → thumbWorker CPU链重建并落盘
    if (thumbguard::fccEncKind(path) != 0) {
        dbgPrint("[capture] (#15378) 加密fcc跳过GPU采集, CPU链重建缩略图: %s\n",
                 path.c_str());
        thumbFallbackDropDisk(path);
        return;
    }

    auto& v = g_viewer;
    std::string cur = v.currentSource, want = path;
    for (char& c : cur) if (c == '\\') c = '/';
    for (char& c : want) if (c == '\\') c = '/';
    // (#2830) forced=保存成功钩子: 编辑器激活时画布显示的就是刚保存的文档,
    // FB即所见 → 允许采集(绕过#2797"非看图状态不采集"); 非forced保持原语义
    const bool forced = s_thumbForce.exchange(false);
    const bool viewingThis =
        !v.isVideo && v.dimsLoaded &&
        (forced ? (editor::isEditorActive() || cur == want)
                : (cur == want && !editor::isEditorActive()));
    if (!viewingThis) {
        thumbFallback(path);
        return;
    }
    int w = g_dx11.width, h = g_dx11.height;
    if (w <= 0 || h <= 0) {
        thumbFallback(path);
        return;
    }
    if (s_thumbJobBusy.load() || s_thumbRead.stg) {  // 单飞: 忙 → 记录重发
        {   // (refine3#2) 与 worker 侧取走共锁(跨线程 string 写入)
            std::lock_guard<std::mutex> lk(s_thumbMtx);
            s_thumbRetry = path;
        }
        return;
    }
    int ax = 0, ay = 0, aw = 0, ah = 0;
    const bool full = !imageArea(ax, ay, aw, ah);
    int sw = w, sh = h;
    ID3D11Texture2D* stg = dx11BeginReadbackAsync(&sw, &sh);
    if (!stg) {
        thumbFallback(path);
        return;
    }
    s_thumbRead.stg = stg;
    s_thumbRead.w = sw; s_thumbRead.h = sh;
    s_thumbRead.cx = ax; s_thumbRead.cy = ay;
    s_thumbRead.cw = full ? 0 : aw; s_thumbRead.ch = full ? 0 : ah;
    s_thumbRead.full = full;
    s_thumbRead.path = path;
    s_thumbRead.t0 = platformGetTime();
    // 数据就绪在下帧 pollThumbReadback 非阻塞轮询取走 (GPU 等待摊到帧间)
}

// FS全屏粒子层 alpha 合成(#10886): dst(BGRA内存序, 非预乘) ← fs(RGBA内存序,
// 预乘)。通道序: fs[R,G,B,A] vs dst[B,G,R,A], R/B交换。
// 半透明粒子按本色(un-premultiply, RGB/a)显示, 黑边区与图片内容区统一 —
// 标准over会把预乘暗值(本色×a)混背景, 粒子跨图片边界亮暗突变且淡出期
// 显暗黑(风主#10886: 花瓣贴图无黑色)。a<32 极淡像素跳过(视觉不可见,
// 直出预乘暗值会呈黑点)。alpha: outA=max(fsA,dstA)。尺寸须一致(全FB域)。
void blendFsOver(uint8_t* dstBgra, const uint8_t* fsPremul, size_t n) {
    for (size_t i = 0; i < n; i++) {
        const uint8_t* fs = fsPremul + i * 4;
        uint8_t* d = dstBgra + i * 4;
        int a = fs[3];
        if (a >= 255) {
            d[0] = fs[2];  // B ← fs.B
            d[1] = fs[1];  // G ← fs.G
            d[2] = fs[0];  // R ← fs.R
            d[3] = 255;
        } else if (a >= 32) {
            d[0] = (uint8_t)std::min(255, fs[2] * 255 / a);
            d[1] = (uint8_t)std::min(255, fs[1] * 255 / a);
            d[2] = (uint8_t)std::min(255, fs[0] * 255 / a);
            d[3] = (uint8_t)std::max(a, (int)d[3]);
        }
    }
}

static void doScreenshot() {  // 执行体: Present 前完整帧时点(主线程)
    FileWriteGuard guard;
    int w = g_dx11.width, h = g_dx11.height;

    // #16988: 包含桌面 → GDI BitBlt屏幕合成(桌面+其他应用+fcc); 否则FB回读
    int srcW, srcH, originX = 0, originY = 0;
    const uint8_t* srcPx;
    if (g_config.captureIncludeDesktop) {
        if (!screenCaptureBGRA(s_buf, srcW, srcH)) {
            dbgPrint("[capture] 截图: BitBlt屏幕捕获失败\n");
            toast(std::string(_("截屏失败")));
            return;
        }
        originX = GetSystemMetrics(SM_XVIRTUALSCREEN);
        originY = GetSystemMetrics(SM_YVIRTUALSCREEN);
        srcPx = s_buf.data();
    } else {
        if (w <= 0 || h <= 0) {
            dbgPrint("[capture] 截图: FB 尺寸无效 %dx%d\n", w, h);
            toast(std::string(_("截屏失败")));
            return;
        }
        s_buf.resize((size_t)w * h * 4);
        bool got = g_config.captureIncludeUI
                       ? dx11ReadbackUI(s_buf.data(), w, h)      // 含UI
                       : dx11ReadbackFresh(s_buf.data(), w, h);  // 仅渲染FB
        if (!got) {
            dbgPrint("[capture] 截图: 回读失败/弃帧\n");
            toast(std::string(_("截屏失败")));
            return;
        }
        srcW = w; srcH = h;
        srcPx = s_buf.data();
        // #10886: 勾"全屏"时连同全屏粒子层(FS独立RT, 预乘RGBA) alpha 合成。
        if (g_config.captureFullscreen) {
            std::vector<uint8_t> fs;
            int fw = 0, fh = 0;
            if (fccFsFrameLatest(fs, fw, fh, -1, -1, 0, 0) && fw == w && fh == h)
                blendFsOver(s_buf.data(), fs.data(), (size_t)w * h);
        }
    }

    // 裁剪图片区域(全屏=整个源; 无图回退全屏) → 交换只处理裁剪区
    const uint8_t* px = srcPx;
    int cw = srcW, ch = srcH;
    int ax, ay, aw, ah;
    if (!g_config.captureFullscreen && imageArea(ax, ay, aw, ah)) {
        // #16987: 包含UI时扩展裁剪区域覆盖所有可见ImGui窗口
        if (g_config.captureIncludeUI) expandRectToUI(ax, ay, aw, ah);
        // BitBlt路径: 屏幕坐标→虚拟桌面缓冲坐标(减原点偏移)
        int cx = ax - originX, cy = ay - originY;
        if (cx < 0) { aw += cx; cx = 0; }
        if (cy < 0) { ah += cy; cy = 0; }
        if (cx + aw > srcW) aw = srcW - cx;
        if (cy + ah > srcH) ah = srcH - cy;
        if (aw >= 2 && ah >= 2) {
            cropBGRA(srcPx, srcW, cx, cy, aw, ah, s_crop);
            px = s_crop.data();
            cw = aw;
            ch = ah;
        }
    }
    swapBGRAtoRGBA(const_cast<uint8_t*>(px), (size_t)cw * ch);

    fs::path out = uniquePath(saveDir(), currentStem(), ".png");
    FILE* fp = fcc::wfopen(out.wstring().c_str(), L"wb");  // 宽路径(中文目录)
    if (!fp) {
        dbgPrint("[capture] 截图: 无法创建 %s\n", out.string().c_str());
        toast(std::string(_("截屏失败")));
        return;
    }
    bool ok = stbi_write_png_to_func(stbiWriteCb, fp, cw, ch, 4, px, cw * 4) != 0;
    fclose(fp);
    if (!ok) {
        fs::remove(out);  // stb 失败可能留下半截文件
        dbgPrint("[capture] 截图: 编码失败 %s\n", out.string().c_str());
        toast(std::string(_("截屏失败")));
        return;
    }
    s_lastShotPathUtf8 = fcc::wideToUtf8(out.wstring());
    dbgPrint("[capture] 截图已保存 %dx%d -> %s\n", cw, ch, out.string().c_str());
    // (#2893) 文件名动态 → 稳定身份键「截屏已保存」
    toast(std::string(_("截屏已保存")) + " -> " +
          fcc::wideToUtf8(out.filename().wstring()), "截屏已保存");
}

// ── 录屏状态机 ──
bool isRecording() { return s_recording; }
bool isStopping() { return s_stopping; }

double recordingElapsedSec() {
    return s_recording ? platformGetTime() - s_t0 : 0.0;
}

long long recordingFrames() {
    if (!s_api || !s_session) return 0;
    long long n = (long long)s_api->session_stats(s_session, FCC_VSTAT_ENCODED);
    return n < 0 ? 0 : n;
}

void startRecording() {
    if (s_recording || s_stopping) return;
    const FccVideoEncApi* a = api();
    if (!a) {
        dbgPrint("[capture] 录屏: 插件不可用\n");
        toast(std::string(_("视频编码插件不可用")));
        return;
    }
    // 0=H.264 1=HEVC 2=AV1→WebM(#2978); 非法值归 H.264
    int codec = g_config.videoRecCodec == 1 ? FCC_VCODEC_HEVC
                : (g_config.videoRecCodec == 2 ? FCC_VCODEC_AV1
                                               : FCC_VCODEC_H264);
    // 编码可用性 gate: 硬件 MFT 优先; H264 硬件为空时插件层已含系统软编回退
    // (2026-11-01 风主令·事务#2544 放宽 #2304 "仅硬件编码": 国产卡无 MFT 注册
    // 机器录制仍可用, CPU 编码帧率受 CPU 限制; HEVC/AV1 无系统软编仍仅硬件)
    if (!a->hw_available(codec)) {
        dbgPrint("[capture] 录屏: 无可用编码器(codec=%d)\n", codec);
        toast(std::string(_("未检测到硬件编码器")));
        return;
    }
    int w = g_dx11.width, h = g_dx11.height;
    if (w < 16 || h < 16) {
        dbgPrint("[capture] 录屏: FB 尺寸无效 %dx%d\n", w, h);
        toast(std::string(_("录屏保存失败")));
        return;
    }
    // 锁定 = 开始时图片区域尺寸(此后缩放改变裁剪尺寸→插件缩放回此基准, #10869);
    // 全屏=整个FB; 无图回退全屏 FB。#16999: 包含UI时按扩展区域(图片+UI面板)计算锁定分辨率
    int ax0, ay0, aw0, ah0;
    if (!g_config.captureFullscreen && imageArea(ax0, ay0, aw0, ah0)) {
        if (g_config.captureIncludeUI) expandRectToUI(ax0, ay0, aw0, ah0);
        s_lockedW = aw0;
        s_lockedH = ah0;
    } else { s_lockedW = w; s_lockedH = h; }
    int ow = 0, oh = 0;
    presetOut(ow, oh);
    s_outW = ow;
    s_outH = oh;   // #10886 GPU直通输出尺寸(NV12纹理)

    // 容器按 codec: AV1 → .webm(#2978), 其余 .mp4
    fs::path out = uniquePath(saveDir(), currentStem() + "_rec",
                              codec == FCC_VCODEC_AV1 ? ".webm" : ".mp4");
    s_outPathUtf8 = fcc::wideToUtf8(out.wstring());  // 供日志/toast(窄字符)

    FccVideoEncConfig cfg = {};
    cfg.structSize = sizeof(cfg);
    cfg.codec = codec;
    cfg.srcW = s_lockedW;
    cfg.srcH = s_lockedH;
    cfg.outW = ow;
    cfg.outH = oh;
    s_fps = std::clamp(g_config.videoRecFps, 1, 240);
    cfg.fps = s_fps;
    cfg.quality = std::clamp(g_config.videoRecQuality, 1, 100);
    cfg.bitrateKbps = 0;   // 由质量推导(插件内 bpp 对数映射)
    cfg.gopFrames = 0;     // 2 秒 GOP
    cfg.audioEnabled = g_config.videoRecAudio ? 1 : 0;
    cfg.audioSampleRate = 0;  // 设备混音采样率(插件查询)
    cfg.audioChannels = 2;
    cfg.audioBitrateKbps = std::clamp(g_config.videoRecAudioBitrate, 32, 320);
    if (s_outPathUtf8.size() >= sizeof(cfg.outputPath)) {
        dbgPrint("[capture] 录屏: 路径过长(%zu)\n", s_outPathUtf8.size());
        toast(std::string(_("保存路径过长")));
        return;
    }
    strncpy_s(cfg.outputPath, sizeof(cfg.outputPath), s_outPathUtf8.c_str(), _TRUNCATE);

    s_buf.resize((size_t)w * h * 4);
    s_session = a->session_create(&cfg);  // 主线程(已初始化 STA COM)
    if (!s_session) {
        const char* e = a->session_error(nullptr);
        dbgPrint("[capture] 录屏: 会话创建失败 %s\n", e ? e : "?");
        toast(std::string(_("录屏保存失败")));
        return;
    }
    s_t0 = platformGetTime();
    s_gridN = 0;
    s_maxDur = std::clamp(g_config.videoRecMaxDuration, 5, 600);
    s_recording = true;
    dbgPrint("[capture] 录屏开始 锁定%dx%d→输出%dx%d@%d codec=%d ui=%d audio=%d max=%ds\n",
             s_lockedW, s_lockedH, ow, oh, s_fps, codec,
             g_config.captureIncludeUI ? 1 : 0, cfg.audioEnabled, s_maxDur);
    toast(std::string(_("录屏已开始")));
}

void tickRecording() {
    // 待截图请求消费(与录屏帧采集同一 Present 前完整帧时点, #10881)
    if (s_pendingShot.exchange(false)) doScreenshot();
    // (#13677) 缩略图采集 (与录屏帧采集同一 Present 前完整帧时点, #10881)
    // (#2797 风主令) 节流+尾随: 距上次实际采集 ≥1s → 立即执行; <1s 内的
    // 请求跳过但记录之(s_thumbPath 单槽, 新冲老), 到期(1s)执行记录的最后
    // 一次 — 首改即时反馈, 每 1 秒最多一次, 尾随更新必落实不跳过。
    if (s_pendingThumb.load() &&
        platformGetTime() - s_thumbLastUpdate.load() >= 1.0) {
        s_pendingThumb.store(false);
        s_thumbLastUpdate.store(platformGetTime());
        issueThumbnailCapture();   // #13708-2 完全异步 (主线程仅 CopyResource)
    }
    pollThumbReadback();   // #13708-2 未完成回读逐帧非阻塞轮询 (零等待)
    // #10886: 全屏录屏期间每帧驱动 FS 层回读(下一帧 FS pass 产出, 稳态新鲜)
    if (s_recording && g_config.captureFullscreen) captureRequestFsFrame();
    if (!s_recording || !s_session || !s_api) return;
    const FccVideoEncApi* a = s_api;
    double now = platformGetTime();

    // 帧率网格(不用墙钟对齐抖动; 到点采集)
    if (now >= s_t0 + (s_gridN + 1) / (double)s_fps || s_gridN == 0) {
        int w = g_dx11.width, h = g_dx11.height;
        if (w >= 16 && h >= 16) {
            // ── #10886 GPU直通: 主帧+FS层GPU合成NV12纹理直投硬件编码器
            // (零CPU回读; 全屏/图片区统一, 裁剪/信箱缩放GPU完成)。
            // #10886多GPU: 编码器在另一GPU(encoder_cross_adapter=1)时跳过
            // 直投(跨adapter无法零拷贝共享NV12), 走下方CPU回读路径──
            // 插件MFT系统内存输入, 硬件编码照常在该GPU执行
            bool cross = a->encoder_cross_adapter &&
                         a->encoder_cross_adapter(s_session) == 1;
            if (a->version >= 2 && a->submit_video_texture && s_outW > 0 &&
                !cross && !g_config.captureIncludeDesktop) {
                int sx = 0, sy = 0, sw = w, sh = h;
                if (!g_config.captureFullscreen) {
                    int ax, ay, aw, ah;
                    if (imageArea(ax, ay, aw, ah)) {
                        sx = ax; sy = ay; sw = aw; sh = ah;
                        // #16987: 包含UI时扩展裁剪区域覆盖所有可见ImGui窗口
                        if (g_config.captureIncludeUI) {
                            expandRectToUI(sx, sy, sw, sh);
                            if (sx < 0) { sw += sx; sx = 0; }
                            if (sy < 0) { sh += sy; sy = 0; }
                            if (sx + sw > w) sw = w - sx;
                            if (sy + sh > h) sh = h - sy;
                        }
                    }
                }
                void* tex = nullptr;
                int sub = 0;
                if (captureComposeNV12GPU(s_outW, s_outH, sx, sy, sw, sh,
                                          g_config.captureIncludeUI != 0,
                                          &tex, &sub)) {
                    int32_t okTex = a->submit_video_texture(
                        s_session, tex, sub, s_outW, s_outH, now - s_t0);
                    if (ID3D11Texture2D* t = (ID3D11Texture2D*)tex)
                        t->Release();
                    if (okTex != 1) {
                        dbgPrint("[capture] GPU直通submit失败, 停止录制\n");
                        // (#2893) 类别稳定身份键(与录屏保存失败同类)
                        toast(std::string(_("录屏保存失败")) + ": GPU",
                              "录屏保存失败");
                        stopRecording();
                    }
                } else {
                    dbgPrint("[capture] GPU合成管线不可用, 停止录制\n");
                    toast(std::string(_("录屏保存失败")) + ": GPU pipeline",
                          "录屏保存失败");
                    stopRecording();
                }
                s_gridN++;
                // 最大时长检查共用下方逻辑
                if (now - s_t0 >= s_maxDur) {
                    s_autoStopToastPending = true;
                    toast(std::string(_("已达到最大录制时长")));
                    stopRecording();
                }
                return;
            }
            // ── CPU回读路径(插件v1/GPU管线未就绪/包含桌面) ──
            int srcW = 0, srcH = 0, originX = 0, originY = 0;
            bool ok = false;
            if (g_config.captureIncludeDesktop) {
                // #16988: GDI BitBlt屏幕合成(桌面+其他应用+fcc)
                ok = screenCaptureBGRA(s_buf, srcW, srcH);
                if (ok) {
                    originX = GetSystemMetrics(SM_XVIRTUALSCREEN);
                    originY = GetSystemMetrics(SM_YVIRTUALSCREEN);
                }
            } else {
                if (w > 0 && h > 0) {
                    s_buf.resize((size_t)w * h * 4);
                    ok = g_config.captureIncludeUI
                            ? dx11ReadbackUI(s_buf.data(), w, h)      // 含UI(#10865)
                            : dx11ReadbackFresh(s_buf.data(), w, h);  // 仅渲染FB
                    if (ok) {
                        srcW = w; srcH = h;
                        // #10886: 全屏录屏连同全屏粒子层(FS独立RT) alpha 合成(裁剪前)
                        if (g_config.captureFullscreen) {
                            std::vector<uint8_t> fs;
                            int fw = 0, fh = 0;
                            if (fccFsFrameLatest(fs, fw, fh, -1, -1, 0, 0) && fw == w &&
                                fh == h)
                                blendFsOver(s_buf.data(), fs.data(), (size_t)w * h);
                        }
                    }
                }
            }
            if (ok) {
                // 裁剪图片区域提交(风主指示: 录图片区域非全屏); 区域随缩放变化,
                // 尺寸≠锁定值时插件回缩放到开始基准(#10869); 全屏=整个源
                const uint8_t* px = s_buf.data();
                int cw = srcW, ch = srcH;
                int ax, ay, aw, ah;
                if (!g_config.captureFullscreen && imageArea(ax, ay, aw, ah)) {
                    // #16987: 包含UI时扩展裁剪区域覆盖所有可见ImGui窗口
                    if (g_config.captureIncludeUI) expandRectToUI(ax, ay, aw, ah);
                    // BitBlt路径: 屏幕坐标→虚拟桌面缓冲坐标(减原点偏移)
                    int cx = ax - originX, cy = ay - originY;
                    if (cx < 0) { aw += cx; cx = 0; }
                    if (cy < 0) { ah += cy; cy = 0; }
                    if (cx + aw > srcW) aw = srcW - cx;
                    if (cy + ah > srcH) ah = srcH - cy;
                    if (aw >= 2 && ah >= 2) {
                        cropBGRA(s_buf.data(), srcW, cx, cy, aw, ah, s_crop);
                        px = s_crop.data();
                        cw = aw;
                        ch = ah;
                    }
                }
                a->submit_video_frame(s_session, px, cw, ch, now - s_t0);  // BGRA直投
            }
        }
        s_gridN++;
    }

    // #10865: 最大时长自动停止(防忘记按结束)
    if (now - s_t0 >= s_maxDur) {
        s_autoStopToastPending = true;
        toast(std::string(_("已达到最大录制时长")));
        stopRecording();
    }
}

void stopRecording() {
    if (!s_recording && !s_session) return;
    s_recording = false;  // 停止 tick 提交
    const FccVideoEncApi* a = s_api;
    void* handle = s_session;  // 句柄移交收尾线程(全局先置空防二次停止)
    s_session = nullptr;
    if (!a || !handle) return;

    // stop_session 阻塞(排空+封装~秒级) → 后台线程, 完成后主线程 toast
    s_stopping = true;
    std::string pathUtf8 = s_outPathUtf8;
    fcc::threads::spawn("plugin/videoenc-finalize", [a, handle, pathUtf8] {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);  // MF 对象要求(实测)
        bool ok = a->stop_session(handle) == 1;
        const char* err = a->session_error(handle);
        {
            std::lock_guard<std::mutex> lk(s_resMtx);
            s_resReady = true;
            s_resOk = ok;
            s_resErr = (ok || !err) ? "" : err;
            s_resPath = pathUtf8;
        }
        a->session_destroy(handle);
        CoUninitialize();
    });   // #3115: 命名注册（videoenc 插件DLL调用线程，卸载前必须回收）
}

void tickPoll() {
    std::lock_guard<std::mutex> lk(s_resMtx);
    if (!s_resReady) return;
    s_resReady = false;
    s_stopping = false;
    if (s_resOk) {
        std::string name = fs::path(fcc::utf8ToWide(s_resPath)).filename().string();
        dbgPrint("[capture] 录屏已保存 -> %s\n", s_resPath.c_str());
        // (#2893) 文件名动态 → 稳定身份键「录屏已保存」
        if (!s_autoStopToastPending)
            toast(std::string(_("录屏已保存")) + " -> " + name, "录屏已保存");
        else toast(std::string(_("录屏已保存")) + " -> " + name + " (" +
                   std::string(_("已达到最大录制时长")) + ")", "录屏已保存");
    } else {
        dbgPrint("[capture] 录屏失败: %s\n", s_resErr.c_str());
        // (#2893) 错误详情动态 → 稳定身份键「录屏保存失败」
        toast(std::string(_("录屏保存失败")) + ": " + s_resErr, "录屏保存失败");
    }
    s_autoStopToastPending = false;
}

void toggleRecording() {
    if (s_recording) stopRecording();
    else startRecording();
}

void shutdownIfRecording() {
    if (!s_recording && !s_session) return;
    // 进程退出: 同步收尾(避免半截文件), 不再走后台线程
    s_recording = false;
    if (s_api && s_session) {
        bool ok = s_api->stop_session(s_session) == 1;
        dbgPrint("[capture] 退出收尾录制 ok=%d %s\n", ok ? 1 : 0,
                 s_outPathUtf8.c_str());
        s_api->session_destroy(s_session);
        s_session = nullptr;
    }
    s_stopping = false;
}

}  // namespace capture
