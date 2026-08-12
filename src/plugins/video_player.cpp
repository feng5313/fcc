// ============================================================================
// fcc VideoPlayer — Plugin DLL implementation (compiled into fcc_mpv_plugin.dll)
// Supports both DX11 (SW rendering) and OpenGL (FBO rendering) backends.
// ============================================================================
#include "video_player.h"
#include "midi_parser.h"
#include "../log.h"
#include "../cpu_idle.h"

// DLL 内日志 (直接写 stderr, 不受主程序 g_debugEnabled 影响)
extern void pluginLog(const char* fmt, ...);

#include <cstdio>
#include <cstring>
#include <cmath>
#include <chrono>
#include <algorithm>
#include <mutex>
#include <atomic>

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
#include <GL/gl.h>
static PROC(APIENTRY* p_wglGetProcAddress)(LPCSTR) = nullptr;

#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "avrt.lib")
#pragma comment(lib, "psapi.lib")
#pragma comment(lib, "winmm.lib")
#include <avrt.h>
#include <psapi.h>

namespace {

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

#include "mpv/client.h"
#include "mpv/render.h"
#include "mpv/render_gl.h"

VideoPlayer::VideoPlayer() {
    // 启动 MIDI 工作线程
    m_midiThreadRun = true;
    m_midiThread = std::thread(&VideoPlayer::midiThreadFunc, this);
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
}

// ── Async SW render thread (DX11 path) ──
// Renders mpv frames to a triple buffer off the main thread.
// mpv_render_context_render() is synchronous and CPU-heavy (YUV→RGBA),
// so offloading it eliminates the main-thread stall that caused stutter.
void VideoPlayer::startRenderThread() {
    // 防御：running=false 但仍 joinable 时先回收，避免 operator= 触发 std::terminate
    if (m_renderThreadRunning.load(std::memory_order_relaxed)) return;
    if (m_renderThread.joinable())
        m_renderThread.join();
    m_renderThreadRunning.store(true, std::memory_order_release);
    m_renderIdx.store(0);
    m_latestReady.store(-1);
    m_readyEpoch.store(0, std::memory_order_release);
    m_mainReading.store(-1);
    m_renderThread = std::thread(&VideoPlayer::renderThreadFunc, this);
}

void VideoPlayer::stopRenderThread() {
    m_renderThreadRunning.store(false, std::memory_order_release);
    m_needRender.store(true, std::memory_order_release);
    if (m_renderThread.joinable())
        m_renderThread.join();
}

void VideoPlayer::pauseRenderThread() {
    // 用于 demote/槽复用：停渲染线程（join），但不动 mpv 状态。
    // 这样该槽不再 publish 任何帧；后续 loadFile() 会重新拉起线程。
    // 与 stop() 的区别：不 stop mpv、不清 currentPath、不卸 IMM。
    std::lock_guard<std::mutex> gate(m_mpvGate);
    if (m_renderThreadRunning.load(std::memory_order_relaxed))
        stopRenderThread();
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

void VideoPlayer::invalidatePublishedSW() {
    // 作废已发布帧：主线程不得再 blit 上一文件/邻居槽残留 RGBA
    const uint64_t oldEp = m_pathEpoch.load(std::memory_order_acquire);
    m_latestReady.store(-1, std::memory_order_release);
    m_readyEpoch.store(0, std::memory_order_release);
    m_pathEpoch.fetch_add(1, std::memory_order_acq_rel);
    m_frameVersion.store(0, std::memory_order_release);
    m_consumedVersion.store(0, std::memory_order_release);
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

void VideoPlayer::renderThreadFunc() {
#ifdef _WIN32
    // 播放槽：最高优先级 + MMCSS Pro Audio；预读槽用普通优先级，避免双实例互抢
    DWORD mmcssTask = 0;
    HANDLE mmcss = nullptr;
    if (!m_standby) {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
        mmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &mmcssTask);
    } else {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    }
#endif
    while (m_renderThreadRunning.load(std::memory_order_relaxed)) {
        if (!m_mpvGl || !m_mpv) {
            Sleep(1);
            continue;
        }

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

        // 周期性刷新内存估算缓存（仅本线程碰 mpv）
        static thread_local int s_memTick = 0;
        if ((++s_memTick % 30) == 0)
            refreshMemoryEstimateFromMpv();

        // Check if mpv has a new frame to render
        uint64_t flags = mpv_render_context_update(m_mpvGl);
        if (!(flags & MPV_RENDER_UPDATE_FRAME)) {
            // Even without a new frame, we need to poll events periodically.
            // mpv_wait_event(0) is non-blocking; Sleep(1) prevents busy-loop.
            Sleep(1);
            continue;
        }

        if (!m_fileLoaded || m_frameW <= 0 || m_frameH <= 0 || !m_videoReconfigured) {
            // UPDATE_FRAME 已置位但尚未可渲染：休眠，避免音乐关视频轨时空转抢 CPU
            Sleep(1);
            continue;
        }

        // 关键硬门：必须等到「本 loadFile 之后」的首个 VIDEO_RECONFIG 才允许渲染。
        // 否则 mpv 渲染上下文仍可能持上一文件 B 的解码帧纹理，render_context_render
        // 会把 B 像素写入我们的缓冲——这正是「跳过的视频帧后来插在另外两个视频之间」
        // 的根因。m_sawFirstReconfigAfterLoad 在 loadFile 中被清零，仅由本线程在收到
        // VIDEO_RECONFIG 时置位。由于 loadFile 在 loadfile 之前 stopRenderThread +
        // 排空事件队列，B 的 teardown reconfig 不可能进入新渲染线程。
        if (!m_sawFirstReconfigAfterLoad.load(std::memory_order_acquire)) {
            Sleep(1);
            continue;
        }

        // 最后一道防线：仅当 FILE_LOADED 已为本路径设置 m_loadedPath、且仍等于
        // m_currentPath 时才渲染并 publish 像素。mpv 通知事件不带 tag（client.h
        // L122-125），无法在事件层区分新旧文件；任何迟到的上一文件残留状态即便
        // 满足上面的前置条件，也会在此被拦下，不会把另一文件帧 publish 到当前路径。
        if (m_loadedPath.empty() || m_loadedPath != m_currentPath) {
            Sleep(1);
            continue;
        }

        int w = m_asyncRenderW.load();
        int h = m_asyncRenderH.load();
        if (w <= 0 || h <= 0) {
            // 播放槽：等主线程给出目标尺寸（音乐关轨时保持 0，勿 busy-spin）
            // 预读槽：主线程不会调 renderToSW，用片源尺寸自渲染以锁存 firstFrameReady
            if (!m_standby || !m_videoEnabled) {
                Sleep(1);
                continue;
            }
            w = m_frameW;
            h = m_frameH;
            // 限制预读 SW 缓冲，避免双实例各持一份 5K RGBA
            const int maxEdge = 1920;
            if (w > maxEdge || h > maxEdge) {
                const float s = (float)maxEdge / (float)((w > h) ? w : h);
                w = (std::max)(1, (int)(w * s));
                h = (std::max)(1, (int)(h * s));
            }
        }

        // Pick a buffer that neither the main thread is reading nor was just written
        int writeIdx = m_renderIdx.load();
        for (int attempt = 0; attempt < 3; attempt++) {
            if (writeIdx == m_mainReading.load() || writeIdx == m_latestReady.load()) {
                writeIdx = (writeIdx + 1) % 3;
            } else {
                break;
            }
        }
        // Ensure buffer is large enough
        FrameBuf& fb = m_frames[writeIdx];
        size_t needSize = (size_t)w * h * 4;
        if (fb.pixels.size() < needSize)
            fb.pixels.resize(needSize);
        fb.w = w; fb.h = h;

        // Render into the buffer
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
        mpv_render_context_render(m_mpvGl, renderParams);
        mpv_render_context_report_swap(m_mpvGl);

        // Belt-and-suspenders：即便 processMpvEvents 已加路径校验，仍要在 publish 前
        // 再确认一次本帧属于当前路径。mpv 异步管道里仍可能夹杂上一文件的解码状态，
        // 在 FILE_LOADED 校验通过之后、本帧渲染之前，主线程也可能再次 loadFile 改 path。
        // 此时把像素 publish 出去会把邻居帧盖上当前 epoch —— 表现为「跳过的视频帧
        // 后来插在另外两个视频之间」。校验失败则丢弃这一帧，不更新 ready/version。
        const std::string loadedPath = m_loadedPath;
        const std::string curPath = m_currentPath;
        if (loadedPath.empty() || loadedPath != curPath) {
            continue;
        }

        // Option B: 后置 filename 闸门。上面 m_loadedPath==m_currentPath 只证明
        // FILE_LOADED 已为我们认定的当前路径触发；但 mpv 的渲染上下文内部纹理仍
        // 可能是上一文件 B 的解码帧（teardown 时 mpv_render_context_render 不会
        // 清空内部纹理）。render 线程把 D 的 epoch 戳到 B 的像素上正是邻居帧泄漏
        // 的根因。这里在 publish 前直接问 mpv：「你现在播放的文件叫什么名字」，
        // 与 m_currentPath 的 basename 比对，作为运行期硬门，捕捉任何事件顺序混乱。
        // 注意：mpv "filename" 是 basename（不含目录），所以做 basename-basename 比较。
        char* fn = m_mpv ? mpv_get_property_string(m_mpv, "filename") : nullptr;
        if (!fn || !fn[0]) {
            // 空指针/空串：mpv 正在切换或尚未确定，保守丢弃
            if (fn) mpv_free(fn);
            continue;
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
            continue;
        }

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
        m_fileChanged = false;
    }
#ifdef _WIN32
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
                                        : THREAD_PRIORITY_TIME_CRITICAL);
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
                                      : THREAD_PRIORITY_TIME_CRITICAL);
    }
