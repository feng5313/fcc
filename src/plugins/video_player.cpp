// ============================================================================
// fcc VideoPlayer — Plugin DLL implementation (compiled into fcc_mpv_plugin.dll)
// Supports both DX11 (SW rendering) and OpenGL (FBO rendering) backends.
// ============================================================================
#include "crt_safe.h"
#include "video_player.h"
#include "wake_registry.h"   // 序14: 跨线程等待改唤醒事件(core/MIDI/swLatch)
#include "midi_parser.h"
#include "../log.h"
#include "../worker_pool.h"   // #3115 命名线程生命周期（DLL 内注册表/池，shutdown 前回收）
#include "../cpu_idle.h"
#include "../text_encoding.h"  // textSystemACP

// DLL 内日志 (直接写 stderr, 不受主程序 g_debugEnabled 影响)
extern void pluginLog(const char* fmt, ...);
// #9707: 看门狗心跳桥(mpv_plugin_impl 提供; 老宿主-1安全)
int fccWatchdogRegister(const char* name, const char* entry, unsigned timeoutMs);
void fccWatchdogBeat(int slot);
void fccWatchdogUnregister(int slot);
void fccWatchdogSetTimeout(int slot, unsigned ms);

#include <cstdio>
#include <cstring>
#include <cmath>
#include <chrono>
#include <algorithm>
#include <mutex>
#include <atomic>
#include <memory>
#include <set>
#include <string>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <mmsystem.h>
#include <mmdeviceapi.h>
#include <shlobj.h>                // (#3452) SHGetFolderPathA — mpv着色器缓存目录
#include <GL/gl.h>
static PROC(APIENTRY* p_wglGetProcAddress)(LPCSTR) = nullptr;

#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "avrt.lib")
#pragma comment(lib, "psapi.lib")
#pragma comment(lib, "winmm.lib")
#pragma comment(lib, "dxgi.lib")   // (#2512) vpIsSoftwareAdapter 适配器枚举
#include <avrt.h>
#include <psapi.h>
#include <dxgi.h>                  // (#2512) 软件适配器判定(无GPU虚拟机)
#include <d3d11.h>                 // (#2573) AV1硬解能力探测(ID3D11VideoDevice)
#include "video_gpu_dx11.h"
void fccPluginGetDx11Device(void** device, void** context);
bool fccPluginGpuInitLockAcquire(int timeoutMs);  // mpv_plugin_impl: 宿主v36锁桥
void fccPluginGpuInitLockRelease();
bool fccPluginGlWindowPhaseWait(int timeoutMs);    // mpv_plugin_impl: 宿主v36阶段门
void fccPluginGlStormBegin();                      // mpv_plugin_impl: 宿主v36风暴标记
void fccPluginGlStormEnd();
void* fccPluginGetMainHwnd();                      // mpv_plugin_impl: 宿主v45主窗HWND桥
void fccPluginGetVideoRect(float* x, float* y, float* w, float* h);  // 宿主视频矩形桥
bool fccPluginGetViewerSize(int* w, int* h);       // 宿主viewer逻辑视口尺寸桥

struct mpv_handle;   // (#2512) 全局前向(mpv/client.h 在文件后方 include, 不完全类型即可)

namespace {

// (#2512) 软件适配器判定(进程内一次枚举缓存) — 全部适配器均为软件
// (Microsoft Basic Render Driver/WARP, 即无GPU虚拟机)时 true。与宿主
// dx11IsBasicRenderDriver 同义; 插件DLL不链接宿主符号, 此处独立实现。
static bool vpIsSoftwareAdapter() {
    static const bool s_soft = [] {
        bool sawHardware = false;
        IDXGIFactory1* f = nullptr;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&f)))) return false;
        IDXGIAdapter1* a = nullptr;
        for (UINT i = 0; !sawHardware &&
                        f->EnumAdapters1(i, &a) != DXGI_ERROR_NOT_FOUND; i++) {
            DXGI_ADAPTER_DESC1 d = {};
            a->GetDesc1(&d);
            a->Release();
            // 软件: Microsoft Basic Render Driver / WARP (vendor 0x1414);
            // 其余(含 iGPU)视为硬件。
            if (!(d.VendorId == 0x1414 && d.DeviceId == 0x008C) &&
                wcsstr(d.Description, L"Basic Render Driver") == nullptr &&
                wcsstr(d.Description, L"WARP") == nullptr)
                sawHardware = true;
        }
        f->Release();
        return !sawHardware;
    }();
    return s_soft;
}

// (#2550) Intel 核显判定(进程内一次枚举缓存) — 与 vpIsSoftwareAdapter 同款
// 枚举。Intel 核显 GL 视频像素通路实测极慢(UHD630 4K: render 42-87ms/帧
// ≈12-23fps, #2540 实测数据), 且楔死后 mpv_render_context_free 抛异常
// (恢复链脆弱)。检测到 Intel 即直接 SW 渲染(硬解 auto-copy 保住解码性能),
// 零试错零卡顿, 开播即流畅。Arc 独显不在此列(vendor 相同但 DeviceId/
// 命名不同 — 按 Description 含 "Arc" 豁免)。
static bool vpIsIntelGpu() {
    static const bool s_intel = [] {
        IDXGIFactory1* f = nullptr;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&f)))) return false;
        IDXGIAdapter1* a = nullptr;
        bool intel = false;
        for (UINT i = 0;
             !intel && f->EnumAdapters1(i, &a) != DXGI_ERROR_NOT_FOUND; i++) {
            DXGI_ADAPTER_DESC1 d = {};
            a->GetDesc1(&d);
            a->Release();
            if (d.VendorId == 0x8086 &&
                wcsstr(d.Description, L"Arc") == nullptr &&
                wcsstr(d.Description, L"WARP") == nullptr &&
                wcsstr(d.Description, L"Basic Render Driver") == nullptr)
                intel = true;
        }
        f->Release();
        return intel;
    }();
    return s_intel;
}


// (#2608) GL跨卡判定跨进程持久化 — 跨卡机(GL默认卡≠宿主D3D卡)上 lite-GL
// 创建+探测实测 ~0.5s 且结论恒定(interop恒不可用), 每进程每次都付纯浪费。
// 键=系统适配器集(LUID/VID/DID 按LUID排序), 换卡/增删显卡自动失效重探,
// 删缓存文件亦可强制重探。
struct VpGlCcAdapterKey { uint64_t luid; uint32_t vid, did; };

static bool vpGlCcEnumAdapters(std::vector<VpGlCcAdapterKey>& out) {
    out.clear();
    IDXGIFactory1* f = nullptr;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&f)))) return false;
    IDXGIAdapter1* a = nullptr;
    for (UINT i = 0; f->EnumAdapters1(i, &a) != DXGI_ERROR_NOT_FOUND; i++) {
        DXGI_ADAPTER_DESC1 d = {};
        a->GetDesc1(&d);
        a->Release();
        VpGlCcAdapterKey k;
        k.luid = (uint64_t)d.AdapterLuid.LowPart |
                 ((uint64_t)d.AdapterLuid.HighPart << 32);
        k.vid = d.VendorId; k.did = d.DeviceId;
        out.push_back(k);
    }
    f->Release();
    std::sort(out.begin(), out.end(), [](const VpGlCcAdapterKey& x,
                                         const VpGlCcAdapterKey& y) {
        return x.luid != y.luid ? x.luid < y.luid : x.vid != y.vid ? x.vid < y.vid
                                                                   : x.did < y.did;
    });
    return !out.empty();
}

static const char* vpGlCcCachePath() {
    static const std::string s_path = [] {
        const char* la = fcc::envGet("LOCALAPPDATA");
        std::string dir = (la && *la) ? (std::string(la) + "\\fcc") : std::string(".");
        CreateDirectoryA(dir.c_str(), nullptr);  // 已存在无害
        return dir + "\\vp_glcross.cache";
    }();
    return s_path.c_str();
}

// 进程内一次: 适配器集与上次探测一致且判定=跨卡 → true(免探测)
static bool vpGlCcCacheProbeCross() {
    static const bool s_cross = [] {
        FILE* fp = fcc::fileOpen(vpGlCcCachePath(), "rb");
        if (!fp) return false;
        uint32_t magic = 0, cnt = 0; uint8_t verdict = 0;
        bool ok = fread(&magic, 4, 1, fp) == 1 && magic == 0x31434347u /*GCC1*/ &&
                  fread(&cnt, 4, 1, fp) == 1 && cnt > 0 && cnt <= 64;
        std::vector<VpGlCcAdapterKey> key;
        for (uint32_t i = 0; ok && i < cnt; i++) {
            VpGlCcAdapterKey k{};
            ok = fread(&k.luid, 8, 1, fp) == 1 && fread(&k.vid, 4, 1, fp) == 1 &&
                 fread(&k.did, 4, 1, fp) == 1;
            key.push_back(k);
        }
        if (ok) ok = fread(&verdict, 1, 1, fp) == 1 && verdict == 1;
        fclose(fp);
        if (!ok) return false;
        std::vector<VpGlCcAdapterKey> cur;
        if (!vpGlCcEnumAdapters(cur) || cur.size() != key.size()) return false;
        for (size_t i = 0; i < cur.size(); i++)
            if (cur[i].luid != key[i].luid || cur[i].vid != key[i].vid ||
                cur[i].did != key[i].did)
                return false;
        LOGD("[视频] #2608 跨卡判定缓存命中: 本进程免lite-GL探测\n");
        return true;
    }();
    return s_cross;
}

static void vpGlCcCacheSaveCross() {
    std::vector<VpGlCcAdapterKey> key;
    if (!vpGlCcEnumAdapters(key)) return;
    FILE* fp = fcc::fileOpen(vpGlCcCachePath(), "wb");
    if (!fp) return;
    uint32_t magic = 0x31434347u, cnt = (uint32_t)key.size();
    if (fwrite(&magic, 4, 1, fp) == 1 && fwrite(&cnt, 4, 1, fp) == 1)
        for (auto& k : key)
            if (fwrite(&k.luid, 8, 1, fp) != 1 || fwrite(&k.vid, 4, 1, fp) != 1 ||
                fwrite(&k.did, 4, 1, fp) != 1)
                break;
    uint8_t v = 1; fwrite(&v, 1, 1, fp);
    fclose(fp);
}

// (#2512) hwdec 统一写入口 — 软件适配器上硬解(d3d11va/dxva2/cuda)每次
// 加载必失败: mpv 探测失败链实测 +300ms 且伴随多轮 AVHWDeviceContext/
// dxva2_vld 噪声日志; 自动降 hwdec=no(纯软解, 无探测开销)。
// (定义在 mpv 头 include 之后的匿名 namespace 延续块 — 同一实体;
//  mpv_handle 用全局前向声明, 见上方)
static void vpApplyHwdec(struct mpv_handle* mpv, const char* mode);

// (#3742) 缩略图抽取(SW render)缩放路径关闭 zimg, 走 swscale。libmpv v0.41.0-dev 的 zimg
// 封装: 子采样源平面 stride 非 64B 对齐时(如 3916 宽 yuv420p, linesize=3936)经 repack 回调
// 取数, graphengine 水平分块给出的右边界不按色度对齐, 而 mpv 只对齐 x0 → repack.c:887
// 断言弹框冻结渲染线程。仅用于非实时的缩略图实例: 主播放器 SW rc 逐帧缩放依赖 zimg
// 多线程性能, 不可关闭。
static void vpDisableZimgForSwRender(struct mpv_handle* mpv);

// #9640: GL初始化串行守卫 — lite-GL ctx创建/rc_create(GL探测+首绑)与宿主
// 粒子worker窗口创建在NV驱动全局锁上并发互踢(实测CreateWindow 13.7s +
// rc_create与worker MakeContextCurrent永久互卡 + 主线程消息泵12.7s忙碌 +
// 挂起加载永不补发)。进跨进程命名互斥体FccGpuInitLock排队; 超时无锁直跑
// (有界, 不死锁)。
struct VideoGlInitLock {
    bool held = false;
    bool acquire(int timeoutMs) {
        held = fccPluginGpuInitLockAcquire(timeoutMs);
        return held;
    }
    ~VideoGlInitLock() {
        if (held) fccPluginGpuInitLockRelease();
    }
};

// #9640: GL风暴守卫 — 本段GL创建期间宿主跳过SetWindowRgn(其DWM同步在
// 驱动争用下卡数十秒+win32k锁饿死主线程消息泵, 实测mt.mp4忙碌40s)。
struct VideoGlStormGuard {
    bool active = false;
    void begin() {
        if (!active) { active = true; fccPluginGlStormBegin(); }
    }
    ~VideoGlStormGuard() {
        if (active) fccPluginGlStormEnd();
    }
};

// DX11 走 mpv SW 渲染(CPU YUV→RGBA)。4K 全屏每帧 ~33MB, 单线程 scaler
// 无法实时; GPU 负责把 ≤1080p 纹理放大到屏幕。硬顶必须在请求侧和渲染侧都做,
// 禁止「跟得上再升回 4K」——那正是周期性卡顿的原因。
static void capSwDims(int& w, int& h) {
    const int maxW = 1920, maxH = 1080;
    if (w <= maxW && h <= maxH) return;
    float s = std::min((float)maxW / (float)std::max(w, 1),
                       (float)maxH / (float)std::max(h, 1));
    w = (std::max)(2, (int)(w * s) & ~1);
    h = (std::max)(2, (int)(h * s) & ~1);
}

static size_t processWorkingSetBytes() {
    PROCESS_MEMORY_COUNTERS pmc{};
    if (GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc)))
        return (size_t)pmc.WorkingSetSize;
    return 0;
}

// Windows 端点通知：mpv WASAPI AO 死后其内部 IMMNotificationClient 不再跑，
// 必须自己听 OnDeviceStateChanged / OnDefaultDeviceChanged 才能在声卡恢复时唤醒。
struct AudioEndpointNotify : public IMMNotificationClient {
    LONG refcnt = 1;
    VideoPlayer* owner = nullptr;

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IMMNotificationClient)) {
            *ppv = static_cast<IMMNotificationClient*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&refcnt); }
    ULONG STDMETHODCALLTYPE Release() override {
        LONG r = InterlockedDecrement(&refcnt);
        if (r == 0) delete this;
        return (ULONG)r;
    }
    HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR, DWORD) override {
        if (owner) owner->notifyAudioDeviceChanged();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR) override {
        if (owner) owner->notifyAudioDeviceChanged();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR) override {
        if (owner) owner->notifyAudioDeviceChanged();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow flow, ERole, LPCWSTR) override {
        if (flow == eRender && owner) owner->notifyAudioDeviceChanged();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override {
        return S_OK; // 属性刷屏忽略
    }
};

} // namespace
#else
namespace {
static size_t processWorkingSetBytes() { return 0; }
}
#endif

// (#2665风主令) 硬件直通开关 — 宿主config(右键菜单·视频控制最后一项, 低性能硬件
// 默认开)经 vp_set_direct_default 下发进程级默认: 1=开 0=关 -1=未下发(回落集显
// 启发式); env(FCC_WID_EMBED/FCC_NO_WID)仅作诊断逃生门, config优先。
static std::atomic<int> s_directDefault{-1};

void VideoPlayer::setDirectDefault(bool on) {
    s_directDefault.store(on ? 1 : 0, std::memory_order_release);
#ifdef _WIN32
    videoGpuLog("[视频] #2665 硬件直通透电: %d (进程级默认)\n", on ? 1 : 0);
#endif
}

// (#2665根修) 直通切换=重建播放器走首航路径(异步) — 运行时libmpv↔gpu切换已被
// 帧序列证实输出链中毒(只出首帧后永久冻结, 0.36.8对照实验铁证), 故开关直通一律
// shutdown+init(首航原生wid)+保位置重载。**异步两阶段**: 同步版阻塞主线程25-35s
// =风主实测"点击无效+黑屏冻结"的真凶 — 本函数只做快段(shutdown~1s+initBegin
// 毫秒级, mpv_initialize走后台线程), 慢段(initFinish)由宿主主循环
// tryCompletePendingVideo状态机轮询完成, 完成钩子(initFinish尾部)保位置重载。
void VideoPlayer::rebuildPlayerForDirect(bool on) {
    const std::string path = m_currentPath;
    if (path.empty()) return;
    setDirectDefault(on);       // initBegin vpDirectWanted 即时生效
    m_rebuildPath = path;
    m_rebuildPos = m_position;
    m_rebuildPaused = m_paused;
    m_rebuildPending = true;    // initFinish 尾部消费(loadFile保位置)
    retireForRebuild();         // (#2665无缝) 退役不销毁: wid画面持续/GL旧帧保留
    initBegin(true, false);     // 快段: mpv_create+options(wid首航); 核心后台
    videoGpuLog("[视频] #2665 直通重建(%d): 异步启动(快段完成, initFinish由主循环"
                "状态机续), 保位置pos=%.2f\n", on ? 1 : 0, m_rebuildPos);
}


#ifdef _WIN32
// initBegin裁定源: config已下发则以其为准, 否则env逃生门+集显启发式
static bool vpDirectWanted() {
    const int d = s_directDefault.load(std::memory_order_acquire);
    if (d >= 0) return d == 1;
    if (fcc::envGet("FCC_WID_EMBED")) return true;
    if (fcc::envGet("FCC_NO_WID")) return false;
    return vpIsIntelGpu();
}
#endif


#include "mpv/client.h"
#include "mpv/render.h"
#include "mpv/render_gl.h"

// (#2665无缝切换) 退役mpv实例槽 — retireForRebuild移交(定义见下方shutdown区),
// 新实例画面就绪后由渲染线程循环头部移交独立线程销毁(detach: terminate阻塞
// ~0.5-1s不得卡渲染线程)。s_retiredWid=退役者是wid实例(vid窗有呈现,
// widSyncWindow退役期继续跟随; GL退役无呈现纹理保留)
static mpv_handle* s_retiredMpv = nullptr;
static bool s_retiredWid = false;
static unsigned long s_retiredT0 = 0;

// #3115: mpv 退役销毁串行池（DLL 内命名生命周期）— mpv_terminate_destroy 阻塞
// ~0.5-1s，旧版每次 std::thread(...).detach() = 无主线程：插件 unload/toggleMpv
// FreeLibrary 时线程仍在 libmpv/DLL 代码里执行 = use-after-free。固定 1 worker
// 串行销毁；std_plugin_shutdown 调 vpJoinBackgroundThreads 回收后再卸 DLL。
static fcc::threads::WorkerPool s_mpvDestroyPool("mpv-destroy", 1);

void vpJoinBackgroundThreads(int budgetMs) {
    s_mpvDestroyPool.requestStop();
    if (!s_mpvDestroyPool.drain(budgetMs))
        pluginLog("[视频] mpv销毁池未在%dms内排空(terminate挂死)，析构有界join兜底\n", budgetMs);
    // 池已停 → 残留退役句柄同步销毁（防卸载泄漏；本路径不在渲染帧预算内）
    if (s_retiredMpv) {
        mpv_handle* p = s_retiredMpv;
        s_retiredMpv = nullptr;
        mpv_terminate_destroy(p);
    }
}


// (#2512) vpApplyHwdec 定义 — mpv API 头已就绪(前向声明在文件头部匿名
// namespace, 此处同一 unnamed namespace 的延续块 = 同一实体)。
// 软件适配器上硬解(d3d11va/dxva2/cuda)每次加载必失败: mpv 探测失败链
// 实测 +300ms 且伴随多轮 AVHWDeviceContext/dxva2_vld 噪声日志; 自动降
// hwdec=no(纯软解, 无探测开销)。
namespace {
static void vpApplyHwdec(mpv_handle* mpv, const char* mode) {
    if (!mpv) return;
    if (vpIsSoftwareAdapter() && strcmp(mode, "no") != 0) {
        static bool s_logged = false;
        if (!s_logged) {
            s_logged = true;
            videoGpuLog("[视频] #2512 软件适配器(无GPU): hwdec 恒 no"
                        "(免每次加载的硬解探测失败链)\n");
        }
        mpv_set_property_string(mpv, "hwdec", "no");
        return;
    }
    mpv_set_property_string(mpv, "hwdec", mode);
}

static void vpDisableZimgForSwRender(mpv_handle* mpv) {
    if (mpv)
        mpv_set_option_string(mpv, "sws-allow-zimg", "no");
}

// (#2573) AV1 硬解能力探测 — 遍历 ID3D11VideoDevice 注册的 decoder
// profile, 无 AV1 GUID 即无硬件 AV1 解码器(Turing NVDEC 无 AV1 块, 驱动
// 同样不注册 D3D11 AV1 profile; Ampere+ 两者皆有 → 探测等价 NVDEC 能力)。
// 背景: 本 libmpv 无 hwdec-codec 选项(实测 set_option "no,av1" ret=-5
// OPTION_NOT_FOUND, 旧排除设置全部静默失败) → 无 AV1 能力的 GPU 上
// auto-copy 仍对 AV1 走 nvdec: init 成功但帧解码全败风暴, 渲染线程被
// mpv 内部锁阻塞 ~800ms(实测 mt.mp4 切回 666→1467ms 黑洞)。结果进程级
// 缓存(GPU 能力不变)。dev 为空时保守视为支持(不限制, 旧行为)。
static bool vpAv1HwdecUsable(ID3D11Device* dev) {
    static std::atomic<int> s_cached{ -1 };     // -1未测 0无 1有
    int c = s_cached.load(std::memory_order_relaxed);
    if (c >= 0) return c != 0;
    if (!dev) return true;
    ID3D11VideoDevice* vd = nullptr;
    if (FAILED(dev->QueryInterface(__uuidof(ID3D11VideoDevice), (void**)&vd)))
        return true;                            // 查询失败: 不限制
    // D3D11_DECODER_PROFILE_AV1_VLD_PROFILE0/1/2 + 12bit 变体 (SDK d3d11.h)
    static const GUID kAv1[] = {
        {0xb8be4ccb,0xcf53,0x46ba,{0x8d,0x59,0xd6,0xb8,0xa6,0xda,0x5d,0x2a}},
        {0x6936ff0f,0x45b1,0x4163,{0x9c,0xc1,0x64,0x6e,0xf6,0x94,0x61,0x08}},
        {0x0c5f2aa1,0xe541,0x4089,{0xbb,0x7b,0x98,0x11,0x0a,0x19,0xd7,0xc8}},
        {0x17127009,0xa00f,0x4ce1,{0x99,0x4e,0xbf,0x40,0x81,0xf6,0xf3,0xf0}},
        {0x2d80bed6,0x9cac,0x4835,{0x9e,0x91,0x32,0x7b,0xbc,0x4f,0x9e,0xe8}},
    };
    const UINT n = vd->GetVideoDecoderProfileCount();
    bool found = false;
    for (UINT i = 0; i < n && !found; ++i) {
        GUID g;
        if (SUCCEEDED(vd->GetVideoDecoderProfile(i, &g)))
            for (const GUID& k : kAv1)
                if (IsEqualGUID(g, k)) { found = true; break; }
    }
    vd->Release();
    s_cached.store(found ? 1 : 0, std::memory_order_relaxed);
    videoGpuLog("[视频] #2573 AV1硬解探测: D3D11 decoder profile %u 个, %s\n",
                n, found ? "含AV1 → 允许硬解" : "无AV1 → AV1软解");
    return found;
}

// (#2573) 按当前文件 codec 施放 hwdec: 视频轨为 av1 且 GPU 无 AV1 解码
// 能力 → hwdec=no(dav1d 纯软解); 其余按 mode 原样(vpApplyHwdec)。
// hwdec-codec 选项不存在于本 libmpv, codec 级限制只能逐案软解。
static void vpApplyHwdecForFile(mpv_handle* mpv, ID3D11Device* dev,
                                const char* mode) {
    if (!mpv || !mode) return;
    if (strcmp(mode, "no") == 0) { vpApplyHwdec(mpv, "no"); return; }
    char* cs = mpv_get_property_string(mpv, "current-tracks/video/codec");
    if (cs && strcmp(cs, "av1") == 0 && !vpAv1HwdecUsable(dev)) {
        videoGpuLog("[视频] #2573 AV1硬解不可用 → hwdec=no 纯软解: %s\n", cs);
        mpv_free(cs);
        mpv_set_property_string(mpv, "hwdec", "no");
        return;
    }
    if (cs) mpv_free(cs);
    vpApplyHwdec(mpv, mode);
}
} // namespace

// (#2512) 数 audio-device-list 中的真实设备条目 — mpv 无设备时列表仍含
// 1 个 "auto" 占位条目(实测 win10 无声卡 VM devCount=1), 须过滤 name=="auto"
// 后计数; 返回 -1=解析失败(未知)。
static int vpCountRealAudioDevices(const mpv_node* n) {
    if (!n || n->format != MPV_FORMAT_NODE_ARRAY) return -1;
    int real = 0;
    for (int i = 0; i < (int)n->u.list->num; i++) {
        const mpv_node* e = &n->u.list->values[i];
        if (e->format != MPV_FORMAT_NODE_MAP) { real++; continue; }
        bool isAuto = false;
        for (int k = 0; k < (int)e->u.list->num; k++) {
            if (strcmp(e->u.list->keys[k], "name") == 0 &&
                e->u.list->values[k].format == MPV_FORMAT_STRING &&
                strcmp(e->u.list->values[k].u.string, "auto") == 0) {
                isAuto = true;
                break;
            }
        }
        if (!isAuto) real++;
    }
    return real;
}

// 前向声明：全局MIDI活跃实例跟踪（定义在文件后面的MIDI区域）
static std::mutex g_midiGlobalMutex;
static HMIDIOUT g_activeMidiOut = nullptr;
static VideoPlayer* g_activeMidiPlayer = nullptr;

// 本会话 NV-DX interop 已因 GL 队列楔死被毒化 — 不再尝试（进程级）。
// 楔死表现: NV-DX 私有设备路径下渲染线程 GL 上下文命令队列被驱动永久楔死
// （fence 永不信号, 全部双超时丢弃）→ 画面冻在第1帧、音频 underrun。
// 毒化后本会话所有实例走 lite/SW 消费管线（保播放），重启进程后重试 GPU。
static std::atomic<bool> g_nvDxPoisoned{false};
// 触发 SW 自恢复的楔死连击阈值 — end() 连续 20 次"双 fence 超时"。
// 楔死时每次尝试 ≈100-200ms（mpv render 阻塞+fence 52ms+Sleep16），20 次
// ≈ 2.5-4s；正常瞬时 GPU 繁忙不可能连续 20 次 52ms 零完成（4090D 一帧 <5ms）。
static constexpr int kWedgeTripStreak = 20;

VideoPlayer::VideoPlayer() {
    // #13632: MIDI 工作线程懒启动 — 构造不再无条件起线程（未开 MIDI 的实例
    // 也起线程，媒体重开风暴期百余实例刷启动日志）；首次播放时在
    // midiPlayEventsFrom() 中创建
}
VideoPlayer::~VideoPlayer() { shutdown(); }

void* VideoPlayer::s_getProcAddress(void* ctx, const char* name) {
#ifdef _WIN32
    if (!p_wglGetProcAddress) {
        HMODULE hOpenGL = GetModuleHandleW(L"opengl32.dll");
        if (hOpenGL)
            p_wglGetProcAddress = (PROC(APIENTRY*)(LPCSTR))GetProcAddress(hOpenGL, "wglGetProcAddress");
    }
    if (p_wglGetProcAddress) {
        PROC p = p_wglGetProcAddress(name);
        if (p) return (void*)p;
    }
    HMODULE hOpenGL = GetModuleHandleW(L"opengl32.dll");
    if (hOpenGL) {
        PROC p = GetProcAddress(hOpenGL, name);
        if (p) return (void*)p;
    }
    return nullptr;
#else
    return nullptr;
#endif
}

void VideoPlayer::s_updateCallback(void* ctx) {
    VideoPlayer* self = (VideoPlayer*)ctx;
    self->m_needRender.store(true, std::memory_order_release);
    self->signalRtWake();   // 序14: 新帧沿唤醒渲染线程节流等待
}

// ── Async SW render thread (DX11 path) ──
// Renders mpv frames to a triple buffer off the main thread.
// mpv_render_context_render() is synchronous and CPU-heavy (YUV→RGBA),
// so offloading it eliminates the main-thread stall that caused stutter.
static HWND vpWidVideoHwnd();   // (#2665) wid视频窗单例(定义于initBegin区)
static HWND vpEnsureWidWindow();  // (#2665) 窗创建/重建helper(即时开启直通用)
// (#3423) vid窗自同步命令槽(实现见WidVideoWin域) — 前置供线程管理域调用;
// 根因: 对vid窗跨线程SetWindowPos/SetWindowLongPtrW=SendMessage语义, vid线程
// 被驱动/RPC异常打死时调用线程永久阻塞=fcc整窗冻结无法交互(xin集显4k实锤)。
// 改异步投递: 命令槽+PostMessage, 窗口操作归属vid窗创建线程(win32归属规则)。
constexpr UINT WM_WIDSYNC = WM_APP + 0x73;
struct WidSyncCmd {
    uint32_t op = 0;          // 0=矩形层序同步 1=挪屏外 2=置EXSTYLE 3=FRAMECHANGED
    int32_t x = 0, y = 0, w = 1, h = 1;
    uint32_t swpFlags = 0;    // op=0 附加flags
    LONG_PTR exStyle = 0;     // op=2 新EXSTYLE
    HWND insertAfter = nullptr; // op=0 层序参考(主窗)
};
static void vpWidPostCmd(const WidSyncCmd& c);  // 异步投递(任意线程, 零阻塞)
void VideoPlayer::startRenderThread() {
    // 防御：running=false 但仍 joinable 时先回收，避免 operator= 触发 std::terminate
    if (m_renderThreadRunning.load(std::memory_order_relaxed)) return;
    if (m_renderThread.joinable())
        m_renderThread.join();
    // (重新)拉起线程 = 活跃执勤, 清除预读槽自停靠请求
    m_parkReq.store(false, std::memory_order_release);
    m_renderThreadRunning.store(true, std::memory_order_release);
    m_renderIdx.store(0);
    m_latestReady.store(-1);
    m_readyEpoch.store(0, std::memory_order_release);
    m_mainReading.store(-1);
    ensureRtWakeEvent();   // 序14: 唤醒事件随线程生命周期
    m_renderThread = std::thread(&VideoPlayer::renderThreadFunc, this);
}

void VideoPlayer::stopRenderThread() {
    m_renderThreadRunning.store(false, std::memory_order_release);
    m_needRender.store(true, std::memory_order_release);
    signalRtWake();        // 序14: 停线程沿唤醒节流等待 → join 不空等超时
    if (m_renderThread.joinable())
        m_renderThread.join();
    closeRtWakeEvent();    // 序14: 线程已回收，事件随之关闭
}

void VideoPlayer::pauseRenderThread() {
    // 用于 demote/槽复用：停渲染线程（join），但不动 mpv 状态。
    // 这样该槽不再 publish 任何帧；后续 loadFile() 会重新拉起线程。
    // 与 stop() 的区别：不 stop mpv、不清 currentPath、不卸 IMM。
    std::lock_guard<std::mutex> gate(m_mpvGate);
    if (m_renderThreadRunning.load(std::memory_order_relaxed))
        stopRenderThread();
    // (#2665) wid窗随线程停靠挪屏外 — loadFile路径不停靠, 免重载闪烁。
    // 绝不可ShowWindow(HIDE): vid是主窗owner, owner隐藏会连带隐藏主窗(假死)
    if (m_widEmbed) {
        HWND wh = vpWidVideoHwnd();
        if (wh && IsWindow(wh) && IsWindowVisible(wh)) {
            WidSyncCmd c;   // #3423: 投递vid线程执行(零跨线SendMessage)
            c.op = 1;
            vpWidPostCmd(c);
        }
    }
    invalidatePublishedSW();
}

void VideoPlayer::applyDemotePauseMute() {
    // pauseRenderThread 只是 join 渲染线程；pending 控制队列（含 demote 时排队的
    // setPaused(true)/setOutputMuted(true)）只能由渲染线程 flush，线程一停它们就
    // 再也不会下发到 mpv —— 结果：降级槽 mpv 实例仍处于「未暂停」状态，WASAPI
    // AO 继续播上一文件的声音。这里持 gate 直接对 mpv 下达 pause + volume=0，
    // 让音频立刻停下；m_paused/m_outputMuted 也同步成目标态以便后续晋升时恢复。
    if (!m_mpv) return;
    std::lock_guard<std::mutex> gate(m_mpvGate);
    // 渲染线程可能仍在跑（demote 路径里已先 pauseRenderThread；这里只做兜底）：
    // 直接 mpv_set_property 在线程活时会与渲染线程的 mpv 调用竞争，因此调用方
    // 必须先 pauseRenderThread。这里仍加一道 assert 式保护。
    int pause = 1;
    mpv_set_property(m_mpv, "pause", MPV_FORMAT_FLAG, &pause);
    mpv_set_property_string(m_mpv, "volume", "0");
    m_paused = true;
    m_outputMuted = true;
    m_volumeMutedForLoad = false;
    // 清空 pending，避免下次晋升时 flushPendingControls 把这些过期值再写回 mpv
    m_pendingVolume.store(-1, std::memory_order_relaxed);
    m_pendingPauseCmd.store(-1, std::memory_order_relaxed);
}

void VideoPlayer::resumeRenderThread() {
    // 把先前 pauseRenderThread 停掉的渲染线程重新拉起（用于秒切回一个曾被降级的槽）。
    // 仅在 mpv/render ctx 存活且当前路径非空时有意义；否则交给 loadFile 处理。
    if (!m_mpv || !m_mpvGl) return;
    std::lock_guard<std::mutex> gate(m_mpvGate);
    if (m_renderThreadRunning.load(std::memory_order_relaxed)) return;
    startRenderThread();
}

// ── 主线程零阻塞 promote/demote 支持 ──────────────────────────────────────
// #9621b: 跨卡机(GL卡≠D3D卡, 图形设置指定无显示输出的卡)粘滞标记 — 首次
// lite-GL 创建后由 createRenderContextInThread 探测写入。跨卡时 interop
// 恒不可用(无法跨卡共享), GL rc 纯负担: 其每帧 rc_render 的 GL 调用与
// 粒子 GL 链(CreateWindow/initParticleUI/ptex贴图上传)在 NV 驱动级串行
// → 视频帧全迟到被丢(实测 mt.mp4 首帧后 Dropped 暴涨 74s 才恢复)。
// want 裁定为 SW rc(纯 CPU 渲染直写内存, 零 GL)后, 播放与粒子 GL 完全解耦。
static std::atomic<bool> g_glCrossCard{false};

// (#2635) 跨卡机(GL≠D3D) SW 槽 hwdec 模式: 纯 "nvdec-copy" — NVDEC 经
// NVIDIA 驱动, 不经 DXGI 适配器枚举(mpv 自建 d3d11 在跨卡机落错卡, init
// 实测秒级且必败)。非跨卡机维持 auto-copy(进程内第2设备一次性 ~400ms)。
// 内联跨卡缓存读取: 启动 SW 先行槽(未建 lite-GL)也能感知跨卡判定。
static const char* vpHwdecCopyMode() {
    if (!g_glCrossCard.load(std::memory_order_acquire) &&
        vpGlCcCacheProbeCross())
        g_glCrossCard.store(true, std::memory_order_release);
    return g_glCrossCard.load(std::memory_order_acquire)
               ? "nvdec-copy" : "auto-copy";
}
// GPU interop 升/降级全部移到渲染线程执行（GL 上下文与 mpv 由它独占）；
// 主线程只置原子请求。升级期间 lite 锁存帧继续经 SW 管线显示（无缝接管），
// 降级后自停靠（省 CPU + promote 时 join≈0）。
void VideoPlayer::requestGpuUpgrade() {
    m_gpuModeReq.store(1, std::memory_order_release);
    signalRtWake();   // 序14: 升级请求沿唤醒渲染线程
    m_needRender.store(true, std::memory_order_release);
}

void VideoPlayer::requestGpuDemote() {
    m_gpuModeReq.store(2, std::memory_order_release);
    signalRtWake();   // 序14: 降级请求沿唤醒渲染线程
}

void VideoPlayer::requestRenderPark() {
    m_parkReq.store(true, std::memory_order_release);
    signalRtWake();   // 序14: 停靠请求沿唤醒渲染线程
}

void VideoPlayer::parkRenderThreadKeepFrames() {
    // 停渲染线程（若仍在跑）但保留已发布 SW 帧：promote 秒切时主线程立即
    // 经 SW 管线显示锁存首帧，GPU 升级在渲染线程后台完成后无缝接管。
    // Ready 槽通常已自停靠（渲染线程见 m_parkReq 退出循环）→ 本函数零等待。
    // 与 pauseRenderThread 的区别: 不 invalidatePublishedSW（保帧 = 保秒切画面）。
    std::lock_guard<std::mutex> gate(m_mpvGate);
    if (m_renderThreadRunning.load(std::memory_order_relaxed))
        stopRenderThread();
#ifdef _WIN32
    // 防御: 停线程后不得残留完整 interop（NV 设备开着而线程已停，会让
    // 下一个晋升槽的升级等设备）。正常时序本函数只停 lite 的 Ready 槽（no-op）。
    if (m_gpu && !m_gpu->lite())
        m_gpu->downgrade();
#endif
    m_parkReq.store(false, std::memory_order_release);
}

void VideoPlayer::invalidatePublishedSW() {
    // 作废已发布帧：主线程不得再 blit 上一文件/邻居槽残留 RGBA
    const uint64_t oldEp = m_pathEpoch.load(std::memory_order_acquire);
    m_latestReady.store(-1, std::memory_order_release);
    m_mainReading.store(-1, std::memory_order_release);
    m_readyEpoch.store(0, std::memory_order_release);
    m_pathEpoch.fetch_add(1, std::memory_order_acq_rel);
    m_frameVersion.store(0, std::memory_order_release);
    m_consumedVersion.store(0, std::memory_order_release);
    signalRtWake();   // 序14: 作废完成沿唤醒渲染线程(等待方醒后读到一致作废态)
    const uint64_t newEp = m_pathEpoch.load(std::memory_order_acquire);
    // 物理清空像素：loadFile 复用槽（B→D）时仅 bump pathEpoch/zero w/h 不够 ——
    // renderToSW/copyLatestSW 的 pathEpoch 校验依赖「published 后 path 没变」，
    // 而 mpv 内部状态在 teardown 时模糊：迟到的旧事件可能让 render 线程在 D
    // 的 epoch 下把残留 B 的 RGBA 像素再次 publish（mpv_render_context_render
    // 还引用着旧帧纹理）。把每个 FrameBuf 的 pixels 完全释放，下一文件首帧时
    // render 线程会重新分配一份干净的缓冲，杜绝任何 B 像素回流。约 ~150MB
    // 重分配，每个文件加载一次，可接受。
    // 安全性：所有调用点（loadFile / stop / pauseRenderThread / flushPendingControls
    // 在 stop 命令分支）要么持 m_mpvGate 且已 stopRenderThread（渲染线程不并发
    // 持有这些 vector），要么就在渲染线程自身里——无数据竞争。
    for (int i = 0; i < 3; ++i) {
        m_frames[i].w = m_frames[i].h = 0;
        m_frames[i].pixels.clear();
        m_frames[i].pixels.shrink_to_fit();
        m_frames[i].path.clear();
    }
}

void VideoPlayer::flushPendingLoadAfterRc() {
    // #9640: rc完成后补发挂起的加载(完整重跑loadFile, 那时命令畅通)。
    // #2599: 预读槽同样需要补发 — 此前唯一调用方是宿主轮询只 flush active
    // 槽, 预读槽 rc 建好后挂起永久滞留 → 槽恒 Loading → 预读全灭。现在渲染
    // 线程 rc 完成出口也会调用本函数。
    if (!m_hasPendingLoad) return;
    if (m_rcCreateInRenderThread.load(std::memory_order_acquire)) return; // 仍在rc中
    std::string path;
    double st = 0.0;
    bool paused = false;
    {   // 与 loadFile 写侧(挂起受理在 m_mpvGate 内)互斥取走载荷, 消除
        // 渲染线程/worker/主线程并发 flush+loadFile 的撕裂窗口
        std::lock_guard<std::mutex> gate(m_mpvGate);
        if (!m_hasPendingLoad) return;   // 双检: 锁内重验
        if (m_rcCreateInRenderThread.load(std::memory_order_acquire)) return;
        m_hasPendingLoad = false;
        path = std::move(m_pendingLoadPath);
        m_pendingLoadPath.clear();
        st = m_pendingLoadStart;
        paused = m_pendingLoadPaused;
    }
    LOGI("[视频] lazy-rc完成, 补发挂起加载(热重载): %s\n", path.c_str());
    // #9668: hotReload — 不停渲染线程。挂起场景=本槽从未成功加载任何文件
    // (mpv 内无文件, 无残留事件), 渲染线程活着且空转等待；停线程再重启会
    // 触发新线程 makeCurrent 失败(gle=2004, ctx 归属交接竞态, 实测 mt.mp4
    // rc创建14s 后补发 → rt#2 首绑永久失败 → GL 渲染管线死 → 有声无画面)。
    // 热重载: 跳过停线程/降级/事件排空/线程重启, 只走标志清零+loadfile。
    loadFile(path, st, paused, /*hotReload=*/true);
}

void VideoPlayer::dropPendingLoad() {
    // #9640: 丢弃过期挂起(用户已切走) — 补发会加载旧文件=错画面闪烁
    // #2608: 与 flushPendingLoadAfterRc 同持 m_mpvGate 双检 — 无锁时渲染
    // 线程可能正取走载荷, 本函数白清标志后挂起加载仍会补发(重复loadfile)。
    std::string path;
    {   // 锁内取走(与 flush 的载荷提取互斥), 锁外打日志
        std::lock_guard<std::mutex> gate(m_mpvGate);
        if (!m_hasPendingLoad) return;
        m_hasPendingLoad = false;
        path = std::move(m_pendingLoadPath);
        m_pendingLoadPath.clear();
        // 受理时预写的 currentPath 同步回滚(槽回到"无路径"状态)
        if (m_currentPath == path)
            m_currentPath.clear();
        // (#2635) 受理在途同步撤销 — 否则槽空置仍占用缩略图并发让路
        m_loadReqPending.store(false, std::memory_order_release);
    }
    LOGW("[视频] 丢弃过期挂起加载(已切走): %s\n", path.c_str());
}

void VideoPlayer::applyMpvOptionsForRc(int profile) {
    // #9652: rc类型相关options — 从initBegin移此(此前由lite-GL是否建成决定
    // 分支, 现由媒体类型裁定)。调用点恒在rc_create之前、loadfile之前(挂起
    // 补发机制保证loadfile晚于rc完成), video-rotate须先于任何首帧渲染。
    // mpv option 在 initialize 后按 property 语义设置(运行时可变项)。
    if (profile == 2) {
        // GL渲染(视频): lite-GL槽直接 nvdec-copy — 晋升时无解码器重新初始化
        // (避免 RECONFIG→noteSeek 跳帧 + 130ms 发布空洞)。NVDEC 会话数=池容量
        // +1, GeForce 上限内; 超限时 mpv 自动回退 d3d11va-copy/软解。
        mpv_set_property_string(m_mpv, "hwdec", "nvdec-copy,d3d11va-copy");
        mpv_set_property_string(m_mpv, "gpu-api", "opengl");
        // GL 旋转安全(见 m_appliedRotate 注释), 与晋升 applyRotateForPlayback
        // 目标一致 → 无属性翻转/无 RECONFIG
        mpv_set_property_string(m_mpv, "video-rotate", "0");
        m_appliedRotate.store(0, std::memory_order_relaxed);
    } else if (profile == 1) {
        // SW完整(纯音频/FCC_FORCE_SWRENDER): 纯音频无视频轨 hwdec 无关紧要;
        // SWRENDER对照时沿用旧 initBegin 的 !interop 分支观感
        if (fcc::envGet("FCC_FORCE_SWDEC")) {
            mpv_set_property_string(m_mpv, "hwdec", "no");
        } else {
            vpApplyHwdec(m_mpv, vpHwdecCopyMode());
            // (#2573) 旧 hwdec-codec=no,av1 排除设置已删 — 选项在本
            // libmpv 不存在(set -5, 从未生效); AV1 按能力探测在预热
            // 切回点/恢复路径逐案处理(vpApplyHwdecForFile)。
        }
        mpv_set_property_string(m_mpv, "sw-fast", "yes");
        mpv_set_property_string(m_mpv, "dither", "no");
        mpv_set_property_string(m_mpv, "correct-downscaling", "no");
        mpv_set_property_string(m_mpv, "linear-downscaling", "no");
        mpv_set_property_string(m_mpv, "sigmoid-upscaling", "no");
        mpv_set_property_string(m_mpv, "deband", "no");
        mpv_set_property_string(m_mpv, "scale", "bilinear");
        mpv_set_property_string(m_mpv, "dscale", "bilinear");
        mpv_set_property_string(m_mpv, "cscale", "bilinear");
        mpv_set_property_string(m_mpv, "framedrop", "vo");
        mpv_set_property_string(m_mpv, "video-rotate", "no");
        m_appliedRotate.store(-1, std::memory_order_relaxed);
    } else {
        // SW最小(rc GL创建失败回退): 保持旧回退分支行为(仅hwdec+rotate,
        // 不动缩放族), 观感字节级等价旧路径
        vpApplyHwdec(m_mpv, vpHwdecCopyMode());   // (#2573) hwdec-codec 已删(选项不存在)
        mpv_set_property_string(m_mpv, "video-rotate", "no");
        m_appliedRotate.store(-1, std::memory_order_relaxed);
    }
    // 诊断开关: FCC_VIDEO_ROTATE 覆盖 video-rotate（如 no/90/180/270）。
    if (const char* vr = fcc::envGet("FCC_VIDEO_ROTATE")) {
        mpv_set_property_string(m_mpv, "video-rotate", vr);
        m_appliedRotate.store(strcmp(vr, "no") == 0 ? -1 : atoi(vr),
                              std::memory_order_relaxed);
    }
}

void VideoPlayer::finishRcCommon() {
    // rc创建公共尾(update callback+blockFlag+observes+日志+播放槽IMM+落闸)
    // — SW/GL两路共用, 自旧 createRenderContextInThread 尾部逐行等价搬运。
    mpv_render_context_set_update_callback(m_mpvGl, VideoPlayer::s_updateCallback, this);

    // render() 内部默认对「帧显示目标时间」做阻塞等待 — SW路径设0立即返回
    // (见 initFinish 注释: 主线程~60fps消费节奏决定显示帧率)。
    if (m_useDx11) {
        int blockFlag = 0;
        mpv_render_param blockParam = { MPV_RENDER_PARAM_BLOCK_FOR_TARGET_TIME, &blockFlag };
        mpv_render_context_set_parameter(m_mpvGl, blockParam);
    }

    mpv_observe_property(m_mpv, 1, "time-pos", MPV_FORMAT_DOUBLE);
    mpv_observe_property(m_mpv, 2, "duration", MPV_FORMAT_DOUBLE);
    mpv_observe_property(m_mpv, 3, "speed", MPV_FORMAT_DOUBLE);
    mpv_observe_property(m_mpv, 4, "width", MPV_FORMAT_INT64);
    mpv_observe_property(m_mpv, 5, "height", MPV_FORMAT_INT64);
    mpv_observe_property(m_mpv, 11, "video-params/w", MPV_FORMAT_INT64);
    mpv_observe_property(m_mpv, 12, "video-params/h", MPV_FORMAT_INT64);
    mpv_observe_property(m_mpv, 23, "video-out-params/w", MPV_FORMAT_INT64);
    mpv_observe_property(m_mpv, 24, "video-out-params/h", MPV_FORMAT_INT64);
    mpv_observe_property(m_mpv, 6, "aid", MPV_FORMAT_FLAG);
    mpv_observe_property(m_mpv, 7, "eof-reached", MPV_FORMAT_FLAG);
    // 设备列表变化 + 当前 AO：声卡恢复时触发 ao-reload（load-scripts=no，不能靠 lua）
    mpv_observe_property(m_mpv, 8, "audio-device-list", MPV_FORMAT_NODE);
    mpv_observe_property(m_mpv, 9, "current-ao", MPV_FORMAT_STRING);
    mpv_observe_property(m_mpv, 10, "container-fps", MPV_FORMAT_DOUBLE);
    mpv_observe_property(m_mpv, 22, "estimated-vf-fps", MPV_FORMAT_DOUBLE);
    mpv_request_log_messages(m_mpv, "warn");

    // 播放槽IMM声卡热插拔监听(预读槽省一轮回调)
    // (#2608) 延迟后台启动 — IMM 初始化 ~427ms 会卡渲染线程帧产出
    if (!m_standby)
        deferAudioWatchStart();

    m_rcCreateInRenderThread.store(false, std::memory_order_release);
}

void VideoPlayer::createRenderContextInThread() {
    // #9640+#9652: 渲染线程lazy rc创建, rc类型按媒体类型裁定(m_rcModeReq):
    //   SW(纯音频/强制SW对照) — rc_create纯CPU毫秒级, 免gpuInitLock排队/免
    //     GL风暴/免lite-GL窗口: 音频槽全程不碰GPU驱动(WASAPI+demux纯CPU),
    //     AI满载下音乐照常秒响, 也不与粒子worker的shader编译在驱动锁上互踩
    //     (双卡实测: GL全落AI满载4090D, 显示器路由无效, 无WGL选卡API)。
    //   GL(视频) — 原路径: lite-GL懒建(槽首次裁定GL时)+GL探测在NV驱动全局
    //     锁上排队(互踢根治, 见#9640), AI满载可达数十秒(首帧自然延后)。
    // 类型变更(SW↔GL, 槽复用载不同媒体): 先mpv stop卸载+free旧rc再按新模式
    // 建 — mpv在ctx重建后不再推旧文件帧(已知陷阱), 但新文件loadfile在重建
    // 完成后由挂起补发机制发出, 帧随新文件到来。
    const int mode = m_rcModeReq.load(std::memory_order_acquire);
    if (mode == 0) return;   // 未决 — renderThreadFunc入口已挡, 双保险
    bool wantGl = (mode == 2);
    auto t0 = std::chrono::steady_clock::now();
    auto ms = [t0]() {
        return std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - t0).count();
    };

    // (#2431) 锁前设备探测(启动媒体先行预热): 宿主NV设备未就绪时 SW rc
    // 先行 — 必须在 VideoGlInitLock 之前判定: 锁被宿主设备创建线程持有
    // (dx11_context createDeviceLocked 入 FccGpuInitLock), 锁内探测将把
    // rc 创建串行到设备就绪后, 先行预热"解码与设备创建并行"的价值尽失。
    // SW rc 纯CPU免锁即时建 → 挂起补发立即 loadfile → 软解/auto-copy硬解
    // 与设备创建真并行。非粘滞: m_rcGlAttainable 不置 false(下方GL路径才
    // 置), 设备就绪后的下次 loadFile 重裁定(want=2 && !m_rcIsGl → lazy
    // 重建)自然升级GL rc; 跨卡机届时 lite probe 判跨卡粘滞SW(正确终态)。
    // SW 分支固定 profile 1(SW完整: auto-copy硬解+sw-fast)。
    bool swWarmupDowngrade = false;   // 仅"设备未就绪先行降级"才触发预热软解
#ifdef _WIN32
    if (wantGl && !m_gpu && m_useDx11 && !fcc::envGet("FCC_FORCE_SWRENDER") &&
        !fcc::envGet("FCC_FORCE_SWDEC")) {
        void* probeDev = nullptr;
        fccPluginGetDx11Device(&probeDev, nullptr);
        if (!probeDev) {
            wantGl = false;
            swWarmupDowngrade = true;
            videoGpuLog("[视频] #2431 宿主设备未就绪: SW rc先行(非粘滞, 免锁等待), "
                        "设备就绪后下次加载升级GL\n");
        }
    }
#endif

    // 类型变更: 旧rc先释放(须先卸载文件+GL rc的ctx current)
    // (#2431) 目标类型==当前类型: 无需重建 — 仅清 lazy 标志放行挂起补发
    // (设备未就绪期先行 SW rc + loadFile 裁定段置位的 GL 升级请求相遇时,
    // 防止"销毁重建同类型"空转循环; 真正的升级由设备就绪后下次 loadFile
    // 触发的类型不一致重建完成)
    if (m_mpvGl &&
        wantGl == m_rcIsGl.load(std::memory_order_acquire)) {
        m_rcCreateInRenderThread.store(false, std::memory_order_release);
        // #2599: rc就绪即可补发挂起的loadFile — 预读槽无宿主轮询兜底,
        // 不补发则挂起永久滞留(槽恒Loading, 预读全灭)
        flushPendingLoadAfterRc();
        return;
    }
    if (m_mpvGl) {
        const bool oldIsGl = m_rcIsGl.load(std::memory_order_acquire);
        if (oldIsGl) {
            if (m_gpu) m_gpu->makeCurrent();   // GL rc free 需其 ctx current
        }
        if (m_fileLoaded) {
            const char* stopCmd[] = {"stop", nullptr};
            mpv_command(m_mpv, stopCmd);   // 卸载旧文件(防重建后旧帧残留陷阱)
            m_fileLoaded = false;
        }
        mpv_render_context_set_update_callback(m_mpvGl, nullptr, nullptr);
        mpv_render_context_free(m_mpvGl);
        m_mpvGl = nullptr;
        m_rcIsGl.store(false, std::memory_order_release);
        LOGD("[视频] rc类型变更(%s→%s): 释放旧rc重建\n",
                 oldIsGl ? "GL" : "SW", wantGl ? "GL" : "SW");
    }

    int err = 0;
    if (!wantGl) {
        // ── SW rc: 纯CPU, 无锁无风暴无GL ──
        applyMpvOptionsForRc(1);
        // (#2431) 视频预热软解: 仅"宿主设备未就绪先行降级SW rc"时 hwdec=no
        // — 免 mpv 内部 D3D 设备创建与宿主设备创建在NV驱动上串行; 首帧
        // 发布或设备就绪后渲染线程切回 auto-copy。跨卡机设备就绪的正常
        // SW rc 裁定(mode==2, 无降级)不设 — auto-copy 硬解直接可用, 否则
        // 4K frame0 软解(~400-900ms)成为出图瓶颈(实测present后白等670ms)。
        // mode==1(纯音频/强制SW)不涉及视频解码, 走原配置。
        // (#2608) 已有起播意图(promote 命中/冷加载起播)时不做软解预热:
        // 软解帧一旦起播, 后续 equip 硬解切换必然重建解码器(播放中零新帧 =
        // 风主实测的首帧后冻结)。此时直接 auto-copy 硬解装载, 无切换无冻结。
        if (swWarmupDowngrade && mode == 2 && !fcc::envGet("FCC_FORCE_SWDEC") &&
            !m_playIntent.load(std::memory_order_acquire)) {
            mpv_set_property_string(m_mpv, "hwdec", "no");
            m_warmupHwdecPending.store(true, std::memory_order_release);
            m_hwdecWarmupSoft.store(true, std::memory_order_release);
            videoGpuLog("[视频] #2431 预热软解(hwdec=no): 免mpv内部D3D设备与"
                        "宿主创建串行, 首帧上屏后切回auto-copy [inst=%p]\n",
                        (void*)this);
        }
        mpv_render_param params[] = {
            {MPV_RENDER_PARAM_API_TYPE, (void*)MPV_RENDER_API_TYPE_SW},
            {MPV_RENDER_PARAM_INVALID, nullptr}
        };
        err = mpv_render_context_create(&m_mpvGl, m_mpv, params);
        if (err < 0 || !m_mpvGl) {
            LOGW("[视频] SW rc创建失败(渲染线程): %s\n",
                     err < 0 ? mpv_error_string(err) : "null ctx");
            m_rcFailed.store(true, std::memory_order_release);
            m_rcCreateInRenderThread.store(false, std::memory_order_release);
            return;
        }
        // rcIsGl先于落闸写入(见GL路径注释); SW路径恒false
        m_rcIsGl.store(false, std::memory_order_release);
        finishRcCommon();
        LOGI("[视频] SW rc创建完成(纯音频零GL): %.0fms\n", ms());
        // #2599: 预读槽rc完成后立即补发挂起加载(首帧锁存由此开始)
        flushPendingLoadAfterRc();
        return;
    }

    // ── GL rc: 驱动初始化串行锁+风暴标记(lite-GL创建+GL探测) ──
    // #9640: 本段makeCurrent+rc_create(GL探测)与宿主粒子worker窗口创建在
    // NV驱动全局锁上同进程互踢(实测互踢时CreateWindow 13.7s+rc_create与
    // worker MakeContextCurrent永久互卡+挂起加载永不补发) → 进GPU初始化
    // 串行锁排队(本段空闲~5ms/AI满载可达60s; 30s界覆盖worker窗口满载最坏
    // 21.8s)。超时不无锁直跑(会加入互踢风暴) — 直接返回, 循环下轮重试。
    // 全程标记GL风暴(含锁等待): 宿主跳过SetWindowRgn防DWM卡死连累主线程。
    VideoGlStormGuard storm;
    storm.begin();
    VideoGlInitLock glLk;
    if (!glLk.acquire(30000)) {
        LOGW("[视频] GPU初始化锁等待30s超时, rc_create推迟重试(持锁方GL创建进行中)\n");
        return;  // lazy标志保持true — renderThreadFunc下轮再进
    }
    // #9652: lite-GL懒建(原initBegin主线程块移此, 语义不变: 不开NV设备不探测
    // interop, 晋升时upgradeNv补)。槽首次裁定GL时创建, 跨rc类型重建复用。
    // standby/active统一锁内创建 — 主线程从此零GL(原活跃槽主线程建窗在AI
    // 满载下拖帧)。
#ifdef _WIN32
    // (#2608) 跨卡判定缓存 — 曾探测出跨卡(且适配器集未变)则整进程免 lite-GL
    // 创建+探测(~0.5s, 跨卡机结论恒定, 每实例都付纯浪费)。
    if (!g_glCrossCard.load(std::memory_order_acquire) && vpGlCcCacheProbeCross())
        g_glCrossCard.store(true, std::memory_order_release);
    if (!m_gpu && m_useDx11 && !g_glCrossCard.load(std::memory_order_acquire) &&
        !fcc::envGet("FCC_FORCE_SWRENDER") &&
        !fcc::envGet("FCC_FORCE_SWDEC")) {
        void* d3dDev = nullptr;
        fccPluginGetDx11Device(&d3dDev, nullptr);
        auto gpu = std::make_unique<VideoGpuDx11>();
        if (gpu->create(d3dDev, /*lite=*/true)) {
            // #9621b 跨卡探测（create(lite) 尾部保持 ctx current，此刻可直接查）：
            // GL卡≠D3D卡 → interop 恒不可用，GL rc 纯负担（每帧 rc_render 与
            // 粒子 GL/ptex 上传在驱动级串行 → 帧全迟到被丢，实测卡 74s）。
            // 弃 lite（unique_ptr 作用域析构即 destroy），glPath=false → 下方
            // 自动走 SW rc_create（纯 CPU 渲染零 GL，与粒子 GL 完全解耦）。
            if (gpu->isCrossCard()) {
                g_glCrossCard.store(true, std::memory_order_release);
                vpGlCcCacheSaveCross();  // (#2608) 持久化: 下次启动免探测
                videoGpuLog("[视频] #9621b 跨卡机(GL≠D3D): 弃GL rc改SW rc — "
                            "interop恒不可用且GL渲染与粒子GL驱动级串行拖垮播放帧\n");
            } else {
                m_gpu = std::move(gpu);
                m_gpuInterop = true;
                // create后立即unbind — 主线程若保持ctx current(gle=170
                // ERROR_BUSY), 本线程makeCurrent失败 → rc_create "not supported"
                // 被迫回退SW丢GL interop。此处释放, 下方自行makeCurrent。
                m_gpu->unbind();
                LOGI("[视频] GPU路径: lite-GL 上下文已建(懒, standby=%d, 晋升免重建ctx)\n",
                         (int)m_standby);
            }
        } else {
            LOGW("[视频] GPU路径: lite-GL 创建失败，回退 SW 渲染 (standby=%d)\n",
                     (int)m_standby);
        }
    }
#endif

    const bool glPath = m_gpuInterop && m_gpu;
    if (!glPath)
        m_rcGlAttainable.store(false, std::memory_order_release);  // 粘滞: lite不可建→槽恒SW
    // #9621b: 跨卡机的SW rc用profile 1(SW完整: sw-fast/framedrop=vo/bilinear
    // 缩放族 — 软解性能优先, 与纯音频SW路径同款观感); 仅GL创建失败的旧回退
    // 分支保持profile 0(观感字节级等价旧路径)
    applyMpvOptionsForRc(glPath ? 2
                                : (g_glCrossCard.load(std::memory_order_acquire) ? 1 : 0));
#ifdef _WIN32
    if (glPath) {
        m_gpu->makeCurrent();
        mpv_opengl_init_params glInit = { VideoPlayer::s_getProcAddress, nullptr };
        mpv_render_param params[] = {
            {MPV_RENDER_PARAM_API_TYPE, (void*)MPV_RENDER_API_TYPE_OPENGL},
            {MPV_RENDER_PARAM_OPENGL_INIT_PARAMS, &glInit},
            {MPV_RENDER_PARAM_INVALID, nullptr}
        };
        err = mpv_render_context_create(&m_mpvGl, m_mpv, params);
        if (err < 0) {
            LOGW("[视频] GPU OpenGL render_context_create 失败: %s，回退 SW\n",
                     mpv_error_string(err));
            m_gpu->destroy();
            m_gpu.reset();
            m_gpuInterop = false;
            m_rcGlAttainable.store(false, std::memory_order_release);  // 粘滞
            applyMpvOptionsForRc(0);   // SW回退(保持旧回退观感)
        } else {
            m_gpu->unbind();
        }
    }
#endif
    if (!m_mpvGl) {
        mpv_render_param params[] = {
            {MPV_RENDER_PARAM_API_TYPE, (void*)MPV_RENDER_API_TYPE_SW},
            {MPV_RENDER_PARAM_INVALID, nullptr}
        };
        err = mpv_render_context_create(&m_mpvGl, m_mpv, params);
    }
    if (err < 0 || !m_mpvGl) {
        LOGW("[视频] lazy render_context_create 失败(渲染线程): %s (useDx11=%d)\n",
                 err < 0 ? mpv_error_string(err) : "null ctx", m_useDx11);
        m_rcFailed.store(true, std::memory_order_release);
        m_rcCreateInRenderThread.store(false, std::memory_order_release);
        return;
    }

    // 类型先于落闸写入 — 主线程loadFile按「flag已落+m_rcIsGl」裁定重建,
    // 顺序颠倒会在窗口期误触发重复重建
    m_rcIsGl.store(glPath && m_mpvGl && err >= 0 &&
                   m_gpuInterop, std::memory_order_release);
    finishRcCommon();
    LOGI("[视频] lazy rc创建完成(渲染线程, %s): %.0fms\n",
             m_rcIsGl.load(std::memory_order_relaxed) ? "GL" : "SW", ms());
    // #2599: rc完成后立即补发挂起的loadFile — 此前仅active槽有宿主轮询
    // 补发, 预读槽(跨卡机SW rc 6-181ms即建好)挂起无人补发 → 槽恒Loading,
    // 永不Ready → 切换恒冷加载卡顿。rc就绪瞬间补发 = 预读首帧锁存零延迟。
    flushPendingLoadAfterRc();
}

// ── 渲染线程诊断计数器(refine3项19 Z2拆分): 原renderThreadFunc内thread_local
// static, 心跳域/闸门域/发布域/主循环共用, 提升为文件级(thread_local语义不变) ──
static thread_local int s_rtBeat = 0;
static thread_local uint64_t s_rtFrameFlags = 0, s_rtUpdateCalls = 0;
static thread_local uint64_t s_rtGateSkipLoaded = 0, s_rtGateSkipReconfig = 0;
static thread_local uint64_t s_rtGateSkipPath = 0, s_rtGateSkipBasename = 0;

// (#3423) vid窗自同步命令槽 — 主线程/泵线程写(mutex互斥), vid窗线程读执行。
// WidSyncCmd/WM_WIDSYNC/vpWidPostCmd声明见线程管理域前置区。vid线程死时仅丢
// 画面, fcc UI照常可交互(降级而非冻结)。
static struct WidVideoWin {
    HWND hwnd = nullptr;
    HANDLE ready = nullptr;
    std::thread th;
    std::mutex cmdMx;          // 命令槽写端互斥(读端单线程)
    WidSyncCmd cmd;            // 最新命令(消息堆积时逐条消费最新值, 幂等收敛)
    ~WidVideoWin() {
        if (hwnd && IsWindow(hwnd)) PostMessageW(hwnd, WM_CLOSE, 0, 0);
        if (th.joinable()) th.join();
        if (ready) CloseHandle(ready);
    }
} s_widWin;

// 投递vid窗操作(任意线程, 异步零阻塞): 写槽+PostMessage唤醒vid线程执行
static void vpWidPostCmd(const WidSyncCmd& c) {
    HWND h;
    {
        std::lock_guard<std::mutex> lk(s_widWin.cmdMx);
        s_widWin.cmd = c;
        h = s_widWin.hwnd;
    }
    if (h && IsWindow(h)) PostMessageW(h, WM_WIDSYNC, 0, 0);
}

// vid窗线程内执行命令 — 窗口操作=本线程归属, 零跨线程SendMessage
static void vpWidExecCmd(HWND h) {
    WidSyncCmd c;
    {
        std::lock_guard<std::mutex> lk(s_widWin.cmdMx);
        c = s_widWin.cmd;
    }
    const DWORD t0 = GetTickCount();
    switch (c.op) {
    case 0:
        SetWindowPos(h, c.insertAfter, c.x, c.y, c.w, c.h,
                     SWP_NOACTIVATE | SWP_SHOWWINDOW | c.swpFlags);
        break;
    case 1:
        SetWindowPos(h, nullptr, -32767, -32767, 1, 1,
                     SWP_NOZORDER | SWP_NOACTIVATE);
        break;
    case 2:
        SetWindowLongPtrW(h, GWL_EXSTYLE, c.exStyle);
        SetWindowPos(h, nullptr, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE |
                         SWP_FRAMECHANGED);
        break;
    default:
        SetWindowPos(h, nullptr, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE |
                         SWP_FRAMECHANGED);
        break;
    }
    const DWORD ms = GetTickCount() - t0;
    if (ms > 3)   // 慢执行采样(同旧主线程侧>3ms必打, 移至执行侧=真实耗时)
        videoGpuLog("[视频] #3423 vid线程swp慢: op=%u %lums rect=(%d,%d %dx%d)\n",
                    c.op, ms, c.x, c.y, c.w, c.h);
}

static LRESULT CALLBACK vpWidWndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_WIDSYNC) { vpWidExecCmd(h); return 0; }
    return DefWindowProcW(h, m, w, l);
}

// ── wid事件泵域(refine3项19 Z2纯搬运拆分): #2665 wid嵌入模式无rc无渲染,
// 渲染线程退化为事件泵(装载看门狗+processMpvEvents消费); 全路径return true ──
bool VideoPlayer::renderThreadWidPump() {
    // (#2665根修) vid窗跟随移出泵线程 — 泵线程SetWindowPos(vid=主窗
    // owner)会把WM_WINDOWPOSCHANGED同步SendMessage给正卡在Present的
    // 主线程, 两线程互相序列化 → 拖动迭代掉3Hz。现由主线程每帧
    // Present后调 widSyncWindow()(见 main_dx11.cpp 呈现段)。
    widApplyPending();
    if (!m_widEmbed) { waitRtWake(1); return true; }  // wid下发失败已回退GL管线(rc重建走下方rc段)
    // (#3491直通) vo=gpu直启,无软首帧/宿主设备门控; mpv自建设备自呈现,泵线程纯事件消费
    // (#2665) 装载看门狗: loadfile后10s无FILE_LOADED=vo初始化死锁
    // (Intel进程内wid d3d11实测60s零装载), 回退GL管线免永久黑屏
    if (m_fileLoaded) {
        if (!m_widLoadDoneMs) m_widLoadDoneMs = GetTickCount();   // (#2665无缝) FILE_LOADED沿: widReady 2s兜底计时
        if (m_widLoadT0) {
            // (#2665风主实测) 装载完成沿踢DWM重合成vid层 — 新SHOW窗
            // 无后续dirty时DWM惰性("默认不显示, 点击无效, 拖动=窗移动
            // 才显示", 风主实锤0.36.14的InvalidateRect/WM_PAINT对
            // swapchain窗无效); SWP_FRAMECHANGED=窗口重评估(拖动的
            // 最小版, DWM必重合成该层) + 失效矩形缓存(下拍就位再动一次)
            HWND vh = vpWidVideoHwnd();
            if (vh && IsWindow(vh)) {
                WidSyncCmd c;   // #3423: 泵线程对vid窗也是跨线程, 同样投递
                c.op = 3;
                vpWidPostCmd(c);
                m_widRectLast[0] = -32767;
                videoGpuLog("[视频] #2665 wid装载完成: 踢DWM重合成"
                            "(SWP_FRAMECHANGED+rect失效)\n");
            }
        }
        m_widLoadT0 = 0;
    } else if (m_widLoadT0 && GetTickCount() - m_widLoadT0 > 10000) {
        widFallbackToGl("装载看门狗10s");
        return true;
    }
    processMpvEvents(this, m_mpv, m_fileLoaded, m_videoReconfigured,
        m_firstFrameReady, m_pendingPause, m_pendingSeek, m_duration,
        m_position, m_speed, m_frameW, m_frameH, m_hasVideo, m_hasAudio,
        m_paused, m_eofReached, m_loop);
    widDiagTick();
    waitRtWake(1);   // 序14: 等mpv事件沿（即时醒），1ms兜底保持泵节奏
    return true;
}

// ── rc重建请求域(refine3项19 Z2纯搬运拆分): #2431 rc类型重建请求消费; true=本轮continue ──
// (#2431) rc 类型重建请求消费 — rc 已存在时也必须处理: loadFile 裁定段
// (want=2 且当前 SW rc)置位 m_rcCreateInRenderThread 后, 若本线程仅在
// !m_mpvGl 时进 rc 段, 该请求永久滞留 → 挂起的 loadFile 无人补发(死锁,
// 实测先行预热 SW rc + 补发裁定段置位触发)。类型一致时 createRender-
// ContextInThread 入口短路清标志(零开销), 类型不一致则销毁重建(含 stop
// 卸载当前文件 — 挂起补发机制随后重发 loadfile)。
bool VideoPlayer::renderThreadRcRebuildReq(int wdSlot) {
    if (m_rcCreateInRenderThread.load(std::memory_order_acquire)) {
        if (m_rcModeReq.load(std::memory_order_acquire) == 0) {
            waitRtWake(5);   // 序14: 等裁定沿（即时醒）
            return true;
        }
        fccWatchdogSetTimeout(wdSlot, 95000);
        createRenderContextInThread();
        fccWatchdogSetTimeout(wdSlot, 500);
        waitRtWake(1);   // 序14: 等请求沿（即时醒）
        return true;
    }
    return false;
}

// ── GPU升降级域(refine3项19 Z2纯搬运拆分): 请求消费+首帧让路(2s护栏) ──
// ── GPU interop 升/降级请求 — 在本线程执行 ──
void VideoPlayer::renderThreadGpuModeReq(int wdSlot) {
    // GL 上下文与 mpv 都由渲染线程独占; 主线程只置原子请求零 GL 操作。
    // （主线程同步执行 upgradeNv/downgrade 含 D3D 设备创建+OpenDevice,
    // 实测 19-290ms, 会造成切换卡顿与 NV 设备抖动楔死。）
    int gpuReq = m_gpuModeReq.exchange(0, std::memory_order_acq_rel);
    // (#2573出图根修) 升级让路首帧: 首帧尚未发布且视频已装载时, GPU
    // interop 升级(D3D11CreateDevice+WGL探测, epyc实测~720ms)会在本
    // 线程内先于首次渲染/发布执行 → 4K出图被拖到「升级+seek0冲洗+硬解
    // 重解」全部串行完成之后(实测1634ms)。让路: 请求放回, 先渲染发布
    // 首帧(SW锁存直显), 下一轮再消费升级(锁存帧续显, GL/硬解后台接管
    // = #2431「已发布则不打扰」原设计语义)。护栏(行为与旧版一致): 无
    // 视频/未装载/停靠请求 → 立即消费; 2s超时 → 照常消费。
    if ((gpuReq == 1 || gpuReq == 2) &&
        m_gpuPubCount.load(std::memory_order_relaxed) == 0 &&
        m_fileLoaded && m_hasVideo &&
        !m_parkReq.load(std::memory_order_acquire)) {
        const double nowS = (double)GetTickCount() / 1000.0;
        if (m_gpuReqDeferT0 <= 0.0)
            m_gpuReqDeferT0 = nowS;           // 开始让路计时
        else if (nowS - m_gpuReqDeferT0 <= 2.0) {
            m_gpuModeReq.store(gpuReq, std::memory_order_release);
            gpuReq = 0;                       // 让路本轮, 稍后消费
        } else {
            m_gpuReqDeferT0 = 0.0;            // 超时护栏: 照常消费
        }
    } else {
        m_gpuReqDeferT0 = 0.0;
    }
    if (gpuReq == 1 || gpuReq == 2) {
        // GPU升降级含D3D设备创建+GL probe(高负载可长) — 预算窗口(#9711)
        fccWatchdogSetTimeout(wdSlot, 30000);
        if (gpuReq == 1)
            handleGpuUpgradeInThread();
        else
            handleGpuDemoteInThread();
        fccWatchdogSetTimeout(wdSlot, 500);
    }
}


// ── 预热硬解切换域(refine3项19 Z2纯搬运拆分): #2431/#2608/#2573 软解→硬解
//    切回决策(AV1例外/起播意图/大帧冲洗武装) ──
void VideoPlayer::renderThreadWarmupHwdec() {
    // (#2431) 预热软解切回: 宿主D3D设备就绪后即把 hwdec 切回 auto-copy
    // — mpv 内部 D3D 设备此时为进程内第二+设备(创建快), 解码器重init
    // 全程在后台。两种触发: ①首帧已发布(画面已上屏, 锁存帧续显至硬解
    // 帧接管) ②预热暂停态(frame 0 软解慢如4K HEVC时, 首帧恰被 hwdec=no
    // 卡住 — 设备就绪立即切回, d3d11va 快解 frame 0, 免软解瓶颈传导到
    // 出图, 实测 ek 轮 present 后白等 ~670ms 根因)。
    if (m_warmupHwdecPending.load(std::memory_order_acquire) && m_mpv) {
        void* probeDev = nullptr;
        fccPluginGetDx11Device(&probeDev, nullptr);
        // (#2608) 设备就绪后延迟 3s 再切, 窗口内等"起播意图"到达:
        // 启动 showImage 的 promote 常在设备就绪后数 ms~数百 ms 内到达,
        // 若抢先切换, 起播后 mpv 忙于解码器重建(实测 360-900ms 零新帧) →
        // 风主看到的"第一帧卡顿"。意图到达即放弃切换, 保持软解播放;
        // 窗口过后仍无起播意图(主界面闲置)则切硬解, 零播放零感知。
        bool doSwitch = false;
        if (probeDev) {
            if (m_playIntent.load(std::memory_order_acquire)) {
                // (#2608) 起播中切换 = mpv 重建解码器, 首帧显示后零新帧 →
                // 风主实测的"第一帧卡顿"。小/中帧一律保持软解(1080p 软解
                // 实测 150 帧无一次 dt>50ms); 大帧(≥8Mpx)例外: 4K 软解跟
                // 不上帧率, 必须切硬解(代价一次重建, 远比幻灯片可接受)。
                const long long px = (long long)m_frameW * m_frameH;
                if (px >= 8000000LL) {
                    videoGpuLog("[视频] #2608 起播中但大帧(%lldpx): 切硬解"
                                "(4K 软解跟不上帧率) [inst=%p]\n",
                                px, (void*)this);
                    doSwitch = true;
                } else {
                    m_warmupHwdecPending.store(false, std::memory_order_release);
                    m_hwdecSwitchArmMs.store(0, std::memory_order_release);
                    videoGpuLog("[视频] #2608 起播意图已确立: 保持软解, 放弃硬解切换"
                                "(免播放中重建冻结; 换文件时前置切回硬解) [inst=%p]\n",
                                (void*)this);
                }
            } else {
                const uint32_t armMs = m_hwdecSwitchArmMs.load(std::memory_order_acquire);
                const uint32_t nowMs = GetTickCount();
                if (!armMs) {
                    m_hwdecSwitchArmMs.store(nowMs, std::memory_order_release);
                    videoGpuLog("[视频] #2608 设备就绪: 武装延迟切换"
                                "(3s内等起播意图) [inst=%p]\n", (void*)this);
                } else if (nowMs - armMs >= 3000) {
                    doSwitch = true;
                }
            }
        }
        if (doSwitch) {
            m_warmupHwdecPending.store(false, std::memory_order_release);
            m_hwdecSwitchArmMs.store(0, std::memory_order_release);
            videoGpuLog("[视频] #2608 预热软解完成清除pending [inst=%p]\n", (void*)this);
            // (#2573) AV1 × 无硬解能力 → 保持 hwdec=no 纯软解: 免
            // auto-copy 的 nvdec AV1 帧失败风暴(实测渲染线程被 mpv
            // 内部锁阻塞 ~800ms, 旧"hwdec-codec=no,av1"排除设置因
            // 选项不存在从未生效)。软解锁存帧直出, 零拆建零风暴。
            char* cs = m_mpv ?
                mpv_get_property_string(m_mpv, "current-tracks/video/codec") : nullptr;
            const bool av1NoHw = cs && strcmp(cs, "av1") == 0 &&
                !vpAv1HwdecUsable((ID3D11Device*)probeDev);
            if (av1NoHw) {
                videoGpuLog("[视频] #2431 预热软解保持: AV1无硬解能力, "
                            "hwdec=no 免解码器重init风暴(codec=%s)\n", cs);
                if (cs) mpv_free(cs);
            } else {
                if (cs) mpv_free(cs);
                // (#2512) 软适配器(无GPU)不折腾: auto-copy 探测必败, 保持 no
                m_hwdecSwitchTickMs.store(GetTickCount(), std::memory_order_release);   // (#2608) 解码器重建窗口起点
                vpApplyHwdec(m_mpv, vpHwdecCopyMode());
                // (#2431) 未发布+已装载(先行预热期): seek 0 强制 mpv 冲洗解码器
                // 并以 auto-copy(d3d11va) 重解 frame 0 — 慢软解场景(4K级大帧,
                // 实测400-900ms)不冲洗则出图被在途软解拖住。中小帧相反:
                // (#2573实测)在途软解(~300ms内)先于 d3d11va 重init(进程内第2
                // 设备~400-600ms)完成 → 冲洗反拖~650ms, 等锁存直显更快。
                // 已发布则不打扰(锁存帧续显, 解码器后台自然重init)。
                // (#2573出图根修) 首帧已在渲染队列(UPDATE_FRAME待消费)时免
                // 冲洗 — 此时seek0会丢弃已解好的frame0再硬解重解(+~500ms),
                // 实测4K预热软解131ms完成、帧在队列等待, 冲洗纯属自残。
                const long long px = (long long)m_frameW * m_frameH;
                const bool frameWaiting =
                    m_mpvGl && (mpv_render_context_update(m_mpvGl) &
                                MPV_RENDER_UPDATE_FRAME);
                videoGpuLog("[视频] #2573 切回诊断: %dx%d px=%lld "
                            "loaded=%d pub=%u wait=%d\n",
                            m_frameW, m_frameH, px, (int)m_fileLoaded,
                            m_gpuPubCount.load(std::memory_order_relaxed),
                            (int)frameWaiting);
                // (#2573) 仅"尺寸已知且≥8Mpx"才武装冲洗: px==0(尺寸未知)时
                // 一律走锁存续显 — 否则小文件(实测mt.mp4)在尺寸未上报时被
                // 误冲洗, seek0同步命令阻塞渲染线程~1s+硬解重init = 首帧
                // 短暂卡顿(风主实测)。软解瓶颈兜底只属大帧场景。
                if (!vpIsSoftwareAdapter() && !frameWaiting &&
                    m_gpuPubCount.load(std::memory_order_relaxed) == 0 &&
                    m_fileLoaded && px >= 8000000LL) {
                    // (#2573出图根修) 改武装式: 不立即冲洗 — 起播unpause后
                    // mpv推帧与render线程存在µs级竞态, 立即seek0会误杀即将
                    // 到达的已解好frame0(实测4K预热软解131ms即完成)。50ms
                    // 窗口仅防"帧已解码即将入队"的竞态; 超窗未发布(4K HEVC
                    // 软解实测1.2-1.4s, 等软解必超预算)即由消费点冲洗走硬解
                    // (冲洗后链路实测110-390ms)。
                    m_warmupSeek0DeadlineMs.store(GetTickCount() + 50,
                                                  std::memory_order_relaxed);
                    videoGpuLog("[视频] #2431 预热软解完成: 切回auto-copy"
                                "(50ms内首帧未发布则seek0冲洗走硬解)\n");
                } else {
                    videoGpuLog("[视频] #2431 预热软解完成: 切回hwdec=auto-copy"
                                "(解码器后台重init, 锁存帧续显%s)\n",
                                frameWaiting ? ", 首帧在队免冲洗" : "");
                }
            }
        }
    }
}

// ── 心跳域(refine3项19 Z2纯搬运拆分): 渲染线程每~5s诊断日志(计数器thread_local已提升文件级) ──
// 诊断: 渲染线程心跳(每~5s), 打印各闸门状态与UPDATE_FRAME命中统计,
// 定位「发布率日志从未出现」时线程究竟停在哪个 continue 分支
void VideoPlayer::renderThreadHeartbeat() {
    s_rtUpdateCalls++;
    if ((++s_rtBeat % 5000) == 0) {
        int paused = 0;
        char* hw = m_mpv ? mpv_get_property_string(m_mpv, "hwdec-current") : nullptr;
        if (m_mpv) mpv_get_property(m_mpv, "pause", MPV_FORMAT_FLAG, &paused);
        LOGD("[视频] 渲染线程心跳: update调用=%llu 帧标志命中=%llu 闸门跳过(loaded=%llu reconfig=%llu path=%llu basename=%llu) ver=%llu fileLoaded=%d reconfig=%d %dx%d pause=%d hwdec=%s standby=%d lite=%d\n",
             (unsigned long long)s_rtUpdateCalls, (unsigned long long)s_rtFrameFlags,
             (unsigned long long)s_rtGateSkipLoaded, (unsigned long long)s_rtGateSkipReconfig,
             (unsigned long long)s_rtGateSkipPath, (unsigned long long)s_rtGateSkipBasename,
             (unsigned long long)m_frameVersion.load(std::memory_order_relaxed),
             (int)m_fileLoaded, (int)m_videoReconfigured, m_frameW, m_frameH,
             paused, hw ? hw : "(none)", (int)m_standby,
             (int)(m_gpu ? m_gpu->lite() : -1));
        if (hw) mpv_free(hw);
    }
}

// ── GL看门狗域(refine3项19 Z2纯搬运拆分): frame-step步进断言窗口 +
//    GPU秒切看门狗(350ms踢帧/1000ms回退replace) + #9668首帧看门狗 ──
void VideoPlayer::renderThreadGlWatchdogs() {
    // promote 秒切看门狗 — tryEnableGpuInterop 热切换 GL 后若 mpv
    // 迟迟不推 UPDATE_FRAME（旧观察：4K 黑屏），frame-step 强制一帧；
    // 仍无则回退旧 loadfile replace 兜底（渲染线程独占 mpv，安全下发）。
    // 已有 GPU 帧发布（计数前进）即解除监视。
    // 门卫去掉 m_gpuInterop 要求 — SW 自恢复（recoverFromGpuWedge）
    // 重建 render context 后 mpv 同样可能不再推 UPDATE_FRAME（已知
    // 行为），恢复路径显式武装本看门狗；SW-from-init 槽从不武装不受影响。
    // frame-step 步进断言窗口 — mpv playloop 处理完 step_frames 后会
    // 强制 set_pause(true)（防止步进期间帧被跳过的 mpv 内建语义）。watchdog
    // 紧随 frame-step 写的一次性 pause=no 若早于该强制暂停执行（软解重建+
    // 慢速解码时几乎必然），会被它覆盖 → mpv 永久 Paused、画面冻结
    // （实测 5K@64fps：ver=2 后 5000 循环 0 帧发布，心跳恒 pause=1）。
    // 改为窗口期内每轮循环比对「目标播放状态 vs mpv 实际 pause」：期望播放
    // （m_paused==false）而 mpv 实际 paused → 重写 pause=no。窗口 1.5s
    // （足够软解一帧）后自动关闭；用户此后主动暂停经 setPaused 同步
    // m_paused=true → 断言条件不成立，不会误解除用户暂停。
    // 独立于 m_glSwitchT0Ms 武装状态：发布计数前进解除监视后窗口仍生效
    // （step 帧的「发布前进」恰发生在强制暂停之前，二者顺序不可依赖）。
#ifdef _WIN32
    if (m_glAssertUntilMs.load(std::memory_order_relaxed) && m_mpv) {
        uint32_t nowMs = (uint32_t)GetTickCount();
        uint32_t until = m_glAssertUntilMs.load(std::memory_order_relaxed);
        if ((int32_t)(nowMs - until) >= 0) {
            m_glAssertUntilMs.store(0, std::memory_order_relaxed);
        } else if (!m_paused) {
            int mpvPaused = 0;
            if (mpv_get_property(m_mpv, "pause", MPV_FORMAT_FLAG, &mpvPaused) >= 0 &&
                mpvPaused) {
                mpv_set_property_string(m_mpv, "pause", "no");
                static thread_local int s_assertLog = 0;
                if (++s_assertLog <= 3)
                    videoGpuLog("[视频] 看门狗断言: mpv被步进强制暂停, 重写pause=no (#%d)\n",
                                s_assertLog);
            }
        }
    }

    if (m_videoEnabled && m_mpv &&
        m_glSwitchT0Ms.load(std::memory_order_relaxed)) {
        // 不再要求 m_hasVideo —— 事件丢失时它同样是 false（直开2K
        // 无画面路径），看门狗会整体失效。武装时已确认过视频存在。
        uint32_t glT0 = m_glSwitchT0Ms.load(std::memory_order_relaxed);
        if (glT0) {
            if (m_gpuPubCount.load(std::memory_order_relaxed) !=
                m_glPubAtSwitch.load(std::memory_order_relaxed)) {
                m_glSwitchT0Ms.store(0, std::memory_order_relaxed);
            } else {
                uint32_t el = (uint32_t)GetTickCount() - glT0;
                int stage = m_glKickStage.load(std::memory_order_relaxed);
                if (stage == 0 && el >= 350) {
                    m_glKickStage.store(1, std::memory_order_relaxed);
                    const char* step[] = {"frame-step", nullptr};
                    mpv_command(m_mpv, step);
                    // frame-step 会顺带暂停播放（mpv 语义：pause+步进一帧）。
                    // 立即解除暂停，恢复"边播边等"状态；若这一步踢活了渲染管线，
                    // UPDATE_FRAME 恢复推送 → 发布计数前进 → 看门狗解除。
                    mpv_set_property_string(m_mpv, "pause", "no");
                    // mpv playloop 处理完 step_frames 后会再次强制暂停
                    // （覆盖上面的一次性 pause=no → 永久冻结）。开 1.5s 断言
                    // 窗口，窗口期内持续比对并恢复播放状态（见上方断言块）。
                    m_glAssertUntilMs.store((uint32_t)GetTickCount() + 1500,
                                            std::memory_order_relaxed);
                    videoGpuLog("[视频] GPU秒切看门狗: 350ms无GPU帧, frame-step踢一帧(+断言窗口1.5s)\n");
                } else if (stage == 1 && el >= 1000) {
                    m_glKickStage.store(2, std::memory_order_relaxed);
                    m_glSwitchT0Ms.store(0, std::memory_order_relaxed);
                    // 回退旧 replace 语义：完整重建硬解+GL vo（3e04ba437 行为）
                    m_pendingPause = false;
                    m_pendingPauseCmd.store(0, std::memory_order_release);
                    m_paused = false;
                    m_fileLoaded = false;
                    m_videoReconfigured = false;
                    m_sawFirstReconfigAfterLoad.store(false, std::memory_order_release);
                    m_hwdecLogged = false;
                    std::string p = m_currentPath;
                    const char* args[] = {"loadfile", p.c_str(), "replace", nullptr};
                    int r = mpv_command_async(m_mpv, 0, args);
                    videoGpuLog("[视频] GPU秒切看门狗: 1000ms无GPU帧, 回退loadfile replace ret=%d: %s\n",
                                r, p.c_str());
                }
            }
        }
    }
#endif

    // #9668: 首帧看门狗 — 视频轨"硬解假死"运行期自适应（细节见
    // firstFrameWatchTick 注释）；纯音频/待命槽不参与。
#ifdef _WIN32
    if (m_videoEnabled && m_hasVideo && !m_standby)
        firstFrameWatchTick((uint32_t)GetTickCount());
#endif
}


// ── 渲染闸门域(refine3项19 Z2纯搬运拆分): loaded/reconfig/path三道硬门
//    (闸门拦下continue→false, 全过→true) ──
bool VideoPlayer::renderThreadRenderGatesOk() {
    if (!m_fileLoaded || m_frameW <= 0 || m_frameH <= 0 || !m_videoReconfigured) {
        // UPDATE_FRAME 已置位但尚未可渲染：休眠，避免音乐关视频轨时空转抢 CPU
        s_rtGateSkipLoaded++;
        waitRtWake(1);   // 序14: 等 FILE_LOADED/reconfig 沿（即时醒）
        return false;
    }

    // 关键硬门：必须等到「本 loadFile 之后」的首个 VIDEO_RECONFIG 才允许渲染。
    // 否则 mpv渲染上下文仍可能持上一文件 B 的解码帧纹理，render_context_render
    // 会把 B 像素写入我们的缓冲——表现为「跳过的视频帧后来插在另外两个
    // 视频之间」。m_sawFirstReconfigAfterLoad 在 loadFile 中被清零，仅由本线程在
    // 收到
    // VIDEO_RECONFIG 时置位。由于 loadFile 在 loadfile 之前 stopRenderThread +
    // 排空事件队列，B 的 teardown reconfig 不可能进入新渲染线程。
    if (!m_sawFirstReconfigAfterLoad.load(std::memory_order_acquire)) {
        s_rtGateSkipReconfig++;
        waitRtWake(1);   // 序14: 等 VIDEO_RECONFIG 沿（即时醒）
        return false;
    }

    // 最后一道防线：仅当 FILE_LOADED 已为本路径设置 m_loadedPath、且仍等于
    // m_currentPath 时才渲染并 publish 像素。mpv 通知事件不带 tag（client.h
    // L122-125），无法在事件层区分新旧文件；任何迟到的上一文件残留状态即便
    // 满足上面的前置条件，也会在此被拦下，不会把另一文件帧 publish 到当前路径。
    if (m_loadedPath.empty() || m_loadedPath != m_currentPath) {
        waitRtWake(1);   // 序14: 等 loadFile 落定沿（即时醒）
        return false;
    }
    return true;
}

// ── 尺寸裁定域(refine3项19 Z2纯搬运拆分): GPU显示矩形等待/预读自渲染封顶
//    (等主线程尺寸continue→false, 成功→true) ──
bool VideoPlayer::renderThreadResolveRenderSize(int& w, int& h) {
    w = m_asyncRenderW.load();
    h = m_asyncRenderH.load();
#ifdef _WIN32
    if (m_gpuInterop && m_gpu && !m_gpu->lite()) {
        // GPU 渲染尺寸 = 主线程显示矩形（acquireGpuFrame 已封顶写入
        // m_asyncRenderW/H，与 SW 路径同源）— 4K 竖屏不再按源分辨率 2160x3928
        // 渲染（mpv GL render / NV blit / 主线程 CopyResource / 展示纹理重建
        // 成本均 ∝ 像素数，实测全分辨率发布率崩到 2-3fps）。显示矩形与片源
        // 等比（baseW/H×scale 由 frameW/H 推出），mpv GL 全幅适配 FBO 无
        // letterbox；旋转由 mpv 内部完成（video-rotate=0）。
        // 刚 promote 尺寸未就绪时短等主线程提供（renderVideoFrame 每帧都
        // 会调用 acquireGpuFrame），超时回退显示尺寸 — 仅影响切换后首帧。
        // （lite 预读槽不走此分支：用下方预读尺寸锁存首帧）
        w = m_asyncRenderW.load(std::memory_order_relaxed);
        h = m_asyncRenderH.load(std::memory_order_relaxed);
        if (w <= 0 || h <= 0) {
            for (int spins = 0; spins < 40; ++spins) {
                if (!m_renderThreadRunning.load(std::memory_order_relaxed))
                    break;
                waitRtWake(1);   // 序14: 等主线程尺寸沿（acquireGpuFrame 置位即醒）
                w = m_asyncRenderW.load(std::memory_order_relaxed);
                h = m_asyncRenderH.load(std::memory_order_relaxed);
                if (w > 0 && h > 0)
                    break;
            }
            if (w <= 0 || h <= 0) {
                // 兜底: 显示尺寸（元数据 90/270 时对调宽高）
                w = frameW();
                h = frameH();
            }
        }
        if (w <= 0 || h <= 0) {
            waitRtWake(1);   // 序14: 等主线程尺寸沿（即时醒）
            return false;
        }
    } else
#endif
    if (w <= 0 || h <= 0) {
        // 播放槽：等主线程给出目标尺寸（音乐关轨时保持 0，勿 busy-spin）
        // 预读槽：主线程不会调 renderToSW，用片源尺寸自渲染以锁存 firstFrameReady
        // (#2431) 启动预热期播放槽同自渲染预锁存：主线程首轮 acquire 前
        // (m_asyncRenderW==0, DX11/showImage 未到) 以片源尺寸(边长封顶1920)
        // 自渲染 frame 0 入 SW 三缓冲 — promote 后首轮 acquireNewSWFrame
        // 立即命中锁存帧上屏, 首帧出图≈max(设备就绪,装载) + 上传ε; 原逻辑
        // 此处 Sleep 等主线程尺寸, 预热期 UPDATE_FRAME(frame 0) 白白过期,
        // 首帧视觉延到 promote 后才首渲+发布(实测尾部 440~900ms)。主线程
        // 一旦提供过尺寸(m_asyncRenderW>0)即回归原精确尺寸等待语义。
        const bool mainProvided =
            m_asyncRenderW.load(std::memory_order_relaxed) > 0;
        if ((!m_standby && mainProvided) || !m_videoEnabled) {
            waitRtWake(1);   // 序14: 等主线程尺寸沿（即时醒，勿 busy-spin）
            return false;
        }
        w = m_frameW;
        h = m_frameH;
        // 自渲染(预读槽/预热期播放槽)限制边长，避免双实例各持一份 5K 纹理
        const int maxEdge = 1920;
        if (w > maxEdge || h > maxEdge) {
            const float s = (float)maxEdge / (float)((w > h) ? w : h);
            w = (std::max)(1, (int)(w * s));
            h = (std::max)(1, (int)(h * s));
        }
#ifdef _WIN32
    } else if (!m_gpuInterop) {
#else
    } else {
#endif
        // (#2654风主令#12504) 播放期不再降 SW 渲染分辨率：目标尺寸就是主线程
        // 传入的显示矩形(m_asyncRenderW/H)，capSwDims 的 1920x1080 硬顶会把
        // 4K竖屏 972x1728 压到 606x1080（画面被 GPU 放大=清晰度损失）。
        if (m_swScale < 0.999f) {
            int sw = (std::max)(2, (int)(w * m_swScale) & ~1);
            int sh = (std::max)(2, (int)(h * m_swScale) & ~1);
            w = sw; h = sh;
        }
    }
    return true;
}


// ── 帧渲染域(refine3项19 Z2纯搬运拆分): GPU interop/lite锁存/SW三路分派
//    (分支内退避continue→return false, 成功落到函数尾return true) ──
bool VideoPlayer::renderThreadRenderFrame(int w, int h, FrameBuf& fb, int writeIdx) {
#ifdef _WIN32
    if (m_gpuInterop && m_gpu && !m_gpu->lite()) {
        m_gpu->tickRetire();
        if (m_gpu->width() != w || m_gpu->height() != h) {
            for (int spins = 0; m_mainReading.load(std::memory_order_acquire) >= 0 && spins < 50; ++spins)
                waitRtWake(1);   // 序14: 等主线程释放读槽沿（即时醒）
            if (!m_gpu->ensureSize(w, h)) {
                waitRtWake(16);   // 序14: 退避等待（事件先到即重试）
                return false;
            }
        }
        if (!m_gpu->begin(writeIdx)) {
            waitRtWake(16);   // 序14: 退避等待（事件先到即重试）
            return false;
        }
        unsigned targetFbo = m_gpu->drawFbo();
        if (!targetFbo)
            targetFbo = m_gpu->fbo(writeIdx);
        mpv_opengl_fbo mpvFbo;
        mpvFbo.fbo = (int)targetFbo;
        mpvFbo.w = w;
        mpvFbo.h = h;
        mpvFbo.internal_format = 0;
        int flipY = 0;
        int blockFlag = 0;
        mpv_render_param renderParams[] = {
            {MPV_RENDER_PARAM_OPENGL_FBO, &mpvFbo},
            {MPV_RENDER_PARAM_FLIP_Y, &flipY},
            {MPV_RENDER_PARAM_BLOCK_FOR_TARGET_TIME, &blockFlag},
            {MPV_RENDER_PARAM_INVALID, nullptr}
        };
        LARGE_INTEGER tR0, tR1, qfreq;
        QueryPerformanceFrequency(&qfreq);
        QueryPerformanceCounter(&tR0);
        mpv_render_context_render(m_mpvGl, renderParams);
        bool gpuOk = m_gpu->end(writeIdx);
        QueryPerformanceCounter(&tR1);
        double renderMs = (double)(tR1.QuadPart - tR0.QuadPart) * 1000.0 / (double)qfreq.QuadPart;
        m_swRenderMsSum += renderMs;
        m_swRenderCount++;
        // #2540 GL render 性能自适应降级 — EMA 持续超 25ms(30fps 预算)
        // 且积累≥30帧 → 置楔死标志走 recoverFromGpuWedge 干净重建 SW。
        // 早于 fence 双超时楔死检测触发(避免楔死态的复杂恢复时序)。
        m_glRenderMsEma = (m_glRenderMsEma < 0.0)
            ? renderMs : (m_glRenderMsEma * 0.9 + renderMs * 0.1);
        if (++m_glRenderN >= 30) {
            if (m_glRenderMsEma > 25.0) {
                videoGpuLog("[视频] #2540 GL render EMA=%.1fms 超25ms预算(30fps) "
                            "持续30帧 — GL像素吞吐不足(Intel GL驱动4K实测55-87ms), "
                            "主动降级SW渲染(硬解copy+CPU转换, 流畅优先)\n",
                            m_glRenderMsEma);
                m_gpuWedgeTripped.store(true, std::memory_order_release);
            }
            m_glRenderN = 0;
        }
        mpv_render_context_report_swap(m_mpvGl);
        fb.pixels.clear();
        if (!gpuOk) {
            // 楔死触发检测 — end() 连续 N 次"双 fence 超时"= 本 GL
            // 上下文命令队列被驱动永久楔死（围栏永不信号；实测 4K NV-DX
            // interop 一旦楔死，后续 ensureSize/丢帧/watchdog replace 都
            // 无法排空队列）。置位后本线程停靠，主线程
            // vp_acquire_gpu_frame→recoverFromGpuWedge() 拆 interop 换 SW。
            if (m_gpu->wedgeStreak() >= kWedgeTripStreak) {
                m_gpuWedgeTripped.store(true, std::memory_order_release);
                videoGpuLog("[视频] GPU楔死: 连续%d次GL fence双超时(队列永久阻塞), "
                            "触发SW自恢复(渲染线程停靠, 等待主线程拆interop)\n",
                            m_gpu->wedgeStreak());
            }
            waitRtWake(16);   // 序14: 退避等待（事件先到即重试）
            return false;
        }
        static DWORD s_hwLogT = 0;
        DWORD nowHw = GetTickCount();
        if (!m_hwdecLogged || (nowHw - s_hwLogT) >= 2000) {
            m_hwdecLogged = true;
            s_hwLogT = nowHw;
            char* hw = mpv_get_property_string(m_mpv, "hwdec-current");
            char* rot = mpv_get_property_string(m_mpv, "video-rotate");
            LOGD("[视频] GPU硬解 render=%.2fms %dx%d hwdec-current=%s rotate=%s interop=%s\n",
                 renderMs, w, h, hw ? hw : "(none)", rot ? rot : "?",
                 m_gpu->interopName());
            pluginLog("[视频] GPU硬解 render=%.2fms %dx%d hwdec-current=%s rotate=%s interop=%s\n",
                      renderMs, w, h, hw ? hw : "(none)", rot ? rot : "?",
                      m_gpu->interopName());
            videoGpuLog("[视频] GPU硬解 render=%.2fms %dx%d hwdec-current=%s rotate=%s interop=%s\n",
                        renderMs, w, h, hw ? hw : "(none)", rot ? rot : "?",
                        m_gpu->interopName());
            // 硬解回退软解的明确提示 —— nvdec/d3d11va 对
            // 超出硬件上限的文件（如宽>4096 的 H264）双双失败，mpv 静默回退
            // 软解，仅 hwdec-current=no 一处迹象，用户只看到"卡顿"。
            if (hw && strcmp(hw, "no") == 0) {
                LOGW("[视频] ⚠ 硬解不可用(超出解码器上限或驱动拒绝), 已回退软解"
                     "(vd-lavc-threads=auto): 如仍卡顿属CPU软解能力上限\n");
                pluginLog("[视频] ⚠ 硬解不可用(超出解码器上限或驱动拒绝), 已回退软解"
                          "(vd-lavc-threads=auto): 如仍卡顿属CPU软解能力上限\n");
            }
            if (hw) mpv_free(hw);
            if (rot) mpv_free(rot);
        }
    } else if (m_gpuInterop && m_gpu) {
        // lite-GL 首帧锁存（预读槽）：mpv 画进普通 GL FBO，glReadPixels
        // 回读到 SW 三缓冲 → firstFrameReady 锁存 + 主线程 SW 消费管线兼容。
        // GL render context 与晋升后同一实例（upgradeNv 只补 interop）—
        // 晋升时无 ctx 重建、无 replace、解码器/vo 状态原样延续 → 秒切。
        // 播放槽过渡期（promote 后 GPU 升级完成前）也走本分支逐帧
        // latch — 封顶到 SW 管线上限，防 4K 显示矩形下 glReadPixels 每帧
        // 33MB 的带宽尖峰拖慢主线程纹理上传（与 capSwDims 同源策略）。
        // (#2654风主令#12504) 播放槽过渡期(lite锁存)不再封顶到1080 —— 按显示矩形
        // 满分辨率回读；仅预读槽(standby)保留封顶，防池内多实例各持一份 4K 缓冲。
        if (m_standby)
            capSwDims(w, h);
        if (!m_gpu->ensureLatchTarget(w, h)) {
            waitRtWake(16);   // 序14: 退避等待（事件先到即重试）
            return false;
        }
        mpv_opengl_fbo mpvFbo;
        mpvFbo.fbo = (int)m_gpu->latchFbo();
        mpvFbo.w = w;
        mpvFbo.h = h;
        mpvFbo.internal_format = 0;
        // flipY 必须=0。mpv FLIP_Y=0 画进 FBO 时内存 row0=画面顶部
        // （与 GPU interop 分支同约定：该内容经共享纹理 CopyResource 后显示
        // 正确，本分支基线截图红顶蓝底实证）；glReadPixels 从 row0 起按内存
        // 行序回读 → 缓冲即顶朝下，与 SW_POINTER/更新纹理语义一致，消费端
        // updateTextureData 直传即正确。flipY=1 会让 mpv 多翻一次 → 锁存帧
        // 整体上下颠倒 —— promote 秒切显示锁存首帧、GPU 升级失败保持 lite
        // 期间全部走本分支，快速切换时表现为"视频上下颠倒"。
        int flipY = 0;
        int blockFlag = 0;
        mpv_render_param renderParams[] = {
            {MPV_RENDER_PARAM_OPENGL_FBO, &mpvFbo},
            {MPV_RENDER_PARAM_FLIP_Y, &flipY},
            {MPV_RENDER_PARAM_BLOCK_FOR_TARGET_TIME, &blockFlag},
            {MPV_RENDER_PARAM_INVALID, nullptr}
        };
        LARGE_INTEGER tR0, tR1, qfreq;
        QueryPerformanceFrequency(&qfreq);
        QueryPerformanceCounter(&tR0);
        mpv_render_context_render(m_mpvGl, renderParams);
        size_t needSize = (size_t)w * h * 4;
        if (fb.pixels.size() < needSize)
            fb.pixels.resize(needSize);
        bool latchOk = m_gpu->latchRead(w, h, fb.pixels.data());
        QueryPerformanceCounter(&tR1);
        double renderMs = (double)(tR1.QuadPart - tR0.QuadPart) * 1000.0 / (double)qfreq.QuadPart;
        m_swRenderMsSum += renderMs;
        m_swRenderCount++;
        mpv_render_context_report_swap(m_mpvGl);
        if (!latchOk) {
            waitRtWake(16);   // 序14: 退避等待（事件先到即重试）
            return false;
        }
    } else
#endif
    {
        size_t needSize = (size_t)w * h * 4;
        if (fb.pixels.size() < needSize)
            fb.pixels.resize(needSize);
        int swSize[2] = {w, h};
        const char* swFormat = "rgba";
        size_t swStride = (size_t)w * 4;
        mpv_render_param renderParams[] = {
            {MPV_RENDER_PARAM_SW_SIZE, swSize},
            {MPV_RENDER_PARAM_SW_FORMAT, (void*)swFormat},
            {MPV_RENDER_PARAM_SW_STRIDE, &swStride},
            {MPV_RENDER_PARAM_SW_POINTER, fb.pixels.data()},
            {MPV_RENDER_PARAM_INVALID, nullptr}
        };
        LARGE_INTEGER tR0, tR1, qfreq;
        QueryPerformanceFrequency(&qfreq);
        QueryPerformanceCounter(&tR0);
        mpv_render_context_render(m_mpvGl, renderParams);
        QueryPerformanceCounter(&tR1);
        double renderMs = (double)(tR1.QuadPart - tR0.QuadPart) * 1000.0 / (double)qfreq.QuadPart;
        if (m_swLastRenderT > 0) {
            double gapMs = tR0.QuadPart * 1000.0 / (double)qfreq.QuadPart - m_swLastRenderT;
            if (gapMs > 0 && gapMs < 10000) { m_swGapMsSum += gapMs; m_swGapCount++; }
        }
        m_swLastRenderT = tR1.QuadPart * 1000.0 / (double)qfreq.QuadPart;
        m_swRenderMsSum += renderMs;
        m_swRenderCount++;
        mpv_render_context_report_swap(m_mpvGl);
    }
    return true;
}


// ── 发布闸门域(refine3项19 Z2纯搬运拆分): 路径/basename双闸
//    (闸门拦下continue→false; 通过闸门的curPath输出供发布域) ──
bool VideoPlayer::renderThreadPublishGateOk(std::string& curPath) {
    // Belt-and-suspenders：即便 processMpvEvents 已加路径校验，仍要在 publish 前
    // 再确认一次本帧属于当前路径。mpv 异步管道里仍可能夹杂上一文件的解码状态，
    // 在 FILE_LOADED 校验通过之后、本帧渲染之前，主线程也可能再次 loadFile 改 path。
    // 此时把像素 publish 出去会把邻居帧盖上当前 epoch —— 表现为「跳过的视频帧
    // 后来插在另外两个视频之间」。校验失败则丢弃这一帧，不更新 ready/version。
    const std::string loadedPath = m_loadedPath;
    curPath = m_currentPath;
    if (loadedPath.empty() || loadedPath != curPath) {
        s_rtGateSkipPath++;
        return false;
    }

    // Option B: 后置 filename 闸门。上面 m_loadedPath==m_currentPath 只证明
    // FILE_LOADED 已为我们认定的当前路径触发；但 mpv 的渲染上下文内部纹理仍
    // 可能是上一文件 B 的解码帧（teardown 时 mpv_render_context_render 不会
    // 清空内部纹理）。render 线程把 D 的 epoch 戳到 B 的像素上即邻居帧泄漏。
    // 这里在 publish 前直接问 mpv：「你现在播放的文件叫什么名字」，
    // 与 m_currentPath 的 basename 比对，作为运行期硬门，捕捉任何事件顺序混乱。
    // 注意：mpv "filename" 是 basename（不含目录），所以做 basename-basename 比较。
    char* fn = m_mpv ? mpv_get_property_string(m_mpv, "filename") : nullptr;
    if (!fn || !fn[0]) {
        // 空指针/空串：mpv 正在切换或尚未确定，保守丢弃
        if (fn) mpv_free(fn);
        return false;
    }
    std::string mpvFn(fn);
    mpv_free(fn);
    // 提取 m_currentPath 的 basename（同时认 \ 与 /）
    std::string curBase;
    if (!curPath.empty()) {
        size_t slash = curPath.find_last_of("\\/");
        curBase = (slash == std::string::npos) ? curPath : curPath.substr(slash + 1);
    }
    if (curBase.empty() || mpvFn != curBase) {
        s_rtGateSkipBasename++;
        return false;
    }
    return true;
}

// ── 帧发布域(refine3项19 Z2纯搬运拆分): epoch戳+出生证+首帧沿+扣留放行+
//    帧追踪(#2608)+SW自恢复首帧+GPU路径1s发布率 ──
void VideoPlayer::renderThreadPublishFrame(int w, int h, FrameBuf& fb, int writeIdx,
                                           const std::string& curPath) {
    // Publish under current pathEpoch so loadFile/stop 作废后旧像素不可 blit
    const uint64_t epoch = m_pathEpoch.load(std::memory_order_acquire);
    // 帧出生证：把通过全部闸门（loadedPath==currentPath==basename）的路径
    // 直接写进像素所属的 FrameBuf。主线程 copyLatestSW/renderToSW 读出时
    // 与期望路径直接比对，不再依赖 epoch/loadedPath 等间接状态。
    // 这里 curBase 已经和 mpv 实际 filename 比对一致，是像素归属的真相。
    fb.path = curPath;
    m_renderIdx.store(writeIdx);
    m_readyEpoch.store(epoch, std::memory_order_release);
    m_latestReady.store(writeIdx, std::memory_order_release);
    m_frameVersion.fetch_add(1, std::memory_order_release);
    m_firstFrameReady = true;
    if (!m_firstReadyMs) m_firstReadyMs = GetTickCount();   // (#2665无缝) 首帧时刻(退役销毁/退场上屏裕量基准)
    m_fileChanged = false;
    // 通用发布计数（GPU/SW/lite 同点）— 秒切看门狗与
    // SW 自恢复看门狗都以"发布计数前进"为解除依据。
    m_gpuPubCount.fetch_add(1, std::memory_order_relaxed);
    // (#2654) 唤醒主循环：新帧已就绪 → 等待该句柄的节流立即返回并消费
    signalFramePublished();
    // (#2635) 起播扣留放行: 切回硬解+seek冲洗后的第一个新帧已发布,
    // decoder 已定型 — 放行 unpause, 首帧出现即流畅播放。
    if (m_holdUnpauseTillFirstFrame.load(std::memory_order_acquire)) {
        const uint32_t swTick = m_hwdecSwitchTickMs.load(
            std::memory_order_relaxed);
        if (!swTick || GetTickCount() >= swTick) {
            m_holdUnpauseTillFirstFrame.store(false,
                                              std::memory_order_release);
            m_pendingPauseCmd.store(0, std::memory_order_release);
            kickPendingControls();
            videoGpuLog("[视频] #2635 硬解首帧已发布, 放行unpause\n");
        }
    }
    // (#2608) 第一帧卡顿逐帧追踪: 发布点记录, 前150帧(5s@30fps)全序列。
    // dt=距上帧间隔(卡顿=>50ms 直接可见), tp=视频时间线位置,
    // 缓冲暂停=paused-for-cache(demux欠载), std=待命槽实例(预读), 与文件名关联的差异将逐帧呈现。
    {
        const int tlN = m_tlTraceN.load(std::memory_order_relaxed);
        if (tlN >= 0 && tlN < 150) {
            const uint32_t tlNow = GetTickCount();
            const uint32_t tlLast = m_tlTraceLastMs.load(std::memory_order_relaxed);
            const uint32_t tlDt = tlLast ? (tlNow - tlLast) : 0;
            m_tlTraceLastMs.store(tlNow, std::memory_order_relaxed);
            double tlTp = -1; int tlPfc = 0, tlPause = 0;
            if (m_mpv) {
                mpv_get_property(m_mpv, "time-pos", MPV_FORMAT_DOUBLE, &tlTp);
                mpv_get_property(m_mpv, "paused-for-cache", MPV_FORMAT_FLAG, &tlPfc);
                mpv_get_property(m_mpv, "pause", MPV_FORMAT_FLAG, &tlPause);
            }
            videoGpuLog("[帧序列#2608] n=%d dt=%ums tp=%.3f pause=%d 缓冲暂停=%d std=%d%s\n",
                        tlN, tlDt, tlTp, tlPause, tlPfc, (int)m_standby,
                        (tlDt > 50 && tlN > 0) ? " ←异常间隔" : "");
            if (m_tlTraceN.fetch_add(1, std::memory_order_relaxed) + 1 == 150)
                videoGpuLog("[帧序列#2608] 150帧窗口结束 tp=%.3f\n", tlTp);
        }
    }
    if (m_swRecoveryArmed.exchange(false, std::memory_order_relaxed))
        videoGpuLog("[视频] SW自恢复首帧已发布 %dx%d (渲染管线已恢复)\n", w, h);
#ifdef _WIN32
    if (m_gpuInterop && m_gpu && !m_gpu->lite()) {
        static int s_pub = 0;
        static DWORD s_t0 = 0;
        if (!s_t0) s_t0 = GetTickCount();
        s_pub++;
        // m_gpuPubCount 在公共发布点统一计数（GPU/SW/lite 都算）—
        // SW 自恢复后看门狗解除依据同样是"有帧发布"。
        DWORD now = GetTickCount();
        if (now - s_t0 >= 1000) {
            videoGpuLog("[视频] GPU路径: 1s 发布=%d\n", s_pub);
            s_pub = 0;
            s_t0 = now;
        }
    }
#endif
}

// ── SW渲染诊断域(refine3项19 Z2纯搬运拆分): 1s评估窗口/暂停期前移/能力上限提示 ──
void VideoPlayer::renderThreadSwDiag() {
#ifdef _WIN32
    if (!(m_gpuInterop && m_gpu && !m_gpu->lite())) // lite 锁存也走 SW 诊断
#endif
    {
        double nowT = (double)GetTickCount64() / 1000.0;
        // #9708: seek重置评估(重新热身) — seek期间发布率骤降是解码管线
        // flush的固有现象, 不是SW渲染能力不足, 误降档后回升门槛过严会
        // 长期卡低分辨率(seek几次→0.75^n速降, 正常丢帧率92~97%区间
        // 既不降也不升=卡死在低档)
        if (m_swEvalResetReq.exchange(false, std::memory_order_acq_rel)) {
            m_swRateArmed = false;
            m_swRateStartT = 0.0;
        }
        if (m_paused) {
            // #9708: 暂停期零新帧, 发布率无意义 — 窗口起点持续前移,
            // 恢复播放后首个窗口即真实发布率
            m_swRateT0 = nowT;
            m_swRateFrames0 = m_frameVersion.load(std::memory_order_relaxed);
            m_swRenderMsSum = 0.0; m_swRenderCount = 0;
            m_swGapMsSum = 0.0; m_swGapCount = 0;
        } else if (!m_swRateArmed) {
            // 热身: 0.5s 后开始评估(原先 2s, 卡顿窗口过长)
            if (m_swRateStartT <= 0) m_swRateStartT = nowT;
            else if (nowT - m_swRateStartT > 0.5) {
                m_swRateFrames0 = m_frameVersion.load(std::memory_order_relaxed);
                m_swRateT0 = nowT;
                m_swRateArmed = true;
            }
        } else if (nowT - m_swRateT0 > 1.0) {
            double cfps = 0.0;
            if (m_mpv)
                mpv_get_property(m_mpv, "container-fps", MPV_FORMAT_DOUBLE, &cfps);
            if (cfps <= 1.0 || cfps > 1000.0) cfps = 30.0;  // 未知时保守按30
            uint64_t ver = m_frameVersion.load(std::memory_order_relaxed);
            double rate = (double)(ver - m_swRateFrames0) / (nowT - m_swRateT0);
            // 诊断: 每窗口打印发布率/需求/缩放/单帧渲染耗时,
            // 定位降级为何未触发(rate≥30但Dropped仍涨 = 解码端瓶颈)
            double avgRenderMs = m_swRenderCount ? (m_swRenderMsSum / m_swRenderCount) : 0.0;
            double avgGapMs = m_swGapCount ? (m_swGapMsSum / m_swGapCount) : 0.0;
            LOGD("[视频] SW诊断: 发布率=%.1f 需求=%.1f swScale=%.2f 单帧渲染=%.1fms(%llu帧) 帧间空闲=%.1fms\n",
                 rate, cfps, m_swScale, avgRenderMs, (unsigned long long)m_swRenderCount, avgGapMs);
            m_swRenderMsSum = 0.0;
            m_swRenderCount = 0;
            m_swGapMsSum = 0.0;
            m_swGapCount = 0;
            m_swRateFrames0 = ver;
            m_swRateT0 = nowT;
            // (#2560 清晰度优先级大于帧率·风主令): 移除发布率驱动的渲染
            // 缩放降档/回升 — 降档让 4K 播放几秒后自动变模糊(SW 渲染路径
            // 0.75^n 速降至 35%), 用户观感不可接受。SW 渲染能力不足时宁可
            // 低帧率跳帧也保持原生分辨率, m_swScale 恒 100%。保留 1s 评估
            // 窗口与一次性能力上限提示(诊断不静默)。
            if (rate < cfps * 0.92 && !m_swCapHinted) {
                m_swCapHinted = true;
                LOGW("[视频] ⚠ SW渲染发布率 %.1f 低于需求 %.1f fps: "
                     "已达本机硬解+SW渲染能力上限(如 4K HEVC@高码率在"
                     "UHD620 上约 10-12fps)。清晰度优先(#2560): 不降分"
                     "辨率, 以跳帧保持原生清晰度\n",
                     rate, cfps);
            }
        }
    }
}


void VideoPlayer::renderThreadFunc() {
#ifdef _WIN32
    // 播放槽渲染线程不用 TIME_CRITICAL。4K HEVC 实测(见 SW诊断日志):
    // 发布率仅5-6fps、单帧render 42-72ms、总CPU仅70%(解码线程被饿死)——
    // TIME_CRITICAL 抢占 mpv 内部解码线程(Normal 优先级), 解码管线跟不上,
    // render 内部等帧阻塞, 形成"渲染线程空转烧CPU+解码饥饿"死锁。
    // 降为 HIGHEST(可被解码让路, 仍高于UI) + MMCSS Pro Audio(高QoS带宽)。
    DWORD mmcssTask = 0;
    HANDLE mmcss = nullptr;
    if (!m_standby) {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
        mmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &mmcssTask);
    } else {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    }
    // makeCurrent 失败要暴露出来（GL上下文被其它
    // 线程占用时整条 GL/latch 路径静默失效）。失败则在循环内周期重试。
    static thread_local bool s_mcFailLogged = false;
    bool glBound = true; // 本线程是否已成功绑定 GL 上下文（无 GPU 路径恒 true）
    // #9640: lazy-rc待建时跳过入口首绑 — 首绑在createRenderContextInThread
    // 内于GPU初始化串行锁保护下进行(入口无锁makeCurrent会与粒子worker窗口
    // 创建互踢); rc已建(线程重启场景)时入口首绑同样入锁(3s有界), 锁忙则
    // 推迟到循环内重试 — 绝不无锁makeCurrent加入互踢风暴。
    // #9640续: lazy-rc待建时即使 m_gpu 暂空(懒建lite进行中, rc段稍后才建)
    // 也必须视为未绑定 — rc段成功后会 unbind, 真实绑定态=false; 若保持
    // 初始true, 循环顶重绑重试(!glBound)永不执行, upgradeNv(keepCurrent=
    // true)的probe()会在无current ctx下调glGetString进nvoglv64 → AV崩溃
    // (实测mt.mp4卡后崩, 崩溃栈upgradeNv→probe→nvoglv64)。
    if (m_rcCreateInRenderThread.load(std::memory_order_acquire))
        glBound = false;
    // #9707/#9710/#9711: 渲染线程心跳注册(500ms超时纪律; beat=宿主relaxed
    // 原子零成本)。已知长单操作(rc_create/GPU升降级/预读装载)用
    // fccWatchdogSetTimeout 临时抬高预算事后复原。卡死时宿主看门狗抓栈/
    // 落盘(崩溃报告管线)/提示。thread_local 名(实例唯一#序号) — 槽表存裸
    // 指针须线程存活期有效。
    static std::atomic<int> s_vpSeq{0};
    static thread_local char t_wdName[32];
    snprintf(t_wdName, sizeof(t_wdName), "mpv-render#%d", s_vpSeq.fetch_add(1) + 1);
    const int wdSlot = fccWatchdogRegister(t_wdName, "renderThreadFunc", 500);
    // 线程任意路径退出时停检看门狗槽 — 否则 stopRenderThread join 后
    // 悬空槽在超时后被误报"卡死"(切回图片模式即触发)。
    struct WdSlotGuard {
        int slot;
        ~WdSlotGuard() { fccWatchdogUnregister(slot); }
    } wdGuard{wdSlot};
    if (m_gpuInterop && m_gpu) {
        if (m_rcCreateInRenderThread.load(std::memory_order_acquire)) {
            glBound = false;  // 首绑延迟到rc段; 循环内重试同步跳过(见下)
        } else {
            VideoGlInitLock glLk;
            if (glLk.acquire(3000)) {
                glBound = m_gpu->makeCurrent();
                if (!glBound && !s_mcFailLogged) {
                    s_mcFailLogged = true;
                    videoGpuLog("[视频] #1806 渲染线程 makeCurrent 失败(将循环重试) gle=%lu\n",
                                GetLastError());
                }
            } else {
                glBound = false;  // 锁忙: 循环内重试
            }
        }
    }
#endif
    while (m_renderThreadRunning.load(std::memory_order_relaxed)) {
        fccWatchdogBeat(wdSlot);  // #9707 心跳(relaxed原子, 零成本; -1安全)
        // (#2665无缝切换) 退役mpv销毁 — 新实例画面就绪(wid真出帧/GL首帧)或
        // 5s兜底后移交独立线程销毁(terminate阻塞~0.5-1s, detach防本线程
        // 停摆=新实例帧发布冻结)
        if (s_retiredMpv &&
            (widReady() ||
             (m_firstFrameReady && GetTickCount() - m_firstReadyMs > 200) ||
             GetTickCount() - s_retiredT0 > 5000)) {
            mpv_handle* p = s_retiredMpv;
            s_retiredMpv = nullptr;
            s_retiredWid = false;
            videoGpuLog("[视频] #2665 退役销毁移交独立线程(画面已交接)\n");
            s_mpvDestroyPool.post([p]{ mpv_terminate_destroy(p); });   // #3115 串行池回收（不再detach）
        }
        // GL 队列楔死已触发 → 停靠等待主线程 recoverFromGpuWedge()。
        // 拆 interop/重建 SW ctx 必须在主线程做：m_gpu 指针被 acquireGpuFrame/
        // gpuPathActive 等主线程路径裸读（现有时序保证=渲染线程先停），且
        // stopRenderThread 的 join 不能由本线程对自己执行。停靠期间不再提交
        // 任何 GL/mpv 渲染（楔死队列只增不减，再渲染纯属浪费）。
        if (m_gpuWedgeTripped.load(std::memory_order_acquire)) {
            waitRtWake(50);   // 序14: 停靠等待（恢复/请求沿即时醒，50ms兜底）
            continue;
        }

        // makeCurrent 失败后重试（WGL 上下文可能被 upgradeNv/downgrade
        // 短暂占用后被释放；绑定成功才允许 GL 分支真正工作）
        // #9640: lazy-rc待建期间跳过(首绑归rc段锁内); 重试同样入锁, 锁忙
        // 跳过本轮 — 绝不无锁makeCurrent(3s节奏×多线程会延长互踢风暴)。
#ifdef _WIN32
        if (!glBound && m_gpuInterop && m_gpu &&
            !m_rcCreateInRenderThread.load(std::memory_order_acquire)) {
            VideoGlInitLock glLk;
            if (glLk.acquire(3000)) {
                if (m_gpu->makeCurrent()) {
                    glBound = true;
                    videoGpuLog("[视频] #1806 渲染线程 makeCurrent 重试成功\n");
                }
            }
        }
#endif
        if (!m_mpvGl || !m_mpv) {
            // (#2665) wid嵌入模式 — 无rc无渲染: 渲染线程退化为事件泵。
            // 首航下发wid/vo/hwdec属性, 之后processMpvEvents消费装载/EOF/
            // 时长/pending控制(与正常路径同一线程模型: 全部mpv调用集中本线程)。
            // mpv自己以vo=gpu(d3d11)+wid呈现到独立窗口, 硬解d3d11va零拷贝。
            if (m_widEmbed && m_mpv) {
                // ── wid事件泵域(refine3项19 Z2拆分): 装载看门狗+事件消费(全路径continue) ──
                if (renderThreadWidPump()) continue;
            }

            // #9640 lazy rc创建(渲染线程): initFinish把DX11路径的rc_create+
            // callback+observe+IMM移到此处(GL探测在GPU高负载下可达60s,
            // 主线程执行=忙碌)。完成后进正常循环; 失败置m_rcFailed(主线程
            // 状态机后续诊断可查, 渲染线程保持空转不崩溃)。
            // #9652: rc类型未决(等首个loadFile按媒体类型裁定)时等待 —
            // 纯音频将走SW rc(零GL), 视频走GL rc。
            if (m_rcCreateInRenderThread.load(std::memory_order_acquire) && m_mpv) {
                if (m_rcModeReq.load(std::memory_order_acquire) == 0) {
                    waitRtWake(5);   // 序14: 等首个loadFile裁定沿（即时醒）
                    continue;
                }
                // rc_create(含GL探测)是已知长单操作(高负载可达60s) —
                // 看门狗预算窗口(#9711), 事后复原500ms
                fccWatchdogSetTimeout(wdSlot, 95000);
                createRenderContextInThread();
                fccWatchdogSetTimeout(wdSlot, 500);
            }
            waitRtWake(1);   // 序14: 等请求沿（loadFile/模式变更即时醒）
            continue;
        }

        // ── rc重建请求域(refine3项19 Z2拆分): #2431 类型不一致销毁重建 ──
        if (renderThreadRcRebuildReq(wdSlot)) continue;


        // (#2665) 关直通延迟隐藏vid窗 — 宿主首帧已出且场景上屏(200ms裕量,
        // 或3s兜底)才退场: 立即隐藏/首帧ready沿即动=主窗场景未重绘拍透黑闪一帧
        if (m_widHidePending &&
            ((m_firstFrameReady && GetTickCount() - m_firstReadyMs > 200) ||
             GetTickCount() - m_widHideT0 > 3000)) {
            HWND vh = vpWidVideoHwnd();
            if (vh && IsWindow(vh)) ShowWindow(vh, SW_HIDE);
            m_widHidePending = false;
            videoGpuLog("[视频] #2665 关直通: vid窗退场(首帧ready=%d)\n",
                        (int)m_firstFrameReady);
        }

        // ── GPU升降级域(refine3项19 Z2拆分): 请求消费+首帧让路(2s护栏) ──
        renderThreadGpuModeReq(wdSlot);


        // ── Ready 预读槽自停靠 ──
        // 首帧已锁存(prefetchDoSync 标记 Ready 后置位)且无 GPU 模式请求时
        // 退出循环: 消除 promote 时 join 的不确定等待, 保留已发布帧供秒切。
        // 退出前 flush pending(本线程=mpv 独占线程): demote 排队的 pause/mute
        // 必须真正下发到 mpv, 否则停靠槽的 AO 继续播上一文件的声音。
        // (#2573出图根修) 预热切回未消费时不停靠: 设备就绪即切hwdec+决定
        // 冲洗(实测停靠会推迟switch到promote重启线程, +135-175ms); 设备
        // 就绪消费后下一轮即正常停靠, promote 的 stop(已停)/resume 语义不变。
        if (m_parkReq.load(std::memory_order_acquire) &&
            m_gpuModeReq.load(std::memory_order_acquire) == 0 &&
            !m_warmupHwdecPending.load(std::memory_order_acquire)) {
            flushPendingControls();
            flushPendingDemuxer();
            m_renderThreadRunning.store(false, std::memory_order_release);
            break;
        }

        // GPU interop 按需 SW 回读 — 放在 UPDATE_FRAME 检查之前：
        // 暂停时 mpv 不推新帧（下方 flags 分支 waitRtWake(1) continue），发布路径
        // 永远到不了；而画目标 FBO 仍保留最后渲染帧，glReadPixels 随时可读。
        // 截帧/设为封面/桌面壁纸经 copyLatestSW → requestGpuSwLatch 置请求，
        // 此处消费（渲染线程独占 GL 上下文，读取安全）。
#ifdef _WIN32
        if (m_swLatchReq.load(std::memory_order_acquire))
            tryGpuSwLatch(glBound);
#endif

        // Process ALL mpv events in this thread to avoid lock contention.
        // mpv_wait_event and mpv_render_context_render share internal locks.
        // If main thread calls mpv_wait_event while render thread calls
        // mpv_render_context_render, the main thread blocks → frame rate
        // locked to video frame rate. Moving all mpv calls to one thread
        // eliminates this coupling.
        processMpvEvents(this, m_mpv, m_fileLoaded, m_videoReconfigured, m_firstFrameReady,
            m_pendingPause, m_pendingSeek, m_duration, m_position, m_speed,
            m_frameW, m_frameH, m_hasVideo, m_hasAudio, m_paused, m_eofReached,
            m_loop);

        // ── 预热硬解切换域(refine3项19 Z2拆分): #2431/#2608/#2573 软解→硬解
        //    切回决策(AV1例外/起播意图/大帧冲洗武装) ──
        renderThreadWarmupHwdec();


        // ── 心跳域(refine3项19 Z2拆分): 渲染线程每~5s诊断日志
        //    (计数器thread_local已提升文件级, 闸门/发布域共用) ──
        renderThreadHeartbeat();


        // ── GL看门狗域(refine3项19 Z2拆分): 步进断言窗口+GPU秒切+首帧看门狗 ──
        renderThreadGlWatchdogs();


        // Check if mpv has a new frame to render
        uint64_t flags = mpv_render_context_update(m_mpvGl);
        if (flags & MPV_RENDER_UPDATE_FRAME) s_rtFrameFlags++;
        // (#2573出图根修) 武装式seek0冲洗消费: 首帧已发布→作废; 到期仍未
        // 发布(软解真慢)→执行冲洗(d3d11va重解frame0, era原语义)
        {
            const uint32_t dl = m_warmupSeek0DeadlineMs.load(std::memory_order_relaxed);
            if (dl) {
                const uint32_t nowT = GetTickCount();
                if (m_gpuPubCount.load(std::memory_order_relaxed) > 0) {
                    m_warmupSeek0DeadlineMs.store(0, std::memory_order_relaxed);
                } else if ((int32_t)(nowT - dl) >= 0 && m_mpv) {
                    m_warmupSeek0DeadlineMs.store(0, std::memory_order_relaxed);
                    // (#2573) 异步下发: seek0同步命令在解码器拆建期实测阻塞
                    // 渲染线程~1s(线程无法继续渲染/停靠/消费升级) → 改
                    // mpv_command_async 即刻返回, 解码器重启在mpv内部线程进行
                    const char* seek0[] = {"seek", "0", "absolute+exact", nullptr};
                    mpv_command_async(m_mpv, 0, seek0);
                    videoGpuLog("[视频] #2431 预热seek0冲洗执行: 首帧窗口内未"
                                "发布(软解瓶颈), d3d11va重解frame0(异步)\n");
                }
            }
        }
        if (!(flags & MPV_RENDER_UPDATE_FRAME)) {
            // (#2635) 起播扣留超时兜底: 硬解首帧迟迟不发布(异常)时强制放行
            // unpause, 防播放冻死。
            if (m_holdUnpauseTillFirstFrame.load(std::memory_order_acquire)) {
                const uint32_t dl = m_holdUnpauseDeadlineMs.load(
                    std::memory_order_relaxed);
                if (dl && (int32_t)(GetTickCount() - dl) >= 0) {
                    m_holdUnpauseTillFirstFrame.store(false,
                                                      std::memory_order_release);
                    m_pendingPauseCmd.store(0, std::memory_order_release);
                    kickPendingControls();
                    videoGpuLog("[视频] #2635 起播扣留超时, 强制放行unpause\n");
                }
            }
            // Even without a new frame, we need to poll events periodically.
            // 序14: 唤醒事件+1ms兜底（mpv事件/主线程请求沿先到即醒，防busy-loop）
            waitRtWake(1);
            continue;
        }

        // ── 渲染闸门域(refine3项19 Z2拆分): loaded/reconfig/path三道硬门
        //    (闸门拦下continue→false) ──
        if (!renderThreadRenderGatesOk()) continue;


        // ── 尺寸裁定域(refine3项19 Z2拆分): GPU显示矩形等待/预读自渲染封顶
        //    (等主线程尺寸continue→false, 成功→true) ──
        int w = 0, h = 0;
        if (!renderThreadResolveRenderSize(w, h)) continue;


        int writeIdx = m_renderIdx.load();
        for (int attempt = 0; attempt < 3; attempt++) {
            if (writeIdx == m_mainReading.load() || writeIdx == m_latestReady.load()) {
                writeIdx = (writeIdx + 1) % 3;
            } else {
                break;
            }
        }
        FrameBuf& fb = m_frames[writeIdx];
        fb.w = w; fb.h = h;

        // ── 帧渲染域(refine3项19 Z2拆分): GPU interop/lite锁存/SW三路分派
        //    (分支内退避continue→false, 成功→true) ──
        if (!renderThreadRenderFrame(w, h, fb, writeIdx)) continue;


        // ── 发布闸门域(refine3项19 Z2拆分): 路径/basename双闸(输出通过闸门的curPath) ──
        std::string pubCurPath;
        if (!renderThreadPublishGateOk(pubCurPath)) continue;

        // ── 帧发布域(refine3项19 Z2拆分): epoch戳+出生证+首帧沿+帧追踪+GPU率 ──
        renderThreadPublishFrame(w, h, fb, writeIdx, pubCurPath);


        // ── SW渲染诊断域(refine3项19 Z2拆分): 1s评估窗口/lite判断在域函数内 ──
        renderThreadSwDiag();

    }
#ifdef _WIN32
    if (m_gpu)
        m_gpu->unbind();
    if (mmcss)
        AvRevertMmThreadCharacteristics(mmcss);
#endif
}

void VideoPlayer::flushPendingDemuxer() {
    if (!m_mpv) return;
    int play = m_pendingDemuxPlayback.exchange(-1, std::memory_order_acq_rel);
    if (play < 0) return;
    size_t maxB = m_pendingDemuxMax.load(std::memory_order_acquire);
    size_t backB = m_pendingDemuxBack.load(std::memory_order_acquire);
    char maxBuf[32], backBuf[32];
    snprintf(maxBuf, sizeof(maxBuf), "%zu", maxB);
    snprintf(backBuf, sizeof(backBuf), "%zu", backB);
    mpv_set_property_string(m_mpv, "demuxer-readahead-secs", play ? "5" : "2");
    mpv_set_property_string(m_mpv, "demuxer-max-bytes", maxBuf);
    mpv_set_property_string(m_mpv, "demuxer-max-back-bytes", backBuf);
    if (!play)
        m_cachedDemuxBytes.store(maxB, std::memory_order_relaxed);
}

void VideoPlayer::setDemuxerProfile(bool playback) {
    if (!m_mpv) return;
    m_demuxBudgetBytes = videoDemuxBudgetBytes(playback);
    size_t back = playback ? (m_demuxBudgetBytes / 3) : (m_demuxBudgetBytes / 8);
    if (back < (1ull << 20)) back = 1ull << 20;
    if (back > m_demuxBudgetBytes / 2) back = std::max(size_t(1ull << 20), m_demuxBudgetBytes / 2);

    m_pendingDemuxMax.store(m_demuxBudgetBytes, std::memory_order_release);
    m_pendingDemuxBack.store(back, std::memory_order_release);
    m_pendingDemuxPlayback.store(playback ? 1 : 0, std::memory_order_release);
    m_needRender.store(true, std::memory_order_release);

    // 渲染线程在跑：由它 flush，禁止主线程 stop/join（promote 高频路径会崩）
    if (m_renderThreadRunning.load(std::memory_order_acquire))
        return;

    std::lock_guard<std::mutex> gate(m_mpvGate);
    if (!m_renderThreadRunning.load(std::memory_order_relaxed))
        flushPendingDemuxer();
#ifdef _WIN32
    if (m_renderThreadRunning.load(std::memory_order_relaxed) && m_renderThread.joinable()) {
        HANDLE th = (HANDLE)m_renderThread.native_handle();
        SetThreadPriority(th, m_standby ? THREAD_PRIORITY_BELOW_NORMAL
                                        : THREAD_PRIORITY_HIGHEST);
    }
#endif
}

void VideoPlayer::setStandbyMode(bool standby, bool adjustDemuxer) {
    m_standby = standby;
    if (adjustDemuxer)
        setDemuxerProfile(!standby);
#ifdef _WIN32
    // 仅改优先级，不 join；必须持 gate，避免与 stop() 并发用失效句柄
    std::lock_guard<std::mutex> gate(m_mpvGate);
    if (m_renderThreadRunning.load(std::memory_order_relaxed) && m_renderThread.joinable()) {
        HANDLE th = (HANDLE)m_renderThread.native_handle();
        SetThreadPriority(th, standby ? THREAD_PRIORITY_BELOW_NORMAL
                                      : THREAD_PRIORITY_HIGHEST);
    }
#endif
    if (standby) {
        stopAudioDeviceWatch();
        m_aoReloadPending = false;
        m_aoReloadAllowHealthy = false;
        m_aoNeedsRecovery = false;
    } else if (!m_devEnum) {
        // (#2608) IMM 初始化本机实测 ~427ms（音频服务慢）— promote 主线程
        // 同步跑卡帧(SLOW 431ms 实测); 延迟到 prefetch worker 后台启动。
        deferAudioWatchStart();
    }
}

void VideoPlayer::setStandbyAudioNull(bool on) {
    // (#2608) 预读槽视频装载钉 ao=null — 池槽装载/驻留期间不再开 wasapi：
    // 慢音频机上预读AO与活跃播放AO并发争用音频栈(开设备0.5~1.7s串行)，
    // 实测播放音频时钟被饿死 → video-sync=audio 下画面冻结数秒。
    // on=false(promote)恢复原值；幂等；音乐预读勿钉(晋升即有声)。
    if (!m_mpv) return;
    std::lock_guard<std::mutex> gate(m_mpvGate);
    if (on && !m_aoNulled) {
        char* cur = mpv_get_property_string(m_mpv, "ao");
        m_aoRestore = cur ? cur : "";
        if (cur) mpv_free(cur);
        mpv_set_property_string(m_mpv, "ao", "null");
        m_aoNulled = true;
        LOGD("[视频] 预读槽AO钉null(免wasapi争用), 原=%s\n",
                 m_aoRestore.empty() ? "(auto)" : m_aoRestore.c_str());
    } else if (!on && m_aoNulled) {
        mpv_set_property_string(m_mpv, "ao", m_aoRestore.c_str());
        m_aoNulled = false;
        m_aoReloadPending = false;  // 钉null期间FILE_LOADED可能误排恢复reload
        LOGD("[视频] 槽AO恢复真设备: %s\n",
                 m_aoRestore.empty() ? "(auto)" : m_aoRestore.c_str());
    }
}

// (#2608) 软解→硬解切换下发后的解码器重建窗口判定: 窗口内 mpv core 忙于
// 重建解码器(实测 360-900ms 无新帧), 此时 promote+unpause 会被排队, 表现为
// 首帧显示后冻结(风主实测 test.mp4 首帧后 437ms)。宽限取 1200ms 覆盖实测
// 上限(重建完成后再放行 promote, 播放启动即正常)。
bool VideoPlayer::hwdecSwitchRecent() const {
#ifdef _WIN32
    const uint32_t t = m_hwdecSwitchTickMs.load(std::memory_order_acquire);
    return t != 0 && (GetTickCount() - t) < 1200;
#else
    return false;
#endif
}

#ifdef _WIN32
void VideoPlayer::applyGpuHwdec() {
    if (!m_mpv || !m_gpu) return;
    // 零拷贝 nvdec/d3d11va 会与主机 D3D / NV lock 抢设备。copy 回 GL 再共享。
    mpv_set_property_string(m_mpv, "hwdec", "nvdec-copy,d3d11va-copy");
    mpv_set_property_string(m_mpv, "gpu-api", "opengl");
}

// #9668 首帧看门狗 — 视频轨"硬解假死"运行期自适应（渲染线程每轮调用）。
// 根因: hwdec 为显式列表(nvdec-copy,d3d11va-copy)时，本机若该 codec 无可用
// hwdevice（NVDEC 无 AV1 / mpv d3d11 hwdevice init 失败），lavc 逐帧 decode
// 报错且永不产出帧 → 视频轨零发布(pos=0/无画面)，音频时钟独立照播。
// 通用性: 只在"播放意图+视频参数就绪"连续 8s 零帧发布、且实测 mpv 处于硬解
// 态时才动作 — 硬解健康的机器首帧秒出即解除武装、配置零改动。动作 = 把实测
// 假死的 codec 直接 hwdec=no 软解 + replace 重载 → 出帧。
void VideoPlayer::firstFrameWatchTick(uint32_t nowMs) {
    if (!m_mpv || m_standby) return;
    const uint32_t t0 = m_firstFrameT0Ms.load(std::memory_order_relaxed);
    if (!t0) {
        // 未武装：全部条件满足才起表（播放意图 + 视频轨参数就绪 + 本文件未做过）
        if (m_firstFrameDone.load(std::memory_order_relaxed)) return;
        if (m_paused || !m_hasVideo || !m_fileLoaded) return;
        if (m_frameW <= 0 || m_frameH <= 0) return;
        m_firstFramePubAt.store(m_gpuPubCount.load(std::memory_order_relaxed),
                                std::memory_order_relaxed);
        m_firstFrameT0Ms.store(nowMs, std::memory_order_relaxed);
        return;
    }
    // 有帧发布 → 管线健康，解除武装并结束本文件监视（此后永不干预）
    if (m_gpuPubCount.load(std::memory_order_relaxed) !=
        m_firstFramePubAt.load(std::memory_order_relaxed)) {
        m_firstFrameT0Ms.store(0, std::memory_order_relaxed);
        m_firstFrameDone.store(true, std::memory_order_relaxed);
        return;
    }
    // 用户已切走/暂停：不干预（窗口随文件切换在 loadFile 中重开）
    if (m_paused) { m_firstFrameT0Ms.store(0, std::memory_order_relaxed); return; }
    if ((int32_t)(nowMs - t0) < 8000) return;   // 首帧窗口未到（软解 4K60 首帧可达数秒）

    // ── 超窗零帧：实测确认是否为"硬解假死"（不是则不动配置）──
    char* hw = mpv_get_property_string(m_mpv, "hwdec-current");
    const std::string hwcur = hw ? hw : "";
    if (hw) mpv_free(hw);
    char* codecS = mpv_get_property_string(m_mpv, "current-tracks/video/codec");
    const std::string codec = codecS ? codecS : "";
    if (codecS) mpv_free(codecS);
    // hwdec-current=no/空 = 已在软解（首帧慢≠硬解假死）；codec 查不到 = 不瞎猜。
    // 两种情形均只结束本文件监视，配置零改动。
    if (codec.empty() || hwcur.empty() || hwcur == "no") {
        m_firstFrameT0Ms.store(0, std::memory_order_relaxed);
        m_firstFrameDone.store(true, std::memory_order_relaxed);
        videoGpuLog("[视频] #9668 首帧看门狗: 8s零发布但非硬解态(hwdec=%s codec=%s) — 不动配置\n",
                    hwcur.empty() ? "(none)" : hwcur.c_str(),
                    codec.empty() ? "(none)" : codec.c_str());
        return;
    }

    // (#2573) hwdec-codec 选项在本 libmpv 不存在 — 旧"排除表"机制从未
    // 生效过(每次 set 均失败, 实际靠 replace 重载侥幸恢复)。动作简化:
    // 直接 hwdec=no(纯软解)+replace 重载, 对任何实测假死的 codec 都出帧。
    mpv_set_property_string(m_mpv, "hwdec", "no");

    // replace 重载（解码器按软解重建）；本文件监视到此为止
    m_firstFrameT0Ms.store(0, std::memory_order_relaxed);
    m_firstFrameDone.store(true, std::memory_order_relaxed);
    m_glSwitchT0Ms.store(0, std::memory_order_relaxed);
    m_pendingPause = false;
    m_pendingPauseCmd.store(0, std::memory_order_release);
    m_paused = false;
    m_fileLoaded = false;
    m_videoReconfigured = false;
    m_sawFirstReconfigAfterLoad.store(false, std::memory_order_release);
    m_hwdecLogged = false;
    const std::string p = m_currentPath;
    const char* args[] = {"loadfile", p.c_str(), "replace", nullptr};
    const int r = mpv_command_async(m_mpv, 0, args);
    videoGpuLog("[视频] #9668 首帧看门狗: 8s零发布+硬解态(hwdec=%s) — %s 实测假死, "
                "hwdec=no + replace 重载转软解 ret=%d\n",
                hwcur.c_str(), codec.c_str(), r);
}

// 当前文件选中的视频轨是否只是「内嵌封面图」(attached picture/album art)。
// FLAC/MP3 内嵌封面在 mpv 里是一条单帧 PNG/JPG 视频轨(albumart=yes)：预读期帧
// 已锁存渲染，promote 升级 interop 后 mpv 不会再推 UPDATE_FRAME → GPU 帧发布
// 计数(m_gpuPubCount)永不前进。若按视频文件武装秒切看门狗，1000ms 后必然误判
// 「无GPU帧」回退 loadfile replace → 整曲从头重播(用户听感=第一秒重复播放)。
// 音乐封面由主体 display override 显示，本就不消费 mpv 视频帧；此类文件一律
// 不武装看门狗。属性查询失败(无视频轨/vid=no/老mpv)按「非封面轨」处理，保持
// 旧视频行为不变。
static bool mpvSelectedVideoIsAlbumArt(mpv_handle* mpv) {
    if (!mpv) return false;
    char* aa = mpv_get_property_string(mpv, "current-tracks/video/albumart");
    if (!aa) return false;
    bool isArt = (strcmp(aa, "yes") == 0);
    mpv_free(aa);
    return isArt;
}

// (#2635) 装载后是否会有视频帧产出 — 无视频轨(纯音乐)或选中轨为内嵌封面
// (单帧 albumart, mpv 不推 UPDATE_FRAME)都不会有首帧, FILE_LOADED 即装载
// 完成, 用于撤销缩略图并发让路(否则纯音乐播放期视频缩略图管线死锁)。
static bool mpvHasRenderableVideo(mpv_handle* mpv) {
    if (!mpv) return false;
    char* aa = mpv_get_property_string(mpv, "current-tracks/video/albumart");
    if (!aa) return false;  // 无视频轨
    bool art = (strcmp(aa, "yes") == 0);
    mpv_free(aa);
    return !art;
}

// ── 渲染线程内执行的 GPU interop 升/降级 ──────────────────────────────────
// GL 上下文与 mpv 均由渲染线程独占，此处可直接安全操作。主线程 promote 只发
// 原子请求（requestGpuUpgrade/requestGpuDemote），零 GL/mpv 调用（主线程同步
// 执行 upgradeNv/downgrade 首次 probe 含 D3D11CreateDevice + OpenDevice +
// 64x64 试分配，实测 19-290ms，且连切时设备开关抖动与并发 GL 竞争会触发
// GL 队列楔死）。
void VideoPlayer::handleGpuUpgradeInThread() {
    // ① 软解线程数恢复 auto（预读槽 init 用 2 省电；播放需全核自适应）。
    //    本线程即 mpv 独占线程，直接写安全。
    if (m_mpv)
        mpv_set_property_string(m_mpv, "vd-lavc-threads", "0");
#ifdef _WIN32
    if (!m_useDx11 || !m_gpuInterop || !m_gpu)
        return; // GL 后端 init 已配好 / 纯 SW 槽（auto-copy 已在 init 设置）
    if (!m_gpu->lite())
        return; // 已是完整 interop（重复升级幂等）
    if (g_nvDxPoisoned.load(std::memory_order_relaxed))
        return; // 本会话 NV-DX 已毒化，保持 lite/SW 消费管线
    // (#2550) Intel 核显 — 保持 lite/SW 消费（不升级 interop）: GL 持续
    // 渲染通路实测极慢(#2540: UHD630 4K 42-87ms/帧)且楔死恢复链脆弱。
    // FCC_FORCE_GLRENDER=1 逃生门。lite SW 锁存管线持续发布帧, 开播即流畅。
    if (vpIsIntelGpu() && !fcc::envGet("FCC_FORCE_GLRENDER")) {
        static bool s_intelNoUp = false;
        if (!s_intelNoUp) {
            s_intelNoUp = true;
            videoGpuLog("[视频] #2550 Intel核显: 渲染线程保持 lite/SW"
                        "(不升级 interop, GL持续渲染通路实测慢)\n");
        }
        return;
    }
    // 文件尚未加载完成（冷加载早路径: loadfile 刚提交）— 升级
    // （D3D11CreateDevice + wglDXOpenDeviceNV + 64x64 试分配）与 mpv 文件
    // 装载/解码器初始化三方重叠会放大驱动级争用（4K 双 GPU 实测主线程被
    // 卡 2.9s）。promote 语义: 升级总发生在文件就绪后。把请求放回队列，
    // FILE_LOADED（本线程 processMpvEvents 置位 m_fileLoaded）后下一轮
    // 循环再执行；渲染线程空转等待期由 lite SW 锁存管线兜底显示。
    if (!m_fileLoaded) {
        m_gpuModeReq.store(1, std::memory_order_release);
        signalRtWake();   // 序14: 升级请求沿唤醒渲染线程
        return;
    }
#ifdef _WIN32
    // #9640续: 硬防护 — 无 current ctx 绝不进GL。懒lite rc完成后到循环顶
    // 重绑成功之间存在窗口期(重绑需gpuInitLock, 锁忙跳过本轮); glBound簿记
    // 任何竞态下此处兜底: 重排队(m_gpuModeReq=1)下轮重试, 循环顶重绑成功后
    // 再升级。upgradeNv(probe)的glGetString/试分配在空ctx下进nvoglv64=AV。
    if (!wglGetCurrentContext()) {
        m_gpuModeReq.store(1, std::memory_order_release);
        signalRtWake();   // 序14: 升级请求沿唤醒渲染线程
        static thread_local int s_noCtxLog = 0;
        if (++s_noCtxLog <= 3)
            videoGpuLog("[视频] #9640续 升级推迟: GL ctx未绑定(等循环顶重绑)\n");
        return;
    }
#endif
    const uint64_t t0 = GetTickCount64();
    // keepCurrent=true: 本线程已 current 且须保持（升级后继续渲染），结尾不 unbind
    if (!m_gpu->upgradeNv(/*keepCurrent=*/true)) {
        // 设备忙不长阻塞: upgradeNv 内部 nvSeqAcquireForOpen 若长等待,
        // 该等待发生在本渲染线程，等待期间事件/锁存渲染全部停摆 = 切换后
        // 画面冻结（快速连切时旧槽反复占设备，逐次叠加）。改为短超时（60ms）
        // 失败即回渲染循环，1.2s 期限内每轮重试一次（期间 lite 锁存帧持续发布，
        // 画面连续）；超期才放弃本轮，等下次晋升再试。
        if (m_gpu->lastAcquireBusy()) {
            const uint64_t now = GetTickCount64();
            if (m_gpuUpgradeDeadlineMs == 0)
                m_gpuUpgradeDeadlineMs = now + 1200;
            if (now < m_gpuUpgradeDeadlineMs) {
                m_gpuModeReq.store(1, std::memory_order_release);
                signalRtWake();   // 序14: 升级重试沿唤醒渲染线程
                return;
            }
            videoGpuLog("[视频] #1944 升级重试超期(设备持续被占), 本轮保持lite: %s\n",
                        m_currentPath.c_str());
        }
        m_gpuUpgradeDeadlineMs = 0;
        videoGpuLog("[视频] #1918 渲染线程 interop 升级未完成(设备忙/探测失败), "
                    "保持lite继续SW播放: %s\n", m_currentPath.c_str());
        return; // lite 锁存管线继续发布 SW 帧 — 无黑屏无冻结，下次晋升再试
    }
    m_gpuUpgradeDeadlineMs = 0;
    applyGpuHwdec();          // 幂等: init 已设同值 → 无解码器重 init
    applyRotateForPlayback(); // 幂等守卫: lite 出生已 0 → no-op
    // 秒切看门狗武装（从 enableHardwareDecode 迁移至此）：升级后 mpv 若不推
    // UPDATE_FRAME，350ms frame-step / 1000ms replace 兜底。
    // 内嵌封面轨(单帧 albumart)永不产生新帧，武装必误触发 replace。
    if (m_fileLoaded && m_mpv && !m_currentPath.empty()) {
        int64_t vwq = 0;
        bool vpOk = mpv_get_property(m_mpv, "video-params/w", MPV_FORMAT_INT64, &vwq) >= 0;
        if (((vpOk && vwq > 0) || m_hasVideo) && !mpvSelectedVideoIsAlbumArt(m_mpv)) {
            m_hasVideo = true;
            m_glPubAtSwitch.store(m_gpuPubCount.load(std::memory_order_relaxed),
                                  std::memory_order_relaxed);
            m_glKickStage.store(0, std::memory_order_relaxed);
            m_glSwitchT0Ms.store((uint32_t)GetTickCount(), std::memory_order_relaxed);
            videoGpuLog("[视频] #1918 渲染线程 interop 升级完成 %lums, GPU帧接管: %s\n",
                        (unsigned long)(GetTickCount64() - t0), m_currentPath.c_str());
        }
    }
#endif
}

void VideoPlayer::handleGpuDemoteInThread() {
#ifdef _WIN32
    // #9640续: 同upgrade硬防护 — downgrade释放GL对象(InteropUnregister等)
    // 需current ctx; 空ctx时重排队(m_gpuModeReq=2)下轮再降。
    if (m_gpuInterop && m_gpu && !m_gpu->lite()) {
        if (!wglGetCurrentContext()) {
            m_gpuModeReq.store(2, std::memory_order_release);
            signalRtWake();   // 序14: 降级请求沿唤醒渲染线程
            static thread_local int s_noCtxLog = 0;
            if (++s_noCtxLog <= 3)
                videoGpuLog("[视频] #9640续 降级推迟: GL ctx未绑定(等循环顶重绑)\n");
            return;
        }
        const uint64_t t0 = GetTickCount64();
        // keepCurrent=true: 本线程持有上下文且降级后仍需渲染（lite 锁存）
        m_gpu->downgrade(/*keepCurrent=*/true);
        videoGpuLog("[视频] #1918 渲染线程 interop 降级 %lums (NV设备已关, 全局时序释放)\n",
                    (unsigned long)(GetTickCount64() - t0));
    }
    m_gpuUpgradeDeadlineMs = 0; // 作废上次升级重试的陈旧期限
#endif
    // 降级后该槽为待命态 → 自停靠（省 CPU；下次 promote 的 join≈0）。
    // pending pause/mute 由停靠分支的 flushPendingControls 真正下发到 mpv。
    m_parkReq.store(true, std::memory_order_release);
    signalRtWake();   // 序14: 停靠请求沿唤醒渲染线程
}

// (#2545) wine 检测 — 插件 DLL 不链接宿主对象(fccRunningUnderWine 在宿主
// platform_win32.cpp), 此处自包含同款探测(ntdll!wine_get_version 仅 wine
// 存在, 原生 Windows GetProcAddress 返回 null 零副作用)。进程内缓存。
static bool vpRunningUnderWine() {
    static int s_cached = -1;
    if (s_cached < 0) {
        HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        s_cached = (ntdll && GetProcAddress(ntdll, "wine_get_version")) ? 1 : 0;
    }
    return s_cached == 1;
}

bool VideoPlayer::tryEnableGpuInterop() {
    if (m_gpuInterop || !m_useDx11 || !m_mpv) return false;
    if (fcc::envGet("FCC_FORCE_SWRENDER") || fcc::envGet("FCC_FORCE_SWDEC")) return false;
    // 本会话 NV-DX interop 已因 GL 队列楔死被毒化 — 不再尝试
    if (g_nvDxPoisoned.load(std::memory_order_relaxed)) return false;
    // (#2545) wine: WGL_NV_dx_interop 在 wine WGL(直通 Mesa)不存在 — GPU 晋升
    // 探测(D3D设备+interop+试分配)恒失败且每次开播重付探测开销, 开播即短路
    // 直接 SW(mpv 软渲染+d3d11va-copy 硬解仍可用)。FCC_FORCE_GLRENDER=1
    // 诊断逃生门(未来 wine 实现该扩展时验证)。
    if (vpRunningUnderWine() && !fcc::envGet("FCC_FORCE_GLRENDER")) {
        static bool s_wineLogged = false;
        if (!s_wineLogged) {
            s_wineLogged = true;
            videoGpuLog("[视频] #2545 wine: WGL_NV_dx_interop不可用, "
                        "视频SW渲染(硬解auto-copy保性能; FCC_FORCE_GLRENDER=1可探测)\n");
        }
        return false;
    }
    // (#2550) Intel 核显直接 SW — GL 视频像素通路实测极慢(#2540: UHD630 4K
    // 42-87ms/帧)且楔死恢复链脆弱(free 抛非 std 异常)。硬件判定零试错,
    // 开播即 SW 流畅; FCC_FORCE_GLRENDER=1 逃生门(诊断/未来新驱动验证)。
    if (vpIsIntelGpu() && !fcc::envGet("FCC_FORCE_GLRENDER")) {
        static bool s_intelLogged = false;
        if (!s_intelLogged) {
            s_intelLogged = true;
            videoGpuLog("[视频] #2550 Intel核显: 视频直接SW渲染"
                        "(GL通路实测慢, 硬解auto-copy保性能; FCC_FORCE_GLRENDER=1可强制GL)\n");
        }
        return false;
    }
    void* d3dDev = nullptr;
    fccPluginGetDx11Device(&d3dDev, nullptr);
    auto gpu = std::make_unique<VideoGpuDx11>();
    if (!gpu->create(d3dDev, /*lite=*/false)) return false;
    gpu->makeCurrent();
    if (m_mpvGl) {
        mpv_render_context_set_update_callback(m_mpvGl, nullptr, nullptr);
        mpv_render_context_free(m_mpvGl);
        m_mpvGl = nullptr;
    }
    mpv_opengl_init_params glInit = { VideoPlayer::s_getProcAddress, nullptr };
    mpv_render_param params[] = {
        {MPV_RENDER_PARAM_API_TYPE, (void*)MPV_RENDER_API_TYPE_OPENGL},
        {MPV_RENDER_PARAM_OPENGL_INIT_PARAMS, &glInit},
        {MPV_RENDER_PARAM_INVALID, nullptr}
    };
    int err = mpv_render_context_create(&m_mpvGl, m_mpv, params);
    if (err < 0) {
        videoGpuLog("[视频] GPU路径: 晋升后 OpenGL render 失败: %s\n", mpv_error_string(err));
        gpu->destroy();
        mpv_render_param sw[] = {
            {MPV_RENDER_PARAM_API_TYPE, (void*)MPV_RENDER_API_TYPE_SW},
            {MPV_RENDER_PARAM_INVALID, nullptr}
        };
        mpv_render_context_create(&m_mpvGl, m_mpv, sw);
        if (m_mpvGl)
            mpv_render_context_set_update_callback(m_mpvGl, s_updateCallback, this);
        return false;
    }
    m_gpu = std::move(gpu);
    m_gpuInterop = true;
    m_gpu->unbind();
    mpv_render_context_set_update_callback(m_mpvGl, s_updateCallback, this);
    int blockFlag = 0;
    mpv_render_param blockParam = { MPV_RENDER_PARAM_BLOCK_FOR_TARGET_TIME, &blockFlag };
    mpv_render_context_set_parameter(m_mpvGl, blockParam);
    applyGpuHwdec();
    applyRotateForPlayback(); // GL 恢复元数据角度（若已有文件）
    // 内嵌封面轨(音乐)永不产生新 GPU 帧 — 武装看门狗只会误触发 replace
    if (m_fileLoaded && m_mpv && !m_currentPath.empty() &&
        !mpvSelectedVideoIsAlbumArt(m_mpv)) {
        // 不 loadfile replace！—— reload 会让 mpv 重新解码首帧，每次切换视频
        // 延迟 300ms+。GL render context 重建后：
        //   - 未暂停（promote 恒 setPaused(false)）→ mpv 继续推帧，UPDATE_FRAME
        //     正常到达，预读槽已锁存的首帧直接发布 → 秒切；
        //   - 暂停态若 mpv 不推 UPDATE_FRAME（旧观察"4K 黑屏"）→ 渲染线程
        //     看门狗 350ms frame-step 踢一帧；1000ms 仍无 → 回退旧 replace 兜底。
        m_glPubAtSwitch.store(m_gpuPubCount.load(std::memory_order_relaxed),
                              std::memory_order_relaxed);
        m_glKickStage.store(0, std::memory_order_relaxed);
        m_glSwitchT0Ms.store((uint32_t)GetTickCount(), std::memory_order_relaxed);
        videoGpuLog("[视频] GPU路径: 秒切模式(SW→GL热切换, 无replace): %s\n",
                    m_currentPath.c_str());
    }
    videoGpuLog("[视频] GPU路径: 晋升后已切换 OpenGL 硬解 (%s)\n", m_gpu->interopName());
    return true;
}

void VideoPlayer::destroyGpuInterop() {
    if (!m_gpu && !m_gpuInterop) return;
#ifdef _WIN32
    // lite-GL 槽（出生即 GL）降级时只拆 interop（共享槽/NV 设备），保留
    // GL 上下文与 GL render context —— 该槽后续 re-prefetch / 再晋升都无需重建
    // render context（重建后 mpv 不推帧 = 旧黑屏根源）。
    if (m_gpu && m_gpuInterop && m_mpvGl) {
        m_gpu->downgrade();
        // 保持 m_gpuInterop=true（render ctx 仍为 GL）；渲染线程走 lite 锁存分支
        videoGpuLog("[视频] GPU路径: 降级为 lite（GL render ctx 保留）\n");
        return;
    }
#endif
    if (m_gpu) m_gpu->makeCurrent();
    if (m_mpvGl) {
        mpv_render_context_set_update_callback(m_mpvGl, nullptr, nullptr);
        mpv_render_context_free(m_mpvGl);
        m_mpvGl = nullptr;
    }
    if (m_gpu) {
        m_gpu->destroy();
        m_gpu.reset();
    }
    m_gpuInterop = false;
    if (!m_mpv) return;
    mpv_set_property_string(m_mpv, "hwdec", "no");
    mpv_render_param sw[] = {
        {MPV_RENDER_PARAM_API_TYPE, (void*)MPV_RENDER_API_TYPE_SW},
        {MPV_RENDER_PARAM_INVALID, nullptr}
    };
    mpv_render_context_create(&m_mpvGl, m_mpv, sw);
    if (m_mpvGl) {
        mpv_render_context_set_update_callback(m_mpvGl, s_updateCallback, this);
        int blockFlag = 0;
        mpv_render_param blockParam = { MPV_RENDER_PARAM_BLOCK_FOR_TARGET_TIME, &blockFlag };
        mpv_render_context_set_parameter(m_mpvGl, blockParam);
    }
    applyRotateForPlayback(); // 回到 SW 渲染必须屏蔽旋转（防崩溃）
    videoGpuLog("[视频] GPU路径: 已关闭 GPU 互操作（降级为 SW）\n");
}

void VideoPlayer::recoverFromGpuWedge() {
    // GL 队列楔死自恢复（仅主线程调用，vp_acquire_gpu_frame 每帧检查）。
    // 渲染线程检测到连续双 fence 超时后已停靠（Sleep 循环，不再碰 GL/mpv），
    // 这里复用 promoteSlot 降级同款时序：停渲染线程 → 变更 → 拉起。
    // 关键差异 vs destroyGpuInterop：① 楔死的 GL 上下文必须彻底销毁
    // （wglDeleteContext），不能 downgrade 保留 — 楔死命令还在队列里，保留
    // 上下文后续任何同步 GL 调用（lite 锁存的 glReadPixels 等）都会永久阻塞；
    // ② hwdec 用 auto-copy 组合（而非 no）：SW 渲染 + 硬解拷贝合法，保住
    // 4K60 解码性能（NVDEC 拷贝到内存，mpv SW 渲染封顶 1080p）。
    if (!m_gpuWedgeTripped.exchange(false, std::memory_order_acq_rel))
        return;
    try {
        std::lock_guard<std::mutex> gate(m_mpvGate);
        // (#2550诊断) 分步日志 — 旧版整段无中间日志, 异常被空吞后无从定位
        // (yun UHD630 4K实测: 异常后渲染线程永停=画面永久静止)
        videoGpuLog("[视频] #2550 recover: 进入, 停渲染线程\n");
        if (m_renderThreadRunning.load(std::memory_order_relaxed))
            stopRenderThread();
        const bool wasNv = m_gpu && m_gpu->nvLockMode();
        videoGpuLog("[视频] #2550 recover: 渲染线程已停(wasNv=%d), free GL rc\n",
                    (int)wasNv);
        if (m_gpu) m_gpu->makeCurrent();
        if (m_mpvGl) {
            mpv_render_context_set_update_callback(m_mpvGl, nullptr, nullptr);
            mpv_render_context_free(m_mpvGl);
            m_mpvGl = nullptr;
        }
        videoGpuLog("[视频] #2550 recover: GL rc已free, destroy gpu\n");
        if (m_gpu) {
            m_gpu->destroy();   // 含 wglDeleteContext：楔死队列随上下文一起消亡
            m_gpu.reset();
        }
        m_gpuInterop = false;
        if (!m_mpv) return;
        // SW 渲染上下文（与 init 的 GL 创建失败回退同款组合）
        mpv_render_param sw[] = {
            {MPV_RENDER_PARAM_API_TYPE, (void*)MPV_RENDER_API_TYPE_SW},
            {MPV_RENDER_PARAM_INVALID, nullptr}
        };
        int err = mpv_render_context_create(&m_mpvGl, m_mpv, sw);
        videoGpuLog("[视频] #2550 recover: SW rc create ret=%d, 恢复hwdec组合\n", err);
        if (err >= 0 && m_mpvGl) {
            mpv_render_context_set_update_callback(m_mpvGl, s_updateCallback, this);
            int blockFlag = 0;
            mpv_render_param blockParam = { MPV_RENDER_PARAM_BLOCK_FOR_TARGET_TIME, &blockFlag };
            mpv_render_context_set_parameter(m_mpvGl, blockParam);
        } else {
            videoGpuLog("[视频] GPU楔死自恢复: SW render ctx 创建失败 ret=%d\n", err);
        }
        // SW 安全组合（与 init GL 失败回退一致）：auto-copy 硬解(AV1 按
        // 能力探测软解) + 旋转屏蔽（SW 渲染 ±90° 旋转崩溃防护）
        {
            void* recDev = nullptr;
            fccPluginGetDx11Device(&recDev, nullptr);
            vpApplyHwdecForFile(m_mpv, (ID3D11Device*)recDev, "auto-copy");
        }
        mpv_set_property_string(m_mpv, "video-rotate", "no");
        m_appliedRotate.store(-1, std::memory_order_relaxed);
        // 武装发布看门狗（不是解除！）— render context 重建后 mpv 可能
        // 不再推 UPDATE_FRAME（已知行为：恢复后 position 前进但 SW 帧从未发布）。
        // 350ms 无发布 → frame-step 踢一帧(+解暂停)；1000ms 仍无 → loadfile
        // replace 兜底。SW 帧发布推进 m_gpuPubCount → 首帧到达即自动解除。
        m_glPubAtSwitch.store(m_gpuPubCount.load(std::memory_order_relaxed),
                              std::memory_order_relaxed);
        m_glKickStage.store(0, std::memory_order_relaxed);
        m_glSwitchT0Ms.store((uint32_t)GetTickCount(), std::memory_order_relaxed);
        m_swRecoveryArmed.store(true, std::memory_order_relaxed); // 首帧确认日志一次性
        // SW 自适应发布率评估重新热身（GL 期间的计数不作数）
        m_swRateArmed = false;
        m_swRateStartT = 0.0;
        if (wasNv) {
            g_nvDxPoisoned.store(true, std::memory_order_relaxed);
            videoGpuLog("[视频] GPU楔死自恢复完成→SW渲染; NV-DX interop 本会话已毒化"
                        "(后续文件直接SW, 重启进程后重试GPU)\n");
        } else {
            videoGpuLog("[视频] GPU楔死自恢复完成→SW渲染\n");
        }
        if (m_mpvGl)
            startRenderThread();
    } catch (...) {
        // (#2550) 异常详情 + 完整安全模式恢复 — 实测(yun UHD630 4K): Intel GL
        // 楔死上下文的 mpv_render_context_free 抛非std异常("未知类型"), 旧版
        // 空吞后渲染线程永停=画面永久静止。catch时 m_mpvGate 仍持有(独占
        // mpv 安全)。每步独立防护: 单步崩泄漏资源也要把 SW 链建起来(功能
        // 优先; 泄漏仅本会话一次)。
        const char* what = "未知类型";
        try {
            throw;
        } catch (const std::exception& e) {
            what = e.what();
        } catch (...) {
            what = "未知类型";   // 非std异常(Intel驱动实测): 保持占位, 详情见上方日志
        }
        videoGpuLog("[视频] recoverFromGpuWedge 异常: %s — 进入安全模式恢复(逐步防护)\n",
                    what);
        // 1. 野指针切断: free 是否完成不可信, 直接置空(最坏泄漏一次)
        m_mpvGl = nullptr;
        // 2. GPU 上下文销毁(独立防护: 楔死 ctx 的 destroy 也可能崩, 崩则放弃)
        try {
            if (m_gpu) m_gpu->destroy();
        } catch (...) {
            videoGpuLog("[视频] #2550 recover: gpu destroy 也异常(放弃销毁, 泄漏换稳定)\n");
        }
        m_gpu.reset();
        m_gpuInterop = false;
        if (!m_mpv) return;
        // 3. SW render ctx 重建 + 安全组合(与正常恢复路径同款)
        try {
            mpv_render_param sw[] = {
                {MPV_RENDER_PARAM_API_TYPE, (void*)MPV_RENDER_API_TYPE_SW},
                {MPV_RENDER_PARAM_INVALID, nullptr}
            };
            int err = mpv_render_context_create(&m_mpvGl, m_mpv, sw);
            if (err >= 0 && m_mpvGl) {
                mpv_render_context_set_update_callback(m_mpvGl, s_updateCallback, this);
                int blockFlag = 0;
                mpv_render_param blockParam = { MPV_RENDER_PARAM_BLOCK_FOR_TARGET_TIME, &blockFlag };
                mpv_render_context_set_parameter(m_mpvGl, blockParam);
            } else {
                videoGpuLog("[视频] #2550 recover安全模式: SW rc 创建失败 ret=%d\n", err);
            }
            {
                void* recDev = nullptr;
                fccPluginGetDx11Device(&recDev, nullptr);
                vpApplyHwdecForFile(m_mpv, (ID3D11Device*)recDev, "auto-copy");
            }
            mpv_set_property_string(m_mpv, "video-rotate", "no");
            m_appliedRotate.store(-1, std::memory_order_relaxed);
            m_glPubAtSwitch.store(m_gpuPubCount.load(std::memory_order_relaxed),
                                  std::memory_order_relaxed);
            m_glKickStage.store(0, std::memory_order_relaxed);
            m_glSwitchT0Ms.store((uint32_t)GetTickCount(), std::memory_order_relaxed);
            m_swRecoveryArmed.store(true, std::memory_order_relaxed);
            m_swRateArmed = false;
            m_swRateStartT = 0.0;
            // NV-DX interop 本会话毒化(与正常路径 wasNv 分支同款 — Intel 上
            // 该 interop 同样走 WGL_NV_DX 扩展, 楔死后不再重试)
            g_nvDxPoisoned.store(true, std::memory_order_relaxed);
        } catch (...) {
            videoGpuLog("[视频] #2550 recover安全模式: SW重建段异常(尽力而为)\n");
        }
        // 4. 渲染线程拉起(独立防护)
        try {
            if (!m_renderThreadRunning.load(std::memory_order_relaxed) && m_mpvGl) {
                startRenderThread();
                videoGpuLog("[视频] #2550 recover: 安全模式已重启渲染线程(SW)\n");
            }
        } catch (...) {
            videoGpuLog("[视频] #2550 recover: 安全模式重启渲染线程失败\n");
        }
    }
}
#endif

void VideoPlayer::enableHardwareDecode() {
    if (!m_mpv || !m_useDx11) return; // GL 后端 init 时已 auto-safe，无需切换
    // 预读槽 init 用 vd-lavc-threads=2 轻量解码省 CPU，但 promote 后
    // 该全局 option 无人重设 —— 硬解不可用的文件（如 >4096 宽 H264，NVDEC
    // H264 硬件上限 4096x4096）回退软解时将永久 2 线程，远低于内容帧率
    // （实测 5K@64fps 幻灯片卡顿）。播放槽重设为 auto(0)：硬解成功时无影响，
    // 软解时全核自适应（与 mpv.exe 默认一致）。调用点（promoteSlot /
    // vp_load_file 冷加载）渲染线程均已 stop（m_mpvGate 独占），主线程写 mpv 安全。
    mpv_set_property_string(m_mpv, "vd-lavc-threads", "0");
#ifdef _WIN32
    // lite-GL 槽晋升 — 只升级 interop（memory_object/NV 私有设备），
    // render context 不重建 → mpv 解码/vo 状态原样延续 → 预读锁存帧直接续播。
    if (m_gpuInterop && m_gpu && m_gpu->lite()) {
        // 本会话 NV-DX 已毒化 — 保持 lite（主线程走 SW 消费管线），
        // 不再升级 interop（升级→楔死→自恢复的循环毫无意义）
        if (g_nvDxPoisoned.load(std::memory_order_relaxed)) {
            static bool s_poisonLogged = false;
            if (!s_poisonLogged) {
                s_poisonLogged = true;
                videoGpuLog("[视频] GPU路径: NV-DX 本会话已毒化, 保持 lite/SW 消费\n");
            }
            return;
        }
        // (#2550) Intel 核显 — 同款保持 lite/SW 消费（GL 持续渲染通路实测
        // 慢, 见 tryEnableGpuInterop 拦截注释; FCC_FORCE_GLRENDER=1 逃生门）
        if (vpIsIntelGpu() && !fcc::envGet("FCC_FORCE_GLRENDER")) {
            static bool s_intelKeepLite = false;
            if (!s_intelKeepLite) {
                s_intelKeepLite = true;
                videoGpuLog("[视频] #2550 Intel核显: 保持 lite/SW 消费"
                            "(不升级 interop, GL通路实测慢)\n");
            }
            return;
        }
        if (m_gpu->upgradeNv()) {
            applyGpuHwdec();      // init 已设同值 → no-op（无解码器重init）
            applyRotateForPlayback(); // init 已设 0 → no-op（无 RECONFIG）
            // 晋升后武装秒切看门狗 — promote 恰逢 mpv 已排队帧但 UPDATE_FRAME
            // 不再来（旧观察「4K 黑屏」）、或首帧发布因事件竞态延迟时：350ms 无 GPU
            // 帧发布 → frame-step 踢一帧；1000ms 仍无 → 回退 loadfile replace 兜底。
            // 正常路径首帧 ~100ms 内发布即自动解除监视，无额外开销。
            // 武装前直接查询确认是视频文件（此刻渲染线程已停，主线程独占 mpv，
            // 与 mpvFileMatchesCurrent 同理）；事件丢失导致 m_hasVideo=false 时
            // 也能武装（否则看门狗在直开复现路径整体失效）。
            if (m_fileLoaded && m_mpv && !m_currentPath.empty()) {
                int64_t vwq = 0;
                bool vpOk = mpv_get_property(m_mpv, "video-params/w", MPV_FORMAT_INT64, &vwq) >= 0;
                // vwq>0/m_hasVideo 可能来自内嵌封面轨(单帧图片, albumart=yes)
                // — 音乐封面不走 mpv 渲染、帧已锁存，发布计数永不前进；武装看门狗
                // 必在 1000ms 误判「无GPU帧」回退 loadfile replace → 歌曲从头重播
                // (第一秒重复播放)。封面轨一律不武装。
                if (((vpOk && vwq > 0) || m_hasVideo) &&
                    !mpvSelectedVideoIsAlbumArt(m_mpv)) {
                    m_hasVideo = true;
                    m_glPubAtSwitch.store(m_gpuPubCount.load(std::memory_order_relaxed),
                                          std::memory_order_relaxed);
                    m_glKickStage.store(0, std::memory_order_relaxed);
                    m_glSwitchT0Ms.store((uint32_t)GetTickCount(), std::memory_order_relaxed);
                    videoGpuLog("[视频] GPU路径: 晋升武装秒切看门狗: %s\n", m_currentPath.c_str());
                }
            }
            return;
        }
        // 升级失败：保持 lite — 主线程走 SW 消费管线（锁存像素），
        // hwdec 保持 nvdec-copy（GL 渲染软解帧也正常）。
        videoGpuLog("[视频] GPU路径: interop 升级失败, 以 lite(SW消费)继续播放\n");
        return;
    }
    if (!m_gpuInterop)
        tryEnableGpuInterop();
    if (m_gpuInterop) {
        applyGpuHwdec();
        applyRotateForPlayback(); // GL 恢复元数据角度（预读槽带 no 晋升而来）
        return;
    }
#endif
    // SW 回退: AV1 + d3d11va-copy 会停摆，排除 av1 走 dav1d
    const char* vcodec = mpv_get_property_string(m_mpv, "video-codec");
    if (vcodec && strstr(vcodec, "av1")) {
        mpv_free((void*)vcodec);
        applyRotateForPlayback(); // SW 渲染保持 no（防旋转崩溃）
        return;
    }
    if (vcodec) mpv_free((void*)vcodec);
    vpApplyHwdec(m_mpv, vpHwdecCopyMode());
    applyRotateForPlayback(); // SW 渲染保持 no（防旋转崩溃）
}

// 按"当前渲染模式"选择 video-rotate —— mpv 0.41-dev 的 SW 渲染
// (MPV_RENDER_API_TYPE_SW) 在渲染任何需要旋转的帧（±90° 元数据或显式角度）时
// 会读无效地址崩溃（实测 H264/HEVC 8/10bit 全崩）。GL 互操作渲染旋转正常。
//   - SW 渲染上下文（预读槽 / 互操作失败回退）→ video-rotate=no（不旋转，保命；
//     预读槽画面不上屏无副作用；播放槽 SW 回退属罕见降级，画面方向暂不校正）。
//   - GL 互操作（播放槽）→ video-rotate=<元数据角度>（绝对角度语义，实测与
//     "跟随元数据"行为一致；角度来自 video-params/rotate 解码层属性）。
void VideoPlayer::applyRotateForPlayback() {
    if (!m_mpv) return;
#ifdef _WIN32
    // DX11 后端: 仅 GPU 互操作（GL 渲染）安全；否则为 SW 渲染。
    // OpenGL 后端: mpv render context 本身是 GL，旋转渲染安全。
    // (#2665风主实测修复) wid直通=vo=gpu(d3d11)在mpv着色器内旋转渲染输出,
    // 无SW崩溃路径 → 恒安全; 旧判定m_gpuInterop=false误归SW→rotate=no
    // (忽略元数据+覆盖用户角)=任意角旋转不生效只多黑边
    bool gl = m_widEmbed ? true : (m_useDx11 ? (m_gpuInterop && m_gpu && m_gpu->ready()) : true);
#else
    bool gl = true;
#endif
    // mpv video-rotate 语义实测：叠加在旋转元数据之上的
    // 额外角度；0 = 等价默认（跟随元数据），no = 忽略元数据（不旋转）。
    //   - SW 渲染 → no（不旋转保命；预读槽画面不上屏无副作用）
    //   - GL 渲染 → 0（等价 mpv 默认，旋转正常且方向正确）
    int target = gl ? 0 : -1;
    // 幂等守卫：与已应用值一致时不写属性（写属性会触发 mpv 内部 reconfig 抖动）
    if (m_appliedRotate.load(std::memory_order_relaxed) == target)
        return;
    if (gl)
        mpv_set_property_string(m_mpv, "video-rotate", "0");
    else
        mpv_set_property_string(m_mpv, "video-rotate", "no");
    m_appliedRotate.store(target, std::memory_order_relaxed);
    LOGD("[视频] #1774 video-rotate => %s (gl=%d standby=%d)\n",
             gl ? "0" : "no", (int)gl, (int)m_standby);
}

// #9652: 纯音频扩展名表 — 与宿主 src/image_list.cpp 的 musicExtensions 镜像
// (插件DLL不链接宿主符号; 增删音频格式须两处同步)。MIDI 在 loadFile 另有
// 分支(不达mpv), 列入无妨。仅用于rc类型裁定/预读门判定, 不影响媒体归类。
static const char* s_audioOnlyExts[] = {
    ".mp3", ".flac", ".wav", ".ogg", ".oga", ".m4a", ".aac", ".opus",
    ".wma", ".ape", ".mka", ".aiff", ".aif", ".amr", ".mid", ".midi",
    ".ac3", ".dts", ".alac", ".caf", ".cue"
};
static constexpr int s_numAudioOnlyExts =
    sizeof(s_audioOnlyExts) / sizeof(s_audioOnlyExts[0]);

bool VideoPlayer::isAudioOnlyPath(const std::string& path) {
    size_t dot = path.find_last_of('.');
    if (dot == std::string::npos || dot + 1 >= path.size()) return false;
    char buf[16];
    size_t n = 0;
    for (size_t i = dot; i < path.size() && n < sizeof(buf) - 1; ++i) {
        char c = path[i];
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');   // ASCII小写(免locale)
        buf[n++] = c;
    }
    buf[n] = '\0';
    for (int i = 0; i < s_numAudioOnlyExts; ++i)
        if (strcmp(buf, s_audioOnlyExts[i]) == 0) return true;
    return false;
}

// (#2654) 帧发布唤醒事件(auto-reset) — 渲染线程 publish 新帧时置位，主循环节流
// 等待该句柄使循环节奏跟随内容到达节拍(满帧率根修)。非Windows为 no-op。
void VideoPlayer::ensureFrameEvent() {
#ifdef _WIN32
    if (!m_frameEvt)
        m_frameEvt = CreateEventW(nullptr, FALSE, FALSE, nullptr);
#endif
}

void VideoPlayer::closeFrameEvent() {
#ifdef _WIN32
    if (m_frameEvt) {
        CloseHandle((HANDLE)m_frameEvt);
        m_frameEvt = nullptr;
    }
#endif
}

void VideoPlayer::signalFramePublished() {
#ifdef _WIN32
    if (m_frameEvt) SetEvent((HANDLE)m_frameEvt);
#endif
}

// 序14: 渲染线程唤醒事件 — auto-reset，等待方消费后自动复位。
void VideoPlayer::ensureRtWakeEvent() {
#ifdef _WIN32
    if (!m_rtWakeEvt)
        m_rtWakeEvt = CreateEventW(nullptr, FALSE, FALSE, nullptr);
#endif
}

void VideoPlayer::closeRtWakeEvent() {
#ifdef _WIN32
    if (m_rtWakeEvt) {
        CloseHandle((HANDLE)m_rtWakeEvt);
        m_rtWakeEvt = nullptr;
    }
#endif
}

void VideoPlayer::signalRtWake() {
#ifdef _WIN32
    if (m_rtWakeEvt) SetEvent((HANDLE)m_rtWakeEvt);
#endif
}

bool VideoPlayer::waitRtWake(unsigned ms) {
#ifdef _WIN32
    if (!m_rtWakeEvt) {
        Sleep(ms);   // 无事件(非Win/未创建) → 原固定节流语义
        return false;
    }
    return WaitForSingleObject((HANDLE)m_rtWakeEvt, (DWORD)ms) == WAIT_OBJECT_0;
#else
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
    return false;
#endif
}

// (#2665) wid嵌入模式启用 — 详述见 video_player.h声明处。仅置原子标志:
// wid/vo/gpu-api/hwdec属性由渲染线程wid事件泵首航下发(该线程=mpv独占线程,
// 免主线程与rc_create/mpv内部锁竞争)。同时作废预热软解pending(#2608/#2635
// 的运行时hwdec切换会覆盖d3d11va零拷贝, wid模式下无意义且有害)。
void VideoPlayer::enableWidEmbed(void* hwnd) {
    if (!hwnd) return;
    m_widHwndReq.store(hwnd, std::memory_order_release);
    if (!m_widEmbed) {
        m_widEmbed = true;
        m_warmupHwdecPending.store(false, std::memory_order_release);
        m_hwdecWarmupSoft.store(false, std::memory_order_release);
        // (#2665) 失效矩形去抖缓存: vid窗可能处于SW_HIDE(上次关闭直通遗留)或
        // 1x1初建态, 早退条件"rect不变+below"若命中→永不SWP_SHOWWINDOW→画面消失
        m_widRectLast[0] = -32767;
        m_widSettleT0 = 0;          // (#3491) 重置沉降窗: 新装载重新触发widReady后1s重assert
        m_widHidePending = false;   // 再开直通: 取消未完成的延迟隐藏
        videoGpuLog("[视频] #2665 wid嵌入模式已请求: hwnd=%p "
                    "(属性由渲染线程下发)\n", hwnd);
    }
}


static HWND vpWidVideoHwnd() { return s_widWin.hwnd; }

// (#2665风主令) vid窗确保存在(独立消息泵线程宿主) — initBegin与"即时开启直通"共用。
// 旧线程可能已退出(窗被销毁): join后再起新线程(对joinable线程赋值否则std::terminate)。
static HWND vpEnsureWidWindow() {
#ifdef _WIN32
    if (s_widWin.hwnd && IsWindow(s_widWin.hwnd)) return s_widWin.hwnd;
    if (s_widWin.th.joinable()) {
        if (s_widWin.hwnd && IsWindow(s_widWin.hwnd))
            PostMessageW(s_widWin.hwnd, WM_CLOSE, 0, 0);
        s_widWin.th.join();
        s_widWin.hwnd = nullptr;
    }
    if (!s_widWin.ready)
        s_widWin.ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    ResetEvent(s_widWin.ready);
    s_widWin.th = std::thread([](HANDLE ready) {
        // 窗口必须宿在带消息泵的线程: mpv vo_w32与窗口SendMessage交互, 无泵线程
        // 宿主窗口→"unable to create window"→vo init失败视频轨eof(widprobe同机
        // main线程泵消息实测满帧29.97; fcc initBegin调用线程无泵实测必死)。
        WNDCLASSW wc = {};
        wc.lpfnWndProc = vpWidWndProc;   // #3423: WM_WIDSYNC自同步命令消费
        wc.lpszClassName = L"fcc_wid_video";
        RegisterClassW(&wc);
        // 初始1x1左上隐藏窗 — 首次同步前不挡主窗UI/透出(大黑窗裸奔旧弊)
        // (#3423) 创建即穿透+永不激活: 装载期(每帧幂等收敛生效前的窗口期)
        // vid窗可被点击激活→抢键盘焦点→键盘永久被吞(风主双击4k实测键鼠
        // 卡死根因); TRANSPARENT挡鼠标命中, NOACTIVATE挡激活抢焦点。
        HWND hwnd = CreateWindowExW(
            WS_EX_TOOLWINDOW | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE,
            L"fcc_wid_video", L"fcc_wid_video",
            WS_POPUP, 0, 0, 1, 1,
            nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        videoGpuLog("[视频] #2665 wid视频窗创建(独立线程): %p (待同步)\n", (void*)hwnd);
        s_widWin.hwnd = hwnd;
        SetEvent(ready);
        MSG msg;
        while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
            if (msg.message == WM_CLOSE || msg.message == WM_QUIT) break;
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        videoGpuLog("[视频] #2665 wid视频窗线程退出\n");
    }, s_widWin.ready);
    WaitForSingleObject(s_widWin.ready, 5000);
    return s_widWin.hwnd;
#else
    return nullptr;
#endif
}


// (#2665) wid视频窗位置同步 — 主线程每帧Present后调用一次(矩形去抖=静止期零调用)。
// ⚠废弃owner关系(旧vid=main.owner): 移动owner会连带挪owned主窗(整对挪位=视觉
// 上面板不跟手), 且WM_WINDOWPOSCHANGED同步SendMessage给正卡在Present的主线程
// (跨线程序列化) → xin拖动实测迭代掉3Hz。现vid=主窗同级下层窗:
// insertAfter=主窗(继承其topmost band)+从主窗GW_HWNDNEXT向下遍历校验顺序(系统窗
// 可插在两者之间, 精确匹配会抖动 — 同 platform_win32.cpp fsOverlay 已验证范式)。
void VideoPlayer::widSyncWindow() {
#ifdef _WIN32
    // (#2665无缝) wid激活期或退役wid期(画面持续呈现)都同步跟随; 纯GL期
    // (无wid无退役)不动窗
    if (!m_widEmbed && !s_retiredWid) return;
    // (#2665无缝切换) 装载期即SHOW就位 — vid窗在主窗下层, 装载期黑swapchain
    // 被主窗GL旧帧盖住不可见, DWM重定向提前建立(交接帧透出零黑帧; 旧门
    // "装载完成才SHOW"=SHOW沿DWM建立间隙1-2帧黑屏, f06铁证)
    HWND hwnd = vpWidVideoHwnd();
    HWND main = (HWND)fccPluginGetMainHwnd();
    if (!hwnd || !IsWindow(hwnd) || !main) return;
    // owner链解除(幂等): 主窗不再随vid窗挪位; owned主窗默认不入任务栏 → 保条目
    if (GetWindowLongPtrW(main, GWLP_HWNDPARENT) != 0) {
        SetWindowLongPtrW(main, GWLP_HWNDPARENT, (LONG_PTR)0);
        LONG_PTR mex = GetWindowLongPtrW(main, GWL_EXSTYLE);
        if (!(mex & WS_EX_APPWINDOW))
            SetWindowLongPtrW(main, GWL_EXSTYLE, mex | WS_EX_APPWINDOW);
        m_widRectLast[0] = -32767;   // 强制重新就位
        videoGpuLog("[视频] #2665 owner链解除: vid窗改为主窗同级下层窗\n");
    }
    LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if ((ex & (WS_EX_TRANSPARENT | WS_EX_NOACTIVATE)) !=
        (WS_EX_TRANSPARENT | WS_EX_NOACTIVATE)) {
        // 命中穿透: 鼠标全归主窗(缩放/拖动/右键/滚轮即时), vid仅视觉层;
        // NOACTIVATE防mpv vo_w32重置样式后vid窗被激活抢键盘焦点。
        // #3423: 置EXSTYLE+FRAMECHANGED是SendMessage语义, 投递vid线程执行
        // (幂等: 应用前每帧重复投递, 下帧读到双标志即收敛)
        WidSyncCmd c;
        c.op = 2;
        c.exStyle = ex | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE;
        vpWidPostCmd(c);
    }
    float rx = 0, ry = 0, rw = 0, rh = 0;
    fccPluginGetVideoRect(&rx, &ry, &rw, &rh);
    // 主窗最小化/隐藏/无有效矩形(音频): vid挪屏外(同级窗无owner连带, 主窗不受影响)
    if (IsIconic(main) || !IsWindowVisible(main) || rw < 2 || rh < 2) {
        // (#3491直通) 启动期场景rect无效(洞未挖出,需宿主设备~2.7s): vid若挪屏外则mpv
        // gpu vo首帧不可见。mpv已就绪(m_firstFrameReady=RECONFIG:vo建设备+首帧解码配置
        // 完成)且主窗可见时,按aspect在主窗内自算rect置顶(insertAfter=NULL=HWND_TOP),让
        // 首帧早于场景洞上屏;场景就绪(rect有效)回正常路径沉主窗下方。音频/未就绪仍挪屏外。
        if (!IsIconic(main) && IsWindowVisible(main) && m_widEmbed &&
            m_firstFrameReady && m_frameW > 0 && m_frameH > 0) {
            RECT mc{};
            if (GetClientRect(main, &mc) && mc.right > 1 && mc.bottom > 1) {
                float ar = (float)m_frameW / (float)m_frameH;
                int mw = mc.right, mh = mc.bottom;
                int fw = mw, fh = (int)((float)mw / ar + 0.5f);
                if (fh > mh) { fh = mh; fw = (int)((float)mh * ar + 0.5f); }
                POINT pt = { (mw - fw) / 2, (mh - fh) / 2 };
                ClientToScreen(main, &pt);
                // 去抖: aspect rect稳定,仅变化时投递(首投带FRAMECHANGED踢DWM合成)
                if (m_widRectLast[0] != pt.x || m_widRectLast[1] != pt.y ||
                    m_widRectLast[2] != fw || m_widRectLast[3] != fh) {
                    WidSyncCmd c;
                    c.op = 0;
                    c.x = pt.x; c.y = pt.y; c.w = fw; c.h = fh;
                    c.swpFlags = SWP_FRAMECHANGED;
                    c.insertAfter = nullptr;   // HWND_TOP: vid置顶主窗之上,启动期透出
                    vpWidPostCmd(c);
                    m_widRectLast[0] = pt.x; m_widRectLast[1] = pt.y;
                    m_widRectLast[2] = fw; m_widRectLast[3] = fh;
                    videoGpuLog("[视频] #3491直通 启动期vid置顶 aspect rect=(%d,%d %dx%d)\n",
                                pt.x, pt.y, fw, fh);
                }
                return;
            }
        }
        if (m_widRectLast[0] != -32767) {
            videoGpuLog("[视频] #3491 widSyncWindow挪屏外op=1\n");
            WidSyncCmd c;   // #3423: 挪屏外投递vid线程(异步, 零跨线SendMessage)
            c.op = 1;
            vpWidPostCmd(c);
            m_widRectLast[0] = -32767;
        }
        return;
    }
    // 逻辑坐标→客户像素(宿主wdAvoidImageRect同款公式): image_get_rect返回
    // viewer逻辑坐标, DPI缩放/非整数客户尺寸下客户像素≠逻辑(sc=ClientW/screenW)
    int vw = 0, vh = 0;
    RECT crc{};
    float sc = 1.0f;
    if (fccPluginGetViewerSize(&vw, &vh) && GetClientRect(main, &crc) && crc.right > 0)
        sc = crc.right / (float)vw;
    POINT pt = { (LONG)(rx * sc), (LONG)(ry * sc) };
    ClientToScreen(main, &pt);
    const LONG sx = pt.x, sy = pt.y, sw2 = (LONG)(rw * sc), sh2 = (LONG)(rh * sc);
    // 层序校验: vid必须紧邻主窗正下方 — 旧宽松遍历(允许隔64窗)在主窗激活
    // 提顶后失效: 中间隔的是盖视频的普通窗(vid窗被继续盖=点击视频不置顶,
    // 拖动才触发重插, 风主实测#3); 改紧邻判定, 不满足即重插(每帧零成本)
    const bool below = (GetWindow(main, GW_HWNDNEXT) == hwnd);
    // (#3491) widReady起1s沉降窗: DWM对新SHOW窗惰性合成(偶发无画面, 需缩放改矩形才出图)。
    // 窗内每帧重assert位置+FRAMECHANGED强制DWM反复重合成vid窗层确保上屏; 窗外恢复去抖零SetWindowPos。
    if (widReady() && m_widSettleT0 == 0) m_widSettleT0 = GetTickCount();
    const bool settle = (m_widSettleT0 != 0 && GetTickCount() - m_widSettleT0 < 1000);
    if (!settle && sx == m_widRectLast[0] && sy == m_widRectLast[1] &&
        sw2 == m_widRectLast[2] && sh2 == m_widRectLast[3] && below)
        return;   // 矩形+层序均就位且非沉降期: 静止期零SetWindowPos
    // (#2665无缝切换) 首次SHOW判定(复位哨兵-32767): DWM对新SHOW窗惰性合成
    // ("拖动才显示"同根) — SHOW帧带SWP_FRAMECHANGED强制DWM立即重合成
    const bool firstShow = (m_widRectLast[0] == -32767);
    m_widRectLast[0] = sx; m_widRectLast[1] = sy;
    m_widRectLast[2] = sw2; m_widRectLast[3] = sh2;
    // (#2665一步到位) 旋转在途: 冻结矩形等mpv应用变换(VIDEO_RECONFIG放行,
    // 300ms兜底防事件丢失死锁) — 同拍换窗+内容后转=错配帧(横画装竖窗=压扁
    // 变形, 风主怒斥"非90度角画面")。RECONFIG清除点见processMpvEvents。
    if (m_widTransPending) {
        if (GetTickCount() - m_widTransT0 < 300) return;
        m_widTransPending = false;
    }
    const DWORD swpT0 = GetTickCount();
    // #3423: 主同步改vid线程执行(异步投递) — 原主线程SetWindowPos(vid)是
    // SendMessage语义, vid线程被驱动/RPC异常打死时主线程永久阻塞=整窗冻结
    // 无法交互(xin集显播放4k实锤)。投递后主线程零等待, 消息堆积幂等收敛。
    WidSyncCmd c;
    c.op = 0;
    c.x = sx; c.y = sy; c.w = sw2; c.h = sh2;
    c.swpFlags = ((firstShow || settle) ? SWP_FRAMECHANGED : 0);
    c.insertAfter = main;
    vpWidPostCmd(c);
    static uint32_t s_swpLogN = 0;
    if ((s_swpLogN++ & 63) == 0)
        videoGpuLog("[视频] #3423 wid窗同步(投递vid线程): t=%u screen=(%d,%d %dx%d) below=%d\n",
                    swpT0, sx, sy, sw2, sh2, (int)below);
#endif
}

// (#2665 P1b) wid旋转/翻转直通 — mpv gpu vo在D3D11着色器里旋转/镜像,
// 零帧率代价(实测满帧保持); video-rotate叠加在元数据旋转之上(绝对角
// 语义与GL路径一致), video-flip-horizontal=宿主flipH左右镜像语义。
// (#2665风主令 0.35.58) 90°/270°不再下发aspect-override: 旧"互换aspect"
// 是拉伸填满语义 — mpv把内容非均匀拉伸到互换比例再旋转 = 画面压扁
// (xin实测铁证: 4K屏4k.mp4 rot90画面充满1728x3072窗口但内容变形)。
// 正确语义=epyc纹理路径: 内容keepaspect均匀缩放, 宿主vid窗矩形=
// swap(baseW,baseH)*scale严格维持原大小(y=-456超屏实测, 溢出由OS裁剪),
// 窗口比例==旋转后内容比例 → mpv自然精确填满零变形。恒override=no。
void VideoPlayer::applyWidTransform(double deg, bool flipH) {
    if (!m_widEmbed || !m_mpv) return;
    m_widRotDeg = std::fmod(std::fmod(deg, 360.0) + 360.0, 360.0);
    m_widFlipH = flipH;
    m_widTransPending = true;   // (#2665) 旋转在途: vid窗矩形冻结, 等mpv应用变换(VIDEO_RECONFIG)放行=一步到位
    m_widTransT0 = GetTickCount();
    videoGpuLog("[#2665x] t=%u applyWidTransform rot=%.2f flip=%d (set_property前)\n",
                GetTickCount(), m_widRotDeg, (int)flipH);
    // (#2665风主实测定案) 本libmpv着色器rotate只对90°整数倍生效(db285铁证:
    // str(90)真转, str(1..4)不转只AABB黑边; DOUBLE=-11/浮点串Invalid/command=-4
    // 均失败) → 直通内仅下发正交角; 任意角由宿主GL路径GPU MVP旋转处理
    // (image_ops非正交沿自动退出直通, 真GPU旋转非CPU滤镜, 保持直通语义纯净)
    bool ortho = std::abs(std::fmod(m_widRotDeg, 90.0)) < 0.5 ||
                 std::abs(std::fmod(m_widRotDeg, 90.0) - 90.0) < 0.5;
    if (ortho) {
        char rotStr[16];
        snprintf(rotStr, sizeof(rotStr), "%d", (int)std::lround(m_widRotDeg));
        mpv_set_property_string(m_mpv, "video-rotate", rotStr);
    } else {
        // (#2665) 非正交角兜底: 宿主开直通沿(image_ops)已吸附90°, 但插件可能
        // 残留任意角(FILE_LOADED沿~4458重发经此) → 吸附最近90°整数倍下发,
        // 内容与宿主vid窗矩形(正交swap口径)同拍同步=无黑边错配
        double snapped = std::round(m_widRotDeg / 90.0) * 90.0;
        m_widRotDeg = std::fmod(std::fmod(snapped, 360.0) + 360.0, 360.0);
        char rotStr[16];
        snprintf(rotStr, sizeof(rotStr), "%d", (int)std::lround(m_widRotDeg));
        mpv_set_property_string(m_mpv, "video-rotate", rotStr);
    }
    mpv_set_property_string(m_mpv, "video-flip-horizontal", flipH ? "yes" : "no");
    mpv_set_property_string(m_mpv, "video-aspect-override", "no");
    videoGpuLog("[视频] #2665 wid变换直通: rotate=%.2f flipH=%d (keepaspect, 宿主矩形按任意角AABB联动)\n",
                m_widRotDeg, (int)flipH);
}

// (#2665) wid属性一次性下发 — 渲染线程wid事件泵消费m_widHwndReq。
// wid/vo/gpu-api均带UPDATE_VO语义, mpv换vo重建; hwdec=d3d11va与vo的D3D11
// 设备同源零拷贝。失败不重试(诊断日志留痕, 保持libmpv模式沿用SW管线)。
// (#2665) wid失败回退GL管线 — rc已被即时切换路径拆毁(或首航从未建), 只置
// m_widEmbed=false撒手不管 → 无rc无vo输出=黑屏死路。恢复与关闭直通路径同款:
// vo=libmpv+rc重建+保位置补发(hotReload), 渲染线程调用loadFile安全(原子标志+
// 挂起补发机制)。供widApplyPending下发失败与泵装载看门狗共用。
void VideoPlayer::widFallbackToGl(const char* why) {
    if (!m_mpv) return;
    mpv_set_property_string(m_mpv, "vo", "libmpv");   // vo未切或切换失败: 幂等复位
    m_widEmbed = false;
    m_widRectLast[0] = -32767;                        // 再开启直通时必重新就位+SHOW
    m_widLoadT0 = 0;
    m_widHidePending = true;                          // vid窗若曾SHOW, 等首帧后延迟退场
    m_widHideT0 = GetTickCount();
    m_rcModeReq.store(1, std::memory_order_release);          // DX11槽: rc段按探测定GL/SW
    m_rcCreateInRenderThread.store(true, std::memory_order_release);
    signalRtWake();   // 序14: rc创建请求沿唤醒渲染线程
    const std::string path = m_currentPath;
    if (!path.empty()) loadFile(path, m_position, m_paused, /*hotReload=*/true);
    videoGpuLog("[视频] #2665 wid回退GL管线(%s): vo=libmpv+rc重建+保位置补发 pos=%.2f\n",
                why, m_position);
}

void VideoPlayer::widApplyPending() {
    void* hwnd = m_widHwndReq.exchange(nullptr, std::memory_order_acq_rel);
    if (!hwnd || !m_mpv) return;
    int64_t wid = (int64_t)(intptr_t)hwnd;
    if (mpv_set_property(m_mpv, "wid", MPV_FORMAT_INT64, &wid) < 0) {
        widFallbackToGl("set wid被拒");
        return;
    }
    if (mpv_set_property_string(m_mpv, "vo", "gpu") < 0) {   // 运行时vo切换被拒=mpv无输出
        widFallbackToGl("vo=gpu被拒");
        return;
    }
    mpv_set_property_string(m_mpv, "gpu-api", "d3d11");     // mpv自建D3D11设备+flip呈现
    mpv_set_property_string(m_mpv, "hwdec", "d3d11va");     // 同设备零拷贝硬解
    mpv_set_property_string(m_mpv, "keepaspect", "yes");
    // wid模式无rc概念 — 作废一切lazy-rc请求(残留会挂起后续loadFile补发)
    m_rcCreateInRenderThread.store(false, std::memory_order_release);
    // (#2665根修) 强制vo呈现链重建: 运行时libmpv→gpu切换对"持续播放中"的
    // 文件不触发VIDEO_RECONFIG(0.36.5铁证: tp每秒前进但画面冻死; 经历过
    // loadfile replace后再切换则RECONFIG即刻到来)。loadfile replace保位置
    // 重载, mpv立即重建渲染链, vid窗冻旧帧~340ms后无缝续播(远好于冻死)。
    const std::string path = m_currentPath;
    if (!path.empty()) {
        m_hasPendingLoad = false;   // 丢弃关闭期遗留挂起补发(其rc依赖刚被作废)
        loadFile(path, m_position, m_paused, /*hotReload=*/true);
    }
    videoGpuLog("[视频] #2665 wid嵌入生效: vo=gpu/d3d11 hwdec=d3d11va wid=%lld%s\n",
                (long long)wid, path.empty() ? "" : " +保位置重载");
}

// (#2665) wid模式每秒诊断 — 视频由mpv独立呈现, 宿主侧无帧事件可统计,
// 以time-pos前进速率+estimated-vf-fps(vo实际输出帧率)判定流畅性。
void VideoPlayer::widDiagTick() {
#ifdef _WIN32
    const uint32_t now = GetTickCount();
    if (m_widDiagLastMs && now - m_widDiagLastMs < 1000) return;
    m_widDiagLastMs = now;
    if (!m_mpv) return;
    double vfFps = 0.0, pos = -1.0;
    int paused = 0;
    char* s = mpv_get_property_string(m_mpv, "estimated-vf-fps");
    if (s) { vfFps = atof(s); mpv_free(s); }
    s = mpv_get_property_string(m_mpv, "time-pos");
    if (s) { pos = atof(s); mpv_free(s); }
    mpv_get_property(m_mpv, "pause", MPV_FORMAT_FLAG, &paused);
    char* hw = mpv_get_property_string(m_mpv, "hwdec-current");
    videoGpuLog("[视频] #2665 wid诊断: tp=%.2f vf-fps=%.1f pause=%d hwdec=%s "
                "frame=%dx%d\n",
                pos, vfFps, paused, hw ? hw : "?", m_frameW, m_frameH);
    if (hw) mpv_free(hw);
#endif
}

bool VideoPlayer::initBegin(bool useDx11, bool standby) {
    // #9640 阶段1(主线程, 快): 锁+mpv_create+lite-GL ctx+全部options;
    // 末尾启动后台线程跑 mpv_initialize(GPU高负载下可达18-30s的唯一黑洞段)。
    std::lock_guard<std::mutex> initLk(m_initMu);
    ensureFrameEvent();  // (#2654) 发布唤醒事件(幂等, 重复begin同样保证句柄存在)
    if (m_mpv) {
        // 已有实例: 重复begin=此前begin过(core可能进行/完成/失败), 状态沿用
        return m_coreState.load(std::memory_order_acquire) != 3;
    }
    m_useDx11 = useDx11;
    m_standby = standby;
    m_finishCalled = false;
    m_coreInitErr = 0;

    m_wsBeforeInit = processWorkingSetBytes();

    m_mpv = mpv_create();
    if (!m_mpv) { LOGW("[视频] mpv_create 失败\n"); return false; }

    mpv_set_option_string(m_mpv, "vo", "libmpv");
#ifdef _WIN32
    // (#2665) wid嵌入实验 — FCC_WID_EMBED=1 且播放槽(非预读): mpv以
    // vo=gpu(d3d11)+wid独立呈现到顶层视频窗, 硬解d3d11va零拷贝, 绕开GL
    // interop(Intel WGL_NV_dx_interop驱动级楔死)与SW渲染(CPU 4K瓶颈)双
    // 管线。选项在mpv_initialize前下发 = 无vo=libmpv期, 全程无rc概念,
    // 渲染线程直接走wid事件泵。P0: 视频窗为独立顶层窗(性能验证用)。
    // (#2665风主令) 硬件直通 = 右键菜单·视频控制最后一项(config.hwDirect, 低性能
    // 硬件默认开)经 vp_set_direct_default 下发; env仅诊断逃生门。开启时mpv以
    // vo=gpu(d3d11)+wid独立呈现到视频窗, 硬解d3d11va零拷贝, 绕开GL interop
    // (Intel WGL_NV_dx_interop驱动级楔死)与SW渲染(CPU 4K瓶颈)双管线。选项在
    // mpv_initialize前下发 = 无vo=libmpv期, 全程无rc概念, 渲染线程走wid事件泵。
    if (useDx11 && !standby && vpDirectWanted()) {
        // (#2665) wid嵌入 — FCC_WID_EMBED=1强制 / Intel核显默认启用(FCC_NO_WID
        // 逃生门): mpv以vo=gpu(d3d11)+wid独立呈现到顶层视频窗, 硬解d3d11va
        // 零拷贝, 绕开GL interop(Intel WGL_NV_dx_interop驱动级楔死)与SW渲染
        // (CPU 4K瓶颈45-71ms/帧)双管线。选项在mpv_initialize前下发 = 无
        // vo=libmpv期, 全程无rc概念, 渲染线程直接走wid事件泵。
        // Intel默认启用的依据: xin实测UPLW呈现150-230ms/帧+SW渲染叠加=2fps,
        // wid嵌入实测4K HEVC 46Mbps满帧30fps零拷贝直渲(wid_test7)。
        // 窗口线程宿主与消息泵要求见上方 WidVideoWin 注释(s_widWin)。
        HWND vh = vpEnsureWidWindow();   // (#2665) 窗创建/重建共用helper(即时开启直通亦走它)
        // (#2665) set_option失败必须跳过wid分支: 强行m_widEmbed=true会让mpv停在
        // vo=libmpv(上方默认值)且宿主不建rc → 无输出黑屏死路(首航"视频不显示"候选)
        int64_t widOpt = vh ? (int64_t)(intptr_t)vh : 0;
        const int widRet = widOpt ? mpv_set_option(m_mpv, "wid", MPV_FORMAT_INT64, &widOpt) : -1;
        // (#3491直通) vo=gpu直启: mpv_initialize即建D3D设备+硬解d3d11va,免csw(坏,
        // "csw not found"零输出)+免widUpgradeToGpu宿主设备门控。mpv自建设备独立宿主。
        const int voRet = widRet >= 0 ? mpv_set_option_string(m_mpv, "vo", "gpu") : -1;
        if (widRet >= 0 && voRet >= 0) {
            // (#2665) d3d11后端疑似Intel进程内wid死锁(60s零装载) — FCC_WID_GL=1
            // 切mpv内部GL呈现(win/WGL context)对照实验定位
            // (#3494) 默认 d3d11(零拷贝 d3d11va, wid 内容可经 DComp 变换直通=滚轮缩放
            // 平滑)。曾因 fcc.exe 映像名触发 Windows AppHelp 兼容路径(进程内首个
            // D3D11CreateDevice 0.8~2.5s)把 Intel 集显默认切 GL, 但 GL wid 为普通子窗口
            // (初始 1x1, 缩放靠改窗矩形, 滚轮缩放严重抖动)且首帧不早; 根治为可执行
            // 文件改名 FanSeeSee.exe(xin 实测设备创建 2136ms→70ms, 可见首帧 ~0.47s)。
            // FCC_WID_GL=1 强制 GL(任意 GPU), =0 强制 d3d11。
            bool glApi = false;
            if (const char* e = fcc::envGet("FCC_WID_GL")) glApi = (*e != '0');
            // (#2665根修) 进程内第二次wid起恒用d3d11_copy呈现(blt模型): 风主实测
            // "第一次切换成功,第二次直通画面不再显示" + V3/V4帧序列冻结 = DWM对同
            // 进程第二个flip swapchain(新vid窗)不合成(会话级flip通道污染, 窗口层
            // 无解); d3d11_copy走GDI兼容blt, 不依赖flip通道, 硬解仍d3d11va零拷贝,
            // present多一次GPU→GDI面拷贝(4K约2-4ms, mpv线程内, 不占主循环)
            static bool s_widFlipTainted = false;
            const bool useCopyCtx = !glApi && s_widFlipTainted;
            mpv_set_option_string(m_mpv, "gpu-api", glApi ? "opengl" : "d3d11");
            if (useCopyCtx) {
                int gcRet = mpv_set_option_string(m_mpv, "gpu-context", "d3d11_copy");
                videoGpuLog("[视频] #2665 wid二次进入: gpu-context=d3d11_copy(blt, "
                            "绕开flip通道污染) ret=%d\n", gcRet);
            }
            s_widFlipTainted = true;   // 本wid退役后, 后续wid进入恒copy
            // (#3491直通) d3d11路径硬解d3d11va(vo=gpu直启即建设备); glApi逃生门d3d11va-copy
            // (#3491) FCC_WID_HWDEC逃生门: 覆盖hwdec(=no→mpv零D3D11设备, 首帧=GL init+软解,
            // 绕开fcc进程内每个CreateDevice慢~2s的瓶颈; 配FCC_WID_GL=1用)
            const char* hwdecOv = fcc::envGet("FCC_WID_HWDEC");
            const char* hwdecOpt = hwdecOv ? hwdecOv
                                          : (glApi ? "dxva2-copy,d3d11va-copy" : "d3d11va");
            mpv_set_option_string(m_mpv, "hwdec", hwdecOpt);
            mpv_set_option_string(m_mpv, "keepaspect", "yes");
            // (#2665) wid诊断: 订阅verbose级mpv日志(事件桥processMpvEvents消费,
            // 定位vo init死锁卡点; FCC_MPV_MSG同步开终端)
            mpv_request_log_messages(m_mpv, "v");
            m_widEmbed = true;
            // (#2665根修) 失效矩形去抖缓存: 重建路径复用本对象, m_widRectLast残留
            // 旧矩形+below=true命中早退 → 新vid窗永不SWP_SHOWWINDOW=vis=0画面
            // 冻结(V3铁证); 首航新对象{0,0,0,0}必首拍SHOW=首航流畅的原因
            m_widRectLast[0] = -32767;
            m_warmupHwdecPending.store(false, std::memory_order_release);
            m_hwdecWarmupSoft.store(false, std::memory_order_release);
            videoGpuLog("[视频] #2665 wid嵌入(init): vo=gpu/%s hwdec=%s wid=%lld\n",
                        glApi ? "opengl" : "d3d11", hwdecOpt, (long long)widOpt);
        } else {
            videoGpuLog("[视频] #2665 wid嵌入(init)失败: set wid ret=%d vo ret=%d "
                        "→ 走GL管线\n", widRet, voRet);
        }
    }
    if (fcc::envGet("FCC_FORCE_SWRENDER"))
        LOGD("[视频] FCC_FORCE_SWRENDER=1: 强制 SW 渲染对照\n");
    if (fcc::envGet("FCC_FORCE_SWDEC"))
        LOGD("[视频] FCC_FORCE_SWDEC=1: 强制软解对照模式\n");
    // #9652: lite-GL 创建移出 initBegin — GL全懒加载: rc类型由首个 loadFile
    // 的媒体类型裁定(纯音频=SW rc零GL零驱动; 视频=渲染线程在gpuInitLock+风暴
    // 保护内建lite-GL+GL rc, 见 createRenderContextInThread)。主线程从此零GL
    // 操作(原活跃槽lite-GL在主线程建窗, AI满载下拖帧); 预读槽init不再付费。
#endif
    if (!useDx11) {
        // GL backend(非DX11): rc在initFinish主线程同步创建(恒GL), options照旧
        mpv_set_option_string(m_mpv, "hwdec", "auto-safe");
        mpv_set_option_string(m_mpv, "gpu-api", "opengl");
        mpv_set_option_string(m_mpv, "gpu-context", "opengl");
        // 旧initBegin对无lite路径的rotate等价(applyRotateForPlayback后续接管)
        mpv_set_option_string(m_mpv, "video-rotate", "no");
        m_appliedRotate.store(-1, std::memory_order_relaxed);
    } else {
        // 播放槽软解线程用 auto(0) —— 固定线程数(如 8)在硬解不可用的文件上
        // （如 >4096 宽 H264, NVDEC H264 硬件上限 4096x4096）会远低于内容帧率
        // （实测 5K@64fps: threads=8 不够, threads=0 全核自适应流畅,
        // 与 mpv.exe 默认一致）。硬解成功时线程数无影响; 低核机器 auto 自适应。
        // 其余 hwdec/scale/video-rotate 等渲染相关 options 依 rc 类型在
        // createRenderContextInThread 的 applyMpvOptionsForRc 统一下发。
        mpv_set_option_string(m_mpv, "vd-lavc-threads", standby ? "2" : "0");
    }
    // (#3452, 复用#3423) vo=gpu着色器磁盘缓存: Intel集显 d3d11 vo 装载时
    // SPIRV-Cross+D3DCompile 多着色器编译 ~1-1.8s 且每次启动重编(首顶点shader
    // shaderc 首次使用init实测719ms); 持久缓存(LOCALAPPDATA\.cache\mpv_shader)
    // 二次启动直读已编译HLSL跳过shaderc, 省~1.4s(4K首帧2.1s→~1s)。选项在
    // mpv_initialize 前下发; 预读槽(vo=null不渲染)设置无害。老libmpv无此选项
    // 时set失败仅日志跳过不影响播放。
    {
        char shBase[MAX_PATH] = {};
        if (SHGetFolderPathA(nullptr, CSIDL_LOCAL_APPDATA, nullptr, 0, shBase) == S_OK) {
            char shDir[MAX_PATH];
            snprintf(shDir, sizeof(shDir), "%s\\FanSeeSee\\.cache\\mpv_shader", shBase);
            SHCreateDirectoryExA(nullptr, shDir, nullptr);
            const int scRet =
                mpv_set_option_string(m_mpv, "gpu-shader-cache-dir", shDir);
            videoGpuLog("[视频] #3452 mpv着色器缓存: %s ret=%d\n", shDir, scRet);
        }
    }
    mpv_set_option_string(m_mpv, "terminal", "no");
    mpv_set_option_string(m_mpv, "osc", "no");
    mpv_set_option_string(m_mpv, "osd-bar", "no");
    mpv_set_option_string(m_mpv, "input-default-bindings", "no");
    mpv_set_option_string(m_mpv, "input-builtin-bindings", "no");
    mpv_set_option_string(m_mpv, "input-vo-keyboard", "no");
    mpv_set_option_string(m_mpv, "config", "no");
    mpv_set_option_string(m_mpv, "load-scripts", "no");
    // video-rotate 依 rc 类型(GL=0 / SW=no, SW渲染±90°旋转帧会崩, 见
    // m_appliedRotate 注释)在 applyMpvOptionsForRc 下发 — 须先于 loadFile,
    // 挂起补发机制保证 rc(含options)恒先于 loadfile 完成。
    if (const char* dbg = fcc::envGet("FCC_MPV_MSG")) {
        // 诊断: FCC_MPV_MSG=vd=v,demux=v 终端打印解码/demux日志
        mpv_set_option_string(m_mpv, "terminal", "yes");
        mpv_set_option_string(m_mpv, "msg-level", dbg);
    }
    mpv_set_option_string(m_mpv, "keep-open", "yes");
    mpv_set_option_string(m_mpv, "video-sync", "audio");
    mpv_set_option_string(m_mpv, "audio-pitch-correction", "yes");
    // 略增音频缓冲，短时 CPU 尖峰时降低 WASAPI 欠载导致的卡顿/噪音
    mpv_set_option_string(m_mpv, "audio-buffer", "0.2");
    mpv_set_option_string(m_mpv, "hr-seek", "yes");
    mpv_set_option_string(m_mpv, "video-timing-offset", "0");
    // demux 上限随「一半空闲内存 / 池容量」动态计算，不写死 MiB
    {
        m_demuxBudgetBytes = videoDemuxBudgetBytes(!standby);
        size_t back = standby ? (m_demuxBudgetBytes / 8) : (m_demuxBudgetBytes / 3);
        if (back < (1ull << 20)) back = 1ull << 20;
        if (back > m_demuxBudgetBytes / 2)
            back = std::max(size_t(1ull << 20), m_demuxBudgetBytes / 2);
        char maxBuf[32], backBuf[32];
        snprintf(maxBuf, sizeof(maxBuf), "%zu", m_demuxBudgetBytes);
        snprintf(backBuf, sizeof(backBuf), "%zu", back);
        mpv_set_option_string(m_mpv, "demuxer-readahead-secs", standby ? "2" : "5");
        mpv_set_option_string(m_mpv, "demuxer-max-bytes", maxBuf);
        mpv_set_option_string(m_mpv, "demuxer-max-back-bytes", backBuf);
    }
    mpv_set_option_string(m_mpv, "demuxer-seekable-cache", "yes");
    // 默认 loop-file=no：mpv 加载新文件时将 file-local option 重置为此全局默认值。
    // FILE_LOADED 事件中会根据 m_loop 再次设置（单文件循环=inf，列表/不循环=no）。
    // 默认 no 而非 inf：万一 FILE_LOADED 尚未处理时文件已到 EOF，
    // no 模式下 keep-open 会暂停 → 面板可靠检测 EOF → 列表循环正常工作。
    mpv_set_option_string(m_mpv, "loop-file", "no");
    // (#2608) audio-wait-open=no — =1 时首帧被压到 AO 完全打开才放行, wasapi
    // 初始化慢的机器(实测 0.9~1.7s/次, 双核并发开 AO 更甚)首帧出图被拖数秒。
    // =no 时视频立即起播, 音频设备后台异步打开后 mpv 自行对齐(audio master)。
    mpv_set_option_string(m_mpv, "audio-wait-open", "no");
    // AO 初始化失败时落到 null（而非无 AO），便于检测并在设备恢复后 ao-reload
    mpv_set_option_string(m_mpv, "audio-fallback-to-null", "yes");
    // (#2512) 无音频设备钉 ao=null — 免 wasapi init 无设备枚举失败(实测
    // 1.4~2.1s, 期间 audio-wait-open=1 压住视频帧→首帧出图被拖)。设备插入
    // 后 IMM 信号恢复(flushPendingAoReload 脏段)。init 前以 option 下发,
    // 免首次 AO init 白跑一轮枚举。
    if (m_aoForcedNull.load(std::memory_order_acquire)) {
        mpv_set_option_string(m_mpv, "ao", "null");
        videoGpuLog("[视频] #2512 ao=null 已下发(init, 无音频设备)\n");
    }
    // 字幕编码自动检测（i18n）: auto(uchardet) → utf8 → 系统ANSI代码页回退
    // 确保非 UTF-8 的字幕文件（系统编码，如中文GB2312/Big5/日文SJIS）能正确解码
    {
        char cpOpt[48];
        snprintf(cpOpt, sizeof(cpOpt), "auto:utf8:%d", textSystemACP());
        mpv_set_option_string(m_mpv, "sub-codepage", cpOpt);
    }
    if (standby) {
        // 预读槽保持静音，晋升为播放槽后再恢复音量
        mpv_set_option_string(m_mpv, "volume", "0");
        m_volume = 0;
    }

    // #9640: mpv_initialize 移后台线程 — GPU高负载(AI推理占满)下可达
    // 18~30s(核心+音频设备初始化被驱动拖), 原主线程同步执行 =
    // tryCompletePendingVideo 单帧卡死 → 窗口忙碌无法操作。后台完成后
    // m_coreState=2, 主线程 initFinish() 做GL收尾(帧间轮询, 主循环泵消息)。
    // 失败不在此清理(m_gpu等GL对象须主线程销毁) — 置state=3由initFinish处理。
    m_coreState.store(1, std::memory_order_release);
    if (m_coreThread.joinable()) m_coreThread.join();  // 失败重试场景: 旧后台线程已结束
    auto tCore0 = std::chrono::steady_clock::now();
    m_coreThread = std::thread([this, tCore0]() {
        int err = mpv_initialize(m_mpv);
        if (err < 0) {
            LOGW("[视频] mpv_initialize 失败(后台): %s\n", mpv_error_string(err));
            m_coreInitErr = err;
            m_coreState.store(3, std::memory_order_release);
            wake::notify();   // 序14: 失败沿唤醒init等待方
            return;
        }
        double ms = std::chrono::duration<double, std::milli>(
                        std::chrono::steady_clock::now() - tCore0).count();
        LOGI("[视频] mpv_initialize 完成(后台): %.0fms\n", ms);
        m_coreState.store(2, std::memory_order_release);
        wake::notify();   // 序14: 完成沿唤醒init等待方
    });
    return true;
}

bool VideoPlayer::initFinish() {
    // #9640 阶段3(主线程, 快): 后台核心完成后做GL约束部分收尾。
    // 前置: initCoreDone()或initCoreFailed()已为真(调用方状态机保证);
    // 同步包装 init() 内部spin等待后调用。
    if (m_finishCalled) return true;
    std::lock_guard<std::mutex> initLk(m_initMu);
    if (m_finishCalled) return true;
    if (!m_mpv) return false;

    if (m_coreState.load(std::memory_order_acquire) == 3) {
        // 后台 mpv_initialize 失败 — 清理(主线程, m_gpu GL对象安全销毁)
        mpv_destroy(m_mpv);
        m_mpv = nullptr;
#ifdef _WIN32
        if (m_gpu) {
            m_gpu->destroy();
            m_gpu.reset();
            m_gpuInterop = false;
        }
#endif
        return false;
    }

    bool useDx11 = m_useDx11;
    bool standby = m_standby;
    int err = 0;  // render_context_create 结果(原 init 内声明随 mpv_initialize 段移出)
    // #9640: 分段计时 — 实测 initFinish 在 GPU 高负载下可达 60s, 需定位
    // 罪魁段(render_context_create/startRenderThread/IMM监听)
    auto tF0 = std::chrono::steady_clock::now();
    auto segMs = [tF0]() {
        return std::chrono::duration<double, std::milli>(
                   std::chrono::steady_clock::now() - tF0).count();
    };
    double tRc0 = 0, tRc = 0, tRt = 0, tImm = 0;
    // 与官方 lua 一致：initialize 后再确认一次（部分构建对 init 前 option 不生效）
    mpv_set_property_string(m_mpv, "options/audio-fallback-to-null", "yes");
    // (#2512) 同上确认 ao=null（无音频设备钉死， 见 init 配置段注释）
    if (m_aoForcedNull.load(std::memory_order_acquire))
        mpv_set_property_string(m_mpv, "ao", "null");
    tRc0 = segMs();
#ifdef _WIN32
    if (useDx11) {
        // #9640 lazy rc创建: rc_create的GL探测(WGL getProcAddress/扩展查询,
        // GL卡=4090D)在GPU高负载(AI推理满载)下可达60s, 主线程执行=单帧卡死
        // →忙碌。DX11路径的 rc_create+callback+observe+IMM 全部移渲染线程
        // (它拥有GL ctx与mpv事件循环, L345空转分支等待rc就绪); 主线程仅
        // startRenderThread(快速)。loadFile/promote只用mpv命令(不依赖
        // render context), 首帧自然延后至rc就绪(display-gate hold语义正确)。
        // (#2665) wid嵌入模式无rc概念 — 不置位lazy-rc(渲染线程直接wid事件泵,
        // 置位会在rc-null分支先入rcCreate路径且vo=gpu下rc_create必失败白等)。
        if (!m_widEmbed) {
            m_rcCreateInRenderThread.store(true, std::memory_order_release);
            signalRtWake();   // 序14: rc创建请求沿唤醒渲染线程
        } else {
            // (#2665) wid模式无rc不走finishRcCommon — 属性观察与播放槽IMM
            // 在此补齐(清单与finishRcCommon逐项一致): 帧尺寸/时长/进度全靠
            // PROPERTY_CHANGE驱动, 不注册则宿主视频矩形与进度显示全失效
            // (xin实测frame=0x0)。log订阅已在initBegin wid分支(v级)。
            mpv_observe_property(m_mpv, 1, "time-pos", MPV_FORMAT_DOUBLE);
            mpv_observe_property(m_mpv, 2, "duration", MPV_FORMAT_DOUBLE);
            mpv_observe_property(m_mpv, 3, "speed", MPV_FORMAT_DOUBLE);
            mpv_observe_property(m_mpv, 4, "width", MPV_FORMAT_INT64);
            mpv_observe_property(m_mpv, 5, "height", MPV_FORMAT_INT64);
            mpv_observe_property(m_mpv, 11, "video-params/w", MPV_FORMAT_INT64);
            mpv_observe_property(m_mpv, 12, "video-params/h", MPV_FORMAT_INT64);
            mpv_observe_property(m_mpv, 23, "video-out-params/w", MPV_FORMAT_INT64);
            mpv_observe_property(m_mpv, 24, "video-out-params/h", MPV_FORMAT_INT64);
            mpv_observe_property(m_mpv, 6, "aid", MPV_FORMAT_FLAG);
            mpv_observe_property(m_mpv, 7, "eof-reached", MPV_FORMAT_FLAG);
            mpv_observe_property(m_mpv, 8, "audio-device-list", MPV_FORMAT_NODE);
            mpv_observe_property(m_mpv, 9, "current-ao", MPV_FORMAT_STRING);
            mpv_observe_property(m_mpv, 10, "container-fps", MPV_FORMAT_DOUBLE);
            mpv_observe_property(m_mpv, 22, "estimated-vf-fps", MPV_FORMAT_DOUBLE);
            if (!standby)
                deferAudioWatchStart();
        }
        m_rcFailed.store(false, std::memory_order_release);
        err = 0;  // 成功占位(下方err<0检查跳过)
        tRc = segMs();
        startRenderThread();
        tRt = segMs();
        // IMM监听也移渲染线程(createRenderContextInThread末尾) — COM枚举
        // 在音频子系统忙时同样可能慢
        tImm = segMs();
        const size_t wsAfter = processWorkingSetBytes();
        if (wsAfter > m_wsBeforeInit)
            m_baseOverheadBytes = wsAfter - m_wsBeforeInit;
        else
            m_baseOverheadBytes = standby ? (48ull << 20) : (64ull << 20);
        LOGI("[视频] 持久 mpv 已初始化 (useDx11=%d, standby=%d, overhead=%.1fMB)"
                 " [lazy-rc: 渲染线程异步创建 | finish主线程耗时=%.0fms]\n",
                 useDx11, (int)standby, m_baseOverheadBytes / (1024.0 * 1024.0),
                 tRt);
        m_finishCalled = true;
        finishRebuildReload();   // (#2665) wid模式走此早退: 不经尾部=钩子曾漏(0.36.16实测tp=-1.00)
        return true;
    }
#endif
    // ── 以下=GL backend路径(!useDx11)与极端fallback: 保持主线程原序 ──

    // Create render context based on backend
#ifdef _WIN32
    if (useDx11 && m_gpuInterop && m_gpu) {
        // lite-GL 槽出生即建 GL render context（渲染时才需 GL 上下文
        // current；创建时 getProcAddress 也要求 current）。
        m_gpu->makeCurrent();
        mpv_opengl_init_params glInit = { VideoPlayer::s_getProcAddress, nullptr };
        mpv_render_param params[] = {
            {MPV_RENDER_PARAM_API_TYPE, (void*)MPV_RENDER_API_TYPE_OPENGL},
            {MPV_RENDER_PARAM_OPENGL_INIT_PARAMS, &glInit},
            {MPV_RENDER_PARAM_INVALID, nullptr}
        };
        err = mpv_render_context_create(&m_mpvGl, m_mpv, params);
        if (err < 0) {
            LOGW("[视频] GPU OpenGL render_context_create 失败: %s，回退 SW\n",
                     mpv_error_string(err));
            m_gpu->destroy();
            m_gpu.reset();
            m_gpuInterop = false;
            // GL 回退 SW：恢复 SW 安全的 hwdec(AV1 按能力探测)/rotate（SW 旋转崩溃防护）
            {
                void* fbDev = nullptr;
                fccPluginGetDx11Device(&fbDev, nullptr);
                vpApplyHwdecForFile(m_mpv, (ID3D11Device*)fbDev, "auto-copy");
            }
            mpv_set_property_string(m_mpv, "video-rotate", "no");
            m_appliedRotate.store(-1, std::memory_order_relaxed);
        } else {
            m_gpu->unbind();
        }
    }
#endif
    if (useDx11 && !m_mpvGl) {
        mpv_render_param params[] = {
            {MPV_RENDER_PARAM_API_TYPE, (void*)MPV_RENDER_API_TYPE_SW},
            {MPV_RENDER_PARAM_INVALID, nullptr}
        };
        err = mpv_render_context_create(&m_mpvGl, m_mpv, params);
    } else if (!useDx11) {
        mpv_opengl_init_params glInit = { VideoPlayer::s_getProcAddress, nullptr };
        mpv_render_param params[] = {
            {MPV_RENDER_PARAM_API_TYPE, (void*)MPV_RENDER_API_TYPE_OPENGL},
            {MPV_RENDER_PARAM_OPENGL_INIT_PARAMS, &glInit},
            {MPV_RENDER_PARAM_INVALID, nullptr}
        };
        err = mpv_render_context_create(&m_mpvGl, m_mpv, params);
    }
    if (err < 0) {
        LOGW("[视频] render_context_create 失败: %s (useDx11=%d)\n", mpv_error_string(err), useDx11);
#ifdef _WIN32
        if (m_gpu) {
            m_gpu->destroy();
            m_gpu.reset();
            m_gpuInterop = false;
        }
#endif
        mpv_terminate_destroy(m_mpv);
        m_mpv = nullptr;
        return false;
    }

    // #9652: 遗留同步rc路径的rc类型镜像 — loadFile按此裁定是否需要类型重建:
    // DX11遗留分支(非Win构建)恒SW rc → GL不可达粘滞; GL backend rc=GL。
    // (Windows DX11已在上方早退走渲染线程lazy路径, 不达此处。)
    m_rcIsGl.store(!useDx11, std::memory_order_release);
    m_rcModeReq.store(!useDx11 ? 2 : 1, std::memory_order_release);
    if (useDx11)
        m_rcGlAttainable.store(false, std::memory_order_release);

    mpv_render_context_set_update_callback(m_mpvGl, VideoPlayer::s_updateCallback, this);

    // render() 内部默认对「帧显示目标时间」做阻塞等待
    // (BLOCK_FOR_TARGET_TIME=1)。video-sync=audio 时帧目标时间锚定音频时钟;
    // 播放落后时(A-V 持续增长)每帧 render 都要等目标时间, 实测单帧 render
    // 42-72ms、发布率仅5-6fps、帧间空闲120ms — 且与 swScale 无关(缩分辨率
    // 不改善, 因为等的是时间不是像素)。设为0后 render 立即取当前可渲染帧
    // 返回, 由主线程~60fps的消费节奏决定实际显示帧率; A/V 同步仍由 mpv
    // 内部音频时钟+framedrop 保证。仅 SW(render_to_sw)路径需要。
    if (useDx11) {
        int blockFlag = 0;
        mpv_render_param blockParam = { MPV_RENDER_PARAM_BLOCK_FOR_TARGET_TIME, &blockFlag };
        mpv_render_context_set_parameter(m_mpvGl, blockParam);
    }

    mpv_observe_property(m_mpv, 1, "time-pos", MPV_FORMAT_DOUBLE);
    mpv_observe_property(m_mpv, 2, "duration", MPV_FORMAT_DOUBLE);
    mpv_observe_property(m_mpv, 3, "speed", MPV_FORMAT_DOUBLE);
    mpv_observe_property(m_mpv, 4, "width", MPV_FORMAT_INT64);
    mpv_observe_property(m_mpv, 5, "height", MPV_FORMAT_INT64);
    mpv_observe_property(m_mpv, 11, "video-params/w", MPV_FORMAT_INT64);
    mpv_observe_property(m_mpv, 12, "video-params/h", MPV_FORMAT_INT64);
    // 滤镜链输出尺寸(视频滤镜处理后) — VR立体模式 frameW/H 用它覆写。
    // 注意不能用 dwidth/dheight: 那是 VO 显示尺寸, 会跟随渲染线程传入的
    // mpvFbo 尺寸(=显示矩形)形成循环依赖; video-out-params/w/h 才是滤镜
    // 管线最终输出帧尺寸, 与窗口无关。
    mpv_observe_property(m_mpv, 23, "video-out-params/w", MPV_FORMAT_INT64);
    mpv_observe_property(m_mpv, 24, "video-out-params/h", MPV_FORMAT_INT64);
    mpv_observe_property(m_mpv, 6, "aid", MPV_FORMAT_FLAG);
    mpv_observe_property(m_mpv, 7, "eof-reached", MPV_FORMAT_FLAG);
    // 设备列表变化 + 当前 AO：声卡恢复时触发 ao-reload（load-scripts=no，不能靠 lua）
    mpv_observe_property(m_mpv, 8, "audio-device-list", MPV_FORMAT_NODE);
    mpv_observe_property(m_mpv, 9, "current-ao", MPV_FORMAT_STRING);
    // 容器帧率 — SW渲染分辨率自适应降级用(发布率<视频帧率时缩渲染尺寸)
    mpv_observe_property(m_mpv, 10, "container-fps", MPV_FORMAT_DOUBLE);
    // 视频实际渲染帧率估计（信息栏在视频模式显示此值而非主循环空转率）
    mpv_observe_property(m_mpv, 22, "estimated-vf-fps", MPV_FORMAT_DOUBLE);
    mpv_request_log_messages(m_mpv, "warn");

    // Start async render thread for SW (DX11) path
    tRc = segMs();
    if (useDx11) {
        startRenderThread();
    }
    tRt = segMs();

    // 仅播放槽监听声卡热插拔；预读槽省一轮 IMM 回调
    if (!standby)
        startAudioDeviceWatch();
    tImm = segMs();

    const size_t wsAfter = processWorkingSetBytes();
    if (wsAfter > m_wsBeforeInit)
        m_baseOverheadBytes = wsAfter - m_wsBeforeInit;
    else
        m_baseOverheadBytes = standby ? (48ull << 20) : (64ull << 20); // 回退估计

    LOGI("[视频] 持久 mpv 已初始化 (useDx11=%d, standby=%d, overhead=%.1fMB)"
             " [finish分段: opts=%.0f rc_create=%.0f render_thread=%.0f imm=%.0fms]\n",
             useDx11, (int)standby, m_baseOverheadBytes / (1024.0 * 1024.0),
             tRc0, tRc - tRc0, tRt - tRc, tImm - tRt);
    m_finishCalled = true;
    finishRebuildReload();   // (#2665) GL/fallback路径同款统一出口
    return true;
}

bool VideoPlayer::init(bool useDx11, bool standby) {
    // #9640: 同步包装 = initBegin + 等后台核心 + initFinish。
    // 调用者=预读worker线程(standby槽, 后台等待无妨)与罕见主线程同步路径
    // (fcp帧音频等); 主线程常态路径走两阶段(tryCompletePendingVideo状态机,
    // 帧间轮询+主循环泵消息, 不卡窗口)。
    if (!initBegin(useDx11, standby)) return false;
    while (m_coreState.load(std::memory_order_acquire) == 1)
        wake::waitMs(2);   // 序14: 等 core 完成/失败沿（notify即时醒）
    return initFinish();
}

size_t VideoPlayer::estimateMemoryBytes() const {
    // 禁止在此调用任何 mpv_*：渲染线程持有内部锁时主线程 get_property 会卡死。
    size_t bytes = m_baseOverheadBytes;
    for (int i = 0; i < 3; ++i)
        bytes += m_frames[i].pixels.capacity();

    size_t dec = m_cachedDecMem.load(std::memory_order_relaxed);
    if (dec > 0) {
        bytes += dec;
    } else if (m_frameW > 0 && m_frameH > 0 && m_fileLoaded) {
        bytes += (size_t)m_frameW * (size_t)m_frameH * 4ull * 3ull;
    }

    size_t demux = m_cachedDemuxBytes.load(std::memory_order_relaxed);
    if (demux > 0) {
        bytes += demux;
    } else if (m_fileLoaded || !m_currentPath.empty()) {
        bytes += m_demuxBudgetBytes ? m_demuxBudgetBytes
                                    : videoDemuxBudgetBytes(!m_standby);
    }
    return bytes;
}

void VideoPlayer::refreshMemoryEstimateFromMpv() {
    // 仅应在拥有该实例 mpv 调用权的渲染线程中调用
    if (!m_mpv) return;

    int64_t decMem = 0;
    if (mpv_get_property(m_mpv, "decoder-frame-memory", MPV_FORMAT_INT64, &decMem) >= 0 &&
        decMem > 0)
        m_cachedDecMem.store((size_t)decMem, std::memory_order_relaxed);

    int64_t fwBytes = 0;
    mpv_node node{};
    if (mpv_get_property(m_mpv, "demuxer-cache-state", MPV_FORMAT_NODE, &node) >= 0) {
        if (node.format == MPV_FORMAT_NODE_MAP && node.u.list) {
            mpv_node_list* list = node.u.list;
            for (int i = 0; i < list->num; ++i) {
                if (list->keys && list->keys[i] &&
                    strcmp(list->keys[i], "fw-bytes") == 0 &&
                    list->values[i].format == MPV_FORMAT_INT64) {
                    fwBytes = list->values[i].u.int64;
                    break;
                }
            }
        }
        mpv_free_node_contents(&node);
    }
    if (fwBytes > 0)
        m_cachedDemuxBytes.store((size_t)fwBytes, std::memory_order_relaxed);
    else if (m_fileLoaded || !m_currentPath.empty())
        m_cachedDemuxBytes.store(m_demuxBudgetBytes ? m_demuxBudgetBytes
                                                    : videoDemuxBudgetBytes(!m_standby),
                                 std::memory_order_relaxed);
}

// (#2665无缝切换) 退役=shutdown减销毁 — make-before-break: wid实例退役后
// vo=gpu自渲染线程继续呈现vid窗(画面持续播放), GL实例退役后宿主纹理保留
// (旧帧冻结显示); 新实例画面就绪(widReady/firstFrameReady)后销毁退役者。
// vid窗不隐藏(常驻: 退役wid呈现中; 装载期黑swapchain被主窗旧帧盖住不可见)
void VideoPlayer::retireForRebuild() {
    if (m_coreThread.joinable()) {
        if (m_coreState.load(std::memory_order_acquire) == 1)
            LOGD("[视频] retire: 等待后台mpv_initialize收尾...\n");
        m_coreThread.join();
    }
    stopAudioDeviceWatch();
    {
        std::lock_guard<std::mutex> gate(m_mpvGate);
        stopRenderThread();
#ifdef _WIN32
        if (m_gpu && m_gpuInterop)
            m_gpu->makeCurrent();
#endif
        if (m_mpvGl) {
            mpv_render_context_set_update_callback(m_mpvGl, nullptr, nullptr);
            mpv_render_context_free(m_mpvGl);
            m_mpvGl = nullptr;
        }
#ifdef _WIN32
        if (m_gpu) {
            m_gpu->destroy();
            m_gpu.reset();
            m_gpuInterop = false;
        }
#endif
        if (m_mpv) {
            // 快速连续toggle兜底: 前退役者立即移交独立线程销毁(防泄漏)
            if (s_retiredMpv) {
                mpv_handle* prev = s_retiredMpv;
                s_retiredMpv = nullptr;
                s_mpvDestroyPool.post([prev]{ mpv_terminate_destroy(prev); });   // #3115 串行池回收（不再detach）
            }
            s_retiredMpv = m_mpv;
            s_retiredWid = m_widEmbed;
            s_retiredT0 = GetTickCount();
            m_mpv = nullptr;
            videoGpuLog("[视频] #2665 退役(wid=%d): mpv保留(画面持续), 新就绪后销毁\n",
                        (int)s_retiredWid);
        }
    }
    // 状态复位(同shutdown, vid窗不隐藏: 退役wid继续呈现, 装载期黑窗被主窗
    // 旧帧盖; m_widEmbed复位防GL新实例被当wid, 退役跟随由s_retiredWid承担)
    m_widEmbed = false;
    m_widTransPending = false;
    m_currentPath.clear();
    m_loadedPath.clear();
    m_baseOverheadBytes = 0;
    m_fileLoaded = false;
    m_firstFrameReady = false;
    m_videoReconfigured = false;
    m_widLoadDoneMs = 0;
    m_loadReqPending.store(false, std::memory_order_release);
    m_currentAo.clear();
    m_aoReloadPending = false;
    m_aoReloadAllowHealthy = false;
    m_aoNeedsRecovery = false;
    m_aoReloadDueMs = 0;
    m_lastAoRecoveryAttemptMs = 0;
    m_audioDeviceDirty.store(false, std::memory_order_release);
    m_frames[0].pixels.clear(); m_frames[1].pixels.clear(); m_frames[2].pixels.clear();
}

// (#2665) 直通重建慢段统一出口 — initFinish有两条成功return路径(DX11早退/
// GL尾部), 钩子单点化: 任一路径遗漏消费=m_rebuildPending悬空, wid切换后新
// 实例永不装载(tp=-1.00黑屏, 0.36.16实测DX11早退路径漏)。
void VideoPlayer::finishRebuildReload() {
    if (!m_rebuildPending) return;
    m_rebuildPending = false;
    if (!m_rebuildPath.empty()) {
        loadFile(m_rebuildPath, m_rebuildPos, m_rebuildPaused);
        videoGpuLog("[视频] #2665 直通重建慢段完成: 保位置重载 pos=%.2f\n",
                    m_rebuildPos);
    }
    m_rebuildPath.clear();
}

// (#2665无缝切换) wid呈现接管 = 嵌入且画面真上屏(实现见.h注释)
bool VideoPlayer::widReady() const {
    if (!m_widEmbed || !m_fileLoaded) return false;
    if (m_paused) return true;
    if (m_estVfFps.load(std::memory_order_relaxed) > 0.5) return true;
    return m_widLoadDoneMs != 0 &&
           GetTickCount() - m_widLoadDoneMs > 2000;
}
void VideoPlayer::shutdown() {
    // #9640: 后台 mpv_initialize 线程先收尾 — 与下方 m_mpvGate 内
    // mpv_terminate_destroy 竞态防护(等当前initialize返回, 极端GPU高负载
    // 下最长=剩余初始化时长; 通常<1s)。
    if (m_coreThread.joinable()) {
        if (m_coreState.load(std::memory_order_acquire) == 1)
            LOGD("[视频] shutdown: 等待后台mpv_initialize收尾...\n");
        m_coreThread.join();
    }
    // MIDI: 关闭设备并停止工作线程
    midiCloseDevice();
    m_isMidi = false;
    m_midiThreadRun = false;
    m_midiCv.notify_all();
    if (m_midiThread.joinable())
        m_midiThread.join();
    stopAudioDeviceWatch();
    {
        std::lock_guard<std::mutex> gate(m_mpvGate);
        stopRenderThread();
#ifdef _WIN32
        if (m_gpu && m_gpuInterop)
            m_gpu->makeCurrent();
#endif
        if (m_mpvGl) {
            mpv_render_context_set_update_callback(m_mpvGl, nullptr, nullptr);
            mpv_render_context_free(m_mpvGl);
            m_mpvGl = nullptr;
        }
#ifdef _WIN32
        if (m_gpu) {
            m_gpu->destroy();
            m_gpu.reset();
            m_gpuInterop = false;
        }
#endif
        if (m_mpv) {
            mpv_terminate_destroy(m_mpv);
            m_mpv = nullptr;
        }
    }
    closeFrameEvent();  // (#2654) 渲染线程已 join，无人再置位 → 安全关闭句柄
    for (int i = 0; i < 3; ++i) {
        m_frames[i].pixels.clear();
        m_frames[i].pixels.shrink_to_fit();
        m_frames[i].w = m_frames[i].h = 0;
    }
    m_currentPath.clear();
    m_loadedPath.clear();
    m_baseOverheadBytes = 0;
    m_fileLoaded = false;
    m_firstFrameReady = false;
    m_loadReqPending.store(false, std::memory_order_release);  // (#2635)
    m_currentAo.clear();
    m_aoReloadPending = false;
    m_aoReloadAllowHealthy = false;
    m_aoNeedsRecovery = false;
    m_aoReloadDueMs = 0;
    m_lastAoRecoveryAttemptMs = 0;
    m_audioDeviceDirty.store(false, std::memory_order_release);
#ifdef _WIN32
    // (#2665风主令) 直通状态随实例销毁复位 — 残留m_widEmbed=true会让宿主停在wid
    // 合成路径(不画视频纹理+vid窗留冻结残影), 关直通切换后画面不刷新(实测两帧
    // 截图哈希相同/videoShownFps=0而mpv位置前进); vid窗=同级窗, 隐藏无owner连带
    if (m_widEmbed) {
        // (#2665无缝切换) 不立即SW_HIDE — vid窗保留显示冻结wid画面, 由新渲染
        // 线程泵的延迟隐藏段等GL首帧(m_firstFrameReady, 3s兜底)才退场; 立即
        // 隐藏=关直通半秒黑窗(重建+装载期视频区裸黑, 风主实测)
        m_widHidePending = true;
        m_widHideT0 = GetTickCount();
        m_widEmbed = false;
        m_widTransPending = false;
    }
#endif
}

void VideoPlayer::notifyAudioDeviceChanged() {
    m_audioDeviceDirty.store(true, std::memory_order_release);
}

bool VideoPlayer::startAudioDeviceWatch() {
#ifdef _WIN32
    stopAudioDeviceWatch();
    HRESULT hrCo = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    (void)hrCo; // S_OK / S_FALSE / RPC_E_CHANGED_MODE 均可继续

    IMMDeviceEnumerator* enumerator = nullptr;
    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                  __uuidof(IMMDeviceEnumerator), (void**)&enumerator);
    if (FAILED(hr) || !enumerator) {
        LOGW("[视频] IMMDeviceEnumerator 创建失败 hr=0x%08lx\n", (unsigned long)hr);
        return false;
    }
    AudioEndpointNotify* notify = new AudioEndpointNotify();
    notify->owner = this;
    hr = enumerator->RegisterEndpointNotificationCallback(notify);
    if (FAILED(hr)) {
        LOGW("[视频] RegisterEndpointNotificationCallback 失败 hr=0x%08lx\n", (unsigned long)hr);
        notify->Release();
        enumerator->Release();
        return false;
    }
    m_devEnum = enumerator;
    m_devNotify = notify;
    // (#2512) 端点计数 — 系统无音频设备(无声卡VM)时钉 ao=null:
    // mpv wasapi init 无设备枚举失败实测 1.4~2.1s, 且 audio-wait-open=1
    // 期间视频帧被压(首帧出图被拖); null AO 时钟即就绪, 视频立即启动。
    // 设备插入由 IMM 回调(notifyAudioDeviceDirty→flush)恢复真 AO。
    {
        UINT n = 0;
        IMMDeviceCollection* col = nullptr;
        if (SUCCEEDED(enumerator->EnumAudioEndpoints(eRender,
                                                     DEVICE_STATE_ACTIVE,
                                                     &col))) {
            col->GetCount(&n);
            col->Release();
        }
        if (n == 0) {
            m_aoForcedNull.store(true, std::memory_order_release);
            LOGW("[视频] #2512 系统无音频设备(IMM端点0): ao=null"
                     "(免wasapi枚举, 音频时钟即就绪), 设备插入后自动恢复\n");
        }
    }
    LOGI("[视频] IMM 声卡热插拔监听已启动\n");
    return true;
#else
    return false;
#endif
}

void VideoPlayer::stopAudioDeviceWatch() {
#ifdef _WIN32
    auto* enumerator = (IMMDeviceEnumerator*)m_devEnum;
    auto* notify = (AudioEndpointNotify*)m_devNotify;
    if (enumerator && notify) {
        enumerator->UnregisterEndpointNotificationCallback(notify);
    }
    if (notify) {
        notify->owner = nullptr;
        notify->Release();
    }
    if (enumerator) enumerator->Release();
    m_devEnum = nullptr;
    m_devNotify = nullptr;
#endif
}

void VideoPlayer::updateCurrentAo(const char* aoName) {
    const char* name = aoName ? aoName : "";
    if (m_currentAo == name) return;
    LOGD("[视频] current-ao: %s -> %s\n",
             m_currentAo.empty() ? "(none)" : m_currentAo.c_str(),
             name[0] ? name : "(none)");
    m_currentAo = name;
    // null/空 = AO 已死或未就绪；已加载文件时进入恢复态，直到重新拿到真实 AO
    if (m_currentAo == "null" || m_currentAo.empty()) {
        if (m_fileLoaded) m_aoNeedsRecovery = true;
    } else {
        m_aoNeedsRecovery = false;
        m_aoReloadFailStreak = 0;   // (#2512) 恢复成功清零退避计数
    }
}

void VideoPlayer::scheduleAoReload(const char* reason) {
    if (m_aoReloadPending) return;
    m_aoReloadPending = true;
    // 仅 IMM 默认设备变化允许在健康 AO 上 reload（用户切换默认输出设备，
    // 需跟随新设备）；死AO恢复类(device-list/null-retry)在 flush 时若 AO 已恢复
    // 则丢弃，避免无谓销毁重建正常发声的 AO。
    m_aoReloadAllowHealthy = (reason && strcmp(reason, "imm-device") == 0);
    m_aoReloadDueMs = GetTickCount64() + 500;
    LOGD("[视频] schedule ao-reload (%s) in 500ms (current-ao=%s)\n",
             reason ? reason : "?",
             m_currentAo.empty() ? "(none)" : m_currentAo.c_str());
}

void VideoPlayer::flushPendingAoReload() {
    if (!m_mpv || m_standby) return; // 待命槽不碰 AO，避免多实例并发 ao-reload

    // (#2512) IMM 渲染端点实查(µs级, m_devEnum 本线程持有) — ao=null 钉死期/
    // null fallback 期 mpv 不推 device-list 变化, 其缓存滞后于系统真态;
    // 设备插入的恢复路径若被旧缓存拦掉将永不恢复, 一切以系统真态为准。
    auto immEndpointCount = [this]() -> UINT {
#ifdef _WIN32
        auto* enumr = (IMMDeviceEnumerator*)m_devEnum;
        IMMDeviceCollection* col = nullptr;
        UINT n = 0;
        if (enumr && SUCCEEDED(enumr->EnumAudioEndpoints(
                            eRender, DEVICE_STATE_ACTIVE, &col))) {
            col->GetCount(&n);
            col->Release();
        }
        return n;
#else
        return 0;
#endif
    };

    // Windows IMM 或 mpv 设备列表变化 → 置脏后在此合并调度
    if (m_audioDeviceDirty.exchange(false, std::memory_order_acq_rel)) {
        // (#2512) 设备插入 — 解除 ao=null 钉死: 清 ao 属性(回默认 wasapi 链)
        // 后走 ao-reload 重建真 AO。IMM 端点实查(m_devEnum 本线程持有),
        // 不依赖 mpv device-list(null AO 下 mpv 不推送设备变化)。
        if (m_aoForcedNull.load(std::memory_order_acquire)) {
            const UINT n = immEndpointCount();
            if (n > 0 && m_mpv) {
                m_aoForcedNull.store(false, std::memory_order_release);
                m_audioDevCount = -1;   // 强制重查(ao=null 期 mpv 缓存已过期)
                mpv_set_property_string(m_mpv, "ao", "");
                mpv_set_property_string(m_mpv, "audio-device", "auto");
                LOGI("[视频] #2512 音频设备已插入(%u端点): 解除ao=null, "
                         "ao-reload 恢复真 AO\n", (unsigned)n);
            }
        }
        if (m_aoReloadPending) {
            // IMM 默认设备变化优先级高于已有恢复类 pending — 升级其语义
            // 为「允许健康 AO reload」，避免 flush 时按「AO 已恢复」误丢弃
            // 用户切换默认输出设备的跟随意图。
            m_aoReloadAllowHealthy = true;
        } else {
            scheduleAoReload("imm-device");
        }
    }

    // AO 卡在 null：设备恢复时 mpv 可能不再推送 audio-device-list，周期性重试
    // (#2512) 指数退避 — ao-reload 失败(AO 仍死)时 2s→4s→8s→16s→30s(封顶),
    // 无声卡 VM 上即便无设备判定漏网也只每 30s 折腾一次 mpv(每次枚举 1.4s+),
    // 不再 2s 一轮持续阻塞视频帧; 恢复成功(updateCurrentAo 健康)清零计数。
    if (m_aoNeedsRecovery && m_fileLoaded && !m_aoReloadPending) {
        uint64_t now = GetTickCount64();
        const int shift = m_aoReloadFailStreak > 4 ? 4 : m_aoReloadFailStreak;
        uint64_t interval = m_aoReloadFailStreak <= 0
                                ? 2000ull : (2000ull << shift);
        if (interval > 30000ull) interval = 30000ull;
        if (m_lastAoRecoveryAttemptMs == 0 || now - m_lastAoRecoveryAttemptMs >= interval)
            scheduleAoReload("null-retry");
    }

    if (!m_aoReloadPending) return;
    if (GetTickCount64() < m_aoReloadDueMs) return;

    // 过时 pending 丢弃 — 死AO恢复类(device-list/null-retry)调度时 AO
    // 未起(典型：预读槽加载期 current-ao 尚空)，待命槽 flush 被搁置，晋升成
    // 播放槽后才真正 flush — 彼时 AO 已健康(wasapi 正常发声)。此时执行
    // ao-reload 会把音频设备销毁重建 → 歌曲开头可闻卡顿/漏音。AO 已恢复的
    // 恢复类 pending 直接丢弃；仅 IMM 默认设备变化(imm-device)保留原有
    // 「健康 AO 也 reload 以跟随新默认设备」语义。
    const bool aoHealthyNow = !m_currentAo.empty() && m_currentAo != "null";
    if (!m_aoReloadAllowHealthy && aoHealthyNow) {
        m_aoReloadPending = false;
        m_aoReloadAllowHealthy = false;
        m_aoReloadDueMs = 0;
        LOGD("[视频] ao-reload 丢弃（AO 已恢复: %s，pending 已过时）\n",
                 m_currentAo.c_str());
        return;
    }

    // (#2512) 无设备快速放弃 — 本函数跑在渲染线程(processMpvEvents 内),
    // wasapi 无设备枚举失败实测 1.4~2.1s/次, 同步 mpv_command("ao-reload")
    // 直接冻结渲染线程(首帧发布被拖+播放中周期性卡死, 无声卡VM实测根因)。
    // audio-device-list 为空(无声卡VM)时 ao-reload 永不可能成功 — 跳过本轮,
    // 设备插入后 audio-device-list 变化事件(上方 handler)即刻触发真恢复;
    // null-retry 的 2s 周期轮询保留(纯属性读, 无副作用), 插设备后 2s 内自愈。
    if (m_audioDevCount < 0 && m_mpv) {
        mpv_node n = {};
        if (mpv_get_property(m_mpv, "audio-device-list", MPV_FORMAT_NODE, &n) >= 0) {
            m_audioDevCount = vpCountRealAudioDevices(&n);
            mpv_free_node_contents(&n);
        }
        if (m_audioDevCount == 0) {
            // (#2512) IMM 实查兜底 — mpv device-list 缓存滞后于系统真态时
            // (钉死/null fallback 期), 以 IMM 端点为准修正放行(设备插入恢复)。
            const UINT nEp = immEndpointCount();
            if (nEp > 0) m_audioDevCount = (int)nEp;
        }
    } else if (m_audioDevCount == 0) {
        // (#2512) 同上兜底(缓存已有 0 值的路径 — observe 事件/上轮跳过留存):
        // ao-reload 到期实查一次, 系统有端点即放行(设备插入后 null-retry
        // 2s 周期自愈; imm-device 路径即时)。
        const UINT nEp = immEndpointCount();
        if (nEp > 0) m_audioDevCount = (int)nEp;
    }
    if (m_audioDevCount == 0) {
        m_aoReloadPending = false;
        m_aoReloadAllowHealthy = false;
        m_aoReloadDueMs = 0;
        const uint64_t now = GetTickCount64();
        m_lastAoRecoveryAttemptMs = now;
        if (now - m_aoNoDevLogMs > 30000) {   // 30s 限流, 免每2s刷屏
            m_aoNoDevLogMs = now;
            LOGW("[视频] #2512 ao-reload 跳过: 系统无音频设备"
                     "(audio-device-list 空, 免渲染线程1.4s+阻塞); "
                     "设备插入后自动恢复\n");
        }
        return;
    }

    m_aoReloadPending = false;
    m_aoReloadAllowHealthy = false;
    m_aoReloadDueMs = 0;
    m_lastAoRecoveryAttemptMs = GetTickCount64();

    // 记录 reload 前 AO 是否真的死了。健康 AO 上的 ao-reload（如 IMM
    // 默认设备变化）不需要 aid cycle —— aid no→1 会强制重开音频路径，产生
    // AUDIO_RECONFIG 风暴 + device-list 变化 → 又触发 ao-reload 的死循环
    // （直开实测：可闻卡顿 + "Track switched" 反复刷屏）。
    // #9640: m_aoDeadAtLoad=加载时刻AO死(FILE_LOADED快照) — 即使当前
    // current-ao已恢复wasapi, 音频链仍可能挂在null fallback上 → 必须cycle。
    const bool aoWasDead = m_currentAo.empty() || m_currentAo == "null"
                           || m_aoDeadAtLoad;

    // 强制回到 auto，避免曾写死的 device id 在设备重现后仍指向失效端点
    mpv_set_property_string(m_mpv, "audio-device", "auto");
    // (#2512) ao-reload 异步化 — 同步 mpv_command 内部 wasapi 枚举(有声卡
    // 环境设备异常时同样可达秒级)会冻结渲染线程; 异步后命令在 mpv 内部
    // 队列执行。aid cycle 挂起到 COMMAND_REPLY(音频链重建完成)后执行 —
    // 紧跟异步发出会被 aid 切换打断重入 → audio null↔(none) 无限震荡
    // (实测 VM 无声卡: 视频首帧永不发布)。
    const char* cmd[] = {"ao-reload", nullptr};
    int err = mpv_command_async(m_mpv, 0, cmd);
    LOGD("[视频] ao-reload %s (current-ao was %s, devCount=%d)\n",
             err < 0 ? mpv_error_string(err) : "已发出(async)",
             m_currentAo.empty() ? "(none)" : m_currentAo.c_str(),
             m_audioDevCount);
    // (#2512) 失败计数 — aid cycle/reply 后 current-ao 仍死(null-retry 再次
    // 调度时判定)则累加, 指数退避(见 null-retry 调度处)。
    ++m_aoReloadFailStreak;
    m_aoReloadAidCyclePending = (m_fileLoaded && aoWasDead);
    // #9640: reload 已发出 — 清加载时刻死快照(避免后续无谓reload)
    m_aoDeadAtLoad = false;
}

bool VideoPlayer::loadFile(const std::string& path, double startTime,
                           bool startPaused, bool hotReload) {
    // ---- MIDI 文件: 使用 midiOut API 播放 ----
    if (midi::isMidiFile(path)) {
        pluginLog("[loadFile] MIDI: %s (isMidi=%d handle=%p this=%p)\n",
                  path.c_str(), (int)m_isMidi, m_midiOutHandle, this);
        // 关闭可能存在的 mpv 播放
        if (m_mpv) {
            std::lock_guard<std::mutex> gate(m_mpvGate);
            if (m_renderThreadRunning.load(std::memory_order_relaxed))
                stopRenderThread();
            int pause = 1;
            mpv_set_property(m_mpv, "pause", MPV_FORMAT_FLAG, &pause);
            mpv_set_property_string(m_mpv, "volume", "0");
            const char* cmd[] = {"stop", nullptr};
            mpv_command(m_mpv, cmd);
            m_fileLoaded = false;
            m_firstFrameReady = false;
            m_loadReqPending.store(false, std::memory_order_release);  // (#2635) 撤销残留 mpv 装载在途
        }
        // 先关闭旧设备
        midiCloseDevice();
        // 打开新设备
        bool ok = midiOpenDevice(path, startTime, startPaused);
        if (ok) {
            m_isMidi = true;
            m_currentPath = path;
            m_loadedPath = path;
            m_fileLoaded = true;
            m_hasVideo = false;
            m_hasAudio = true;
            m_paused = startPaused;
            m_eofReached = false;
            m_firstFrameReady = false;
            m_duration = m_midiDuration;
            m_position = (startTime > 0) ? startTime : 0;
            m_fileChanged = true;
        } else {
            m_isMidi = false;
            m_currentPath.clear();
            m_loadedPath.clear();
        }
        return ok;
    }
    // 非MIDI: 如果之前是MIDI模式（本实例或其他实例），先关闭
    if (m_isMidi)
        midiCloseDevice();
    // 只有当本实例就是全局活跃MIDI实例时才不需要关闭其他实例。
    // 预读槽加载非MIDI文件时绝不能关闭活跃MIDI设备！
    // （否则预读线程在后台加载非MIDI邻居时会误关正在播放的MIDI设备）
    if (g_activeMidiPlayer && g_activeMidiPlayer != this &&
        g_activeMidiPlayer->m_isMidi) {
        pluginLog("[MIDI] 切到非MIDI文件(可能预读)，跳过关闭活跃MIDI this=%p active=%p\n",
                  this, g_activeMidiPlayer);
        // 不关闭！预读槽加载非MIDI不应该影响活跃MIDI播放。
        // 只有 vp_load_file/vp_try_promote 中的 active 槽切换才需要关闭MIDI。
    }
    m_isMidi = false;

    if (!m_mpv) return false;
    m_frameW = 0; m_frameH = 0; m_position = 0; m_duration = 0;
    m_warmupSeek0DeadlineMs.store(0, std::memory_order_relaxed);  // (#2573)换文件作废武装冲洗
    // m_paused 记录目标状态（供 isPaused 判断）；主程序切换视频时恒传
    // startPaused=false（自动播放），per-文件暂停记忆机制已移除。
    // (#2431) 挂起补发(hotReload)与外部 setPaused 竞态: 受理~补发窗口内
    // tryPromote 可能已 setPaused(false) 起播(清 pendingPause, 见 setPaused
    // 防冻注释), 补发不得用受理时的旧暂停意图覆盖 — 序列号判定外部介入,
    // 介入时尊重外部最新意图(m_paused 已由 setPaused 同步更新)。
    {
        const bool extPause = hotReload &&
            m_pauseReqSeq.load(std::memory_order_acquire) != m_pendingLoadPauseSeq;
        m_pendingPause = extPause ? m_paused : startPaused;
        m_paused = m_pendingPause;
        m_pendingSeek = startTime;
        // (#2608) 播放意图按本次装载的最终暂停意图重置: 预读槽(paused=true)
        // 允许软解预热; 起播装载(paused=false)直接硬解装载, 免中途切换重建。
        m_playIntent.store(!m_pendingPause, std::memory_order_release);
    }
    m_hasVideo = false; m_hasAudio = false; m_speed = 1.0;
    m_eofReached = false;
    m_pendingVolume.store(-1, std::memory_order_relaxed);
    m_pendingPauseCmd.store(-1, std::memory_order_relaxed);
    m_pendingStop.store(false, std::memory_order_relaxed);

    // 渲染线程持有同一 mpv：必须先停线程再作废 SW / loadfile。
    // 若先清 latestReady 再 join，渲染线程可能把上一文件帧重新 publish → 切视频闪邻居画面。
    // #9652: rc类型裁定(原子, 在pend检查之前) — 纯音频/FCC_FORCE_SW*=SW rc
    // (零GL零驱动: rc_create纯CPU毫秒级 → 音乐秒响); 其余=GL rc(GL不可达
    // 时塌缩SW防重建死循环)。重建仅"SW rc→需GL"单向(SW rc渲染视频无interop
    // 性能差); GL rc已存在时音频直用(无帧可渲染=零GL成本, 免来回拆建churn)。
    // 挂起补发机制在重建后完整重跑本函数。modeReq先于flag写入(acq/rel序),
    // 渲染线程先读flag再读mode。
    {
        const bool forceSw = fcc::envGet("FCC_FORCE_SWRENDER") || fcc::envGet("FCC_FORCE_SWDEC");
        int want = (forceSw || isAudioOnlyPath(path)) ? 1 : 2;
        if (want == 2 && !m_rcGlAttainable.load(std::memory_order_acquire))
            want = 1;   // GL不可达(粘滞): 塌缩SW
        // #9621b: 跨卡机(粘滞) — GL rc纯负担(渲染与粒子GL驱动级串行),
        // 后续视频加载直接SW rc(连lite-GL都不建, 省创建耗时)
        if (want == 2 && g_glCrossCard.load(std::memory_order_acquire))
            want = 1;
        // (#2431) 挂起补发(hotReload)不请求类型重建 — rc 刚为本加载建好
        // (先行预热场景设备未就绪时为 SW rc), 重建请求会使补发再次挂起
        // (渲染线程消费重建 → flush 再补发的多一轮往返), 先行装载直发。
        // 真正的 GL 升级留给设备就绪后的下次非补发 loadFile。
        if (!hotReload && m_mpvGl && want == 2 &&
            !m_rcIsGl.load(std::memory_order_acquire)) {
            m_rcCreateInRenderThread.store(true, std::memory_order_release);
        }
        m_rcModeReq.store(want, std::memory_order_release);
        signalRtWake();   // 序14: loadFile请求沿唤醒渲染线程(裁定/重建已置位)
    }
    std::lock_guard<std::mutex> gate(m_mpvGate);
    // #9640: lazy rc创建进行中 — 渲染线程在 createRenderContextInThread
    // (GL ctx创建于GPU高负载/AI满载4090D下可达数十秒), 主线程 join 等它=被连累
    // 单帧卡49.7s(实测); 且 loadfile 命令会被 rc_create 的 mpv 内部锁阻塞
    // (实测28s)。挂起请求: rc完成后由主线程(tryCompletePendingVideo轮询
    // flushPendingLoadAfterRc)完整重跑本函数(那时rc完成, 命令畅通)。
    // (#2665) wid嵌入模式无rc概念 — 挂起只会死锁(wid分支不消费rcCreate,
    // 补发永远不来), 直接装载。
    if (!m_widEmbed &&
        m_rcCreateInRenderThread.load(std::memory_order_acquire)) {
        LOGD("[视频] loadFile: lazy-rc进行中, 挂起加载请求(rc完成后补发): %s\n",
                 path.c_str());
        m_pendingLoadPath = path;
        m_pendingLoadStart = startTime;
        m_pendingLoadPaused = startPaused;
        m_hasPendingLoad = true;
        // (#2431) 快照外部暂停意图序列号 — 补发时对比检测受理~补发窗口内
        // 的外部 setPaused 介入(先行预热+tryPromote起播竞态)
        m_pendingLoadPauseSeq = m_pauseReqSeq.load(std::memory_order_acquire);
        // #9668: 受理即预写 currentPath(渲染线程此后可见最终路径) — 补发热
        // 重载时无需再写(消除跨线程 string 竞态); 预读侧 prefetchDoSync 的
        // active->currentPath()==path 判断也据此提前跳过重复预读。
        m_currentPath = path;
        // (#2635) 受理即装载在途 — rc 重建期同样要给缩略图并发让路
        m_loadReqPending.store(true, std::memory_order_release);
        // #9652: 渲染线程可能已停靠(Ready预读槽requestRenderPark) — rc创建/
        // 重建无人执行=挂起永久滞留。拉起(startRenderThread幂等: running
        // =false时join旧线程(已退出, 立即返回)+起新线程消费rc请求)。
        if (!m_renderThreadRunning.load(std::memory_order_relaxed))
            startRenderThread();
        return true;  // 受理(真正加载在rc完成后补发)
    }
    // #9668: hotReload(挂起补发)不停线程 — 渲染线程活着且 current(ctx 归它),
    // 停/重启会触发新线程 makeCurrent 失败(gle=2004, 实测永久失败 → GL 渲染
    // 管线死 → 有声无画面)。此场景无旧文件(mpv 内无文件), 停线程防的
    // "旧事件/旧像素 publish"风险不存在。
    if (!hotReload && m_renderThreadRunning.load(std::memory_order_relaxed))
        stopRenderThread();
#ifdef _WIN32
    // 冻结防护: 线程已停时绝不能残留完整 interop。快速连切时本槽（旧
    // 活跃槽）常在持有 NV-DX 设备状态下被冷加载复用；线程停了设备却无人关，
    // 新晋升槽的 upgradeNv 就会等设备 3 秒（渲染线程阻塞 = 画面冻结），连续
    // 切换逐次叠加成"卡顿 5 秒以上"。此处（gate 已持有 + 线程已停，GL 上下文
    // 归本线程独占）同步降级，设备即刻释放；lite 状态时为无开销 no-op。
    // #9668: hotReload 时线程活着(GL ctx 归渲染线程), 主线程绝不触碰 GL。
    if (!hotReload && m_gpu && !m_gpu->lite())
        m_gpu->downgrade();
    // (#2608) 预热软解遗留 → 换文件前置切回硬解: 此刻渲染线程已停, loadfile 即将
    // 卸载旧文件(无文件无播放), 切换零重建可见代价 — 补上"起播意图优先"策略中
    // 推迟掉的那次切换, 后续文件直接硬解装载。
    if (!hotReload && m_mpv && !isAudioOnlyPath(path) && !m_standby &&
        !fcc::envGet("FCC_FORCE_SWDEC") && !fcc::envGet("FCC_FORCE_SWRENDER") &&
        m_hwdecWarmupSoft.load(std::memory_order_acquire)) {
        bool av1NoHw = false;
        char* oldCodec = mpv_get_property_string(m_mpv, "current-tracks/video/codec");
        if (oldCodec) {
            void* probeDev = nullptr;
            fccPluginGetDx11Device(&probeDev, nullptr);
            av1NoHw = strcmp(oldCodec, "av1") == 0 && probeDev &&
                !vpAv1HwdecUsable((ID3D11Device*)probeDev);
            mpv_free(oldCodec);
        }
        m_warmupHwdecPending.store(false, std::memory_order_release);
        m_hwdecSwitchArmMs.store(0, std::memory_order_release);
        m_hwdecSwitchTickMs.store(0, std::memory_order_release);
        m_hwdecWarmupSoft.store(false, std::memory_order_release);
        if (av1NoHw) {
            videoGpuLog("[视频] #2608 换文件保持软解: AV1无硬解能力\n");
        } else {
            vpApplyHwdec(m_mpv, vpHwdecCopyMode());
            videoGpuLog("[视频] #2608 换文件前置切回硬解(auto-copy): "
                        "免播放中重建冻结\n");
        }
    }
#endif

    // 排空 mpv 事件队列：loadfile 是异步命令，上一文件的 FILE_LOADED / PROPERTY_CHANGE
    // 可能仍滞留在队列里。若不排空，新启动的渲染线程会把它们当成新文件的事件，
    // 误把 fileLoaded 置位、按旧 duration 触发错位 seek，甚至解码出上一文件的帧
    // 并在新路径下 publish —— 表现为「被跳过的视频帧后来插在另外两个视频之间」。
    // #9668: hotReload 跳过 — 无旧文件即无残留事件; 且主线程 mpv_wait_event
    // 与活跃渲染线程的事件循环争锁(实测拖慢), 本就该避免。
    if (!hotReload && m_mpv) {
        for (;;) {
            mpv_event* ev = mpv_wait_event(m_mpv, 0);
            if (!ev || ev->event_id == MPV_EVENT_NONE) break;
        }
    }

    m_fileLoaded = false; m_firstFrameReady = false; m_videoReconfigured = false;
    m_widLoadDoneMs = 0;   // (#2665无缝) 新装载重置widReady兜底计时
    m_widSettleT0 = 0;     // (#3491) 新装载重置沉降窗: widReady后重新触发1s重assert
    m_firstReadyMs = 0;    // (#2665无缝) 重置首帧时刻(上屏裕量基准)
    m_sawFirstReconfigAfterLoad.store(false, std::memory_order_release);
    invalidatePublishedSW();
    // 渲染线程已停: 新文件从满分辨率重新评估 SW 发布率
    m_swScale = 1.0f;
    m_swRateArmed = false;
    m_swRateStartT = 0.0;
    m_swRateT0 = 0.0;
    m_swRateFrames0 = 0;
    m_swRenderMsSum = 0.0;
    m_swRenderCount = 0;
    m_swLastRenderT = 0.0;
    m_swGapMsSum = 0.0;
    m_swGapCount = 0;
    m_swCapHinted = false;
#ifdef _WIN32
    m_hwdecLogged = false;
#endif
    m_containerFps.store(0.0, std::memory_order_relaxed);
    // currentPath 必须在 gate 内写入：否则与 stop() 并发时会被清掉，留下「已加载但 path 空」
    // #9668: hotReload 已在受理时预写, 跳过赋值(避免与活跃渲染线程的 string 竞态)
    if (!hotReload)
        m_currentPath = path;
    // (#2635) loadfile 下达即装载在途(hotReload 受理时已置位, 幂等)
    m_loadReqPending.store(true, std::memory_order_release);
    m_loadedPath.clear();

    // 先静音再操作 pause/loadfile：keep-open 旧文件解暂停与 AO 重配的噪音都被压住
    m_volumeMutedForLoad = true;
    mpv_set_property_string(m_mpv, "volume", "0");
    // 与原先一致：loadfile 前先取消暂停，真正是否暂停由 FILE_LOADED 按 pendingPause 决定
    int unpause = 0;
    mpv_set_property(m_mpv, "pause", MPV_FORMAT_FLAG, &unpause);
    char spdStr[16]; snprintf(spdStr, sizeof(spdStr), "%.3f", m_speed);
    mpv_set_property_string(m_mpv, "speed", spdStr);

    // 同步 loadfile：不依赖 COMMAND_REPLY / START_FILE 的 reply_userdata。
    // mpv 的 START_FILE/END_FILE/FILE_LOADED 是 notification（client.h L122-125
    // 明确说明非 reply 事件 reply_userdata 恒为 0），无法用 tag 区分新旧文件。
    // 防邻居帧的屏障是上面已执行的 stopRenderThread + invalidatePublishedSW
    // （bump pathEpoch，旧帧 readyEpoch 不再匹配）以及 renderer.cpp 中按
    // currentSource 作废 s_videoTex；mpv_render_context_update 在新首帧就绪前
    // 不返回 MPV_RENDER_UPDATE_FRAME，所以旧文件的像素也不会被渲染线程 publish。
    const char* cmd[] = {"loadfile", path.c_str(), nullptr};
    int err = mpv_command(m_mpv, cmd);
    if (err < 0) {
        m_volumeMutedForLoad = false;
        m_currentPath.clear();
        m_loadedPath.clear();
        m_loadReqPending.store(false, std::memory_order_release);  // (#2635) 装载未受理
        invalidatePublishedSW();
        LOGW("[视频] loadfile 失败: %s\n", mpv_error_string(err));
        // 失败也保持线程停着（与 stop 一致）；有画面需求时由下次成功 load 拉起
        return false;
    }
#ifdef _WIN32
    // (#2665) wid装载看门狗起点 — FILE_LOADED由泵清零; 10s不到=vo死锁回退GL
    if (m_widEmbed) m_widLoadT0 = GetTickCount();
#endif

    // 注意：这里不再排空 loadfile 之后的事件队列（旧实现曾加 post-drain）。
    // loadfile 是异步命令，新文件的 FILE_LOADED / VIDEO_RECONFIG / width-height
    // /audio-params 等事件会在该命令返回后陆续投递。若在这里阻塞 drain 直到 NONE，
    // 会与新文件的早期事件竞态：要么把它们一起吃掉（→ m_fileLoaded 永不置位 →
    // 新视频画面卡住、音频残留），要么在 mpv 内部锁上自旋拖慢切视频。
    // 防邻居帧的正确性已由「pre-loadfile drain + publish 前 m_loadedPath==
    // m_currentPath 校验 + pathEpoch（invalidatePublishedSW）」三道屏障保证，
    // post-drain 既冗余又有害，故删除。

    // loadfile 会重置 file-local 的 vid/audio-display → 按片源类型重新裁定视频轨：
    // 纯音频的内嵌封面是 mpv 单帧 albumart 视频轨，音乐画面由主体 display override
    // （插件封面列表）提供，装载即关视频轨，免封面轨解码、免它抢先上屏。
    m_videoEnabled = !isAudioOnlyPath(path);
    // 尺寸期望无条件清零 — 槽复用（demote→prefetch 新文件）时旧文件的
    // m_asyncRenderW/H 残留会让新文件首帧按旧尺寸渲染（宽高比不符→mpv 内部
    // letterbox 黑边）；GPU/SW 消费方（acquireGpuFrame/acquireNewSWFrame/
    // renderToSW）都会在首次消费时重新提供正确尺寸。
    m_asyncRenderW.store(0, std::memory_order_relaxed);
    m_asyncRenderH.store(0, std::memory_order_relaxed);
    if (!m_videoEnabled) {
        mpv_set_property_string(m_mpv, "vid", "no");
        mpv_set_property_string(m_mpv, "audio-display", "no");
    }

    // loop-file 由 FILE_LOADED 事件处理器设置（mpv 加载新文件后的可靠时机）。
    // m_loop 由面板的 setLoop() 调用提前设置好正确值。

    // stop() 后渲染线程是停的；load 成功必须拉起（含冷启动首次）
    // (#2665) wid嵌入模式无rc(m_mpvGl恒null) — 事件泵(装载/EOF/pending控制
    // 消费+unpause)同样由渲染线程承载, 必须拉起
    if (m_mpv && (m_mpvGl || m_widEmbed))
        startRenderThread();

    // stop() 会卸 IMM；播放实例需重新监听声卡热插拔
    // (#2608) 延迟后台启动 — 冷加载在主线程, IMM 初始化 ~427ms 会卡帧
    if (!m_standby)
        deferAudioWatchStart();

    m_needRender.store(true); m_fileChanged = true;
    return true;
}

void VideoPlayer::processMpvEvents(VideoPlayer* self, mpv_handle* mpv,
    bool& fileLoaded, bool& videoReconfigured, bool& firstFrameReady,
    bool& pendingPause, double& pendingSeek, double& duration,
    double& position, double& speed, int& frameW, int& frameH,
    bool& hasVideo, bool& hasAudio, bool& paused, bool& eofReached,
    bool loop) {

    while (mpv) {
        mpv_event* event = mpv_wait_event(mpv, 0);
        if (event->event_id == MPV_EVENT_NONE) break;
        if (event->event_id == MPV_EVENT_START_FILE) {
            // mpv notification：reply_userdata 恒为 0（client.h L122-125）。
            // 不在此推进任何状态：FILE_LOADED 是真正可渲染的判定点。
        }
        else if (event->event_id == MPV_EVENT_LOG_MESSAGE) {
            auto* msg = (mpv_event_log_message*)event->data;
            // (#2665) wid诊断: 订阅v级时全量透传(实验期定位vo init死锁),
            // 常规仅warn及以下
            const int lv = msg ? (int)msg->log_level : 100;
            if (msg && msg->text &&
                (lv <= MPV_LOG_LEVEL_WARN || (self && self->m_widEmbed)))
                videoGpuLog("[mpv] %s: %s", msg->prefix ? msg->prefix : "?", msg->text);
        }
        else if (event->event_id == MPV_EVENT_END_FILE) {
            // 文件结束（含 keep-open 进入暂停后的 stop/replace）。仅诊断日志；
            // 不在此清理 fileLoaded 等：keep-open=yes 时本事件不是「真正卸载文件」，
            // 清理会导致秒切回到刚刚 keep-open 的文件时画面丢失。
            // (#2635) 装载/解码失败(reason=ERROR)不会再有 FILE_LOADED/首帧 —
            // 撤销装载在途, 否则缩略图并发让路永久挂起(管线死锁)。EOF/STOP
            // (切走/stop)不动: 新装载的 loadReqPending 已在 gate 内重新置位。
            if (self && event->data) {
                auto* ef = (mpv_event_end_file*)event->data;
                if (ef->reason == MPV_END_FILE_REASON_ERROR && ef->error < 0) {
                    self->m_loadReqPending.store(false, std::memory_order_release);
                    videoGpuLog("[视频] END_FILE error, 装载在途撤销: %s\n",
                                mpv_error_string(ef->error));
                }
            }
        }
        else if (event->event_id == MPV_EVENT_COMMAND_REPLY) {
            // (#2512) ao-reload(async)完成 — 补 aid cycle: 短暂切换强制重开
            // 音频路径(部分情况下 AO 起来了但音轨未重新绑定)。必须在音频链
            // 重建完成后执行(紧跟异步发出会打断重入 → null↔(none) 震荡)。
            // loadfile 为同步 mpv_command, 其余 async 命令完成也会到此处,
            // m_aoReloadAidCyclePending 标志保证仅 ao-reload 后执行一次。
            if (self && self->m_aoReloadAidCyclePending && self->m_mpv) {
                self->m_aoReloadAidCyclePending = false;
                char* aidStr = mpv_get_property_string(mpv, "aid");
                mpv_set_property_string(mpv, "aid", "no");
                if (aidStr && aidStr[0] && strcmp(aidStr, "no") != 0)
                    mpv_set_property_string(mpv, "aid", aidStr);
                else
                    mpv_set_property_string(mpv, "aid", "1");
                if (aidStr) mpv_free(aidStr);
                LOGD("[视频] aid cycled after ao-reload(reply)\n");
            }
        }
        else if (event->event_id == MPV_EVENT_FILE_LOADED) {
            // 无条件接受：mpv 通知事件不带 reply_userdata，无法用 tag 区分新旧文件。
            // 防邻居帧的屏障是 loadFile 中 stopRenderThread+invalidatePublishedSW
            // （bump pathEpoch）+ 渲染线程 publish 前 m_loadedPath==m_currentPath
            // 校验 + renderer.cpp 按 currentSource 作废 s_videoTex。
            // 任何迟到的上一文件 FILE_LOADED 即便把 fileLoaded 置位，render 线程
            // 的 m_loadedPath==m_currentPath 校验也会拒绝把它 publish 到当前路径下。
            fileLoaded = true;
            // (#2665 P1b) mpv装载新文件重置file-local options — wid旋转/翻转重发
            if (self && self->m_widEmbed)
                self->applyWidTransform(self->m_widRotDeg, self->m_widFlipH);
            // (#2608) 逐帧追踪窗口重开: FILE_LOADED 起前60个发布帧逐帧记录
            if (self) {
                self->m_tlTraceN.store(0, std::memory_order_relaxed);
                self->m_tlTraceLastMs.store(0, std::memory_order_relaxed);
            }
            // 记录已通过 FILE_LOADED 的 path：publish 块用它做最后一道 belt-and-suspenders。
            if (self)
                self->m_loadedPath = self->m_currentPath;
            // (#2635) 无视频帧产出(纯音乐/仅封面轨)时 FILE_LOADED 即装载完成
            // — 撤销在途让路, 否则音乐播放期视频缩略图并发恒 0(死锁)。
            // 有视频轨则保持, 由首帧出屏(m_firstFrameReady)自然撤销。
            if (self && !mpvHasRenderableVideo(mpv))
                self->m_loadReqPending.store(false, std::memory_order_release);
            // 清除残留的 EOF 状态（防止上一首的 eof-reached 导致误触发切换）
            eofReached = false;
            // 先恢复音量再解暂停；待命槽保持输出静音（勿用 setVolume(0) 抹掉用户音量）
            if (self) {
                self->m_volumeMutedForLoad = false;
                int vol = self->m_outputMuted ? 0 : self->m_volume;
                const int pending = self->m_pendingVolume.load(std::memory_order_acquire);
                if (pending >= 0)
                    vol = pending;
                char volStr[16];
                snprintf(volStr, sizeof(volStr), "%d", vol);
                mpv_set_property_string(mpv, "volume", volStr);
            }
            if (pendingPause) {
                paused = true; int flag=1; mpv_set_property(mpv,"pause",MPV_FORMAT_FLAG,&flag); pendingPause=false;
                LOGD("[视频] FILE_LOADED: 暂停播放 (pendingPause)\n");
            } else {
                // Explicitly unpause: when transitioning from keep-open EOF state,
                // mpv may inherit the paused state. Force unpause to start playback.
                // 若主线程已 setPaused(false) 清掉 pendingPause，此处也会解暂停，保证自动播放。
                paused = false; int flag=0; mpv_set_property(mpv,"pause",MPV_FORMAT_FLAG,&flag);
                LOGD("[视频] FILE_LOADED: 强制取消暂停（确保新文件开始播放）\n");
            }
            // 在 FILE_LOADED 中设置 loop-file：这是 mpv 加载新文件后、file-local option 
            // 已重置为全局默认值的唯一可靠时机。m_loop 由面板的 setLoop() 调用提前设置。
            // - m_loop=true (单文件循环): loop-file=inf → mpv 自动循环
            // - m_loop=false (列表循环/不循环): loop-file=no → 到 EOF 时面板检测并切换
            const char* loopVal = loop ? "inf" : "no";
            mpv_set_property_string(mpv, "loop-file", loopVal);
            LOGD("[视频] FILE_LOADED: 应用 loop-file=%s\n", loopVal);

            // #9668: 每个新文件 FILE_LOADED 重开首帧看门狗窗口（旧文件的监视
            // 随文件终结；防循环的 done 也在此复位 — replace 重载后若软解首帧
            // 同样超窗，tick 会以"非硬解态"分支结束监视，不会无限重载）。
            // 音乐内嵌封面轨(mpv 不再推 UPDATE_FRAME)不武装：置 done 跳过。
            if (self) {
                self->m_firstFrameT0Ms.store(0, std::memory_order_relaxed);
                self->m_firstFramePubAt.store(0, std::memory_order_relaxed);
                self->m_firstFrameDone.store(mpvSelectedVideoIsAlbumArt(mpv),
                                             std::memory_order_relaxed);
            }

            // 重新应用音频滤镜（mpv 加载新文件时音频滤镜链被重置）
            if (self) {
                self->reapplyAudioFilters();
                // 视频滤镜链(VR立体模式)同理被重置, 重应用 vf
                self->reapplyVideoFilters();
            }

            // #9640: 加载时刻AO死快照 — 区分两种"未就绪":
            // ① "null": audio-fallback-to-null把音频链挂到null AO → 真死,
            //    AO稍后翻wasapi ≠ 音频流自动重绑 → AllowHealthy强制reload+
            //    aid cycle重开音频路径(原#9640修复语义, 保留)。
            // ② 空: mpv时序上 FILE_LOADED 先于音频启动(AO init发生在首帧
            //    音频), 属正常未启动而非死。旧逻辑把它也判死+AllowHealthy
            //    → 500ms后已在健康 wasapi 上强推 ao-reload → 流销毁重建+
            //    AUDIO_RECONFIG风暴+wasapi↔(none)振荡(实测每首歌开头)。
            //    改为 AllowHealthy=false: flush时AO已健康则按既有"已恢复
            //    丢弃"语义跳过(2351行); 仍空/翻null才真正reload。
            if (self && !self->m_standby) {
                const bool aoNull = self->m_currentAo == "null";
                const bool aoEmpty = self->m_currentAo.empty();
                self->m_aoDeadAtLoad = aoNull || aoEmpty;
                if (aoNull || aoEmpty) {
                    self->scheduleAoReload(aoNull ? "loaded-null-ao" : "loaded-no-ao");
                    self->m_aoReloadAllowHealthy = aoNull;  // 仅null链强制; 空串=未启动
                    LOGW("[视频] FILE_LOADED: AO未就绪(%s) — %s\n",
                             aoNull ? "null" : "(none)",
                             aoNull ? "恢复后强制ao-reload" : "恢复即丢弃(未启动非死)");
                }
            }
        }
        else if (event->event_id == MPV_EVENT_VIDEO_RECONFIG) {
            videoGpuLog("[#2665x] t=%u VIDEO_RECONFIG事件\n", GetTickCount());
            if (self) self->m_widTransPending = false;  // (#2665) mpv已应用变换 → 放行vid窗移动
            // 新文件的 VIDEO_RECONFIG：loadFile 已先 stopRenderThread+pre-drain，
            // 旧文件的 keep-open teardown reconfig 不会进入新渲染线程。此处置位
            // m_sawFirstReconfigAfterLoad 作为 publish 块的硬门：mpv 的渲染上下文
            // 内部纹理此时已被新文件的首帧覆盖，杜绝上一文件像素的 epoch 误盖。
            //
            // 路径闸门：仅当 FILE_LOADED 已为本路径（m_loadedPath==m_currentPath）
            // 置位时才认这个 RECONFIG。否则可能是 keep-on teardown 的旧文件
            // RECONFIG 排在新文件 FILE_LOADED 之后到达——此时 mpv 内部纹理仍是
            // 旧文件残留，若放它置位 m_sawFirstReconfigAfterLoad，紧随其后的
            // mpv_render_context_render 会把旧像素 publish 到新 pathEpoch 下 → 串帧。
            if (self &&
                !self->m_loadedPath.empty() &&
                self->m_loadedPath == self->m_currentPath) {
                videoReconfigured = true;
                self->m_sawFirstReconfigAfterLoad.store(true, std::memory_order_release);
#ifdef _WIN32
                if (self->m_gpu) self->m_gpu->noteSeek();
#endif
                // (#2665) wid嵌入: mpv独立呈现无宿主发布管线, RECONFIG(新文件
                // 首帧解码配置)即装载完成 — 置首帧+撤销在途+唤醒等待方
                // (正常路径由发布点完成, wid恒不触达, 不补则loadReqPending
                // 永真→缩略图并发让路死锁)。
                if (self->m_widEmbed) {
                    self->m_firstFrameReady = true;
                    if (!self->m_firstReadyMs) self->m_firstReadyMs = GetTickCount();   // (#2665无缝) 时刻记录
                    self->m_fileChanged = false;
                    self->m_loadReqPending.store(false, std::memory_order_release);
                    self->signalFramePublished();
                }
            }
            if (self) {
                // 缓存元数据旋转角度（只读属性查询，无写反馈循环）。
                // unavailable（音乐封面/关视频轨）→ 0。
                char* r = mpv_get_property_string(mpv, "video-params/rotate");
                int rot = 0;
                if (r) { rot = atoi(r) % 360; if (rot < 0) rot += 360; mpv_free(r); }
                self->m_displayRotate.store(rot, std::memory_order_relaxed);
                // (#2665) mpv的rotate含用户video-rotate(总角) — wid期宿主几何需
                // 源朝向尺寸(用户旋转归宿主矩形swap+mpv keepaspect均匀适配负责),
                // 元数据旋转=总角-用户角; 否则frameW/H互换触发宿主重fit=画面缩小
                int meta = (int)std::lround(rot - self->m_widRotDeg) % 360;
                self->m_metaRotate.store((meta + 360) % 360, std::memory_order_relaxed);
            }
        }
        else if (event->event_id == MPV_EVENT_AUDIO_RECONFIG) {
            // AO 重建完成；current-ao 的 PROPERTY_CHANGE 会同步更新缓存
            LOGD("[视频] AUDIO_RECONFIG\n");
        }
        else if (event->event_id == MPV_EVENT_PROPERTY_CHANGE) {
            mpv_event_property* prop = (mpv_event_property*)event->data;
            if (strcmp(prop->name, "time-pos") == 0 && prop->format == MPV_FORMAT_DOUBLE)
                position = *(double*)prop->data;
            else if (strcmp(prop->name, "duration") == 0 && prop->format == MPV_FORMAT_DOUBLE) {
                duration = *(double*)prop->data;
                if (pendingSeek >= 0 && duration > 0) {
                    if (pendingSeek < duration) {
                        char cmd[64]; snprintf(cmd, sizeof(cmd), "%.3f", pendingSeek);
                        const char* seekCmd[] = {"seek", cmd, "absolute+exact", nullptr};
                        mpv_command_async(mpv, 0, seekCmd);
                    }
                    pendingSeek = -1.0;
                }
            }
            else if (strcmp(prop->name, "speed") == 0 && prop->format == MPV_FORMAT_DOUBLE)
                speed = *(double*)prop->data;
            else if (strcmp(prop->name, "container-fps") == 0) {
                double f = 0;
                if (prop->format == MPV_FORMAT_DOUBLE) f = *(double*)prop->data;
                else if (prop->format == MPV_FORMAT_INT64) f = (double)*(int64_t*)prop->data;
                if (self) self->m_containerFps.store(f > 0 && f < 1000 ? f : 0.0,
                                                     std::memory_order_relaxed);
            }
            else if (strcmp(prop->name, "estimated-vf-fps") == 0 && self) {
                // mpv 视频实际渲染帧率估计（暂停时 mpv 保持上次值）
                double f = 0;
                if (prop->format == MPV_FORMAT_DOUBLE) f = *(double*)prop->data;
                else if (prop->format == MPV_FORMAT_INT64) f = (double)*(int64_t*)prop->data;
                self->m_estVfFps.store(f > 0 && f < 1000 ? f : 0.0,
                                       std::memory_order_relaxed);
            }
            else if (strcmp(prop->name, "width") == 0 && prop->format == MPV_FORMAT_INT64) {
                // 无条件接受 width：迟到的旧文件尺寸即便满足 publish 前置条件，
                // 也会被 m_loadedPath==m_currentPath 校验 + pathEpoch 拦下。
                // (#2665) wid旋转态(90/270)下 mpv的width/height=旋转后互换的
                // 显示参数, 不是源尺寸 — 宿主据此重fit会逐次缩小画面(实锤: 旋转
                // 300ms后461x768塌成614x346=×0.75) → 旋转态不采纳本事件,
                // 源尺寸由video-params/w|h维护。
                if (!(self && self->m_widEmbed &&
                      std::abs(std::fmod(self->m_widRotDeg, 180.0) - 90.0) < 0.01)) {
                    frameW = (int)*(int64_t*)prop->data; hasVideo = true;
                    LOGD("[视频] width属性事件: %d\n", frameW);  // (#2573)诊断
                }
            }
            else if (strcmp(prop->name, "height") == 0 && prop->format == MPV_FORMAT_INT64) {
                if (!(self && self->m_widEmbed &&
                      std::abs(std::fmod(self->m_widRotDeg, 180.0) - 90.0) < 0.01)) {
                    frameH = (int)*(int64_t*)prop->data;
                    LOGD("[视频] height属性事件: %d\n", frameH);  // (#2573)诊断
                }
            }
            else if (strcmp(prop->name, "video-params/w") == 0 && prop->format == MPV_FORMAT_INT64) {
                int nw = (int)*(int64_t*)prop->data;
                if (nw > 0) { frameW = nw; hasVideo = true; }
            }
            else if (strcmp(prop->name, "video-params/h") == 0 && prop->format == MPV_FORMAT_INT64) {
                int nh = (int)*(int64_t*)prop->data;
                if (nh > 0) frameH = nh;
            }
            else if (strcmp(prop->name, "video-out-params/w") == 0 && prop->format == MPV_FORMAT_INT64 && self) {
                // 滤镜链输出宽（管线最终帧, 与窗口无关）— VR 模式 frameW 覆写用
                int nw = (int)*(int64_t*)prop->data;
                if (nw > 0) self->m_vfOutW.store(nw, std::memory_order_release);
            }
            else if (strcmp(prop->name, "video-out-params/h") == 0 && prop->format == MPV_FORMAT_INT64 && self) {
                int nh = (int)*(int64_t*)prop->data;
                if (nh > 0) self->m_vfOutH.store(nh, std::memory_order_release);
            }
            else if (strcmp(prop->name, "aid") == 0 && prop->format == MPV_FORMAT_FLAG)
                hasAudio = *(int*)prop->data;
            else if (strcmp(prop->name, "eof-reached") == 0 && prop->format == MPV_FORMAT_FLAG) {
                bool newVal = *(int*)prop->data != 0;
                if (newVal != eofReached) {
                    LOGD("[视频] eof-reached 变化: %d -> %d (pos=%.2f, dur=%.2f)\n",
                             (int)eofReached, (int)newVal, position, duration);
                }
                eofReached = newVal;
            }
            else if (strcmp(prop->name, "current-ao") == 0 && self) {
                if (prop->format == MPV_FORMAT_STRING && prop->data)
                    self->updateCurrentAo(*(const char**)prop->data);
                else if (prop->format == MPV_FORMAT_NONE || !prop->data)
                    self->updateCurrentAo(nullptr);
            }
            else if (strcmp(prop->name, "audio-device-list") == 0 && self) {
                // (#2512) 缓存设备条数 — flushPendingAoReload 据此在无设备
                // (无声卡VM等)时快速放弃 ao-reload(wasapi 无设备枚举失败
                // 实测1.4~2.1s/次且永不可能成功)。
                if (prop->format == MPV_FORMAT_NODE && prop->data) {
                    // 过滤 "auto" 占位条目 — 无声卡时 mpv 仍返回 1 条 auto
                    self->m_audioDevCount =
                        vpCountRealAudioDevices((mpv_node*)prop->data);
                } else {
                    self->m_audioDevCount = -1;
                }
                // 设备列表任何变化都无条件触发 ao-reload 的话，ao-reload
                // 本身会重建 AO + aid cycle → device-list 再变化 → 每 500ms~2s 一轮
                // AUDIO_RECONFIG 风暴（多实例互为源头形成死循环，直开实测可闻卡顿
                // + 大量事件挤兑）。改为仅在「AO 已死（current-ao 空/null）且已加载
                // 文件」时才由设备列表驱动恢复；AO 健康时的设备热插拔由 IMM 监听
                // （imm-device 路径）与 mpv audio-device=auto 自行处理。WASAPI 死亡
                // 仍报告 wasapi 的情况由 current-ao 翻空后的 null-retry 兜底。
                if (self->m_fileLoaded &&
                    (self->m_currentAo.empty() || self->m_currentAo == "null"))
                    self->scheduleAoReload("device-list");
            }
        }
    }
    if (self) {
        // 在 FILE_LOADED 之后刷：晋升时 applyVolumeNow 的 pending 覆盖加载期恢复值
        self->flushPendingControls();
        self->flushPendingAoReload();
    }
}

bool VideoPlayer::renderToFBO(unsigned int fbo, int w, int h) {
    if (!m_mpvGl || !m_mpv) return false;

    processMpvEvents(this, m_mpv, m_fileLoaded, m_videoReconfigured, m_firstFrameReady,
        m_pendingPause, m_pendingSeek, m_duration, m_position, m_speed,
        m_frameW, m_frameH, m_hasVideo, m_hasAudio, m_paused, m_eofReached,
        m_loop);

    bool rendered = false;
    uint64_t flags = mpv_render_context_update(m_mpvGl);
    if ((flags & MPV_RENDER_UPDATE_FRAME) && m_fileLoaded && m_frameW > 0 && m_frameH > 0 && m_videoReconfigured) {
        mpv_opengl_fbo mpvFbo;
        mpvFbo.fbo = (int)fbo; mpvFbo.w = w; mpvFbo.h = h; mpvFbo.internal_format = 0;
        int flipY = 0;
        mpv_render_param renderParams[] = {
            {MPV_RENDER_PARAM_OPENGL_FBO, &mpvFbo},
            {MPV_RENDER_PARAM_FLIP_Y, &flipY},
            {MPV_RENDER_PARAM_INVALID, nullptr}
        };
        mpv_render_context_render(m_mpvGl, renderParams);
        rendered = true; m_firstFrameReady = true;
        if (!m_firstReadyMs) m_firstReadyMs = GetTickCount();   // (#2665无缝) 首帧时刻记录
        m_fileChanged = false;
    } else {
        // 诊断: 渲染条件不满足 — 定期输出卡点状态
        static int s_diagCnt = 0;
        if ((s_diagCnt++ % 120) == 0) {
            pluginLog("[诊断] renderToFBO未渲染: flags=%llu loaded=%d reconfig=%d %dx%d path=%s\n",
                      (unsigned long long)flags, (int)m_fileLoaded, (int)m_videoReconfigured,
                      m_frameW, m_frameH, m_currentPath.c_str());
        }
    }
    mpv_render_context_report_swap(m_mpvGl);
    m_needRender.store(false);
    return rendered;
}

bool VideoPlayer::renderToSW(uint8_t* outPixels, int w, int h) {
    if (!m_mpvGl || !m_mpv || !outPixels || w <= 0 || h <= 0) return false;

    // Set desired render dimensions for the async thread
    m_asyncRenderW.store(w);
    m_asyncRenderH.store(h);
    signalRtWake();   // 序14: 尺寸提供沿唤醒渲染线程(两维均已置位)

    // NOTE: processMpvEvents is called by the render thread, NOT here.
    // Calling mpv_wait_event() on the main thread while the render thread
    // holds mpv internal locks during mpv_render_context_render() would
    // block the main thread → frame rate locked to video frame rate.

    // Check if a new frame is available from the render thread
    int readyIdx = m_latestReady.load(std::memory_order_acquire);
    if (readyIdx < 0 || readyIdx > 2) {
        return false;
    }
    // 拒绝 path 变更前发布的帧（槽复用/loadFile 竞态残留）
    const uint64_t pathEp = m_pathEpoch.load(std::memory_order_acquire);
    const uint64_t readyEp = m_readyEpoch.load(std::memory_order_acquire);
    if (readyEp == 0 || readyEp != pathEp)
        return false;

    FrameBuf& fb = m_frames[readyIdx];
    if (fb.w != w || fb.h != h || fb.pixels.empty()) {
        return false;
    }
    // 出生证比对：像素里写的 path 必须等于本实例当前播放路径。
    // 这是 epoch/loadedPath/sawFirstReconfig 等间接闸门之后的最终硬门——
    // 像素自身记录它属于哪个文件，任何上层状态混乱都无法让旧文件帧通过。
    if (fb.path.empty() || fb.path != m_currentPath)
        return false;

    // Only copy if there's a NEW frame (version changed since last consume)
    uint64_t curVer = m_frameVersion.load(std::memory_order_acquire);
    uint64_t consumedVer = m_consumedVersion.load(std::memory_order_relaxed);
    if (curVer == consumedVer) {
        return false;
    }

    m_mainReading.store(readyIdx, std::memory_order_relaxed);
    memcpy(outPixels, fb.pixels.data(), (size_t)w * h * 4);
    m_mainReading.store(-1, std::memory_order_release);
    m_consumedVersion.store(curVer, std::memory_order_release);
    signalRtWake();   // 序14: 读槽释放沿唤醒渲染线程等待(簿记已更新)

    return true;
}

bool VideoPlayer::acquireNewSWFrame(const uint8_t** outPixels, int* outW, int* outH) {
    if (!m_mpvGl || !m_mpv || !outPixels || !outW || !outH) return false;

    // 告知渲染线程目标渲染尺寸(显示矩形)。±10% 内不改, 避免逐帧微变
    // 导致 SW 重渲+纹理重建。(#2560) m_swScale 恒 100%, 发布尺寸=原生分辨率。
    if (*outW > 0 && *outH > 0) {
        int curW = m_asyncRenderW.load(std::memory_order_relaxed);
        int curH = m_asyncRenderH.load(std::memory_order_relaxed);
        if (curW <= 0 || curH <= 0 ||
            *outW * 10 < curW * 9 || *outW * 10 > curW * 11 ||
            *outH * 10 < curH * 9 || *outH * 10 > curH * 11) {
            m_asyncRenderW.store(*outW);
            m_asyncRenderH.store(*outH);
            signalRtWake();   // 序14: 尺寸提供沿唤醒渲染线程(两维均已置位)
        }
    }

    int readyIdx = m_latestReady.load(std::memory_order_acquire);
    if (readyIdx < 0 || readyIdx > 2) return false;
    const uint64_t pathEp = m_pathEpoch.load(std::memory_order_acquire);
    const uint64_t readyEp = m_readyEpoch.load(std::memory_order_acquire);
    if (readyEp == 0 || readyEp != pathEp) return false;
    FrameBuf& fb = m_frames[readyIdx];
    if (fb.pixels.empty() || fb.w <= 0 || fb.h <= 0) return false;
    if (fb.path.empty() || fb.path != m_currentPath) return false;
    uint64_t curVer = m_frameVersion.load(std::memory_order_acquire);
    uint64_t consumedVer = m_consumedVersion.load(std::memory_order_relaxed);
    if (curVer == consumedVer) return false;

    // 拿住槽位: 渲染线程 writeIdx 选择避让 m_mainReading, 不会覆写
    m_mainReading.store(readyIdx, std::memory_order_relaxed);
    *outPixels = fb.pixels.data();
    *outW = fb.w;
    *outH = fb.h;
    return true;
}

void VideoPlayer::releaseSWFrame() {
    m_mainReading.store(-1, std::memory_order_release);
    m_consumedVersion.store(m_frameVersion.load(std::memory_order_acquire),
                            std::memory_order_release);
    signalRtWake();   // 序14: 读槽释放沿唤醒渲染线程等待(簿记已更新)
}

int VideoPlayer::frameW() const {
    // VR立体模式 stereo3d 已分离出单眼镜像帧 — 输出尺寸可直接推算:
    // SBS(1/3/5)=宽减半, TB(2/4/6)=高减半。不依赖 mpv 属性(video-params 是
    // 解码源尺寸; dwidth 跟随 VO 窗口循环依赖; video-out-params 部分版本不
    // 上报) — 推算值与滤镜输出严格一致。画面显示比例随之正确(方形源=方形窗)。
    int w = m_frameW, h = m_frameH;
    switch (m_stereoMode) {
    case 1: case 3: case 5: w = (m_frameW + 1) / 2; break;   // SBS
    case 2: case 4: case 6: h = (m_frameH + 1) / 2; break;   // TB
    default: break;
    }
    // (#2665) wid期互换只认元数据旋转(m_metaRotate): 用户旋转由宿主矩形swap+
    // mpv aspect负责 — 若按总角互换, 宿主wid块会把互换尺寸当源尺寸重fit=缩小
    int swapRot = m_widEmbed ? m_metaRotate.load(std::memory_order_relaxed)
                             : m_displayRotate.load(std::memory_order_relaxed);
    return (swapRot % 180 == 90) ? h : w;
}

int VideoPlayer::frameH() const {
    int w = m_frameW, h = m_frameH;
    switch (m_stereoMode) {
    case 1: case 3: case 5: w = (m_frameW + 1) / 2; break;
    case 2: case 4: case 6: h = (m_frameH + 1) / 2; break;
    default: break;
    }
    int swapRot = m_widEmbed ? m_metaRotate.load(std::memory_order_relaxed)
                             : m_displayRotate.load(std::memory_order_relaxed);
    return (swapRot % 180 == 90) ? w : h;
}

bool VideoPlayer::gpuInteropActive() const {
#ifdef _WIN32
    // lite（仅 GL 上下文无 interop）不算 GPU 路径 — 主线程走 SW 消费
    // 管线（acquireNewSWFrame 读锁存像素），renderer 的 SW 封顶/宽高互换生效。
    return m_gpuInterop && m_gpu && m_gpu->ready() && !m_gpu->lite();
#else
    return false;
#endif
}

bool VideoPlayer::acquireGpuFrame(void** outD3dTex, int* outW, int* outH) {
#ifdef _WIN32
    if (!outD3dTex || !outW || !outH) return false;
    // 告知渲染线程目标渲染尺寸（显示矩形，renderer.cpp 已按显示需求封顶
    // 后传入）— GPU 路径与 SW 路径（acquireNewSWFrame）同源语义。±10% 滞回防
    // 逐帧微变导致共享纹理重建。必须在就绪检查之前写：promote 后首个
    // renderVideoFrame 调用即提供尺寸，渲染线程首帧就有正确封顶目标。
    if (*outW > 0 && *outH > 0) {
        int curW = m_asyncRenderW.load(std::memory_order_relaxed);
        int curH = m_asyncRenderH.load(std::memory_order_relaxed);
        if (curW <= 0 || curH <= 0 ||
            *outW * 10 < curW * 9 || *outW * 10 > curW * 11 ||
            *outH * 10 < curH * 9 || *outH * 10 > curH * 11) {
            m_asyncRenderW.store(*outW, std::memory_order_relaxed);
            m_asyncRenderH.store(*outH, std::memory_order_relaxed);
            signalRtWake();   // 序14: 尺寸提供沿唤醒渲染线程(两维均已置位)
        }
    }
    if (!m_gpuInterop || !m_gpu || !m_gpu->ready()) return false;

    int readyIdx = m_latestReady.load(std::memory_order_acquire);
    if (readyIdx < 0 || readyIdx > 2) return false;
    const uint64_t pathEp = m_pathEpoch.load(std::memory_order_acquire);
    const uint64_t readyEp = m_readyEpoch.load(std::memory_order_acquire);
    if (readyEp == 0 || readyEp != pathEp) return false;
    FrameBuf& fb = m_frames[readyIdx];
    if (fb.w <= 0 || fb.h <= 0) return false;
    if (fb.path.empty() || fb.path != m_currentPath) return false;
    void* tex = m_gpu->d3dTex(readyIdx);
    if (!tex) return false;
    uint64_t curVer = m_frameVersion.load(std::memory_order_acquire);
    uint64_t consumedVer = m_consumedVersion.load(std::memory_order_relaxed);
    if (curVer == consumedVer) return false;

    m_mainReading.store(readyIdx, std::memory_order_relaxed);
    *outD3dTex = tex;
    *outW = fb.w;
    *outH = fb.h;
    return true;
#else
    (void)outD3dTex; (void)outW; (void)outH;
    return false;
#endif
}

void VideoPlayer::releaseGpuFrame() {
    // 只标记已消费。槽位钉在 m_mainReading，直到下次 acquire 换槽，
    // 主线程整帧都可以直接采样这块共享纹理，不必 CopyResource。
    m_consumedVersion.store(m_frameVersion.load(std::memory_order_acquire),
                            std::memory_order_release);
}

bool VideoPlayer::copyLatestSW(uint8_t* outPixels, int* outW, int* outH) {
    if (!outW || !outH) return false;
    int readyIdx = m_latestReady.load(std::memory_order_acquire);
    if (readyIdx < 0 || readyIdx > 2) return false;
    const uint64_t pathEp = m_pathEpoch.load(std::memory_order_acquire);
    const uint64_t readyEp = m_readyEpoch.load(std::memory_order_acquire);
    if (readyEp == 0 || readyEp != pathEp) return false;
    FrameBuf& fb = m_frames[readyIdx];
    if (fb.w <= 0 || fb.h <= 0 || fb.pixels.empty()) {
        // GPU interop 模式 SW 像素恒空（渲染线程 fb.pixels.clear()）。
        // 按需请求渲染线程从画目标 FBO 回读一帧（暂停时也可用），再从回读
        // 缓冲取像素。出生证同硬门：回读帧的路径必须等于当前播放路径。
        if (!requestGpuSwLatch()) return false;
        std::lock_guard<std::mutex> lk(m_latchMutex);
        if (m_latchW <= 0 || m_latchH <= 0 ||
            m_latchPath.empty() || m_latchPath != m_currentPath)
            return false;
        if (!outPixels) {
            *outW = m_latchW;
            *outH = m_latchH;
            return true;
        }
        if (*outW != m_latchW || *outH != m_latchH) return false;
        memcpy(outPixels, m_latchPixels.data(), (size_t)m_latchW * m_latchH * 4);
        return true;
    }
    if (fb.path.empty() || fb.path != m_currentPath) return false;

    if (!outPixels) {
        *outW = fb.w;
        *outH = fb.h;
        return true;
    }
    if (*outW != fb.w || *outH != fb.h) return false;

    m_mainReading.store(readyIdx, std::memory_order_relaxed);
    memcpy(outPixels, fb.pixels.data(), (size_t)fb.w * fb.h * 4);
    m_mainReading.store(-1, std::memory_order_release);
    signalRtWake();   // 序14: 读槽释放沿唤醒渲染线程等待
    return true;
}

// 渲染线程侧 — 消费回读请求。读最近一次成功渲染的画目标内容：
// 暂停时 mpv 不推新帧，但 FBO 内容保留（begin 的 clear 在下一次 render 前
// 才发生），所以放在发布路径之外、循环早期执行。出生证闸门：只回读已发布
// 且 fb.path==m_currentPath 的帧，杜绝把上一文件残留像素交给消费者。
void VideoPlayer::tryGpuSwLatch(bool glBound) {
#ifdef _WIN32
    if (!m_swLatchReq.exchange(false, std::memory_order_acq_rel))
        return;
    bool ok = false;
    do {
        if (!glBound || !m_gpuInterop || !m_gpu || m_gpu->lite() || !m_gpu->ready())
            break;
        int slot = m_latestReady.load(std::memory_order_acquire);
        if (slot < 0 || slot > 2) break;
        FrameBuf& fb = m_frames[slot];
        if (fb.w <= 0 || fb.h <= 0 || fb.path.empty() || fb.path != m_currentPath)
            break;
        // 尺寸一致性：画目标/槽在最近一次渲染 ensureSize(w,h)，与 fb.w/h 同源
        if (m_gpu->width() != fb.w || m_gpu->height() != fb.h) break;
        std::lock_guard<std::mutex> lk(m_latchMutex);
        m_latchPixels.resize((size_t)fb.w * fb.h * 4);
        if (m_gpu->readFrameRgba(slot, fb.w, fb.h, m_latchPixels.data())) {
            m_latchW = fb.w;
            m_latchH = fb.h;
            m_latchPath = fb.path;
            ok = true;
        } else {
            m_latchW = 0;
            m_latchH = 0;
            m_latchPath.clear();
        }
    } while (false);
    if (!ok) {
        std::lock_guard<std::mutex> lk(m_latchMutex);
        m_latchW = 0;
        m_latchH = 0;
        m_latchPath.clear();
    }
    m_swLatchSeq.fetch_add(1, std::memory_order_release);
    wake::notify();   // 序14: 锁存完成沿唤醒消费者(requestGpuSwLatch)
#endif
}

// 消费者侧（主线程/插件渲染线程）— 置请求并等待渲染线程完成。
// 序14: 唤醒事件等待（锁存完成沿即时返回），1ms 兜底保持原节奏；
// 100ms 上限兜底（升级/降级瞬态、无已发布帧等）。
bool VideoPlayer::requestGpuSwLatch() {
#ifdef _WIN32
    if (!m_gpuInterop || !m_gpu || m_gpu->lite() || !m_gpu->ready())
        return false;
    // 渲染线程未跑（预读槽暂停渲染/stopRenderThread）时无法服务请求
    if (!m_renderThreadRunning.load(std::memory_order_acquire))
        return false;
    const uint64_t before = m_swLatchSeq.load(std::memory_order_acquire);
    m_swLatchReq.store(true, std::memory_order_release);
    signalRtWake();   // 序14: 锁存请求沿唤醒渲染线程
    for (int waited = 0; waited < 100; ++waited) {
        if (m_swLatchSeq.load(std::memory_order_acquire) != before)
            return true;
        wake::waitMs(1);   // 序14: 等完成沿（notify即时醒）
    }
    return false;
#else
    return false;
#endif
}

bool VideoPlayer::mpvFileMatchesCurrent() const {
    // MIDI 模式: 不经过 mpv, 直接认为匹配 (避免 promote 校验失败导致反复 reload)
    if (m_isMidi) return true;
    if (!m_mpv || m_currentPath.empty()) return false;
    char* fn = mpv_get_property_string(m_mpv, "filename");
    if (!fn || !fn[0]) {
        if (fn) mpv_free(fn);
        return false;
    }
    std::string mpvFn(fn);
    mpv_free(fn);
    size_t slash = m_currentPath.find_last_of("\\/");
    std::string curBase = (slash == std::string::npos) ? m_currentPath : m_currentPath.substr(slash + 1);
    return !curBase.empty() && mpvFn == curBase;
}

void VideoPlayer::clearPathState() {
    m_currentPath.clear();
    m_loadedPath.clear();
    m_sawFirstReconfigAfterLoad.store(false, std::memory_order_release);
    m_loadReqPending.store(false, std::memory_order_release);  // (#2635) 路径作废同步撤销在途
    invalidatePublishedSW();
}

void VideoPlayer::queueMpvVolume(int mpvVol) {
    mpvVol = std::max(0, std::min(100, mpvVol));
    m_pendingVolume.store(mpvVol, std::memory_order_release);
    kickPendingControls();
}

void VideoPlayer::kickPendingControls() {
    m_needRender.store(true, std::memory_order_release);
    // 禁止在主线程 flush：与即将 start 的渲染线程会撞 mpv。
    // stop() 后线程停着，pending 等下次 loadFile 拉起渲染线程再消费。
}

void VideoPlayer::reapplyAudioFilters() {
    // 在渲染线程上下文中调用（FILE_LOADED 事件处理器内）
    // mpv 加载新文件后音频滤镜链被重置，需要重新设置 pan + eq 滤镜
    if (!m_mpv) return;

    std::string af = buildAfFilterString();
    int ret = mpv_set_property_string(m_mpv, "af", af.c_str());
    pluginLog("[音频] FILE_LOADED 重新应用 af ret=%d filter=%s\n", ret, af.c_str());
}

std::string VideoPlayer::buildAfFilterString() {
    // 构建完整 af 滤镜链: pan(声道平衡) + firequalizer(均衡器) 组合
    // 该 mpv 版本只能用 set af 属性设置整个链，所以这里拼接完整字符串
    std::string filters;

    // pan 滤镜（声道平衡，balance≠0 时）
    if (std::abs(m_balance) >= 0.001f) {
        // balance: -1.0 = 全左, 0.0 = 居中(左右各满), +1.0 = 全右
        // 线性衰减模型: 平衡向一侧移动时衰减另一侧
        float leftGain = m_balance <= 0 ? 1.0f : (1.0f - m_balance);
        float rightGain = m_balance >= 0 ? 1.0f : (1.0f + m_balance);
        char buf[128];
        snprintf(buf, sizeof(buf),
                 "pan=stereo|c0=%.4f*c0|c1=%.4f*c1",
                 (double)leftGain, (double)rightGain);
        filters += buf;
    }

    // firequalizer 滤镜（均衡器，有非零增益时）
    if (m_eqActive && !m_lastEqGains.empty()) {
        if (!filters.empty()) filters += ",";
        filters += "firequalizer=gain_entry='" + m_lastEqGains + "'";
    }

    // 包装为 lavfi 图（空=清空滤镜链）
    if (filters.empty()) return "";
    return "lavfi=[" + filters + "]";
}

// ============================================================================
// VR立体模式 vf 滤镜链 — 正规VR播放方式还原单眼正常2D画面
//
// 原理(正规VR播放器管线, 同 VLC/mpv 手册 3D→2D 用法):
//   1. stereo3d 立体分离: sbsl(全宽左右分屏,左眼左半)/tbl(全高上下分屏,左眼上半)
//      → ml(mono left 单眼输出)。左右/上下眼画面内容几乎一致, 取左(上)眼为惯例。
//   2. 投影重映射: 由渲染端 GPU shader 完成(贴球面+透视相机; VR180 分发源
//      (每眼1:1)为 equirect180 等距柱状投影)。
//   3. 滤镜输出帧即正常2D画面, 帧尺寸=单眼尺寸 → 主体显示/截帧/壁纸全链路
//      自动正确(渲染端零改动)。
//
// 硬解兼容: 本项目 hwdec 全为 *-copy 模式(帧在系统内存), vf 软件滤镜链正常工作。
// 转义说明: gain_entry='...'/min(iw,ih) 引号内的逗号由 FFmpeg filtergraph 引号
// 规则保护(与 af firequalizer 同款, mpv lavfi 桥已验证)。
// ============================================================================
std::string VideoPlayer::buildVfFilterString() {
    // 架构(正规VR眼镜播放器管线): mpv 只做立体分离(stereo3d, 纯重排
    // 零畸变), 反畸变重映射与视角旋转在 fcc 渲染端 GPU shader 完成(贴球面+透视
    // 相机, renderer.cpp setVrViewParams)。CPU v360 remap 每次视角变化重算
    // (~30ms 卡帧)且投影参数与片源强耦合难匹配, 不采用。
    //   mode 1/3/5 = SBS(左右3D取左眼)  mode 2/4/6 = TB(上下3D取左/上眼)
    //   3/4=equirect180(VR180分发标准, 每眼1:1等距柱状)  5/6=equirect360(全景)
    //   — 投影模型由渲染端按模式选择
    switch (m_stereoMode) {
    case 1:
    case 3:
    case 5: return "lavfi=[stereo3d=sbsl:ml]";   // SBS → 左眼
    case 2:
    case 4:
    case 6: return "lavfi=[stereo3d=tbl:ml]";    // TB → 上眼
    default: return "";                          // 关闭
    }
}

void VideoPlayer::queueVfFilter(const std::string& filter) {
    {
        std::lock_guard<std::mutex> lk(m_eqMutex);
        m_pendingVfFilter = filter;
        m_vfPending = true;
    }
    kickPendingControls();
}

void VideoPlayer::setStereoMode(int mode) {
    if (m_isMidi) return;
    if (mode < 0) mode = 0;
    if (mode > 6) mode = 6;
    m_stereoMode = mode;
    // 模式切换时使滤镜输出尺寸缓存失效（新滤镜链重新上报 dwidth/dheight）
    m_vfOutW.store(0, std::memory_order_release);
    m_vfOutH.store(0, std::memory_order_release);
    // 重新构建 vf 滤镜链并排队应用（渲染线程安全, 与 af 同机制）
    queueVfFilter(buildVfFilterString());
    pluginLog("[视频] setStereoMode=%d vf=%s\n", mode,
              m_pendingVfFilter.c_str());
}

void VideoPlayer::reapplyVideoFilters() {
    // 在渲染线程上下文中调用（FILE_LOADED 事件处理器内）
    // mpv 加载新文件后视频滤镜链被重置（与 af 同理），需要重新设置 vf
    if (!m_mpv) return;

    // pending 优先: promote 后主线程可能刚 setStereoMode 排了新链,
    // FILE_LOADED 若晚到, 直接 reapply m_stereoMode 亦可 — 但若 pending
    // 尚未消费(渲染线程刚起), 让 flushPendingControls 消费最新值, 此处跳过
    // 避免旧状态先写一次再被 pending 覆盖(两次滤镜链重建, 视频管线抖动)。
    {
        std::lock_guard<std::mutex> lk(m_eqMutex);
        if (m_vfPending) {
            pluginLog("[视频] FILE_LOADED reapply vf: pending优先, 跳过\n");
            return;
        }
    }

    std::string vf = buildVfFilterString();
    int ret = mpv_set_property_string(m_mpv, "vf", vf.c_str());
    pluginLog("[视频] FILE_LOADED 重新应用 vf ret=%d mode=%d filter=%s\n",
              ret, m_stereoMode, vf.c_str());
}

void VideoPlayer::flushPendingControls() {
    if (!m_mpv) return;
    flushPendingDemuxer();
    if (m_pendingStop.exchange(false, std::memory_order_acq_rel)) {
        const char* cmd[] = {"stop", nullptr};
        mpv_command(m_mpv, cmd);
        m_fileLoaded = false;
        m_firstFrameReady = false;
        m_paused = true;
        m_volumeMutedForLoad = false;
        m_currentPath.clear();
        m_loadedPath.clear();
        m_loadReqPending.store(false, std::memory_order_release);  // (#2635)
        invalidatePublishedSW();
    }
    int vol = m_pendingVolume.exchange(-1, std::memory_order_acq_rel);
    if (vol >= 0) {
        char volStr[16];
        snprintf(volStr, sizeof(volStr), "%d", vol);
        mpv_set_property_string(m_mpv, "volume", volStr);
    }
    int pauseCmd = m_pendingPauseCmd.exchange(-1, std::memory_order_acq_rel);
    if (pauseCmd >= 0) {
        int flag = pauseCmd ? 1 : 0;
        mpv_set_property(m_mpv, "pause", MPV_FORMAT_FLAG, &flag);
    }
    int loopCmd = m_pendingLoop.exchange(-1, std::memory_order_acq_rel);
    if (loopCmd >= 0) {
        mpv_set_property_string(m_mpv, "loop-file", loopCmd ? "inf" : "no");
    }
    int spdMilli = m_pendingSpeedMilli.exchange(-1, std::memory_order_acq_rel);
    if (spdMilli >= 0) {
        char spdStr[16];
        snprintf(spdStr, sizeof(spdStr), "%.3f", spdMilli / 1000.0);
        mpv_set_property_string(m_mpv, "speed", spdStr);
    }
    int seekAbs = m_pendingSeekAbsMs.exchange(-1, std::memory_order_acq_rel);
    if (seekAbs >= 0) {
        char cmd[64];
        snprintf(cmd, sizeof(cmd), "%.3f", seekAbs / 1000.0);
        const char* seekCmd[] = {"seek", cmd, "absolute+exact", nullptr};
        mpv_command_async(m_mpv, 0, seekCmd);
    }
    if (m_hasPendingSeekRel.exchange(false, std::memory_order_acq_rel)) {
        int seekRel = m_pendingSeekRelMs.exchange(0, std::memory_order_acq_rel);
        char cmd[64];
        snprintf(cmd, sizeof(cmd), "%.3f", seekRel / 1000.0);
        const char* seekCmd[] = {"seek", cmd, "relative+exact", nullptr};
        mpv_command_async(m_mpv, 0, seekCmd);
    }
    // 音频滤镜链 (pan 声道平衡 + firequalizer 均衡器)
    // 注意：该 mpv 版本不支持 af-add/af-remove 命令，必须用 set af 属性
    // 设置整个滤镜链。pan 和 eq 组合在同一个 lavfi 图中（逗号分隔）。
    {
        std::string afFilter;
        bool hasPending = false;
        {
            std::lock_guard<std::mutex> lk(m_eqMutex);
            if (m_afPending) {
                afFilter = m_pendingAfFilter;
                m_afPending = false;
                m_pendingAfFilter.clear();
                hasPending = true;
            }
        }
        if (hasPending) {
            int ret = mpv_set_property_string(m_mpv, "af", afFilter.c_str());
            pluginLog("[音频] set af ret=%d filter=%s\n", ret, afFilter.c_str());
        }
    }
    // VR 立体视频滤镜链 (vf): 与 af 同模式 — 该 mpv 版本只支持 set vf
    // 属性设置整个滤镜链。空串=清空滤镜链（恢复原生播放）。
    {
        std::string vfFilter;
        bool hasPending = false;
        {
            std::lock_guard<std::mutex> lk(m_eqMutex);
            if (m_vfPending) {
                vfFilter = m_pendingVfFilter;
                m_vfPending = false;
                m_pendingVfFilter.clear();
                hasPending = true;
            }
        }
        if (hasPending) {
            int ret = mpv_set_property_string(m_mpv, "vf", vfFilter.c_str());
            pluginLog("[视频] set vf ret=%d mode=%d filter=%s\n",
                      ret, m_stereoMode, vfFilter.c_str());
        }
    }
}

void VideoPlayer::setVolume(int vol) {
    vol = std::max(0, std::min(100, vol));
    m_volume = vol;
    // MIDI 模式: 设置 MIDI 输出设备音量 (0-100)
    if (m_isMidi) {
        midiApplyVolume(m_volume);
        return;
    }
    if (m_volumeMutedForLoad) return;
    queueMpvVolume(m_outputMuted ? 0 : m_volume);
}

void VideoPlayer::applyVolumeNow(int vol) {
    vol = std::max(0, std::min(100, vol));
    m_volume = vol;
    m_volumeMutedForLoad = false;
    m_outputMuted = false;
    // MIDI 模式: 设置 MIDI 输出设备音量 (0-100)
    if (m_isMidi) {
        midiApplyVolume(m_volume);
        return;
    }
    queueMpvVolume(m_volume);
}

void VideoPlayer::setOutputMuted(bool muted) {
    m_outputMuted = muted;
    if (m_volumeMutedForLoad) return;
    queueMpvVolume(muted ? 0 : m_volume);
}

void VideoPlayer::seek(double seconds) {
    if (seconds < 0) seconds = 0;
    // MIDI 模式: 投递 seek 到工作线程（通过暂停+恢复实现）
    if (m_isMidi) {
        m_midiSeekOffset = seconds;
        midiPlayEventsFrom(seconds);
        m_position = seconds;
        return;
    }
    m_pendingSeekAbsMs.store((int)(seconds * 1000.0 + 0.5), std::memory_order_release);
    m_swEvalResetReq.store(true, std::memory_order_release); // #9708 seek重置SW发布率评估
    kickPendingControls();
}

void VideoPlayer::seekRelative(double delta) {
    // MIDI 模式: 相对跳转 = 当前位置 + delta
    if (m_isMidi) {
        double cur = position();
        m_midiSeekOffset = cur + delta;
        midiPlayEventsFrom(cur + delta);
        m_position = cur + delta;
        return;
    }
    m_pendingSeekRelMs.store((int)(delta * 1000.0 + (delta >= 0 ? 0.5 : -0.5)),
                             std::memory_order_release);
    m_hasPendingSeekRel.store(true, std::memory_order_release);
    m_swEvalResetReq.store(true, std::memory_order_release); // #9708 seek重置SW发布率评估
    kickPendingControls();
}

void VideoPlayer::setSpeed(double speed) {
    speed = std::max(0.1, std::min(10.0, speed));
    if (std::abs(speed - m_speed) < 0.01) return;
    m_speed = speed;
    // MIDI 模式: 速度调整（在播放线程中实时应用）
    if (m_isMidi) {
        // 速度通过工作线程的定时计算调整
        return;
    }
    m_pendingSpeedMilli.store((int)(speed * 1000.0 + 0.5), std::memory_order_release);
    kickPendingControls();
}

double VideoPlayer::position() const {
    if (m_isMidi) {
        // MIDI 模式: 暂停时返回冻结位置, 播放时从工作线程缓存读取
        if (m_midiPaused) return m_midiPausePos;
        double pos = midiQueryPos();
        // 诊断：每秒最多记录一次（避免刷屏）
        static thread_local double lastLoggedPos = -999;
        if (fabs(pos - lastLoggedPos) > 1.0) {
            pluginLog("[MIDI] position()=%.2f this=%p handle=%p\n", pos, this, m_midiOutHandle);
            lastLoggedPos = pos;
        }
        return pos;
    }
    return m_position;
}

void VideoPlayer::setLoop(bool loop) {
    m_loop = loop;
    // MIDI 模式: 记录循环标志 (pollMidiState 处理循环重播)
    if (m_isMidi) {
        m_midiLoop = loop;
        return;
    }
    m_pendingLoop.store(loop ? 1 : 0, std::memory_order_release);
    kickPendingControls();
}

void VideoPlayer::togglePause() { setPaused(!m_paused); }

void VideoPlayer::setPaused(bool paused) {
    m_paused = paused;
    // (#2608) 起播意图 — 渲染线程据此放弃"预热软解→硬解"切换(播放中重建
    // 解码器 = 零新帧冻结, 风主实测首帧后卡顿根因)
    if (!paused) {
        m_playIntent.store(true, std::memory_order_release);
        // (#2635) 预热软解槽起播: 起播前切回硬解+seek当前位置冲洗, 并把
        // unpause 扣留到 decoder 定型后的第一个新帧发布(渲染线程放行, 带
        // deadline 兜底) — 首帧出现即流畅播放, 消灭"首帧后隔几百 ms 才开
        // 始正式播"(mpv 播放中 hwdec 变更的 drain 重建停顿)。装载初值已定
        // 型的槽(非预热)不经此路径。
        // (#2665) wid嵌入模式跳过 — hwdec已恒d3d11va零拷贝, 运行时切换+冲洗
        // 会覆盖wid配置并扣留unpause(wid模式无"硬解首帧发布"事件=冻结到超时)。
        if (!m_widEmbed && m_warmupHwdecPending.load(std::memory_order_acquire) &&
            m_mpv && m_useDx11) {
            void* probeDev = nullptr;
            fccPluginGetDx11Device(&probeDev, nullptr);
            if (probeDev) {
            char* cs = mpv_get_property_string(m_mpv,
                                               "current-tracks/video/codec");
            const bool av1NoHw =
                cs && strcmp(cs, "av1") == 0 &&
                !vpAv1HwdecUsable((ID3D11Device*)probeDev);
            mpv_free(cs);
            bool expected = true;
            // (#3064) 中小帧(<8Mpx)起播保持软解，与渲染线程 #2608 策略统一:
            // 此处切 hwdec=auto-copy + seek 冲洗会让 mpv 重建解码器(实测首帧前
            // 682ms / 二次装载 443ms 零新帧)，用户看到「卡在首帧数百 ms 才开播」。
            // 1080p60 软解实测满帧率，重建纯属无谓代价；大帧(≥8Mpx)软解跟不上
            // 帧率才切硬解(一次重建换流畅)。换文件时前置切回硬解(既有规则)。
            // m_frameW/H 由 video-params/width 事件维护，起播可能早于事件 →
            // 同步查 mpv；仍未知则不切不扣(立即起播)，交渲染线程按真实尺寸裁定。
            long long px = (long long)m_frameW * m_frameH;
            if (px <= 0) {
                int64_t pw = 0, ph = 0;
                if (mpv_get_property(m_mpv, "video-params/w", MPV_FORMAT_INT64, &pw) >= 0 &&
                    mpv_get_property(m_mpv, "video-params/h", MPV_FORMAT_INT64, &ph) >= 0)
                    px = (long long)pw * ph;
                if (px <= 0) {
                    char* sw = mpv_get_property_string(m_mpv, "current-tracks/video/w");
                    char* sh = mpv_get_property_string(m_mpv, "current-tracks/video/h");
                    if (sw && sh) px = (long long)atoll(sw) * atoll(sh);
                    mpv_free(sw);
                    mpv_free(sh);
                }
            }
            if (av1NoHw || px < 8000000LL) {
                if (m_warmupHwdecPending.compare_exchange_strong(expected,
                                                                 false)) {
                    m_hwdecWarmupSoft.store(false,
                                            std::memory_order_release);
                    m_hwdecSwitchArmMs.store(0, std::memory_order_relaxed);
                    videoGpuLog("[视频] #3064 起播保持软解免解码器重建(%s, "
                                "%lldpx): 立即起播, 换文件时前置切回硬解\n",
                                av1NoHw ? "AV1无硬解能力" : "中小帧", px);
                }
            } else if (px <= 0) {
                videoGpuLog("[视频] #3064 起播尺寸未知: 本处不切硬解, "
                            "交渲染线程#2608按真实尺寸裁定(立即起播不扣留)\n");
            } else if (m_warmupHwdecPending.compare_exchange_strong(expected,
                                                                    false)) {
                m_hwdecSwitchArmMs.store(0, std::memory_order_relaxed);
                m_hwdecWarmupSoft.store(false, std::memory_order_release);
                m_hwdecSwitchTickMs.store(GetTickCount(),
                                          std::memory_order_relaxed);
                m_warmupSeek0DeadlineMs.store(0, std::memory_order_relaxed);
                vpApplyHwdec(m_mpv, vpHwdecCopyMode());
                double pos = -1.0;
                char* posS = mpv_get_property_string(m_mpv, "time-pos");
                if (posS) { pos = atof(posS); mpv_free(posS); }
                char posStr[32];
                snprintf(posStr, sizeof(posStr), "%.3f",
                         pos > 0.0 ? pos : 0.0);
                const char* seekFlush[] = {"seek", posStr,
                                           "absolute+exact", nullptr};
                mpv_command_async(m_mpv, 0, seekFlush);
                m_holdUnpauseTillFirstFrame.store(true,
                                                  std::memory_order_release);
                m_holdUnpauseDeadlineMs.store(GetTickCount() + 2000,
                                              std::memory_order_relaxed);
                videoGpuLog("[视频] #2635 起播前切回硬解(%s)+seek %s 冲洗, "
                            "unpause 扣留至硬解首帧\n",
                            vpHwdecCopyMode(), posStr);
            }
            }
        }
    }
    // (#2431) 外部暂停意图递增 — 补发(hotReload) loadFile 据此检测
    // 受理~补发窗口内的外部介入(见 loadFile 段注释)
    m_pauseReqSeq.fetch_add(1, std::memory_order_release);
    // MIDI 模式: 通过播放线程控制暂停/恢复
    if (m_isMidi) {
        if (paused) {
            m_midiPauseReq.store(true);
            m_midiPaused = true;
        } else {
            m_midiPauseReq.store(false);
            m_midiPaused = false;
            m_midiCv.notify_one();
        }
        return;
    }
    // 清除 pending：预读槽 loadFile(paused=true) 后若已晋升并 setPaused(false)，
    // 迟到的 FILE_LOADED 不得再按 pendingPause 把画面冻住。
    m_pendingPause = paused;
    // (#2635) unpause 扣留中: 保持 pause pending 不 flush, 等渲染线程发布
    // decoder 定型后的首帧再放行(见渲染线程发布点)
    if (!paused && m_holdUnpauseTillFirstFrame.load(std::memory_order_acquire))
        return;
    m_pendingPauseCmd.store(paused ? 1 : 0, std::memory_order_release);
    kickPendingControls();
}

void VideoPlayer::stop() {
    // MIDI 模式: 关闭 midiOut 设备
    if (m_isMidi) {
        midiCloseDevice();
        m_isMidi = false;
        m_fileLoaded = false;
        m_firstFrameReady = false;
        m_eofReached = false;
        m_duration = 0;
        m_position = 0;
        m_paused = true;
        m_currentPath.clear();
        m_loadedPath.clear();
        return;
    }
    // 渲染线程持有 mpv 时，主线程/预读/插件线程直接 mpv_command 会崩。
    // 停渲染线程后独占 stop，且故意不拉起：删除后同帧面板还会 setLoop，
    // 若此时空转渲染线程已在跑，主线程再写 mpv 必崩。下次 loadFile 再拉起。
    // 先卸 IMM：stop/ao 拆解时设备回调与主线程写 mpv 叠在一起易崩
    stopAudioDeviceWatch();
    std::lock_guard<std::mutex> gate(m_mpvGate);
    stopRenderThread();
    // (#2665) wid窗随停止挪屏外(切图片/清列表等; 不处理则黑窗残留)。绝不可hide:
    // vid是主窗owner, owner隐藏会连带隐藏主窗(风主"切换卡死"实锤)
    if (m_widEmbed) {
        HWND wh = vpWidVideoHwnd();
        if (wh && IsWindow(wh) && IsWindowVisible(wh)) {
            WidSyncCmd c;   // #3423: 投递vid线程执行(零跨线SendMessage)
            c.op = 1;
            vpWidPostCmd(c);
        }
    }
#ifdef _WIN32
    // 冻结防护: 同 loadFile —— 线程已停不得残留完整 interop（NV 设备
    // 悬挂会让其它槽的 upgradeNv 长等）。stop 多发主线程/工作线程（evict/
    // release_path），此处同步降级即刻释放设备；lite 时 no-op。
    if (m_gpu && !m_gpu->lite())
        m_gpu->downgrade();
#endif
    m_aoReloadPending = false;
    m_aoReloadAllowHealthy = false;
    m_aoNeedsRecovery = false;
    m_aoReloadDueMs = 0;
    m_audioDeviceDirty.store(false, std::memory_order_relaxed);
    if (m_mpv) {
        // 排空渲染线程留下的事件，再 pause/stop，减少 libmpv 内部竞态
        for (;;) {
            mpv_event* ev = mpv_wait_event(m_mpv, 0);
            if (!ev || ev->event_id == MPV_EVENT_NONE) break;
        }
        int pause = 1;
        mpv_set_property(m_mpv, "pause", MPV_FORMAT_FLAG, &pause);
        mpv_set_property_string(m_mpv, "volume", "0");
        const char* cmd[] = {"stop", nullptr};
        mpv_command(m_mpv, cmd);
        for (;;) {
            mpv_event* ev = mpv_wait_event(m_mpv, 0);
            if (!ev || ev->event_id == MPV_EVENT_NONE) break;
        }
    }
    m_fileLoaded = false;
    m_firstFrameReady = false;
    m_videoReconfigured = false;
    m_sawFirstReconfigAfterLoad.store(false, std::memory_order_release);
    m_eofReached = false;
    m_duration = 0;
    m_position = 0;
    m_frameW = 0;
    m_frameH = 0;
    m_paused = true;
    m_volumeMutedForLoad = false;
    m_outputMuted = false;
    m_loadReqPending.store(false, std::memory_order_release);  // (#2635) 停止即无装载在途
    m_pendingVolume.store(-1, std::memory_order_relaxed);
    m_pendingPauseCmd.store(-1, std::memory_order_relaxed);
    m_pendingStop.store(false, std::memory_order_relaxed);
    m_pendingLoop.store(-1, std::memory_order_relaxed);
    m_pendingSpeedMilli.store(-1, std::memory_order_relaxed);
    m_pendingSeekAbsMs.store(-1, std::memory_order_relaxed);
    m_hasPendingSeekRel.store(false, std::memory_order_relaxed);
    m_pendingDemuxPlayback.store(-1, std::memory_order_relaxed);
    m_currentPath.clear();
    m_loadedPath.clear();
    invalidatePublishedSW();
}

// ---- Track list ----
int VideoPlayer::getSid() {
    if (!m_mpv) return 0;
    // 渲染线程持有 mpv 时禁止 get_property
    if (m_renderThreadRunning.load(std::memory_order_acquire)) return 0;
    std::unique_lock<std::mutex> gate(m_mpvGate, std::try_to_lock);
    if (!gate.owns_lock() || m_renderThreadRunning.load(std::memory_order_relaxed)) return 0;
    int64_t val = 0;
    if (mpv_get_property(m_mpv, "sid", MPV_FORMAT_INT64, &val) < 0) return 0;
    return (int)val;
}

void VideoPlayer::setAid(int id) {
    if (!m_mpv) return;
    if (m_renderThreadRunning.load(std::memory_order_acquire)) return;
    std::unique_lock<std::mutex> gate(m_mpvGate, std::try_to_lock);
    if (!gate.owns_lock() || m_renderThreadRunning.load(std::memory_order_relaxed)) return;
    if (id <= 0) mpv_set_property_string(m_mpv, "aid", "no");
    else { char buf[16]; snprintf(buf, sizeof(buf), "%d", id); mpv_set_property_string(m_mpv, "aid", buf); }
}

void VideoPlayer::setSid(int id) {
    if (!m_mpv) return;
    if (m_renderThreadRunning.load(std::memory_order_acquire)) return;
    std::unique_lock<std::mutex> gate(m_mpvGate, std::try_to_lock);
    if (!gate.owns_lock() || m_renderThreadRunning.load(std::memory_order_relaxed)) return;
    if (id <= 0) mpv_set_property_string(m_mpv, "sid", "no");
    else { char buf[16]; snprintf(buf, sizeof(buf), "%d", id); mpv_set_property_string(m_mpv, "sid", buf); }
}

int VideoPlayer::getAid() {
    if (!m_mpv) return 0;
    if (m_renderThreadRunning.load(std::memory_order_acquire)) return 0;
    std::unique_lock<std::mutex> gate(m_mpvGate, std::try_to_lock);
    if (!gate.owns_lock() || m_renderThreadRunning.load(std::memory_order_relaxed)) return 0;
    int64_t val = 0;
    if (mpv_get_property(m_mpv, "aid", MPV_FORMAT_INT64, &val) < 0) return 0;
    return (int)val;
}

int VideoPlayer::trackCount() {
    if (!m_mpv) return 0;
    if (m_renderThreadRunning.load(std::memory_order_acquire)) return 0;
    std::unique_lock<std::mutex> gate(m_mpvGate, std::try_to_lock);
    if (!gate.owns_lock() || m_renderThreadRunning.load(std::memory_order_relaxed)) return 0;
    int64_t cnt = 0;
    if (mpv_get_property(m_mpv, "track-list/count", MPV_FORMAT_INT64, &cnt) < 0) return 0;
    return (int)cnt;
}

bool VideoPlayer::trackInfo(int idx, char* type, int type_sz, int* id,
                            char* title, int title_sz, char* lang, int lang_sz, bool* selected) {
    if (!m_mpv || !type || !selected) return false;
    if (m_renderThreadRunning.load(std::memory_order_acquire)) return false;
    std::unique_lock<std::mutex> gate(m_mpvGate, std::try_to_lock);
    if (!gate.owns_lock() || m_renderThreadRunning.load(std::memory_order_relaxed)) return false;
    char prop[64];
    // type
    snprintf(prop, sizeof(prop), "track-list/%d/type", idx);
    char* tv = mpv_get_property_string(m_mpv, prop);
    if (tv) { snprintf(type, type_sz, "%s", tv); mpv_free(tv); }
    else type[0] = 0;
    // id
    snprintf(prop, sizeof(prop), "track-list/%d/id", idx);
    int64_t trackId = 0;
    mpv_get_property(m_mpv, prop, MPV_FORMAT_INT64, &trackId);
    if (id) *id = (int)trackId;
    // title
    snprintf(prop, sizeof(prop), "track-list/%d/title", idx);
    char* tval = mpv_get_property_string(m_mpv, prop);
    if (tval) { snprintf(title, title_sz, "%s", tval); mpv_free(tval); }
    else if (title && title_sz > 0) title[0] = 0;
    // lang
    snprintf(prop, sizeof(prop), "track-list/%d/lang", idx);
    char* lval = mpv_get_property_string(m_mpv, prop);
    if (lval) { snprintf(lang, lang_sz, "%s", lval); mpv_free(lval); }
    else if (lang && lang_sz > 0) lang[0] = 0;
    // selected
    snprintf(prop, sizeof(prop), "track-list/%d/selected", idx);
    int selFlag = 0;
    mpv_get_property(m_mpv, prop, MPV_FORMAT_FLAG, &selFlag);
    *selected = selFlag != 0;
    return true;
}

void VideoPlayer::setVideoEnabled(bool enabled) {
    if (m_videoEnabled == enabled) return;
    m_videoEnabled = enabled;
    if (!m_mpv) return;
    if (m_renderThreadRunning.load(std::memory_order_acquire)) return;
    std::unique_lock<std::mutex> gate(m_mpvGate, std::try_to_lock);
    if (!gate.owns_lock() || m_renderThreadRunning.load(std::memory_order_relaxed)) return;
    // vid=no: 停解码器；audio-display=no: 禁止 mpv 把内嵌封面当视频轨再拉起
    if (enabled) {
        mpv_set_property_string(m_mpv, "audio-display", "cover");
        mpv_set_property_string(m_mpv, "vid", "auto");
    } else {
        mpv_set_property_string(m_mpv, "vid", "no");
        mpv_set_property_string(m_mpv, "audio-display", "no");
        m_asyncRenderW.store(0, std::memory_order_relaxed);
        m_asyncRenderH.store(0, std::memory_order_relaxed);
    }
    LOGD("[视频] setVideoEnabled(%d)\n", (int)enabled);
}

// ── 声道 ──
int VideoPlayer::getAudioChannels() {
    if (!m_mpv) return 2;
    if (m_renderThreadRunning.load(std::memory_order_acquire)) return 2;
    std::unique_lock<std::mutex> gate(m_mpvGate, std::try_to_lock);
    if (!gate.owns_lock() || m_renderThreadRunning.load(std::memory_order_relaxed)) return 2;
    int64_t ch = 2;
    if (mpv_get_property(m_mpv, "audio-params/channel-count", MPV_FORMAT_INT64, &ch) >= 0)
        return (int)ch;
    return 2;
}

void VideoPlayer::setAudioChannels(const char* mode) {
    if (!m_mpv || !mode) return;
    if (m_renderThreadRunning.load(std::memory_order_acquire)) return;
    std::unique_lock<std::mutex> gate(m_mpvGate, std::try_to_lock);
    if (!gate.owns_lock() || m_renderThreadRunning.load(std::memory_order_relaxed)) return;
    mpv_set_property_string(m_mpv, "audio-channels", mode);
}

std::string VideoPlayer::getAudioChannelMode() {
    if (!m_mpv) return "stereo";
    if (m_renderThreadRunning.load(std::memory_order_acquire)) return "stereo";
    std::unique_lock<std::mutex> gate(m_mpvGate, std::try_to_lock);
    if (!gate.owns_lock() || m_renderThreadRunning.load(std::memory_order_relaxed)) return "stereo";
    char* s = mpv_get_property_string(m_mpv, "audio-channels");
    if (!s) return "stereo";
    std::string r(s);
    mpv_free(s);
    return r;
}

void VideoPlayer::setAudioBalance(float balance) {
    if (m_isMidi) return; // MIDI 模式不支持 balance
    m_balance = std::max(-1.0f, std::min(1.0f, balance));
    // 重新构建滤镜链并排队应用
    queueAfFilter(buildAfFilterString());
}

float VideoPlayer::getAudioBalance() {
    return m_balance;
}

void VideoPlayer::queueAfFilter(const std::string& filter) {
    {
        std::lock_guard<std::mutex> lk(m_eqMutex);
        m_pendingAfFilter = filter;
        m_afPending = true;
    }
    kickPendingControls();
}

void VideoPlayer::setEqualizer(const float* freqs, const float* gains, int count) {
    if (m_isMidi) return;

    // 检查是否全零（无需滤镜）
    bool allZero = true;
    if (count > 0 && freqs && gains) {
        for (int i = 0; i < count && i < 16; i++) {
            if (std::abs(gains[i]) > 0.01f) { allZero = false; break; }
        }
    }

    if (allZero || count <= 0 || !freqs || !gains) {
        // 清除滤镜
        m_eqActive = false;
        m_lastEqGains.clear();
    } else {
        // 构建 firequalizer gain_entry 参数
        std::string entries;
        for (int i = 0; i < count && i < 16; i++) {
            if (i > 0) entries += ";";
            char buf[64];
            snprintf(buf, sizeof(buf), "entry(%.1f,%.1f)", (double)freqs[i], (double)gains[i]);
            entries += buf;
        }
        m_eqActive = true;
        m_lastEqGains = entries;
    }
    // 重新构建滤镜链并排队应用
    queueAfFilter(buildAfFilterString());
}

std::string VideoPlayer::getLyricsMetadata() {
    if (!m_mpv) return "";
    if (m_renderThreadRunning.load(std::memory_order_acquire)) return "";
    std::unique_lock<std::mutex> gate(m_mpvGate, std::try_to_lock);
    if (!gate.owns_lock() || m_renderThreadRunning.load(std::memory_order_relaxed)) return "";
    std::string result;

    mpv_node node;
    if (mpv_get_property(m_mpv, "metadata", MPV_FORMAT_NODE, &node) >= 0) {
        if (node.format == MPV_FORMAT_NODE_MAP && node.u.list) {
            for (int i = 0; i < node.u.list->num; i++) {
                const char* key = node.u.list->keys[i];
                if (!key) continue;
                std::string upperKey;
                for (const char* p = key; *p; p++)
                    upperKey.push_back((char)toupper((unsigned char)*p));
                if (upperKey.find("LYRIC") != std::string::npos) {
                    mpv_node& val = node.u.list->values[i];
                    if (val.format == MPV_FORMAT_STRING && val.u.string && val.u.string[0]) {
                        result = val.u.string;
                        break;
                    }
                }
            }
        }
        mpv_free_node_contents(&node);
    }

    if (result.empty()) {
        static const char* lyricKeys[] = {
            "metadata/by-key/LYRICS",
            "metadata/by-key/Lyrics",
            "metadata/by-key/lyrics",
            "metadata/by-key/UNSYNCED LYRICS",
            "metadata/by-key/UNSYNCEDLYRICS",
            "metadata/by-key/lyrics-XXX"
        };
        for (auto& keyPath : lyricKeys) {
            char* val = mpv_get_property_string(m_mpv, keyPath);
            if (val && val[0]) {
                result = val;
                mpv_free(val);
                break;
            }
            if (val) mpv_free(val);
        }
    }

    return result;
}

double VideoPlayer::probeDuration(const std::string& path) {
    if (path.empty()) return -1.0;

    mpv_handle* mpv = mpv_create();
    if (!mpv) return -1.0;

    // Independent metadata-only instance — never shares state with playback players.
    mpv_set_option_string(mpv, "vo", "null");
    mpv_set_option_string(mpv, "ao", "null");
    mpv_set_option_string(mpv, "pause", "yes");
    mpv_set_option_string(mpv, "idle", "yes");
    mpv_set_option_string(mpv, "terminal", "no");
    mpv_set_option_string(mpv, "osc", "no");
    mpv_set_option_string(mpv, "osd-bar", "no");
    mpv_set_option_string(mpv, "config", "no");
    mpv_set_option_string(mpv, "load-scripts", "no");
    mpv_set_option_string(mpv, "keep-open", "yes");
    mpv_set_option_string(mpv, "loop-file", "no");
    mpv_set_option_string(mpv, "msg-level", "all=no");
    mpv_set_option_string(mpv, "cache", "no");
    mpv_set_option_string(mpv, "demuxer-readahead-secs", "0");

    if (mpv_initialize(mpv) < 0) {
        mpv_destroy(mpv);
        return -1.0;
    }

    const char* cmd[] = { "loadfile", path.c_str(), "replace", nullptr };
    if (mpv_command(mpv, cmd) < 0) {
        mpv_terminate_destroy(mpv);
        return -1.0;
    }

    double duration = -1.0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < deadline) {
        mpv_event* event = mpv_wait_event(mpv, 0.1);
        if (event->event_id == MPV_EVENT_FILE_LOADED) {
            mpv_get_property(mpv, "duration", MPV_FORMAT_DOUBLE, &duration);
            // Duration can arrive a tick after FILE_LOADED on some demuxers.
            for (int i = 0; i < 20 && !(duration > 0.0); ++i) {
                mpv_wait_event(mpv, 0.05);
                mpv_get_property(mpv, "duration", MPV_FORMAT_DOUBLE, &duration);
            }
            break;
        }
        if (event->event_id == MPV_EVENT_END_FILE) {
            mpv_get_property(mpv, "duration", MPV_FORMAT_DOUBLE, &duration);
            break;
        }
        if (event->event_id == MPV_EVENT_SHUTDOWN)
            break;
    }

    mpv_terminate_destroy(mpv);
    if (duration > 0.0 && std::isfinite(duration))
        return duration;
    return -1.0;
}

// ============================================================================
// ThumbExtractor — thread-local reusable mpv instance for thumbnail extraction.
// Eliminates the 300-2000ms mpv_create/initialize/destroy overhead per frame.
// Each worker thread gets its own instance via thread_local; the mpv handle
// and SW render context are reused across extractions, only loadfile changes.
// ============================================================================
class ThumbExtractor {
    mpv_handle* m_mpv = nullptr;
    mpv_render_context* m_ctx = nullptr;
    std::string m_loadedPath;  // currently loaded file (to skip reload)

    bool init() {
        if (m_mpv) return true;
        m_mpv = mpv_create();
        if (!m_mpv) return false;
        mpv_set_option_string(m_mpv, "vo", "libmpv");
        mpv_set_option_string(m_mpv, "ao", "null");
        mpv_set_option_string(m_mpv, "aid", "no");
        mpv_set_option_string(m_mpv, "sid", "no");
        mpv_set_option_string(m_mpv, "pause", "yes");
        mpv_set_option_string(m_mpv, "idle", "yes");
        mpv_set_option_string(m_mpv, "terminal", "no");
        mpv_set_option_string(m_mpv, "osc", "no");
        mpv_set_option_string(m_mpv, "osd-bar", "no");
        mpv_set_option_string(m_mpv, "config", "no");
        mpv_set_option_string(m_mpv, "load-scripts", "no");
        mpv_set_option_string(m_mpv, "keep-open", "yes");
        mpv_set_option_string(m_mpv, "loop-file", "no");
        mpv_set_option_string(m_mpv, "msg-level", "all=no");
        mpv_set_option_string(m_mpv, "hwdec", "no");  // SW decode — avoids DXVA contention with player
        mpv_set_option_string(m_mpv, "cache", "yes");
        // 预算需覆盖 seek 落点附近整个 GOP — 原 1MiB/readahead0/back0 只够短 GOP
        // 小文件; 长 GOP 高码率(如 46Mbps HEVC, GOP≈2-12MB)在 phase2 seek 内
        // 无法喂饱解码器 → 渲染缓冲保持空白 → 黑首帧视频永远无缩略图(#2438)
        mpv_set_option_string(m_mpv, "demuxer-readahead-secs", "0.5");
        mpv_set_option_string(m_mpv, "demuxer-max-bytes", "8MiB");
        mpv_set_option_string(m_mpv, "demuxer-max-back-bytes", "4MiB");
        mpv_set_option_string(m_mpv, "vd-lavc-threads", "3");
        mpv_set_option_string(m_mpv, "vid", "1");
        mpv_set_option_string(m_mpv, "screenshot-format", "rgba");
        mpv_set_option_string(m_mpv, "screenshot-vaapi", "no");
    vpDisableZimgForSwRender(m_mpv);
        if (mpv_initialize(m_mpv) < 0) {
            mpv_destroy(m_mpv); m_mpv = nullptr;
            return false;
        }
        mpv_render_param params[] = {
            {MPV_RENDER_PARAM_API_TYPE, (void*)MPV_RENDER_API_TYPE_SW},
            {MPV_RENDER_PARAM_INVALID, nullptr}
        };
        if (mpv_render_context_create(&m_ctx, m_mpv, params) < 0 || !m_ctx) {
            mpv_terminate_destroy(m_mpv); m_mpv = nullptr; m_ctx = nullptr;
            return false;
        }
        return true;
    }

    void destroy() {
        if (m_ctx) { mpv_render_context_free(m_ctx); m_ctx = nullptr; }
        if (m_mpv) { mpv_terminate_destroy(m_mpv); m_mpv = nullptr; }
        m_loadedPath.clear();
    }

public:
    ThumbExtractor() = default;
    ~ThumbExtractor() { destroy(); }
    // Non-copyable
    ThumbExtractor(const ThumbExtractor&) = delete;
    ThumbExtractor& operator=(const ThumbExtractor&) = delete;

    // If the mpv instance is in a bad state, reset it so the next call re-inits.
    void reset() { destroy(); }

    // Helper: check if RGBA buffer is mostly black or mostly white (>66%)
    // Returns true if the frame is a solid/near-solid black or white frame.
    static bool isMostlyBlank(const std::vector<uint8_t>& rgba) {
        int sampled = 0, blackCount = 0, whiteCount = 0;
        const size_t step = 4;  // sample every 4th pixel
        for (size_t i = 0; i + 2 < rgba.size(); i += 4 * step) {
            int r = rgba[i], g = rgba[i + 1], b = rgba[i + 2];
            int lum = (r * 299 + g * 587 + b * 114) / 1000;
            sampled++;
            if (lum <= 16) blackCount++;         // near-black
            else if (lum >= 232) whiteCount++;   // near-white
        }
        if (sampled == 0) return true;
        int blackPct = blackCount * 100 / sampled;
        int whitePct = whiteCount * 100 / sampled;
        return (blackPct > 66 || whitePct > 66);
    }

    // Helper: render one frame to outRgba
    bool renderFrame(int tw, int th, std::vector<uint8_t>& outRgba, int timeoutMs) {
        outRgba.assign((size_t)tw * th * 4, 0);
        int dsize[2] = {tw, th};
        size_t dstride = (size_t)tw * 4;
        mpv_render_param drp[] = {
            {MPV_RENDER_PARAM_SW_SIZE, dsize},
            {MPV_RENDER_PARAM_SW_FORMAT, (void*)"rgba"},
            {MPV_RENDER_PARAM_SW_STRIDE, &dstride},
            {MPV_RENDER_PARAM_SW_POINTER, outRgba.data()},
            {MPV_RENDER_PARAM_INVALID, nullptr}
        };
        const auto deadline = std::chrono::steady_clock::now() +
                              std::chrono::milliseconds(timeoutMs);
        while (std::chrono::steady_clock::now() < deadline) {
            uint64_t flags = mpv_render_context_update(m_ctx);
            if (flags & MPV_RENDER_UPDATE_FRAME) {
                // 渲染返回值必须检查 — 失败时缓冲保持全零(黑), 不能谎报成功
                int rr = mpv_render_context_render(m_ctx, drp);
                if (rr < 0) {
                    pluginLog("[thumbx] render ret=%d (retry)\n", rr);
                    mpv_wait_event(m_mpv, 0.01);
                    continue;
                }
                mpv_render_context_report_swap(m_ctx);
                return true;
            }
            mpv_event* ev = mpv_wait_event(m_mpv, 0.01);
            if (ev->event_id == MPV_EVENT_SHUTDOWN) break;
        }
        return false;
    }

    // seek+轮询非黑帧: seekArgs=mpv seek 命令(keyframes 落点=最近关键帧 /
    // exact 强制解码推进到目标帧). 拿到非黑帧返回 true (#2438)
    bool seekSample(const char** seekArgs, double seekTarget, int tw, int th,
                    std::vector<uint8_t>& outRgba, int scale) {
        mpv_command(m_mpv, seekArgs);

        // Wait for seek (预算按 tScale 分档)
        bool seekOk = false;
        {
            const auto deadline = std::chrono::steady_clock::now() +
                                  std::chrono::milliseconds(1500 * scale);
            while (std::chrono::steady_clock::now() < deadline) {
                mpv_render_context_update(m_ctx);
                double tp = -1.0;
                if (mpv_get_property(m_mpv, "time-pos", MPV_FORMAT_DOUBLE, &tp) >= 0 &&
                    fabs(tp - seekTarget) < 2.0) {
                    seekOk = true;
                    break;
                }
                mpv_event* ev = mpv_wait_event(m_mpv, 0.02);
                if (ev->event_id == MPV_EVENT_SHUTDOWN) break;
            }
        }
        pluginLog("[thumbx] seek %.3f mode=%s ok=%d\n", seekTarget, seekArgs[2], (int)seekOk);

        // 预算内轮询新帧直到拿到非黑帧
        bool r = false, blank = true;
        {
            const auto deadline = std::chrono::steady_clock::now() +
                                  std::chrono::milliseconds(1500 * scale);
            for (;;) {
                long long remain = std::chrono::duration_cast<std::chrono::milliseconds>(
                                       deadline - std::chrono::steady_clock::now()).count();
                if (remain <= 0) break;
                int slice = (int)std::min<long long>(remain, 300);
                if (!renderFrame(tw, th, outRgba, slice)) break;  // 不再有新帧
                r = true;
                blank = isMostlyBlank(outRgba);
                if (!blank) break;
            }
        }
        pluginLog("[thumbx] phase2 mode=%s render=%d blank=%d\n", seekArgs[2], (int)r, (int)blank);
        return r && !blank;
    }

    bool extract(const std::string& path, int maxDim,
                 std::vector<uint8_t>& outRgba,
                 int& outW, int& outH, int& outOrigW, int& outOrigH,
                 double seekTime = -1.0) {
        outW = outH = outOrigW = outOrigH = 0;
        outRgba.clear();
        if (path.empty() || maxDim <= 0) return false;
        if (!init()) {
            pluginLog("[thumbx] init失败 (mpv_create/initialize/render_ctx)\n");
            return false;
        }

        // 超时预算按文件大小分档 — 大文件 seek 后需要回灌数据+前向解码整段 GOP;
        // 小文件保持原快响应预算 (filmstrip 延迟不变) (#2438)
        int tScale = 1;
        {
            wchar_t wp[1024];
            if (MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, wp,
                                    (int)(sizeof(wp) / sizeof(wp[0]))) > 1) {
                WIN32_FILE_ATTRIBUTE_DATA fa = {};
                if (GetFileAttributesExW(wp, GetFileExInfoStandard, &fa)) {
                    unsigned long long mb =
                        ((((unsigned long long)fa.nFileSizeHigh) << 32) |
                         fa.nFileSizeLow) >> 20;
                    if (mb >= 512) tScale = 4;
                    else if (mb >= 128) tScale = 2;
                }
            }
        }

        // Load file (always reload — different path each time)
        const char* cmd[] = {"loadfile", path.c_str(), "replace", nullptr};
        if (mpv_command(m_mpv, cmd) < 0) {
            pluginLog("[thumbx] loadfile命令失败: %s\n", path.c_str());
            return false;
        }
        m_loadedPath = path;

        // Wait for FILE_LOADED + dimensions (aggressive 2s timeout)
        int64_t fw = 0, fh = 0;
        double duration = 0.0;
        bool fileLoaded = false;
        {
            const auto deadline = std::chrono::steady_clock::now() +
                                  std::chrono::milliseconds(1500 * tScale);
            while (std::chrono::steady_clock::now() < deadline) {
                mpv_event* ev = mpv_wait_event(m_mpv, 0.02);
                if (ev->event_id == MPV_EVENT_SHUTDOWN) break;
                if (ev->event_id == MPV_EVENT_END_FILE) {
                    if (!fileLoaded) {
                        mpv_get_property(m_mpv, "duration", MPV_FORMAT_DOUBLE, &duration);
                        continue;
                    }
                }
                if (ev->event_id == MPV_EVENT_FILE_LOADED) {
                    fileLoaded = true;
                    mpv_get_property(m_mpv, "duration", MPV_FORMAT_DOUBLE, &duration);
                }
                if (fw <= 0 || fh <= 0) {
                    mpv_get_property(m_mpv, "width", MPV_FORMAT_INT64, &fw);
                    mpv_get_property(m_mpv, "height", MPV_FORMAT_INT64, &fh);
                }
                if (fileLoaded && fw > 0 && fh > 0) break;
            }
        }
        if (!fileLoaded || fw <= 0 || fh <= 0) {
            pluginLog("[thumbx] load失败: loaded=%d %dx%d (%s)\n",
                      (int)fileLoaded, (int)fw, (int)fh, path.c_str());
            return false;
        }
        outOrigW = (int)fw;
        outOrigH = (int)fh;
        pluginLog("[thumbx] loaded %dx%d dur=%.3f (%s)\n", (int)fw, (int)fh,
                  duration, path.c_str());

        // Thumbnail render size
        int tw = (int)fw, th = (int)fh;
        if (tw > maxDim || th > maxDim) {
            const double s = std::min((double)maxDim / tw, (double)maxDim / th);
            tw = std::max(1, (int)(tw * s + 0.5));
            th = std::max(1, (int)(th * s + 0.5));
        }

        // Phase 1: Try first frame (fast — no seek needed, mpv loads paused at frame 0)
        bool p1r = renderFrame(tw, th, outRgba, 500);
        bool p1blank = p1r ? isMostlyBlank(outRgba) : false;
        pluginLog("[thumbx] phase1 render=%d blank=%d\n", (int)p1r, (int)p1blank);
        if (p1r && !p1blank) {
            outW = tw; outH = th;
            return true;
        }

        // Phase 2: First frame black/white → seek to middle.
        // If seekTime explicitly specified, use it; otherwise middle of video
        double seekTarget;
        if (seekTime >= 0.0) seekTarget = seekTime;
        else if (duration > 0.0) seekTarget = duration * 0.5;
        else seekTarget = 3.0;

        char seekStr[32];
        snprintf(seekStr, sizeof(seekStr), "%.3f", seekTarget);

        // 双模式采样 (#2438) — keyframes 落点=最近关键帧(其本身即内容帧时最快);
        // 若拿到的是黑/旧帧(长 GOP, 目标非关键帧), 再用 exact 强制解码推进到目标帧
        const char* seekArgsKF[] = {"seek", seekStr, "absolute+keyframes", nullptr};
        if (seekSample(seekArgsKF, seekTarget, tw, th, outRgba, tScale)) {
            outW = tw; outH = th;
            return true;
        }
        const char* seekArgsEX[] = {"seek", seekStr, "absolute+exact", nullptr};
        if (seekSample(seekArgsEX, seekTarget, tw, th, outRgba, tScale)) {
            outW = tw; outH = th;
            return true;
        }

        return false;
    }
};

// Thread-local extractor pool: each worker thread reuses its own mpv instance
static thread_local std::unique_ptr<ThumbExtractor> tl_thumbExtractor;

bool VideoPlayer::extractVideoThumb(const std::string& path, int maxDim,
                                    std::vector<uint8_t>& outRgba,
                                    int& outW, int& outH, int& outOrigW, int& outOrigH,
                                    double seekTime) {
    if (!tl_thumbExtractor)
        tl_thumbExtractor = std::make_unique<ThumbExtractor>();

    bool ok = tl_thumbExtractor->extract(path, maxDim, outRgba,
                                          outW, outH, outOrigW, outOrigH, seekTime);
    if (!ok) {
        // mpv instance might be in bad state — reset for next call
        tl_thumbExtractor->reset();
        // One retry with fresh instance
        tl_thumbExtractor = std::make_unique<ThumbExtractor>();
        ok = tl_thumbExtractor->extract(path, maxDim, outRgba,
                                         outW, outH, outOrigW, outOrigH, seekTime);
        if (!ok) tl_thumbExtractor->reset();
    }
    return ok;
}

// ============================================================================
// MIDI 播放模式 — midiOut API (完全替代 MCI Sequencer)
// 使用 midiOutOpen + midiOutShortMsg 播放，解析MIDI文件后直接发送消息。
// 不依赖 MCI，不会阻塞，可处理任意大小的MIDI文件。
// ============================================================================

// MIDI 音量: 设置已打开的 MIDI 输出设备音量
static void midiApplyVolumeGlobal(int volPct) {
    if (volPct < 0) volPct = 0;
    if (volPct > 100) volPct = 100;
    DWORD vol = (DWORD)(volPct * 655.35);
    DWORD vv = (vol << 16) | vol;
    // 仅对全局活跃句柄设置音量，不再遍历open/close所有设备
    // （遍历方式会与已打开的 MIDI_MAPPER 句柄产生干扰）
    if (g_activeMidiOut) {
        midiOutSetVolume(g_activeMidiOut, vv);
    }
}

// g_midiGlobalMutex / g_activeMidiOut / g_activeMidiPlayer 已在文件头部前向声明

// ---- MIDI 设备独占仲裁(#9602) ----
// GS Wavetable 同时只允许一个 midiOut 句柄; audio域(sfx_file.cpp)的BGM播放
// 与本播放器共用命名互斥量 Local\fcc_midi_out: 谁先持有谁播放, 后者优雅放弃
// (音频域占用时本播放器MIDI加载失败→该文件按普通文件走mpv/无音轨降级)。
static HANDLE g_midiArbMtx = nullptr;
static bool midiAcquireArb() {
    if (g_midiArbMtx) return true;   // 已持有(同插件内多实例串行, 幂等)
    HANDLE h = CreateMutexW(nullptr, FALSE, L"Local\\fcc_midi_out");
    if (!h) return false;
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(h);
        pluginLog("[MIDI] 仲裁: audio域BGM占用MIDI设备, 本次加载放弃\n");
        return false;
    }
    g_midiArbMtx = h;
    return true;
}
static void midiReleaseArb() {
    if (g_midiArbMtx) { ReleaseMutex(g_midiArbMtx); CloseHandle(g_midiArbMtx); g_midiArbMtx = nullptr; }
}

// 供 mpv_plugin_impl.cpp 调用：关闭全局活跃MIDI设备（仅 active 槽切换时调用）
void vp_forceCloseGlobalMidi() {
    std::unique_lock<std::mutex> gk(g_midiGlobalMutex);
    if (!g_activeMidiOut || !g_activeMidiPlayer) return;
    pluginLog("[MIDI] vp_forceCloseGlobalMidi: 关闭活跃MIDI player=%p\n", g_activeMidiPlayer);
    VideoPlayer* old = g_activeMidiPlayer;
    HMIDIOUT oldHandle = g_activeMidiOut;
    old->m_midiPlaying.store(false);
    old->m_midiPauseReq.store(false);
    old->m_midiCv.notify_all();
    gk.unlock();
    // 等待播放线程停止
    for (int i = 0; i < 50 && !old->m_midiStopped.load(); i++)
        wake::waitMs(10);   // 序14: 等播放线程停止沿（notify即时醒）
    // 关闭设备
    for (int ch = 0; ch < 16; ch++)
        midiOutShortMsg(oldHandle, (0xB0 | ch) | (120 << 8));
    midiOutReset(oldHandle);
    midiOutClose(oldHandle);
    old->m_midiOutHandle = nullptr;
    old->m_midiPlayEvents.clear();
    old->m_midiPlaying.store(false);
    old->m_midiStopped.store(true); wake::notify();   // 序14: 停止沿唤醒等待方
    old->m_isMidi = false;
    g_activeMidiOut = nullptr;
    g_activeMidiPlayer = nullptr;
    midiReleaseArb();   // 归还设备仲裁量(#9602)
}

void VideoPlayer::midiApplyVolume(int volPct) {
    m_midiVolume = volPct;
    midiApplyVolumeGlobal(volPct);
}

bool VideoPlayer::midiOpenDevice(const std::string& path, double startTime, bool startPaused) {
    pluginLog("[MIDI] midiOpenDevice: %s\n", path.c_str());

    // 设备独占仲裁(#9602): audio域BGM播放中则本次MIDI加载放弃(调用方降级)
    if (!midiAcquireArb()) {
        pluginLog("[MIDI] 仲裁失败(audio域占用), 放弃: %s\n", path.c_str());
        return false;
    }

    // 解析 MIDI 文件
    midi::MidiFile mf = midi::parseMidiFile(path);
    if (!mf.valid || mf.events.empty()) {
        pluginLog("[MIDI] 解析失败或无事件: %s\n", path.c_str());
        midiReleaseArb();   // 仲裁量归还(否则audio域永占)
        return false;
    }
    m_midiDuration = mf.duration;
    pluginLog("[MIDI] 解析成功: %zu 事件, 时长%.1fs\n", mf.events.size(), m_midiDuration);

    // 全局锁：确保同一时刻只有一个 midiOut 句柄活跃
    std::unique_lock<std::mutex> gk(g_midiGlobalMutex);
    // 如果有其他实例正在播放 MIDI，强制关闭它
    if (g_activeMidiOut && g_activeMidiPlayer != this) {
        pluginLog("[MIDI] 强制关闭旧实例的 midiOut: handle=%p player=%p\n",
                  g_activeMidiOut, g_activeMidiPlayer);
        VideoPlayer* old = g_activeMidiPlayer;
        HMIDIOUT oldHandle = g_activeMidiOut;
        // 停止旧实例的播放线程
        old->m_midiPlaying.store(false);
        old->m_midiPauseReq.store(false);
        old->m_midiCv.notify_all();
        // 临时解锁让旧播放线程能响应停止信号
        gk.unlock();
        // 等待旧播放线程确认停止（最多500ms）
        for (int i = 0; i < 50 && !old->m_midiStopped.load(); i++)
            wake::waitMs(10);   // 序14: 等播放线程停止沿（notify即时醒）
        gk.lock();
        // 此时旧播放线程已停止发送消息，安全关闭设备
        // All Sound Off
        for (int ch = 0; ch < 16; ch++)
            midiOutShortMsg(oldHandle, ((0xB0 | ch)) | (120 << 8));
        midiOutReset(oldHandle);
        midiOutClose(oldHandle);
        old->m_midiOutHandle = nullptr;
        old->m_midiPlayEvents.clear();
        old->m_midiPlaying.store(false);
        old->m_midiStopped.store(true); wake::notify();   // 序14: 停止沿唤醒等待方
        g_activeMidiOut = nullptr;
        g_activeMidiPlayer = nullptr;
    }

    // 打开 MIDI 输出设备
    // 优先用设备0（Microsoft GS Wavetable Synth），而非 MIDI_MAPPER。
    // MIDI_MAPPER 是一个间接层，多次 open/close 后可能出现状态不一致。
    HMIDIOUT hMidi = nullptr;
    // 枚举找到第一个支持 MIDI 的输出设备
    UINT nDevs = midiOutGetNumDevs();
    pluginLog("[MIDI] midiOutGetNumDevs=%u\n", nDevs);
    MMRESULT mmr = MMSYSERR_ERROR;
    for (UINT i = 0; i < nDevs; i++) {
        MIDIOUTCAPSW caps{};
        if (midiOutGetDevCapsW(i, &caps, sizeof(caps)) == MMSYSERR_NOERROR) {
            pluginLog("[MIDI] 设备%u: '%ls' tech=%u\n", i, caps.szPname, caps.wTechnology);
        }
        mmr = midiOutOpen(&hMidi, i, 0, 0, CALLBACK_NULL);
        if (mmr == MMSYSERR_NOERROR) {
            pluginLog("[MIDI] midiOutOpen(设备%u) 成功\n", i);
            break;
        }
    }
    if (mmr != MMSYSERR_NOERROR) {
        pluginLog("[MIDI] 所有 midiOutOpen 均失败\n");
        midiReleaseArb();   // 打开失败归还仲裁量
        return false;
    }
    m_midiOutHandle = hMidi;
    g_activeMidiOut = hMidi;
    g_activeMidiPlayer = this;
    pluginLog("[MIDI] midiOutOpen 成功: handle=%p\n", m_midiOutHandle);

    // 将事件复制到播放列表
    m_midiPlayEvents.clear();
    m_midiPlayEvents.reserve(mf.events.size());
    for (const auto& ev : mf.events) {
        if (ev.isChannel)
            m_midiPlayEvents.push_back({ev.timeSec, ev.msg});
    }
    pluginLog("[MIDI] 播放事件: %zu (过滤后)\n", m_midiPlayEvents.size());
    // 诊断: 打印前10个事件
    for (size_t i = 0; i < m_midiPlayEvents.size() && i < 10; i++) {
        uint32_t msg = m_midiPlayEvents[i].msg;
        int status = msg & 0xFF;
        int d1 = (msg >> 8) & 0xFF;
        int d2 = (msg >> 16) & 0xFF;
        pluginLog("[MIDI] ev[%zu] t=%.3f status=0x%02X d1=%d d2=%d\n",
                  i, m_midiPlayEvents[i].timeSec, status, d1, d2);
    }

    // 设置音量
    midiApplyVolume(m_volume);
    {
        DWORD vol = 0;
        if (midiOutGetVolume(hMidi, &vol) == MMSYSERR_NOERROR)
            pluginLog("[MIDI] 音量设置: volPct=%d getVol=0x%08X handle=%p\n",
                      m_midiVolume, (unsigned)vol, hMidi);
        else
            pluginLog("[MIDI] midiOutGetVolume失败 handle=%p\n", hMidi);
    }

    // 重置所有通道（关闭所有音符）
    if (hMidi) {
        for (int ch = 0; ch < 16; ch++) {
            midiOutShortMsg(hMidi, (0xB0 | ch) | (123 << 8)); // All Notes Off
            midiOutShortMsg(hMidi, (0xB0 | ch) | (121 << 8)); // Reset All Controllers
        }
    }

    // 开始播放
    if (!startPaused) {
        midiPlayEventsFrom(startTime);
    } else {
        m_midiPaused = true;
        m_midiPausePos = startTime;
        m_midiResultPos.store(startTime);
    }

    pluginLog("[MIDI] Open成功: 时长%.1fs %s\n",
              m_midiDuration, startPaused ? "(暂停)" : "(播放)");
    return true;
}

void VideoPlayer::midiCloseDevice() {
    if (!m_midiOutHandle) return;
    pluginLog("[MIDI] midiCloseDevice this=%p handle=%p\n", this, m_midiOutHandle);

    std::unique_lock<std::mutex> gk(g_midiGlobalMutex);
    // 停止播放线程
    m_midiPlaying.store(false);
    m_midiPauseReq.store(false);
    m_midiCv.notify_all();

    // 临时解锁让播放线程能响应停止信号
    gk.unlock();
    // 等待播放线程确认停止（最多500ms）
    for (int i = 0; i < 50 && !m_midiStopped.load(); i++)
        wake::waitMs(10);   // 序14: 等播放线程停止沿（notify即时醒）
    gk.lock();

    // 此时播放线程已停止发送消息，安全关闭设备
    HMIDIOUT hMidi = (HMIDIOUT)m_midiOutHandle;
    // All Sound Off (CC 120 = 立即静音所有振荡器)
    for (int ch = 0; ch < 16; ch++) {
        midiOutShortMsg(hMidi, (0xB0 | ch) | (120 << 8));
    }
    midiOutReset(hMidi);
    midiOutClose(hMidi);
    m_midiOutHandle = nullptr;
    if (g_activeMidiOut == hMidi) {
        g_activeMidiOut = nullptr;
        g_activeMidiPlayer = nullptr;
    }
    m_midiPlayEvents.clear();
    m_midiPlayIdx = 0;
    m_midiPaused = false;
    m_midiPausePos = 0;
    m_isMidi = false;  // 标记不再处于MIDI模式，防止后续seek/pause走MIDI路径
    midiReleaseArb();  // 归还设备仲裁量(#9602, audio域可接管)
    pluginLog("[MIDI] midiCloseDevice 完成\n");
}

void VideoPlayer::midiPlayEventsFrom(double startTime) {
    if (!m_midiOutHandle) {
        pluginLog("[MIDI] playFrom 失败: handle为空!\n");
        return;
    }
    // #13632: 首次播放懒启动工作线程（锁内创建防并发重复启动；
    // shutdown 置 m_midiThreadRun=false 后不再启动）
    {
        std::lock_guard<std::mutex> lk(m_midiMutex);
        if (!m_midiThread.joinable() && m_midiThreadRun)
            m_midiThread = std::thread(&VideoPlayer::midiThreadFunc, this);
    }
    // startTime < 0 (默认-1) 表示从头播放，归零
    if (startTime < 0) startTime = 0;
    // 找到 startTime 之后的事件索引
    m_midiPlayIdx = 0;
    for (size_t i = 0; i < m_midiPlayEvents.size(); i++) {
        if (m_midiPlayEvents[i].timeSec >= startTime) {
            m_midiPlayIdx = i;
            break;
        }
    }
    m_midiSeekOffset = startTime;
    m_midiPaused = false;
    m_midiPauseReq.store(false);
    m_midiEpoch.fetch_add(1, std::memory_order_release); // 中断旧播放循环
    m_midiPlaying.store(true);
    m_midiStopped.store(false);
    m_midiCv.notify_one();
    pluginLog("[MIDI] playFrom: %.2fs idx=%zu/%zu epoch=%u this=%p\n",
              startTime, m_midiPlayIdx, m_midiPlayEvents.size(),
              m_midiEpoch.load(), this);
}

double VideoPlayer::midiQueryPos() const {
    return m_midiResultPos.load(std::memory_order_relaxed);
}

// ── MIDI 播放工作线程 ──
void VideoPlayer::midiThreadFunc() {
    pluginLog("[MIDI] 播放线程启动 tid=%lu\n", (unsigned long)GetCurrentThreadId());

    while (m_midiThreadRun) {
        // 等待播放请求
        {
            std::unique_lock<std::mutex> lk(m_midiMutex);
            m_midiCv.wait(lk, [this] {
                return (m_midiPlaying.load() && !m_midiPauseReq.load()) || !m_midiThreadRun;
            });
            if (!m_midiThreadRun) break;
            if (!m_midiPlaying.load() || m_midiPauseReq.load()) continue;
        }

        // 播放循环
        uint32_t myEpoch = m_midiEpoch.load();
        auto playStart = std::chrono::high_resolution_clock::now();
        double seekOff = m_midiSeekOffset;
        size_t idx = m_midiPlayIdx;
        HMIDIOUT hMidi = (HMIDIOUT)m_midiOutHandle;

        if (!hMidi) {
            m_midiPlaying.store(false);
            m_midiStopped.store(true); wake::notify();   // 序14: 停止沿唤醒等待方
            continue;
        }

        pluginLog("[MIDI] 播放开始: seekOff=%.2fs idx=%zu epoch=%u handle=%p events=%zu this=%p\n",
                  seekOff, idx, myEpoch, hMidi, m_midiPlayEvents.size(), this);

        int localHeartbeat = 0; // 每次进入播放循环重置

        while (m_midiThreadRun && m_midiPlaying.load() && idx < m_midiPlayEvents.size()) {
            // 检查 epoch 变化（seek/切歌触发）
            if (m_midiEpoch.load() != myEpoch) {
                pluginLog("[MIDI] epoch变化，发送All Sound Off后重启播放循环\n");
                // 先停止所有正在响的音符，否则旧NoteOn的音会持续到新循环
                for (int ch = 0; ch < 16; ch++)
                    midiOutShortMsg(hMidi, (0xB0 | ch) | (120 << 8)); // CC120 All Sound Off
                break; // 退出内循环，外循环重新读取参数
            }
            // 检查暂停
            if (m_midiPauseReq.load()) {
                m_midiPaused = true;
                m_midiPausePos = m_midiResultPos.load();
                // 暂停时必须显式静音设备：midiOut 是纯消息驱动模型，
                // 合成器(GS Wavetable)收到 NoteOn 后会持续发音，只有
                // NoteOff/CC120/CC123/midiOutReset 能停声。若只冻结时间轴，
                // 挂起的音符（含踏板延音）会一直响 → “暂停后残留声音”。
                // （seek 的 epoch 路径与 close 路径均发送 CC120，此处补齐）
                for (int ch = 0; ch < 16; ch++) {
                    midiOutShortMsg(hMidi, (0xB0 | ch) | (120 << 8)); // CC120 All Sound Off(立即停振荡器)
                    midiOutShortMsg(hMidi, (0xB0 | ch) | (123 << 8)); // CC123 All Notes Off
                    midiOutShortMsg(hMidi, (0xB0 | ch) | (64 << 8));  // CC64 Sustain Off(松延音踏板)
                }
                std::unique_lock<std::mutex> lk(m_midiMutex);
                m_midiCv.wait(lk, [this] {
                    return !m_midiPauseReq.load() || !m_midiThreadRun || !m_midiPlaying.load();
                });
                if (!m_midiThreadRun || !m_midiPlaying.load()) break;
                m_midiPaused = false;
                seekOff = m_midiPausePos;
                idx = m_midiPlayIdx;
                playStart = std::chrono::high_resolution_clock::now();
                continue;
            }

            // 计算当前播放时间
            auto now = std::chrono::high_resolution_clock::now();
            double elapsed = std::chrono::duration<double>(now - playStart).count();
            double curTime = seekOff + elapsed;
            m_midiResultPos.store(curTime, std::memory_order_relaxed);

            // 发送所有 <= curTime 的事件
            int evCountThisIter = 0;
            while (idx < m_midiPlayEvents.size() &&
                   m_midiPlayEvents[idx].timeSec <= curTime) {
                MMRESULT mmr2 = midiOutShortMsg(hMidi, m_midiPlayEvents[idx].msg);
                if (mmr2 != MMSYSERR_NOERROR && idx < 10) {
                    pluginLog("[MIDI] midiOutShortMsg失败: idx=%zu mmr=%u msg=0x%08X\n",
                              idx, (unsigned)mmr2, m_midiPlayEvents[idx].msg);
                }
                idx++;
                evCountThisIter++;
            }
            // 每发50个事件记录一次心跳
            localHeartbeat += evCountThisIter;
            if (localHeartbeat >= 50) {
                pluginLog("[MIDI] 心跳: curTime=%.2f idx=%zu/%zu this=%p playing=%d hb=%d\n",
                          curTime, idx, m_midiPlayEvents.size(), this, (int)m_midiPlaying.load(), localHeartbeat);
                localHeartbeat = 0;
            }

            if (idx >= m_midiPlayEvents.size()) {
                pluginLog("[MIDI] 所有事件发送完毕 idx=%zu this=%p\n", idx, this);
                break;
            }

            // 计算到下一个事件的等待时间
            double nextTime = m_midiPlayEvents[idx].timeSec;
            double waitSec = nextTime - curTime;
            if (waitSec > 0.001) {
                std::unique_lock<std::mutex> lk(m_midiMutex);
                m_midiCv.wait_for(lk, std::chrono::microseconds((int)(waitSec * 1000000)),
                    [this, myEpoch] {
                        return !m_midiPlaying.load() || m_midiPauseReq.load() ||
                               !m_midiThreadRun ||
                               m_midiEpoch.load() != myEpoch;
                    });
                // 等待被唤醒后记录原因
                if (!m_midiPlaying.load() || m_midiPauseReq.load() ||
                    !m_midiThreadRun || m_midiEpoch.load() != myEpoch) {
                    pluginLog("[MIDI] wait_for被唤醒: playing=%d pause=%d threadRun=%d epochChg=%d this=%p\n",
                              (int)m_midiPlaying.load(), (int)m_midiPauseReq.load(),
                              (int)m_midiThreadRun, (int)(m_midiEpoch.load() != myEpoch), this);
                }
            }
        }

        // epoch 是否变化（seek/切歌）？如果是，直接重启循环，不清除 m_midiPlaying
        if (m_midiEpoch.load() != myEpoch) {
            pluginLog("[MIDI] epoch变化, 重启播放\n");
            continue; // 回到外循环，重新读取 m_midiPlayIdx/m_midiSeekOffset/m_midiEpoch
        }

        // 播放循环结束（EOF/停止/暂停退出后不再播放）：显式静音设备，
        // 防止文件末尾悬挂音符/延音踏板导致“结束后残留声音一直响”
        // （与暂停路径相同的静音处理，hMidi 在 close 等待 m_midiStopped 后才失效）
        for (int ch = 0; ch < 16; ch++) {
            midiOutShortMsg(hMidi, (0xB0 | ch) | (120 << 8)); // CC120 All Sound Off
            midiOutShortMsg(hMidi, (0xB0 | ch) | (123 << 8)); // CC123 All Notes Off
            midiOutShortMsg(hMidi, (0xB0 | ch) | (64 << 8));  // CC64 Sustain Off
        }

        m_midiPlaying.store(false);
        m_midiStopped.store(true); wake::notify();   // 序14: 停止沿唤醒等待方
        m_midiCv.notify_all();

        // 检测EOF
        if (m_midiThreadRun && idx >= m_midiPlayEvents.size()) {
            if (m_midiLoop) {
                pluginLog("[MIDI] 循环重播\n");
                m_midiPlayIdx = 0;
                m_midiSeekOffset = 0;
                m_midiPlaying.store(true);
                m_midiCv.notify_one();
            } else {
                m_eofReached = true;
                m_paused = true;
                m_midiPaused = true;
                pluginLog("[MIDI] EOF\n");
            }
        }
    }

    pluginLog("[MIDI] 播放线程退出\n");
}

void VideoPlayer::pollMidiState() {
    if (!m_isMidi || !m_midiOutHandle) return;
    if (m_midiPaused) return;
    if (m_eofReached) return;
    // 位置由播放线程自动更新，主线程只读取
    m_position = midiQueryPos();
}