#endif
    if (standby) {
        stopAudioDeviceWatch();
        m_aoReloadPending = false;
        m_aoNeedsRecovery = false;
    } else if (!m_devEnum) {
        startAudioDeviceWatch();
    }
}

bool VideoPlayer::init(bool useDx11, bool standby) {
    if (m_mpv) return true;
    m_useDx11 = useDx11;
    m_standby = standby;

    const size_t wsBefore = processWorkingSetBytes();

    m_mpv = mpv_create();
    if (!m_mpv) { dbgPrint("[视频] mpv_create 失败\n"); return false; }

    mpv_set_option_string(m_mpv, "vo", "libmpv");
    if (useDx11) {
        // DX11 backend: SW rendering, use hardware decoding with copy-back
        mpv_set_option_string(m_mpv, "hwdec", "auto-copy");
        mpv_set_option_string(m_mpv, "vd-lavc-threads", standby ? "2" : "4");
    } else {
        // OpenGL backend: hardware decoding via GL interop
        mpv_set_option_string(m_mpv, "hwdec", "auto-safe");
        mpv_set_option_string(m_mpv, "gpu-api", "opengl");
        mpv_set_option_string(m_mpv, "gpu-context", "opengl");
    }
    mpv_set_option_string(m_mpv, "terminal", "no");
    mpv_set_option_string(m_mpv, "osc", "no");
    mpv_set_option_string(m_mpv, "osd-bar", "no");
    mpv_set_option_string(m_mpv, "input-default-bindings", "no");
    mpv_set_option_string(m_mpv, "input-builtin-bindings", "no");
    mpv_set_option_string(m_mpv, "input-vo-keyboard", "no");
    mpv_set_option_string(m_mpv, "config", "no");
    mpv_set_option_string(m_mpv, "load-scripts", "no");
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
    // 默认 loop-file=inf：mpv 加载新文件时将 file-local option 重置为此全局默认值。
    // FILE_LOADED 事件中会根据 m_loop 再次设置（单文件循环=inf，列表/不循环=no）。
    mpv_set_option_string(m_mpv, "loop-file", "inf");
    mpv_set_option_string(m_mpv, "audio-wait-open", "1");
    // AO 初始化失败时落到 null（而非无 AO），便于检测并在设备恢复后 ao-reload
    mpv_set_option_string(m_mpv, "audio-fallback-to-null", "yes");
    // 字幕编码自动检测：auto(uchardet) → utf8 → gbk 回退链
    // 确保非 UTF-8 的中文字幕文件（GBK/GB2312）能正确解码
    mpv_set_option_string(m_mpv, "sub-codepage", "auto:utf8:gbk");
    if (standby) {
        // 预读槽保持静音，晋升为播放槽后再恢复音量
        mpv_set_option_string(m_mpv, "volume", "0");
        m_volume = 0;
    }

    int err = mpv_initialize(m_mpv);
    if (err < 0) {
        dbgPrint("[视频] mpv_initialize 失败: %s\n", mpv_error_string(err));
        mpv_destroy(m_mpv);
        m_mpv = nullptr;
        return false;
    }
    // 与官方 lua 一致：initialize 后再确认一次（部分构建对 init 前 option 不生效）
    mpv_set_property_string(m_mpv, "options/audio-fallback-to-null", "yes");

    // Create render context based on backend
    if (useDx11) {
        // DX11: software render context
        mpv_render_param params[] = {
            {MPV_RENDER_PARAM_API_TYPE, (void*)MPV_RENDER_API_TYPE_SW},
            {MPV_RENDER_PARAM_INVALID, nullptr}
        };
        err = mpv_render_context_create(&m_mpvGl, m_mpv, params);
    } else {
        // OpenGL: GL render context
        mpv_opengl_init_params glInit = { VideoPlayer::s_getProcAddress, nullptr };
        mpv_render_param params[] = {
            {MPV_RENDER_PARAM_API_TYPE, (void*)MPV_RENDER_API_TYPE_OPENGL},
            {MPV_RENDER_PARAM_OPENGL_INIT_PARAMS, &glInit},
            {MPV_RENDER_PARAM_INVALID, nullptr}
        };
        err = mpv_render_context_create(&m_mpvGl, m_mpv, params);
    }
    if (err < 0) {
        dbgPrint("[视频] render_context_create 失败: %s (useDx11=%d)\n", mpv_error_string(err), useDx11);
        mpv_terminate_destroy(m_mpv);
        m_mpv = nullptr;
        return false;
    }

    mpv_render_context_set_update_callback(m_mpvGl, VideoPlayer::s_updateCallback, this);

    mpv_observe_property(m_mpv, 1, "time-pos", MPV_FORMAT_DOUBLE);
    mpv_observe_property(m_mpv, 2, "duration", MPV_FORMAT_DOUBLE);
    mpv_observe_property(m_mpv, 3, "speed", MPV_FORMAT_DOUBLE);
    mpv_observe_property(m_mpv, 4, "width", MPV_FORMAT_INT64);
    mpv_observe_property(m_mpv, 5, "height", MPV_FORMAT_INT64);
    mpv_observe_property(m_mpv, 6, "aid", MPV_FORMAT_FLAG);
    mpv_observe_property(m_mpv, 7, "eof-reached", MPV_FORMAT_FLAG);
    // 设备列表变化 + 当前 AO：声卡恢复时触发 ao-reload（load-scripts=no，不能靠 lua）
    mpv_observe_property(m_mpv, 8, "audio-device-list", MPV_FORMAT_NONE);
    mpv_observe_property(m_mpv, 9, "current-ao", MPV_FORMAT_STRING);

    // Start async render thread for SW (DX11) path
    if (useDx11) {
        startRenderThread();
    }

    // 仅播放槽监听声卡热插拔；预读槽省一轮 IMM 回调
    if (!standby)
        startAudioDeviceWatch();

    const size_t wsAfter = processWorkingSetBytes();
    if (wsAfter > wsBefore)
        m_baseOverheadBytes = wsAfter - wsBefore;
    else
        m_baseOverheadBytes = standby ? (48ull << 20) : (64ull << 20); // 回退估计

    dbgPrint("[视频] 持久 mpv 已初始化 (useDx11=%d, standby=%d, overhead=%.1fMB)\n",
             useDx11, (int)standby, m_baseOverheadBytes / (1024.0 * 1024.0));
    return true;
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

void VideoPlayer::shutdown() {
    // MIDI: 关闭设备并停止工作线程
    midiCloseSync();
    m_isMidi = false;
    m_midiThreadRun = false;
    m_midiCv.notify_all();
    if (m_midiThread.joinable())
        m_midiThread.join();
    stopAudioDeviceWatch();
    {
        std::lock_guard<std::mutex> gate(m_mpvGate);
        stopRenderThread();
        if (m_mpvGl) {
            mpv_render_context_set_update_callback(m_mpvGl, nullptr, nullptr);
            mpv_render_context_free(m_mpvGl);
            m_mpvGl = nullptr;
        }
        if (m_mpv) {
            mpv_terminate_destroy(m_mpv);
            m_mpv = nullptr;
        }
    }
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
    m_currentAo.clear();
    m_aoReloadPending = false;
    m_aoNeedsRecovery = false;
    m_aoReloadDueMs = 0;
    m_lastAoRecoveryAttemptMs = 0;
    m_audioDeviceDirty.store(false);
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
        dbgPrint("[视频] IMMDeviceEnumerator 创建失败 hr=0x%08lx\n", (unsigned long)hr);
        return false;
    }
    AudioEndpointNotify* notify = new AudioEndpointNotify();
    notify->owner = this;
    hr = enumerator->RegisterEndpointNotificationCallback(notify);
    if (FAILED(hr)) {
        dbgPrint("[视频] RegisterEndpointNotificationCallback 失败 hr=0x%08lx\n", (unsigned long)hr);
        notify->Release();
        enumerator->Release();
        return false;
    }
    m_devEnum = enumerator;
    m_devNotify = notify;
    dbgPrint("[视频] IMM 声卡热插拔监听已启动\n");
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
    dbgPrint("[视频] current-ao: %s -> %s\n",
             m_currentAo.empty() ? "(none)" : m_currentAo.c_str(),
             name[0] ? name : "(none)");
    m_currentAo = name;
    // null/空 = AO 已死或未就绪；已加载文件时进入恢复态，直到重新拿到真实 AO
    if (m_currentAo == "null" || m_currentAo.empty()) {
        if (m_fileLoaded) m_aoNeedsRecovery = true;
    } else {
        m_aoNeedsRecovery = false;
    }
}

void VideoPlayer::scheduleAoReload(const char* reason) {
    if (m_aoReloadPending) return;
    m_aoReloadPending = true;
    m_aoReloadDueMs = GetTickCount64() + 500;
    dbgPrint("[视频] schedule ao-reload (%s) in 500ms (current-ao=%s)\n",
             reason ? reason : "?",
             m_currentAo.empty() ? "(none)" : m_currentAo.c_str());
}

void VideoPlayer::flushPendingAoReload() {
    if (!m_mpv || m_standby) return; // 待命槽不碰 AO，避免多实例并发 ao-reload

    // Windows IMM 或 mpv 设备列表变化 → 置脏后在此合并调度
    if (m_audioDeviceDirty.exchange(false, std::memory_order_acq_rel))
        scheduleAoReload("imm-device");

    // AO 卡在 null：设备恢复时 mpv 可能不再推送 audio-device-list，周期性重试
    if (m_aoNeedsRecovery && m_fileLoaded && !m_aoReloadPending) {
        uint64_t now = GetTickCount64();
        if (m_lastAoRecoveryAttemptMs == 0 || now - m_lastAoRecoveryAttemptMs >= 2000)
            scheduleAoReload("null-retry");
    }

    if (!m_aoReloadPending) return;
    if (GetTickCount64() < m_aoReloadDueMs) return;

    m_aoReloadPending = false;
    m_aoReloadDueMs = 0;
    m_lastAoRecoveryAttemptMs = GetTickCount64();

    // 强制回到 auto，避免曾写死的 device id 在设备重现后仍指向失效端点
    mpv_set_property_string(m_mpv, "audio-device", "auto");
    const char* cmd[] = {"ao-reload", nullptr};
    int err = mpv_command(m_mpv, cmd);
    dbgPrint("[视频] ao-reload %s (current-ao was %s)\n",
             err < 0 ? mpv_error_string(err) : "ok",
             m_currentAo.empty() ? "(none)" : m_currentAo.c_str());

    // 部分情况下 AO 起来了但音轨未重新绑定：短暂 aid 切换强制重开音频路径
    if (m_fileLoaded) {
        char* aidStr = mpv_get_property_string(m_mpv, "aid");
        mpv_set_property_string(m_mpv, "aid", "no");
        if (aidStr && aidStr[0] && strcmp(aidStr, "no") != 0)
            mpv_set_property_string(m_mpv, "aid", aidStr);
        else
            mpv_set_property_string(m_mpv, "aid", "1");
        if (aidStr) mpv_free(aidStr);
        dbgPrint("[视频] aid cycled after ao-reload\n");
    }
}

bool VideoPlayer::loadFile(const std::string& path, double startTime, bool startPaused) {
    // ---- MIDI 文件: 通过工作线程操作 MCI Sequencer ----
    if (midi::isMidiFile(path)) {
        pluginLog("[loadFile] MIDI: %s (当前isMidi=%d devId=%u)\n",
                  path.c_str(), (int)m_isMidi, (unsigned)m_midiDevId.load());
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
        }
        // 先关闭旧设备
        if (m_midiDevId.load() != 0)
            midiCloseSync();
        // 工作线程同步打开新设备
        bool ok = midiOpenSync(path, startTime, startPaused);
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
    // 非MIDI: 如果之前是MIDI模式, 先关闭MCI设备
    if (m_isMidi)
        midiCloseSync();
    m_isMidi = false;

    if (!m_mpv) return false;
    m_frameW = 0; m_frameH = 0; m_position = 0; m_duration = 0;
    // m_paused 记录目标状态（供 isPaused/续播），不要写成 true，否则快速切视频会把
    // “加载中暂停”存进 videoPaused，下次进来就一直不播。
    m_paused = startPaused; m_pendingSeek = startTime; m_pendingPause = startPaused;
    m_hasVideo = false; m_hasAudio = false; m_speed = 1.0;
    m_eofReached = false;
    m_pendingVolume.store(-1, std::memory_order_relaxed);
    m_pendingPauseCmd.store(-1, std::memory_order_relaxed);
    m_pendingStop.store(false, std::memory_order_relaxed);

    // 渲染线程持有同一 mpv：必须先停线程再作废 SW / loadfile。
    // 若先清 latestReady 再 join，渲染线程可能把上一文件帧重新 publish → 切视频闪邻居画面。
    std::lock_guard<std::mutex> gate(m_mpvGate);
    if (m_renderThreadRunning.load(std::memory_order_relaxed))
        stopRenderThread();

    // 排空 mpv 事件队列：loadfile 是异步命令，上一文件的 FILE_LOADED / PROPERTY_CHANGE
    // 可能仍滞留在队列里。若不排空，新启动的渲染线程会把它们当成新文件的事件，
    // 误把 fileLoaded 置位、按旧 duration 触发错位 seek，甚至解码出上一文件的帧
    // 并在新路径下 publish —— 这正是「被跳过的视频帧后来插在另外两个视频之间」的根因。
    if (m_mpv) {
        for (;;) {
            mpv_event* ev = mpv_wait_event(m_mpv, 0);
            if (!ev || ev->event_id == MPV_EVENT_NONE) break;
        }
    }

    m_fileLoaded = false; m_firstFrameReady = false; m_videoReconfigured = false;
    m_sawFirstReconfigAfterLoad.store(false, std::memory_order_release);
    invalidatePublishedSW();
    // currentPath 必须在 gate 内写入：否则与 stop() 并发时会被清掉，留下「已加载但 path 空」
    m_currentPath = path;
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
        invalidatePublishedSW();
        dbgPrint("[视频] loadfile 失败: %s\n", mpv_error_string(err));
        // 失败也保持线程停着（与 stop 一致）；有画面需求时由下次成功 load 拉起
        return false;
    }

    // 注意：这里不再排空 loadfile 之后的事件队列（旧实现曾加 post-drain）。
    // loadfile 是异步命令，新文件的 FILE_LOADED / VIDEO_RECONFIG / width-height
    // /audio-params 等事件会在该命令返回后陆续投递。若在这里阻塞 drain 直到 NONE，
    // 会与新文件的早期事件竞态：要么把它们一起吃掉（→ m_fileLoaded 永不置位 →
    // 新视频画面卡住、音频残留），要么在 mpv 内部锁上自旋拖慢切视频。
    // 防邻居帧的正确性已由「pre-loadfile drain + publish 前 m_loadedPath==
    // m_currentPath 校验 + pathEpoch（invalidatePublishedSW）」三道屏障保证，
    // post-drain 既冗余又有害，故删除。

    // loadfile 会重置 file-local 的 vid/audio-display；封面 override 关闭视频轨时须重施加
    if (!m_videoEnabled) {
        mpv_set_property_string(m_mpv, "vid", "no");
        mpv_set_property_string(m_mpv, "audio-display", "no");
        m_asyncRenderW.store(0, std::memory_order_relaxed);
        m_asyncRenderH.store(0, std::memory_order_relaxed);
    }

    // loop-file 由 FILE_LOADED 事件处理器设置（mpv 加载新文件后的可靠时机）。
    // m_loop 由面板的 setLoop() 调用提前设置好正确值。

    // stop() 后渲染线程是停的；load 成功必须拉起（含冷启动首次）
    if (m_mpv && m_mpvGl)
        startRenderThread();

    // stop() 会卸 IMM；播放实例需重新监听声卡热插拔
    if (!m_standby)
        startAudioDeviceWatch();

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
        else if (event->event_id == MPV_EVENT_END_FILE) {
            // 文件结束（含 keep-open 进入暂停后的 stop/replace）。仅诊断日志；
            // 不在此清理 fileLoaded 等：keep-open=yes 时本事件不是「真正卸载文件」，
            // 清理会导致秒切回到刚刚 keep-open 的文件时画面丢失。
        }
        else if (event->event_id == MPV_EVENT_COMMAND_REPLY) {
            // loadfile 已改回同步 mpv_command，不会有 COMMAND_REPLY。
        }
        else if (event->event_id == MPV_EVENT_FILE_LOADED) {
            // 无条件接受：mpv 通知事件不带 reply_userdata，无法用 tag 区分新旧文件。
            // 防邻居帧的屏障是 loadFile 中 stopRenderThread+invalidatePublishedSW
            // （bump pathEpoch）+ 渲染线程 publish 前 m_loadedPath==m_currentPath
            // 校验 + renderer.cpp 按 currentSource 作废 s_videoTex。
            // 任何迟到的上一文件 FILE_LOADED 即便把 fileLoaded 置位，render 线程
            // 的 m_loadedPath==m_currentPath 校验也会拒绝把它 publish 到当前路径下。
            fileLoaded = true;
            // 记录已通过 FILE_LOADED 的 path：publish 块用它做最后一道 belt-and-suspenders。
            if (self)
                self->m_loadedPath = self->m_currentPath;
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
                dbgPrint("[视频] FILE_LOADED: 暂停播放 (pendingPause)\n");
            } else {
                // Explicitly unpause: when transitioning from keep-open EOF state,
                // mpv may inherit the paused state. Force unpause to start playback.
                // 若主线程已 setPaused(false) 清掉 pendingPause，此处也会解暂停，保证自动播放。
                paused = false; int flag=0; mpv_set_property(mpv,"pause",MPV_FORMAT_FLAG,&flag);
                dbgPrint("[视频] FILE_LOADED: 强制取消暂停（确保新文件开始播放）\n");
            }
            // 在 FILE_LOADED 中设置 loop-file：这是 mpv 加载新文件后、file-local option 
            // 已重置为全局默认值的唯一可靠时机。m_loop 由面板的 setLoop() 调用提前设置。
            // - m_loop=true (单文件循环): loop-file=inf → mpv 自动循环
            // - m_loop=false (列表循环/不循环): loop-file=no → 到 EOF 时面板检测并切换
            const char* loopVal = loop ? "inf" : "no";
            mpv_set_property_string(mpv, "loop-file", loopVal);
            dbgPrint("[视频] FILE_LOADED: 应用 loop-file=%s\n", loopVal);
        }
        else if (event->event_id == MPV_EVENT_VIDEO_RECONFIG) {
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
            }
        }
        else if (event->event_id == MPV_EVENT_AUDIO_RECONFIG) {
            // AO 重建完成；current-ao 的 PROPERTY_CHANGE 会同步更新缓存
            dbgPrint("[视频] AUDIO_RECONFIG\n");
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
            else if (strcmp(prop->name, "width") == 0 && prop->format == MPV_FORMAT_INT64) {
                // 无条件接受 width：迟到的旧文件尺寸即便满足 publish 前置条件，
                // 也会被 m_loadedPath==m_currentPath 校验 + pathEpoch 拦下。
                frameW = (int)*(int64_t*)prop->data; hasVideo = true;
            }
            else if (strcmp(prop->name, "height") == 0 && prop->format == MPV_FORMAT_INT64) {
                frameH = (int)*(int64_t*)prop->data;
            }
            else if (strcmp(prop->name, "aid") == 0 && prop->format == MPV_FORMAT_FLAG)
                hasAudio = *(int*)prop->data;
            else if (strcmp(prop->name, "eof-reached") == 0 && prop->format == MPV_FORMAT_FLAG) {
                bool newVal = *(int*)prop->data != 0;
                if (newVal != eofReached) {
                    dbgPrint("[视频] eof-reached 变化: %d -> %d (pos=%.2f, dur=%.2f)\n",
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
                // 不再要求 current-ao==null：WASAPI 可能已死但仍报告 wasapi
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
        m_fileChanged = false;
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

    return true;
}

bool VideoPlayer::copyLatestSW(uint8_t* outPixels, int* outW, int* outH) {
    if (!outW || !outH) return false;
    int readyIdx = m_latestReady.load(std::memory_order_acquire);
    if (readyIdx < 0 || readyIdx > 2) return false;
    const uint64_t pathEp = m_pathEpoch.load(std::memory_order_acquire);
    const uint64_t readyEp = m_readyEpoch.load(std::memory_order_acquire);
    if (readyEp == 0 || readyEp != pathEp) return false;
    FrameBuf& fb = m_frames[readyIdx];
    if (fb.w <= 0 || fb.h <= 0 || fb.pixels.empty()) return false;
    // 出生证比对（同 renderToSW）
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
    return true;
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
    int chap = m_pendingChapter.exchange(-1, std::memory_order_acq_rel);
    if (chap >= 0) {
        int64_t ch = chap;
        mpv_set_property(m_mpv, "chapter", MPV_FORMAT_INT64, &ch);
    }
}

// MIDI 音量: MCI sequencer 不支持 setaudio 命令, 改用 midiOutSetVolume
// 设置所有 MIDI 输出设备 (Microsoft GS Wavetable Synth 等) 的主音量。
// 注意: midiOutSetVolume 需要先 midiOutOpen 获取句柄, 直接用设备ID会失败。
// volPct: 0-100
static void midiApplyVolume(int volPct) {
    if (volPct < 0) volPct = 0;
    if (volPct > 100) volPct = 100;
    DWORD vol = (DWORD)(volPct * 655.35);  // 0..0xFFFF
    DWORD vv = (vol << 16) | vol;          // 低16位左声道, 高16位右声道
    UINT n = midiOutGetNumDevs();
    for (UINT i = 0; i < n; i++) {
        HMIDIOUT h = nullptr;
        if (midiOutOpen(&h, i, 0, 0, CALLBACK_NULL) == MMSYSERR_NOERROR) {
            midiOutSetVolume(h, vv);
            midiOutClose(h);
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
    // MIDI 模式: 投递 seek 到工作线程
    if (m_isMidi) {
        midiSendCmd(MidiCmd::Seek, "", 0, false, seconds);
        m_position = seconds;
        return;
    }
    m_pendingSeekAbsMs.store((int)(seconds * 1000.0 + 0.5), std::memory_order_release);
    kickPendingControls();
}

void VideoPlayer::seekRelative(double delta) {
    // MIDI 模式: 相对跳转 = 当前位置 + delta
    if (m_isMidi) {
        double cur = position();
        midiSendCmd(MidiCmd::Seek, "", 0, false, cur + delta);
        m_position = cur + delta;
        return;
    }
    m_pendingSeekRelMs.store((int)(delta * 1000.0 + (delta >= 0 ? 0.5 : -0.5)),
                             std::memory_order_release);
    m_hasPendingSeekRel.store(true, std::memory_order_release);
    kickPendingControls();
}

void VideoPlayer::setSpeed(double speed) {
    speed = std::max(0.1, std::min(10.0, speed));
    if (std::abs(speed - m_speed) < 0.01) return;
    m_speed = speed;
    // MIDI 模式: 投递 set speed 到工作线程 (MCI set speed 命令)
    if (m_isMidi) {
        midiSendCmd(MidiCmd::SetSpeed, "", 0, false, 0, speed);
        return;
    }
    m_pendingSpeedMilli.store((int)(speed * 1000.0 + 0.5), std::memory_order_release);
    kickPendingControls();
}

double VideoPlayer::position() const {
    if (m_isMidi) {
        // MIDI 模式: 暂停时返回冻结位置, 播放时从工作线程缓存读取
        if (m_midiPaused) return m_midiPausePos;
        return midiQueryPos();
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
    // MIDI 模式: 通过工作线程控制暂停/恢复
    if (m_isMidi) {
        if (paused)
            midiPauseAsync();
        else
            midiResumeAsync();
        return;
    }
    // 清除 pending：预读槽 loadFile(paused=true) 后若已晋升并 setPaused(false)，
    // 迟到的 FILE_LOADED 不得再按 pendingPause 把画面冻住。
    m_pendingPause = paused;
    m_pendingPauseCmd.store(paused ? 1 : 0, std::memory_order_release);
    kickPendingControls();
}

void VideoPlayer::stop() {
    // MIDI 模式: 通过工作线程关闭 MCI 设备
    if (m_isMidi) {
        midiCloseSync();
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
    m_aoReloadPending = false;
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

// ── Chapter list (CUE sheet tracks) ──
int VideoPlayer::chapterCount() {
    if (!m_mpv) return 0;
    if (m_renderThreadRunning.load(std::memory_order_acquire)) return 0;
    std::unique_lock<std::mutex> gate(m_mpvGate, std::try_to_lock);
    if (!gate.owns_lock() || m_renderThreadRunning.load(std::memory_order_relaxed)) return 0;
    int64_t cnt = 0;
    if (mpv_get_property(m_mpv, "chapter-list/count", MPV_FORMAT_INT64, &cnt) < 0) return 0;
    return (int)cnt;
}

bool VideoPlayer::chapterInfo(int idx, char* title, int title_sz, double* startTime) {
    if (!m_mpv || idx < 0) return false;
    if (m_renderThreadRunning.load(std::memory_order_acquire)) return false;
    std::unique_lock<std::mutex> gate(m_mpvGate, std::try_to_lock);
    if (!gate.owns_lock() || m_renderThreadRunning.load(std::memory_order_relaxed)) return false;
    char prop[64];
    // title
    if (title && title_sz > 0) title[0] = 0;
    snprintf(prop, sizeof(prop), "chapter-list/%d/title", idx);
    char* tval = mpv_get_property_string(m_mpv, prop);
    if (tval) { snprintf(title, title_sz, "%s", tval); mpv_free(tval); }
    // start time
    if (startTime) {
        *startTime = 0;
        snprintf(prop, sizeof(prop), "chapter-list/%d/time", idx);
        double t = 0;
        if (mpv_get_property(m_mpv, prop, MPV_FORMAT_DOUBLE, &t) >= 0)
            *startTime = t;
    }
    return true;
}

int VideoPlayer::currentChapter() {
    if (!m_mpv) return -1;
    if (m_renderThreadRunning.load(std::memory_order_acquire)) return -1;
    std::unique_lock<std::mutex> gate(m_mpvGate, std::try_to_lock);
    if (!gate.owns_lock() || m_renderThreadRunning.load(std::memory_order_relaxed)) return -1;
    int64_t ch = -1;
    if (mpv_get_property(m_mpv, "chapter", MPV_FORMAT_INT64, &ch) < 0) return -1;
    return (int)ch;
}

void VideoPlayer::setChapter(int idx) {
    if (!m_mpv || idx < 0) return;
    if (m_renderThreadRunning.load(std::memory_order_acquire)) {
        // 渲染线程活跃：排队 chapter 切换，由 flushPendingControls 消费
        m_pendingChapter.store(idx, std::memory_order_release);
        kickPendingControls();
        return;
    }
    // 渲染线程停着：直接设置
    std::unique_lock<std::mutex> gate(m_mpvGate, std::try_to_lock);
    if (!gate.owns_lock() || m_renderThreadRunning.load(std::memory_order_relaxed)) {
        m_pendingChapter.store(idx, std::memory_order_release);
        return;
    }
    int64_t ch = idx;
    mpv_set_property(m_mpv, "chapter", MPV_FORMAT_INT64, &ch);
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
    dbgPrint("[视频] setVideoEnabled(%d)\n", (int)enabled);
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
        mpv_set_option_string(m_mpv, "demuxer-readahead-secs", "0");
        mpv_set_option_string(m_mpv, "demuxer-max-bytes", "1MiB");
        mpv_set_option_string(m_mpv, "demuxer-max-back-bytes", "0");
        mpv_set_option_string(m_mpv, "vd-lavc-threads", "3");
        mpv_set_option_string(m_mpv, "vid", "1");
        mpv_set_option_string(m_mpv, "screenshot-format", "rgba");
        mpv_set_option_string(m_mpv, "screenshot-vaapi", "no");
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
                mpv_render_context_render(m_ctx, drp);
                mpv_render_context_report_swap(m_ctx);
                return true;
            }
            mpv_event* ev = mpv_wait_event(m_mpv, 0.01);
            if (ev->event_id == MPV_EVENT_SHUTDOWN) break;
        }
        return false;
    }

    bool extract(const std::string& path, int maxDim,
                 std::vector<uint8_t>& outRgba,
                 int& outW, int& outH, int& outOrigW, int& outOrigH,
                 double seekTime = -1.0) {
        outW = outH = outOrigW = outOrigH = 0;
        outRgba.clear();
        if (path.empty() || maxDim <= 0) return false;
        if (!init()) return false;

        // Load file (always reload — different path each time)
        const char* cmd[] = {"loadfile", path.c_str(), "replace", nullptr};
        if (mpv_command(m_mpv, cmd) < 0) return false;
        m_loadedPath = path;

        // Wait for FILE_LOADED + dimensions (aggressive 2s timeout)
        int64_t fw = 0, fh = 0;
        double duration = 0.0;
        bool fileLoaded = false;
        {
            const auto deadline = std::chrono::steady_clock::now() +
                                  std::chrono::milliseconds(1500);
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
        if (!fileLoaded || fw <= 0 || fh <= 0) return false;
        outOrigW = (int)fw;
        outOrigH = (int)fh;

        // Thumbnail render size
        int tw = (int)fw, th = (int)fh;
        if (tw > maxDim || th > maxDim) {
            const double s = std::min((double)maxDim / tw, (double)maxDim / th);
            tw = std::max(1, (int)(tw * s + 0.5));
            th = std::max(1, (int)(th * s + 0.5));
        }

        // Phase 1: Try first frame (fast — no seek needed, mpv loads paused at frame 0)
        if (renderFrame(tw, th, outRgba, 500) && !isMostlyBlank(outRgba)) {
            outW = tw; outH = th;
            return true;
        }

        // Phase 2: First frame black/white → seek to middle keyframe
        // If seekTime explicitly specified, use it; otherwise middle of video
        double seekTarget;
        if (seekTime >= 0.0) seekTarget = seekTime;
        else if (duration > 0.0) seekTarget = duration * 0.5;
        else seekTarget = 3.0;

        char seekStr[32];
        snprintf(seekStr, sizeof(seekStr), "%.3f", seekTarget);
        const char* seekArgs[] = {"seek", seekStr, "absolute+keyframes", nullptr};
        mpv_command(m_mpv, seekArgs);

        // Wait for seek (1.5s timeout — keyframes seek is faster than exact)
        {
            const auto deadline = std::chrono::steady_clock::now() +
                                  std::chrono::milliseconds(1500);
            while (std::chrono::steady_clock::now() < deadline) {
                mpv_render_context_update(m_ctx);
                double tp = -1.0;
                if (mpv_get_property(m_mpv, "time-pos", MPV_FORMAT_DOUBLE, &tp) >= 0 &&
                    fabs(tp - seekTarget) < 2.0)
                    break;
                mpv_event* ev = mpv_wait_event(m_mpv, 0.02);
                if (ev->event_id == MPV_EVENT_SHUTDOWN) break;
            }
        }

        // Render the seeked frame (1.5s timeout)
        if (renderFrame(tw, th, outRgba, 1500) && !isMostlyBlank(outRgba)) {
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
// MIDI 播放模式 — MCI Sequencer (Windows 系统波表合成器)
// 所有 MCI 操作在工作线程中串行执行，避免主线程阻塞。
// ============================================================================

// UTF-8 → ANSI (使用系统代码页, MCI需要ANSI路径)
static bool utf8ToAnsi(const std::string& utf8, std::string& ansi) {
#ifdef _WIN32
    int wlen = MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, nullptr, 0);
    if (wlen <= 0) return false;
    std::wstring ws(wlen - 1, 0);
    MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, ws.data(), wlen);
    int alen = WideCharToMultiByte(CP_ACP, 0, ws.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (alen <= 0) return false;
    ansi.resize(alen - 1);
    WideCharToMultiByte(CP_ACP, 0, ws.c_str(), -1, ansi.data(), alen, nullptr, nullptr);
    return true;
#else
    ansi = utf8;
    return true;
#endif
}

// 检查字符串是否纯ASCII (MCI路径需要)
static bool isPureAscii(const std::string& s) {
    for (unsigned char c : s)
        if (c >= 0x80) return false;
    return true;
}

// MCI 工作线程: 在专用线程中发送 MCI 命令字符串
static MCIERROR midiSendStrOnThread(const char* cmd) {
    MCIERROR err = mciSendStringA(cmd, nullptr, 0, nullptr);
    if (err != 0) {
        char errBuf[256];
        mciGetErrorStringA(err, errBuf, sizeof(errBuf));
        pluginLog("[MCI] 命令失败: %s → %s (err=%u tid=%lu)\n",
                  cmd, errBuf, (unsigned)err, (unsigned long)GetCurrentThreadId());
    }
    return err;
}

// MCI 工作线程: 查询 MCI 状态值 (毫秒)
static double midiQueryValueOnThread(const char* cmd) {
    char ret[64] = {0};
    MCIERROR err = mciSendStringA(cmd, ret, sizeof(ret) - 1, nullptr);
    if (err != 0) return -1;
    return atof(ret);
}

// 固定 alias，所有操作在同一个工作线程
static constexpr const char* MIDI_ALIAS = "fcc_midi";

std::string VideoPlayer::mciPreparePath(const std::string& utf8Path) {
    // 清理旧的临时文件
    if (m_midiHasTemp && !m_midiTempPath.empty()) {
        DeleteFileA(m_midiTempPath.c_str());
        m_midiTempPath.clear();
        m_midiHasTemp = false;
    }

    // 纯ASCII路径直接转换ANSI
    if (isPureAscii(utf8Path)) {
        std::string ansi;
        if (utf8ToAnsi(utf8Path, ansi))
            return ansi;
        return utf8Path; // 转换失败兜底
    }

    // 非ASCII路径: 复制到临时ASCII路径
    char tempDir[MAX_PATH];
    if (!GetTempPathA(MAX_PATH, tempDir)) {
        strcpy_s(tempDir, ".\\");
    }
    static uint32_t s_tempCounter = 0;
    char tempFile[MAX_PATH];
    snprintf(tempFile, sizeof(tempFile), "%sfcc_midi_%lu_%u.mid",
             tempDir, (unsigned long)GetCurrentProcessId(), s_tempCounter++);

    int wlen = MultiByteToWideChar(CP_UTF8, 0, utf8Path.c_str(), -1, nullptr, 0);
    HANDLE hSrc = INVALID_HANDLE_VALUE;
    if (wlen > 0) {
        std::wstring ws(wlen - 1, 0);
        MultiByteToWideChar(CP_UTF8, 0, utf8Path.c_str(), -1, ws.data(), wlen);
        hSrc = CreateFileW(ws.c_str(), GENERIC_READ, FILE_SHARE_READ,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    }
    if (hSrc == INVALID_HANDLE_VALUE) {
        hSrc = CreateFileA(utf8Path.c_str(), GENERIC_READ, FILE_SHARE_READ,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hSrc == INVALID_HANDLE_VALUE) return "";
    }
    HANDLE hDst = CreateFileA(tempFile, GENERIC_WRITE, 0,
                              nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hDst == INVALID_HANDLE_VALUE) {
        CloseHandle(hSrc);
        return "";
    }
    BYTE buf[8192];
    DWORD rd;
    while (ReadFile(hSrc, buf, sizeof(buf), &rd, nullptr) && rd > 0) {
        DWORD wr;
        WriteFile(hDst, buf, rd, &wr, nullptr);
    }
    CloseHandle(hDst);
    CloseHandle(hSrc);

    m_midiTempPath = tempFile;
    m_midiHasTemp = true;
    return tempFile;
}

// ── 工作线程: 串行处理所有 MCI 命令 + 周期位置轮询 ──
// 设计: 使用 wait_for(50ms) 而非永久 wait，空闲时每 50ms 自动轮询播放位置，
// 使 midiQueryPos() 无需投递命令，直接读 m_midiResultPos 原子变量。
void VideoPlayer::midiThreadFunc() {
    pluginLog("[MIDI] 工作线程启动 tid=%lu\n", (unsigned long)GetCurrentThreadId());

    while (m_midiThreadRun) {
        MidiCmd cmd;
        cmd.type = MidiCmd::None;
        {
            std::unique_lock<std::mutex> lk(m_midiMutex);
            m_midiCv.wait_for(lk, std::chrono::milliseconds(50),
                [this] { return m_midiHasCmd || !m_midiThreadRun; });
            if (!m_midiThreadRun) break;
            if (m_midiHasCmd) {
                cmd = m_midiPending;
                m_midiPending.type = MidiCmd::None;
                m_midiHasCmd = false;
            }
        }

        if (cmd.type != MidiCmd::None) {
            // ── 执行命令 ──
            switch (cmd.type) {
            case MidiCmd::Open: {
                pluginLog("[MIDI] 工作线程 Open: %s\n", cmd.path.c_str());
                if (m_midiDevId.load() != 0) {
                    midiSendStrOnThread(("stop " + std::string(MIDI_ALIAS)).c_str());
                    midiSendStrOnThread(("close " + std::string(MIDI_ALIAS)).c_str());
                    m_midiDevId.store(0);
                }
                std::string mciPath = mciPreparePath(cmd.path);
                if (mciPath.empty()) {
                    pluginLog("[MIDI] 路径准备失败\n");
                    m_midiOpenOk.store(false);
                    break;
                }
                char openCmd[1024];
                snprintf(openCmd, sizeof(openCmd),
                         "open \"%s\" type sequencer alias %s", mciPath.c_str(), MIDI_ALIAS);
                MCIERROR err = midiSendStrOnThread(openCmd);
                if (err != 0) {
                    m_midiOpenOk.store(false);
                    break;
                }
                midiSendStrOnThread(("set " + std::string(MIDI_ALIAS) + " time format milliseconds").c_str());
                double len = midiQueryValueOnThread(("status " + std::string(MIDI_ALIAS) + " length").c_str());
                m_midiDuration = (len > 0) ? len / 1000.0 : 0;
                m_midiDevId.store(1);

                if (cmd.startPaused) {
                    if (cmd.startTime > 0) {
                        char playCmd[128];
                        snprintf(playCmd, sizeof(playCmd), "play %s from %d",
                                 MIDI_ALIAS, (int)(cmd.startTime * 1000));
                        midiSendStrOnThread(playCmd);
                    } else {
                        midiSendStrOnThread(("play " + std::string(MIDI_ALIAS)).c_str());
                    }
                    Sleep(20);
                    midiSendStrOnThread(("pause " + std::string(MIDI_ALIAS)).c_str());
                    m_midiPaused = true;
                    m_midiPausePos = cmd.startTime;
                } else {
                    if (cmd.startTime > 0) {
                        char playCmd[128];
                        snprintf(playCmd, sizeof(playCmd), "play %s from %d",
                                 MIDI_ALIAS, (int)(cmd.startTime * 1000));
                        midiSendStrOnThread(playCmd);
                    } else {
                        midiSendStrOnThread(("play " + std::string(MIDI_ALIAS)).c_str());
                    }
                    m_midiPaused = false;
                    m_midiPausePos = 0;
                }
                midiApplyVolume(m_volume);
                m_midiPolling.store(!cmd.startPaused);
                m_midiOpenOk.store(true);
                pluginLog("[MIDI] Open成功: 时长%.1fs %s\n",
                          m_midiDuration, cmd.startPaused ? "(暂停)" : "(播放)");
                break;
            }
            case MidiCmd::Close: {
                pluginLog("[MIDI] 工作线程 Close\n");
                m_midiPolling.store(false);
                if (m_midiDevId.load() != 0) {
                    midiSendStrOnThread(("stop " + std::string(MIDI_ALIAS)).c_str());
                    midiSendStrOnThread(("close " + std::string(MIDI_ALIAS)).c_str());
                    m_midiDevId.store(0);
                }
                m_midiPaused = false;
                m_midiPausePos = 0;
                if (m_midiHasTemp && !m_midiTempPath.empty()) {
                    DeleteFileA(m_midiTempPath.c_str());
                    m_midiTempPath.clear();
                    m_midiHasTemp = false;
                }
                break;
            }
            case MidiCmd::Play: {
                if (m_midiDevId.load() == 0) break;
                if (cmd.startTime > 0) {
                    char playCmd[128];
                    snprintf(playCmd, sizeof(playCmd), "play %s from %d",
                             MIDI_ALIAS, (int)(cmd.startTime * 1000));
                    midiSendStrOnThread(playCmd);
                } else {
                    midiSendStrOnThread(("play " + std::string(MIDI_ALIAS)).c_str());
                }
                m_midiPaused = false;
                m_midiPolling.store(true);
                break;
            }
            case MidiCmd::Stop: {
                if (m_midiDevId.load() == 0) break;
                midiSendStrOnThread(("stop " + std::string(MIDI_ALIAS)).c_str());
                m_midiPolling.store(false);
                break;
            }
            case MidiCmd::Pause: {
                if (m_midiDevId.load() == 0) break;
                double pos = midiQueryValueOnThread(("status " + std::string(MIDI_ALIAS) + " position").c_str());
                m_midiPausePos = (pos > 0) ? pos / 1000.0 : m_midiPausePos;
                midiSendStrOnThread(("pause " + std::string(MIDI_ALIAS)).c_str());
                m_midiPaused = true;
                m_midiPolling.store(false);
                break;
            }
            case MidiCmd::Resume: {
                if (m_midiDevId.load() == 0) break;
                if (m_midiPausePos > 0) {
                    char playCmd[128];
                    snprintf(playCmd, sizeof(playCmd), "play %s from %d",
                             MIDI_ALIAS, (int)(m_midiPausePos * 1000));
                    midiSendStrOnThread(playCmd);
                } else {
                    midiSendStrOnThread(("play " + std::string(MIDI_ALIAS)).c_str());
                }
                m_midiPaused = false;
                m_midiPausePos = 0;
                m_midiPolling.store(true);
                break;
            }
            case MidiCmd::Seek: {
                if (m_midiDevId.load() == 0) break;
                char seekCmd[128];
                snprintf(seekCmd, sizeof(seekCmd), "seek %s to %d",
                         MIDI_ALIAS, (int)(cmd.seekTime * 1000));
                midiSendStrOnThread(seekCmd);
                if (!m_midiPaused) {
                    char playCmd[128];
                    snprintf(playCmd, sizeof(playCmd), "play %s from %d",
                             MIDI_ALIAS, (int)(cmd.seekTime * 1000));
                    midiSendStrOnThread(playCmd);
                } else {
                    m_midiPausePos = cmd.seekTime;
                }
                break;
            }
            case MidiCmd::SetSpeed: {
                if (m_midiDevId.load() == 0) break;
                char spdCmd[64];
                snprintf(spdCmd, sizeof(spdCmd), "set %s speed %d",
                         MIDI_ALIAS, (int)(cmd.speed * 1000));
                midiSendStrOnThread(spdCmd);
                break;
            }
            case MidiCmd::QueryLen: {
                if (m_midiDevId.load() == 0) {
                    m_midiResultPos.store(0);
                    break;
                }
                double len = midiQueryValueOnThread(("status " + std::string(MIDI_ALIAS) + " length").c_str());
                m_midiResultPos.store((len > 0) ? len / 1000.0 : 0);
                break;
            }
            case MidiCmd::QueryPos:
            case MidiCmd::None:
                break;
            }
            m_midiCmdDone.store(true, std::memory_order_release);
            m_midiCv.notify_all();
        } else {
            // ── 空闲: 周期轮询播放位置 ──
            if (m_midiPolling.load() && m_midiDevId.load() != 0) {
                double pos = midiQueryValueOnThread(
                    ("status " + std::string(MIDI_ALIAS) + " position").c_str());
                m_midiResultPos.store((pos > 0) ? pos / 1000.0 : 0);
            }
        }
    }

    // 线程退出前清理
    if (m_midiDevId.load() != 0) {
        midiSendStrOnThread(("stop " + std::string(MIDI_ALIAS)).c_str());
        midiSendStrOnThread(("close " + std::string(MIDI_ALIAS)).c_str());
        m_midiDevId.store(0);
    }
    if (m_midiHasTemp && !m_midiTempPath.empty()) {
        DeleteFileA(m_midiTempPath.c_str());
        m_midiTempPath.clear();
        m_midiHasTemp = false;
    }
    pluginLog("[MIDI] 工作线程退出\n");
}

// ── 主线程接口: 投递命令到工作线程 ──

void VideoPlayer::midiSendCmd(MidiCmd::Type type, const std::string& path,
                              double startTime, bool startPaused,
                              double seekTime, double speed) {
    {
        std::lock_guard<std::mutex> lk(m_midiMutex);
        m_midiPending.type = type;
        m_midiPending.path = path;
        m_midiPending.startTime = startTime;
        m_midiPending.startPaused = startPaused;
        m_midiPending.seekTime = seekTime;
        m_midiPending.speed = speed;
        m_midiHasCmd = true;
        m_midiCmdDone.store(false, std::memory_order_release);
    }
    m_midiCv.notify_one();
}

bool VideoPlayer::midiOpenSync(const std::string& path, double startTime, bool startPaused) {
    m_midiOpenOk.store(false);
    // 投递 Open 命令并等待完成 (Open/Close 必须同步)
    {
        std::unique_lock<std::mutex> lk(m_midiMutex);
        m_midiPending.type = MidiCmd::Open;
        m_midiPending.path = path;
        m_midiPending.startTime = startTime;
        m_midiPending.startPaused = startPaused;
        m_midiHasCmd = true;
        m_midiCmdDone.store(false, std::memory_order_release);
        m_midiCv.notify_one();
        // 等待工作线程完成 (最多等待 10 秒)
        m_midiCv.wait_for(lk, std::chrono::seconds(10), [this] {
            return m_midiCmdDone.load(std::memory_order_acquire) || !m_midiThreadRun;
        });
    }
    return m_midiOpenOk.load();
}

void VideoPlayer::midiCloseSync() {
    if (m_midiDevId.load() == 0) return;
    {
        std::unique_lock<std::mutex> lk(m_midiMutex);
        m_midiPending.type = MidiCmd::Close;
        m_midiHasCmd = true;
        m_midiCmdDone.store(false, std::memory_order_release);
        m_midiCv.notify_one();
        // 等待工作线程完成 (最多等待 10 秒)
        m_midiCv.wait_for(lk, std::chrono::seconds(10), [this] {
            return m_midiCmdDone.load(std::memory_order_acquire) || !m_midiThreadRun;
        });
    }
}

void VideoPlayer::midiPlayAsync(double startTime) {
    midiSendCmd(MidiCmd::Play, "", startTime);
}

void VideoPlayer::midiStopAsync() {
    midiSendCmd(MidiCmd::Stop);
}

void VideoPlayer::midiPauseAsync() {
    midiSendCmd(MidiCmd::Pause);
}

void VideoPlayer::midiResumeAsync() {
    midiSendCmd(MidiCmd::Resume);
}

double VideoPlayer::midiQueryPos() const {
    // 仅读原子变量 (工作线程每 50ms 自动轮询更新)
    return m_midiResultPos.load(std::memory_order_relaxed);
}

double VideoPlayer::midiQueryLenSync() {
    midiSendCmd(MidiCmd::QueryLen);
    // 等待结果
    {
        std::unique_lock<std::mutex> lk(m_midiMutex);
        m_midiCv.wait_for(lk, std::chrono::seconds(2), [this] {
            return m_midiCmdDone.load(std::memory_order_acquire);
        });
    }
    return m_midiResultPos.load(std::memory_order_relaxed);
}

void VideoPlayer::pollMidiState() {
    if (!m_isMidi || m_midiDevId.load() == 0) return;
    if (m_midiPaused) return;
    if (m_eofReached) return;

    // 从工作线程缓存读取位置 (midiQueryPos 投递查询, 返回上次结果)
    double pos = midiQueryPos();
    double dur = m_midiDuration > 0 ? m_midiDuration : 0;
    m_position = pos;

    if (dur > 0 && pos >= dur - 0.1) {
        if (m_midiLoop) {
            // 单曲循环: 回到开头重新播放
            midiSendCmd(MidiCmd::Seek, "", 0, false, 0);
            m_position = 0;
            m_eofReached = false;
        } else {
            // 播放结束 (不循环): 标记EOF
            m_eofReached = true;
            m_paused = true;
            m_midiPaused = true;
        }
    }
}