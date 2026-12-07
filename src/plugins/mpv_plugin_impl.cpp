// ============================================================================
// fcc MPV Plugin Implementation — wraps VideoPlayer with C API
// This file is compiled into fcc_mpv_plugin.dll
// ============================================================================
#include "crt_safe.h"
#include "mpv_plugin_api.h"
#include "fcc_plugin_api.h"
#include "video_player.h"
#include "music_cover.h"
#include "music_lyrics.h"
#include "midi_parser.h"
#include "../log.h"
#include "../cpu_idle.h"
#include "../image_meta.h"

#include <exception>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <cmath>
#include <thread>
#include <chrono>
#include <string>
#include <vector>
#include <cstdint>
#include <deque>
#include <mutex>
#include <condition_variable>
#include <atomic>
#include <fstream>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#ifndef _WIN32
bool fccPluginWaitDx11Copies(int) { return true; }
#endif

// ============================================================================
// 全局封面浏览器（单例：同一时间只有一个活跃的音乐播放器）
// ============================================================================

static uint64_t nowMs() {
#ifdef _WIN32
    return GetTickCount64();
#else
    using namespace std::chrono;
    return (uint64_t)duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
#endif
}

static MusicCover s_coverBrowser;
static MusicLyrics s_lyrics;
// (异步封面构建线程已移除: build 现为零解码同步构建(典型<50ms),
//  切歌同帧完成 构建→恢复选择→一次性推送, 不再有异步中间态)

static VideoPluginHandle* s_activeHandle = nullptr;
// 由 video_player.cpp 提供：关闭全局活跃MIDI设备
void vp_forceCloseGlobalMidi();
static bool s_coverOverrideActive = false;
static bool s_coverForceNone = false;
static const FccHostApi* s_hostApi = nullptr;

void fccPluginGetDx11Device(void** device, void** context) {
    if (s_hostApi && s_hostApi->get_dx11_device)
        s_hostApi->get_dx11_device(device, context);
    else {
        if (device) *device = nullptr;
        if (context) *context = nullptr;
    }
}

// #2665 wid视频窗整合桥 — 主窗HWND(位置同步/z序/输入转发锚点)与
// 视频显示矩形(主窗客户区坐标系)。老宿主(version<45)返回空/零。
void* fccPluginGetMainHwnd() {
    if (s_hostApi && s_hostApi->version >= 45 && s_hostApi->get_main_hwnd)
        return s_hostApi->get_main_hwnd();
    return nullptr;
}
void fccPluginGetVideoRect(float* x, float* y, float* w, float* h) {
    if (x) *x = 0; if (y) *y = 0; if (w) *w = 0; if (h) *h = 0;
    if (s_hostApi && s_hostApi->image_get_rect)
        s_hostApi->image_get_rect(x, y, w, h);
}
// #2665 viewer逻辑视口尺寸(viewer坐标系=逻辑像素) — wid窗逻辑→客户像素
// 换算用(与宿主wdAvoidImageRect同款公式: sc=ClientW/screenW, DPI≠100%时≠1)。
// 老宿主或无效时返回false(调用方按1:1处理)。
bool fccPluginGetViewerSize(int* w, int* h) {
    if (w) *w = 0;
    if (h) *h = 0;
    if (s_hostApi && s_hostApi->viewer_get_screen_size) {
        s_hostApi->viewer_get_screen_size(w, h);
        return w && h && *w > 0 && *h > 0;
    }
    return false;
}

// #9640: GL初始化串行锁桥 — 详见fcc_plugin_api.h v36注释(视频插件GL ctx
// 创建/rc_create与宿主粒子worker窗口创建在NV驱动全局锁上互踢根治)。
// 老宿主(version<36)或无API时返回false, 调用方无锁直跑(旧观感兼容)。
bool fccPluginGpuInitLockAcquire(int timeoutMs) {
    if (s_hostApi && s_hostApi->version >= 36 && s_hostApi->gpu_init_lock_acquire)
        return s_hostApi->gpu_init_lock_acquire(timeoutMs);
    return false;
}
void fccPluginGpuInitLockRelease() {
    if (s_hostApi && s_hostApi->version >= 36 && s_hostApi->gpu_init_lock_release)
        s_hostApi->gpu_init_lock_release();
}
// #9640: GL窗口创建阶段门 — mpv装载(解码器探测的驱动级D3D/CUDA创建)须
// 排在宿主粒子worker窗口创建之后(并发=NV驱动全局锁互踢, 实测CreateWindow
// 8.7~13.7s+主线程消息泵7.7~12.7s忙碌)。老宿主无门时立即放行(旧行为)。
bool fccPluginGlWindowPhaseWait(int timeoutMs) {
    if (s_hostApi && s_hostApi->version >= 36 && s_hostApi->gl_window_phase_wait)
        return s_hostApi->gl_window_phase_wait(timeoutMs);
    return true;
}
// #9640: GL初始化风暴标记 — rc_create/lite-GL创建驱动争用窗口内成对调用,
// 宿主风暴期跳过SetWindowRgn(DWM同步卡死+win32k锁饿死主线程消息泵根治)。
void fccPluginGlStormBegin() {
    if (s_hostApi && s_hostApi->version >= 36 && s_hostApi->gl_storm_begin)
        s_hostApi->gl_storm_begin();
}
void fccPluginGlStormEnd() {
    if (s_hostApi && s_hostApi->version >= 36 && s_hostApi->gl_storm_end)
        s_hostApi->gl_storm_end();
}

// #9707/#9710: 看门狗心跳桥 — mpv渲染线程等插件线程经此注册/心跳。
// 宿主侧relaxed原子(x86普通mov零成本)。老宿主(version<38)返回-1,
// beat(-1)由调用方判掉(video_player侧inline守卫)。
int fccWatchdogRegister(const char* name, const char* entry, unsigned timeoutMs) {
    if (s_hostApi && s_hostApi->version >= 38 && s_hostApi->watchdog_register)
        return s_hostApi->watchdog_register(name, entry, timeoutMs);
    return -1;
}
void fccWatchdogBeat(int slot) {
    if (slot < 0) return;
    if (s_hostApi && s_hostApi->version >= 38 && s_hostApi->watchdog_beat)
        s_hostApi->watchdog_beat(slot);
}
void fccWatchdogUnregister(int slot) {
    if (slot < 0) return;
    if (s_hostApi && s_hostApi->version >= 38 && s_hostApi->watchdog_unregister)
        s_hostApi->watchdog_unregister(slot);
}
void fccWatchdogSetTimeout(int slot, unsigned ms) {
    if (slot < 0) return;
    if (s_hostApi && s_hostApi->version >= 38 && s_hostApi->watchdog_set_timeout)
        s_hostApi->watchdog_set_timeout(slot, ms);
}

#ifdef _WIN32
bool fccPluginWaitDx11Copies(int maxMs) {
    if (!s_hostApi || !s_hostApi->dx11_copy_issued || !s_hostApi->dx11_copy_completed)
        return true;
    const uint64_t n = s_hostApi->dx11_copy_issued();
    if (s_hostApi->dx11_copy_completed() >= n)
        return true;
    const DWORD t0 = GetTickCount();
    const DWORD budget = maxMs > 0 ? (DWORD)maxMs : 0;
    while (s_hostApi->dx11_copy_completed() < n) {
        if (GetTickCount() - t0 > budget)
            return false;
        Sleep(0);
    }
    return true;
}
#endif

// 延迟持久化封面标签
static std::pair<std::string, std::string> s_pendingSaveLabel;
static double s_saveLabelTimer = 0.0;
static double s_lastPluginUpdateTime = 0.0;

// 用户主动选择标志：仅当用户从封面按钮弹出框中主动选择封面时设为 true。
// std_plugin_update() 据此决定是否持久化 music_cover_label 到 .fcc.json。
// 自动选择（build默认、切歌恢复、右键翻页等）不会设置此标志。
static bool s_userSelectedCover = false;

// 预读内存：实时「一半当前空闲物理内存」预算（见 videoPrefetchMemBudgetBytes），不写死 GB。

static size_t systemAvailPhys() {
    return systemAvailPhysBytes();
}

// Plugin logging via host API (DLL's own dbgPrint is inactive)
// Writes to %TEMP%\fcc_plugin.log — ONLY when the host enabled logging
// (--debug/--log):
// no log output by default.
static FILE* getPluginLogFile() {
    static FILE* s_logFile = []() -> FILE* {
        // Follow host log switch: the DLL's own g_debugEnabled copy is
        // independent from the exe, so query the host via has_arg().
        if (s_hostApi && s_hostApi->has_arg) {
            bool on = s_hostApi->has_arg("--debug") || s_hostApi->has_arg("--log");
            if (!on) return nullptr;
        } else {
            return nullptr; // no host API yet -> no logging
        }
        char tmpDir[MAX_PATH];
        if (!GetTempPathA(MAX_PATH, tmpDir)) return nullptr;
        char logPath[MAX_PATH];
        snprintf(logPath, sizeof(logPath), "%sfcc_plugin.log", tmpDir);
        // 新建/空文件先写 UTF-8 BOM — 中文 Windows 记事本等默认按
        // ANSI(GBK) 解码无 BOM 的 UTF-8, 中文日志全乱码。
        WIN32_FILE_ATTRIBUTE_DATA fad;
        bool fresh = !GetFileAttributesExA(logPath, GetFileExInfoStandard, &fad) ||
                     (fad.nFileSizeHigh == 0 && fad.nFileSizeLow == 0);
        FILE* f = fcc::fileOpen(logPath, "a");
        if (f && fresh) fwrite("\xEF\xBB\xBF", 1, 3, f);
        return f;
    }();
    return s_logFile;
}

// Host log switch (same flags as getPluginLogFile). Checked per call so
// pluginLog called before init() stays silent.
static bool pluginLogEnabled() {
    if (!s_hostApi || !s_hostApi->has_arg) return false;
    return s_hostApi->has_arg("--debug") || s_hostApi->has_arg("--log");
}

// Write UTF-8 buf to stderr. Pipe protocol is unified UTF-8:
// fcc_cli.exe decodes with CP_UTF8 and renders via WriteConsoleW (code-page
// independent). This replaces the old UTF-8->ACP conversion which broke when
// the console was not GBK or when mixed with other UTF-8 writers.
static void pluginLogWriteStderr(const char* buf, int n) {
    fwrite(buf, 1, (size_t)n, stderr);
    fflush(stderr);
}

void pluginLog(const char* fmt, ...) {
    // Default OFF: only log when host command line has a log flag
    if (!pluginLogEnabled()) return;
    char buf[4096];
    va_list args;
    va_start(args, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    if (n <= 0) return;
    // stderr (encoding-aware)
    pluginLogWriteStderr(buf, n);
    // Temp log file (same switch as stderr)
    FILE* f = getPluginLogFile();
    if (f) { fputs(buf, f); fflush(f); }
    // Also via host API if available
    if (s_hostApi && s_hostApi->log) {
        s_hostApi->log("%s", buf);
    }
}

// Get embedded fcc.jpg data from host API
bool getEmbeddedFccPng(const uint8_t** outData, int* outSize) {
    if (!s_hostApi || !s_hostApi->get_embedded_resource) return false;
    auto* data = s_hostApi->get_embedded_resource("fcc.jpg", outSize);
    if (data && outSize && *outSize > 0) {
        *outData = data;
        return true;
    }
    return false;
}

// 多实例预读池：槽数 = 一半空闲核；内存 = 一半当前空闲物理内存（均动态，不写死）。
// 预读内容仅续播点附近约数秒（见 VideoPlayer::setDemuxerProfile）。
// 重活（init/loadFile）在后台线程执行，避免切视频时主线程卡死。
enum class SlotState : uint8_t { Idle = 0, Loading = 1, Ready = 2, Busy = 3 };

struct PrefetchSlot {
    VideoPlayer* vp = nullptr;
    uint64_t lastUsedMs = 0;
    SlotState state = SlotState::Idle;
    std::string path; // 与 vp->currentPath 同步，Loading 期间也可匹配
    uint64_t loadId = 0; // 每次开始 load 递增；完成后校验，防止下标错位/过期加载
};

static bool slotImmutable(SlotState s) {
    return s == SlotState::Loading || s == SlotState::Busy;
}

struct PrefetchReq {
    std::string path;
    double startTime = -1.0;
};

struct VideoPluginHandle {
    std::vector<PrefetchSlot> slots;
    VideoPlayer* player = nullptr; // == slots[activeIdx].vp，兼容旧调用点
    int activeIdx = 0;
    bool useDx11 = false;
    bool inited = false;
    std::mutex poolMu;
    /// 切目录/快速导航时递增：作废进行中的预读 load
    std::atomic<uint64_t> prefetchEpoch{0};

    // 延迟销毁队列 — 驱逐的预读实例(mpv_terminate_destroy 实测
    // 50-150ms)移交 prefetch worker 后台销毁, 主线程(每次切换的
    // evictLruUntilMemoryOk 调用点)只摘链入队, 零阻塞。
    std::mutex disposeMu;
    std::vector<VideoPlayer*> disposeQ;

    // 异步预读队列（仅非活跃槽；主线程只 enqueue）
    std::mutex qMu;
    std::condition_variable qCv;
    std::deque<PrefetchReq> q;
    std::thread worker;
    std::atomic<bool> workerStop{false};
    std::atomic<bool> workerStarted{false};

    // (#2608) Ready 槽的延迟AO预恢复队列 — 预读装载钉 null 的槽在 Ready 后
    // 由 worker 到期(2.5s)在后台重建真AO链：链重建(实测~800ms)发生在
    // parked槽自己的核心线程上不可见，用户切过去时AO已就绪 → promote 零等待。
    // slotIdx+loadId 双键校验，槽被复用/驱逐即放弃。qMu 保护。
    struct AoPrewarm { int64_t dueMs; int slotIdx; uint64_t loadId; };
    std::vector<AoPrewarm> aoPrewarms;

    /// 「当前焦点集合」（current, current±1）。
    /// 由 vp_prefetch_focus 写入；prefetchDoSync 完成后据此判断是否丢弃
    /// 已不再相关的过时 load（胶片条远跳后最常见的卡顿来源）。
    /// 独立小锁，避免与 poolMu/qMu 嵌套（worker 持 poolMu 时可安全读取）。
    std::mutex focusMu;
    std::vector<std::string> focusPaths;
    /// focusGen 仅用于诊断：每次更新 focus 集合时递增。
    std::atomic<uint64_t> focusGen{0};

    VideoPlayer* active() const {
        if (activeIdx < 0 || activeIdx >= (int)slots.size()) return nullptr;
        return slots[activeIdx].vp;
    }
    void syncPlayerPtr() { player = active(); }
    void touch(int idx) {
        if (idx >= 0 && idx < (int)slots.size())
            slots[idx].lastUsedMs = nowMs();
    }
};

/// path 是否在 focus 集合内。
/// focus 集合为空时返回 true（视为"未指定焦点"，不丢弃），
/// 避免 cold-start / 非 prefetchNeighborMedia 路径
/// （如从 Windows 资源管理器直接双击进入）误杀刚加载好的当前文件。
static bool pathInFocus(VideoPluginHandle* h, const std::string& path) {
    if (!h) return true;
    std::lock_guard<std::mutex> lk(h->focusMu);
    if (h->focusPaths.empty()) return true;
    for (const auto& p : h->focusPaths) {
        if (p == path) return true;
    }
    return false;
}

// ── 延迟销毁队列 ─────────────────────────────────────────────────────────
// mpv_terminate_destroy 需要 join mpv 内部全部线程(实测 50-150ms), 在主线程
// 执行即切换卡顿; 移交 prefetch worker 后台销毁(退出路径同步排空)。
static void queueDisposePlayer(VideoPluginHandle* h, VideoPlayer* vp) {
    if (!h || !vp) return;
    std::lock_guard<std::mutex> lk(h->disposeMu);
    h->disposeQ.push_back(vp);
}

static void drainDisposeQueue(VideoPluginHandle* h) {
    if (!h) return;
    std::vector<VideoPlayer*> batch;
    {
        std::lock_guard<std::mutex> lk(h->disposeMu);
        if (h->disposeQ.empty()) return;
        batch.swap(h->disposeQ);
    }
    for (VideoPlayer* vp : batch) {
        if (!vp) continue;
        try { vp->shutdown(); } catch (...) { LOGW("[mpv] drainDisposeQueue: vp->shutdown 异常\n"); }
        delete vp;
    }
    dbgPrint("[视频] #1918 后台销毁预读槽 x%zu (离主线程)\n", batch.size());
}

static size_t poolTrackedBytes(const VideoPluginHandle* h) {
    if (!h) return 0;
    size_t sum = 0;
    for (const auto& s : h->slots)
        if (s.vp) sum += s.vp->estimateMemoryBytes();
    return sum;
}

static bool systemMemoryOk(const VideoPluginHandle* h) {
    return videoPrefetchMemoryOk(poolTrackedBytes(h));
}

static int findSlotByPathLocked(VideoPluginHandle* h, const char* path, bool includeActive,
                                bool readyOnly) {
    if (!h || !path) return -1;
    for (int i = 0; i < (int)h->slots.size(); ++i) {
        if (!includeActive && i == h->activeIdx) continue;
        if (h->slots[i].path != path) continue;
        if (readyOnly && h->slots[i].state != SlotState::Ready) continue;
        return i;
    }
    return -1;
}

static int findSlotByPath(VideoPluginHandle* h, const char* path, bool includeActive) {
    return findSlotByPathLocked(h, path, includeActive, false);
}

/// 续播：startTime>=0 跳到切出点；<0 表示无进度 → 从头。
/// 已在目标附近则不 seek：absolute+exact 在高码率上会卡数秒（画面停在旧帧）。
static void applyResumePosition(VideoPlayer* p, double startTime, bool forceSeek = false) {
    if (!p) return;
    const double target = (startTime >= 0.0) ? startTime : 0.0;
    if (!forceSeek && p->firstFrameReady()) {
        const double cur = p->position();
        if (std::fabs(cur - target) < 0.5) {
            dbgPrint("[视频] 续播跳过 seek (cur=%.2f target=%.2f)\n", cur, target);
            return;
        }
    }
    p->seek(target);
}

static bool poolNeedsEvict(const VideoPluginHandle* h) {
    if (!h) return false;
    if ((int)h->slots.size() > videoPrefetchPoolCapacity()) return true;
    return !systemMemoryOk(h);
}

/// 驱逐最久未用的非活跃槽。持锁进入；实例销毁移交 worker 后台队列
/// （mpv_terminate_destroy 50-150ms 不阻塞主线程），无需再解锁/加锁。
static void evictLruUntilMemoryOk(VideoPluginHandle* h, std::unique_lock<std::mutex>& lk) {
    if (!h) return;
    while (!h->workerStop.load(std::memory_order_acquire) &&
           poolNeedsEvict(h) && h->slots.size() > 1) {
        int victim = -1;
        uint64_t oldest = UINT64_MAX;
        for (int i = 0; i < (int)h->slots.size(); ++i) {
            if (i == h->activeIdx) continue;
            if (slotImmutable(h->slots[i].state)) continue;
            if (h->slots[i].lastUsedMs < oldest) {
                oldest = h->slots[i].lastUsedMs;
                victim = i;
            }
        }
        if (victim < 0) break;
        PrefetchSlot& s = h->slots[victim];
        size_t freed = s.vp ? s.vp->estimateMemoryBytes() : 0;
        dbgPrint("[视频] 驱逐预读槽#%d path=%s tracked=%.1fMB avail=%.1fMB slots=%d/%d\n",
                 victim,
                 (s.vp && !s.vp->currentPath().empty()) ? s.vp->currentPath().c_str() : "(empty)",
                 freed / (1024.0 * 1024.0),
                 systemAvailPhys() / (1024.0 * 1024.0),
                 (int)h->slots.size() - 1, videoPrefetchPoolCapacity());
        VideoPlayer* doomed = s.vp;
        s.vp = nullptr;
        h->slots.erase(h->slots.begin() + victim);
        if (victim < h->activeIdx)
            h->activeIdx--;
        h->syncPlayerPtr();
        // mpv_terminate_destroy(join 内部线程 50-150ms)移交 worker
        // 后台销毁 — 主线程(切换路径)只摘链, 不被阻塞。持锁进入亦安全
        // (disposeMu 独立于 poolMu, 批量销毁在锁外由 worker 执行)。
        queueDisposePlayer(h, doomed);
        // 槽已从池中移除, tracked 内存账目立减; 实际释放由 worker 异步完成
    }
}

/// 复用最久未用的非活跃、非 Loading 槽（覆盖其文件）。
static int pickLruStandbySlot(VideoPluginHandle* h) {
    if (!h) return -1;
    int victim = -1;
    uint64_t oldest = UINT64_MAX;
    for (int i = 0; i < (int)h->slots.size(); ++i) {
        if (i == h->activeIdx) continue;
        if (slotImmutable(h->slots[i].state)) continue;
        if (h->slots[i].lastUsedMs < oldest) {
            oldest = h->slots[i].lastUsedMs;
            victim = i;
        }
    }
    return victim;
}

/// 抢占最久未用的 Loading 非活跃槽（胶片条远跳 / 快速←→ 时丢掉过期预读）
static int pickLruLoadingStandbySlot(VideoPluginHandle* h) {
    if (!h) return -1;
    int victim = -1;
    uint64_t oldest = UINT64_MAX;
    for (int i = 0; i < (int)h->slots.size(); ++i) {
        if (i == h->activeIdx) continue;
        if (h->slots[i].state != SlotState::Loading || !h->slots[i].vp) continue;
        if (h->slots[i].lastUsedMs < oldest) {
            oldest = h->slots[i].lastUsedMs;
            victim = i;
        }
    }
    return victim;
}

/// 找可复用的空闲槽（已 stop / 无路径），或在内存/槽位允许时新建
static int acquireStandbySlot(VideoPluginHandle* h, std::unique_lock<std::mutex>& lk) {
    if (!h || !h->inited) return -1;
    if (h->workerStop.load(std::memory_order_acquire)) return -1;

    // 1) 复用已有 Idle/空路径 非活跃槽
    for (int i = 0; i < (int)h->slots.size(); ++i) {
        if (i == h->activeIdx) continue;
        if (slotImmutable(h->slots[i].state)) continue;
        VideoPlayer* vp = h->slots[i].vp;
        if (vp && (h->slots[i].state == SlotState::Idle || h->slots[i].path.empty())) {
            h->touch(i);
            return i;
        }
    }

    // 2) 超硬上限或内存紧：驱逐后复用 LRU（禁止再 new）
    if ((int)h->slots.size() >= videoPrefetchPoolCapacity() || !systemMemoryOk(h))
        evictLruUntilMemoryOk(h, lk);

    if (h->workerStop.load(std::memory_order_acquire)) return -1;

    for (int i = 0; i < (int)h->slots.size(); ++i) {
        if (i == h->activeIdx) continue;
        if (slotImmutable(h->slots[i].state)) continue;
        VideoPlayer* vp = h->slots[i].vp;
        if (vp && (h->slots[i].state == SlotState::Idle || h->slots[i].path.empty())) {
            h->touch(i);
            return i;
        }
    }

    // 3) 已达硬上限 / 仍紧：覆盖最久未用 Ready 槽
    if ((int)h->slots.size() >= videoPrefetchPoolCapacity() || !systemMemoryOk(h)) {
        int victim = pickLruStandbySlot(h);
        if (victim >= 0) {
            h->touch(victim);
            return victim;
        }
        // Ready 都被钉住时，抢占过期 Loading，否则 ±1 永远排不上
        victim = pickLruLoadingStandbySlot(h);
        if (victim >= 0) {
            PrefetchSlot& s = h->slots[victim];
            VideoPlayer* vp = s.vp;
            s.loadId++;
            s.state = SlotState::Busy;
            s.path.clear();
            lk.unlock();
            try { if (vp) vp->stop(); } catch (...) { LOGW("[mpv] 抢占LRU预读槽: vp->stop 异常\n"); }
            lk.lock();
            if (victim < (int)h->slots.size() && h->slots[victim].vp == vp) {
                h->slots[victim].state = SlotState::Idle;
                h->slots[victim].path.clear();
                h->touch(victim);
                return victim;
            }
            return -1;
        }
        return -1;
    }

    // 4) 未满且内存允许：锁外新建
    return -2;
}

static int createStandbySlotUnlocked(VideoPluginHandle* h) {
    if (!h || h->workerStop.load(std::memory_order_acquire)) return -1;
    {
        std::lock_guard<std::mutex> lk(h->poolMu);
        if ((int)h->slots.size() >= videoPrefetchPoolCapacity())
            return -1;
    }
    auto* vp = new VideoPlayer();
    if (!vp->init(h->useDx11, true)) {
        delete vp;
        dbgPrint("[video] prefetch instance init failed\\n");
        return -1;
    }
    if (h->workerStop.load(std::memory_order_acquire) || !systemMemoryOk(h)) {
        dbgPrint("[video] prefetch init aborted: stop or below reserve\\n");
        vp->shutdown();
        delete vp;
        return -1;
    }
    {
        std::lock_guard<std::mutex> lk(h->poolMu);
        if (h->workerStop.load(std::memory_order_acquire) ||
            (int)h->slots.size() >= videoPrefetchPoolCapacity()) {
            // 已满或退出：不要再挂进池
        } else {
            PrefetchSlot slot;
            slot.vp = vp;
            slot.lastUsedMs = nowMs();
            slot.state = SlotState::Idle;
            slot.path.clear();
            h->slots.push_back(slot);
            int idx = (int)h->slots.size() - 1;
            dbgPrint("[video] prefetch pool size=%d tracked=%.1fMB avail=%.1fMB (cap=%d)\\n",
                     (int)h->slots.size(),
                     poolTrackedBytes(h) / (1024.0 * 1024.0),
                     systemAvailPhys() / (1024.0 * 1024.0),
                     videoPrefetchPoolCapacity());
            return idx;
        }
    }
    vp->shutdown();
    delete vp;
    return -1;
}


static int findSlotIndexByVp(VideoPluginHandle* h, VideoPlayer* vp);

static bool promoteSlot(VideoPluginHandle* h, std::unique_lock<std::mutex>& lk,
                        int toIdx, double startTime, bool startPaused) {
    if (!h || toIdx < 0 || toIdx >= (int)h->slots.size() || toIdx == h->activeIdx)
        return false;
    VideoPlayer* from = h->active();
    VideoPlayer* to = h->slots[toIdx].vp;
    if (!from || !to) return false;
    // tryPromote 已要求 Ready；Busy/Loading 不可晋升
    if (h->slots[toIdx].state != SlotState::Ready)
        return false;

    // #9640/#9666: 同路径去重 — 活跃槽已装载/正在装载与晋升槽相同的文件
    // (EOF 自动切歌竞态: 0.3s 冷加载兜底先在 from 上 loadFile, 预读槽稍后
    // Ready 又 promote)。若照常换槽: from 被 demote(pending pause+mute) 而
    // 其 loadfile 仍在途, FILE_LOADED 落在被降级槽 → 活跃槽暂停+volume=0
    // 卡死(实测切歌后 paused=true、设 100 仍静音)。此时 promote 冗余: 不换
    // 槽不降级, to 保持 Ready 复用, from 的加载按冷加载语义自然恢复音量/播放。
    if (from->currentPath() == to->currentPath()) {
        dbgPrint("[视频] promote 同路径跳过(活跃槽已受理同文件): %s\n",
                 to->currentPath().c_str());
        return true;
    }

    const int vol = from->volume();
    const bool loop = from->loop();
    const double speed = from->speed();
    const int demotedIdx = h->activeIdx;

    // (#2608) promote 分段计时 — 切换场景主线程阻塞定位(实测 Ready 晋升
    // 单帧卡 ~450ms); >15ms 的段打印, 常态安静。
    const auto promoteNowMs = [] {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::steady_clock::now().time_since_epoch())
            .count();
    };
    const int64_t tPromote0 = promoteNowMs();
    int64_t tPromotePrev = tPromote0;
    const char* segName = "vol/loop/speed读取";
    auto promoteSeg = [&](const char* next) {
        const int64_t now = promoteNowMs();
        if (now - tPromotePrev > 15)
            dbgPrint("[视频] promote分段[%s] %dms\n", segName,
                     (int)(now - tPromotePrev));
        segName = next;
        tPromotePrev = now;
    };

    // 钉住两端：解锁后预读/驱逐不得复用或 delete 这两个实例（否则 UAF → Del 二次崩）
    h->slots[demotedIdx].state = SlotState::Busy;
    h->slots[toIdx].state = SlotState::Busy;
    h->activeIdx = toIdx;
    h->syncPlayerPtr();
    s_activeHandle = h;
    h->touch(demotedIdx);
    h->touch(toIdx);

    lk.unlock();
    promoteSeg("锁内钉住");

    // ── 主线程零阻塞降级/晋升 ─────────────────────────────────────────────
    // 降级/晋升动作若同步串行在主线程(join 渲染线程 end() fence 等待 +
    // 主线程 GL + CloseDevice + 首次 probe 含 D3D11CreateDevice+OpenDevice+
    // 64x64 试配)会造成切换卡顿; 连切时 NV 设备开关抖动还会触发 GL
    // 队列楔死(楔死→主线程 recover→看门狗 replace 冻结→全会话降级 SW)。
    // 新时序: ①降级动作全部异步 — pause/mute 走 pending 队列(from 渲染线程
    // ~1ms 内 flush), GL 降级由 from 自己的渲染线程 in-thread 执行后自停靠;
    // ②晋升槽 Ready 时已自停靠(join≈0)且保留锁存首帧 → 主线程立即经 SW 管线
    // 显示, GPU interop 升级在 to 的渲染线程后台完成(全局 NV 设备时序保证
    // 「先关后开」, 详见 video_gpu_dx11)后由 GPU 帧无缝接管。
    from->setPaused(true);       // pending: from 渲染线程消费(停靠前 flush)
    from->setOutputMuted(true);  // pending(勿 setVolume(0) 抹掉用户音量记忆)
#ifdef _WIN32
    if (from->gpuWedgeTripped()) {
        // 楔死槽的渲染线程停靠在 wedge 循环无法消费降级请求: 同步 join
        // (≤50ms — 循环检查 running) + recoverFromGpuWedge 完整拆除楔死上下文
        // 并重建 SW 管线(该槽后续可正常复用, 不依赖主线程 acquire hook)。
        from->pauseRenderThread();
        from->recoverFromGpuWedge();
    }
#endif
    from->requestGpuDemote();    // 渲染线程: in-thread downgrade(关NV设备) + 自停靠
    from->setStandbyMode(true, true); // 优先级 BELOW_NORMAL + demux 减档(pending)
    promoteSeg("from降级");

    // 晋升槽: Ready 预读槽渲染线程已自停靠 → join≈0; 保留锁存帧(不 invalidate)
    // → 主线程立即显示锁存首帧, GPU 升级期间 lite latch 帧无缝续供。
    to->parkRenderThreadKeepFrames();
    promoteSeg("to停靠join");
    if (to->isMidiMode())
        pluginLog("[视频] promote MIDI槽: path=%s paused=%d\n",
                  to->currentPath().c_str(), (int)to->m_midiPaused);
#ifdef _WIN32
    const bool toUsable = to->mpvFileMatchesCurrent() && !to->gpuWedgeTripped();
#else
    const bool toUsable = to->mpvFileMatchesCurrent();
#endif
    if (!toUsable) {
        dbgPrint("[视频] promote 拒绝：槽内 mpv 文件与目标不一致/槽已楔死，改走 cold load: %s\n",
                 to->currentPath().c_str());
        to->clearPathState();
        // 回滚：to 保持 Idle（path 已不可信），from 复位为原 active。
        // from 未被 join、未同步降 GL — 恢复播放态即可; 异步 demote 若已落地,
        // requestGpuUpgrade 让其渲染线程 in-thread 升回(全局时序保证安全)。
        h->activeIdx = demotedIdx;
        h->syncPlayerPtr();
        s_activeHandle = h;
        h->slots[toIdx].state = SlotState::Idle;
        h->slots[toIdx].path.clear();
        h->slots[demotedIdx].state = from->currentPath().empty() ? SlotState::Idle : SlotState::Ready;
        if (!from->currentPath().empty())
            h->slots[demotedIdx].path = from->currentPath();
        // from 的渲染线程可能已消费 demote(自停靠) — 拉回播放态并恢复
        if (!from->currentPath().empty()) {
            from->setStandbyMode(false, true);
            from->setOutputMuted(false);
            from->requestGpuUpgrade();
            from->resumeRenderThread();
            from->setPaused(false); // 覆盖 demote 排队的 pause(pending 后写胜出)
        }
        return false;
    }
    to->setStandbyMode(false, true); // 含 demux 播放档(pending) + HIGHEST 优先级
    promoteSeg("setStandbyMode");
    to->setStandbyAudioNull(false);  // (#2608) 恢复真AO(wasapi后台开, 视频即时显示)
    promoteSeg("setStandbyAudioNull");
    to->requestGpuUpgrade();         // 渲染线程: vd-lavc-threads=0 + upgradeNv + 看门狗
    promoteSeg("requestGpuUpgrade");
    to->resumeRenderThread();        // 拉起线程(启动即消费 Upgrade 请求)
    promoteSeg("resumeRenderThread");
    to->setOutputMuted(false);
    to->applyVolumeNow(vol);
    promoteSeg("unmute+volume");
    to->setLoop(loop);
    to->setSpeed(speed);
    to->markFileChanged();
    promoteSeg("loop/speed/markChanged");
    applyResumePosition(to, startTime, false);
    promoteSeg("applyResumePosition");
    to->setPaused(startPaused);
    if (!startPaused)
        to->setPaused(false);
    promoteSeg("setPaused");
    lk.lock();
    promoteSeg("relock");

    const int fromIdx = findSlotIndexByVp(h, from);
    const int newToIdx = findSlotIndexByVp(h, to);
    {
        const int64_t now = promoteNowMs();
        dbgPrint("[视频] promote总耗时 %dms -> slot#%d\n",
                 (int)(now - tPromote0), toIdx);
    }
    if (fromIdx < 0 || newToIdx < 0) {
        dbgPrint("[视频] promote 后槽已丢失，回滚 Busy\n");
        if (fromIdx >= 0) {
            h->slots[fromIdx].state = from->currentPath().empty() ? SlotState::Idle : SlotState::Ready;
            if (!from->currentPath().empty())
                h->slots[fromIdx].path = from->currentPath();
        }
        if (newToIdx >= 0) {
            h->slots[newToIdx].state = to->currentPath().empty() ? SlotState::Idle : SlotState::Ready;
            if (!to->currentPath().empty())
                h->slots[newToIdx].path = to->currentPath();
        }
        // from 若仍在播放（fromIdx>=0 且非空路径）：恢复播放级 demux 配置 + 拉起渲染线程
        if (fromIdx >= 0 && !from->currentPath().empty()) {
            h->activeIdx = fromIdx;
            h->syncPlayerPtr();
            s_activeHandle = h;
            // 主线程零 GL — 异步升回 + 恢复播放（demote 可能已/未落地均安全）
            from->setStandbyMode(false, true);
            from->setOutputMuted(false);
            from->requestGpuUpgrade();
            from->resumeRenderThread();
            from->setPaused(false);
        }
        return false;
    }
    if (h->slots[newToIdx].vp == to) {
        h->activeIdx = newToIdx;
        h->syncPlayerPtr();
        s_activeHandle = h;
    }

    // 降级槽保留 Ready（不 stop）— A↔B 来回切换时旧文件槽直接命中
    // 秒切（<100ms）；stop→重新 loadFile 全量加载（4K demux+解码+首帧 500ms+）
    // 会造成来回切换明显卡顿。资源回收交给既有机制：池满/内存紧时
    // acquireStandbySlot 覆盖 LRU Ready 槽、evictLruUntilMemoryOk 驱逐。
    // 该槽 demote 时已 pause+mute+standby 化（渲染线程停、静音、demux 减档），
    // 保留无副作用；下次 promote 由 mpvFileMatchesCurrent 校验文件一致性。
    const int fromIdx2 = findSlotIndexByVp(h, from);
    if (fromIdx2 >= 0 && h->slots[fromIdx2].vp == from) {
        if (!from->currentPath().empty()) {
            h->slots[fromIdx2].path = from->currentPath();
            h->slots[fromIdx2].state = SlotState::Ready;
        } else {
            h->slots[fromIdx2].path.clear();
            h->slots[fromIdx2].state = SlotState::Idle;
        }
        h->slots[fromIdx2].loadId++; // 作废遗留回调
    }
    h->slots[newToIdx].path = to->currentPath();
    h->slots[newToIdx].state = SlotState::Idle;

    dbgPrint("[视频] 预读命中 swap -> #%d %s resume=%.2f pool=%zu\n",
             newToIdx, to->currentPath().c_str(), startTime, h->slots.size());
    return true;
}

static void markSlotIdleLocked(VideoPluginHandle* h, VideoPlayer* vp) {
    if (!h || !vp) return;
    for (int i = 0; i < (int)h->slots.size(); ++i) {
        if (h->slots[i].vp != vp) continue;
        h->slots[i].state = SlotState::Idle;
        h->slots[i].path.clear();
        h->slots[i].loadId++; // 作废任何仍指向旧 loadId 的完成回调
        return;
    }
}

static int findSlotIndexByVp(VideoPluginHandle* h, VideoPlayer* vp) {
    if (!h || !vp) return -1;
    for (int i = 0; i < (int)h->slots.size(); ++i) {
        if (h->slots[i].vp == vp)
            return i;
    }
    return -1;
}

static void prefetchDoSync(VideoPluginHandle* h, const std::string& path, double startTime) {
    if (!h || path.empty()) return;
    if (h->workerStop.load(std::memory_order_acquire) || !h->inited) return;
    // #9652: 纯音频装载零驱动级GPU对象(WASAPI+demux+SW rc纯CPU) — 跳过
    // 阶段门, AI满载/GL风暴期音乐预读照常即时完成。视频装载(解码器探测在
    // 驱动层创建D3D/CUDA对象)仍须排在宿主GL窗口创建阶段之后 — 并发会互踢
    // NV驱动全局锁(实测CreateWindow 8.7~13.7s + 主线程消息泵7.7~12.7s忙碌)。
    // 首个请求在启动窗口期到达时视频路径有界等待15s; 之后事件恒已置位=零开销。
    if (!VideoPlayer::isAudioOnlyPath(path))
        fccPluginGlWindowPhaseWait(15000);
    // MIDI 文件: 不预读。MCI 播放轻量且加载快, 由 vp_load_file/vp_try_promote
    // 直接在 active 槽加载; 预读 MIDI 会与 promote 产生 MCI 设备竞态 (263)。
    if (midi::isMidiFile(path)) return;

    const uint64_t epochAtStart = h->prefetchEpoch.load(std::memory_order_acquire);
    VideoPlayer* vp = nullptr;
    uint64_t myLoadId = 0;
    {
        std::unique_lock<std::mutex> lk(h->poolMu);
        if (h->workerStop.load(std::memory_order_acquire) || !h->inited) return;
        if (epochAtStart != h->prefetchEpoch.load(std::memory_order_relaxed))
            return;

        VideoPlayer* active = h->active();
        if (active && active->currentPath() == path) return;
        // #9640: 活跃槽挂起加载同文件(rc进行中受理, rc完成后补发) — 同样
        // 无需预读(补发即装载), 避免双解码器并发探测/解码同一文件。
        if (active && active->hasPendingLoadAfterRc() &&
            active->pendingLoadMatches(path.c_str()))
            return;

        int existing = findSlotByPath(h, path.c_str(), false);
        if (existing >= 0) {
            PrefetchSlot& s = h->slots[existing];
            if (s.state == SlotState::Loading) return;
            if (s.vp) {
                applyResumePosition(s.vp, startTime);
                s.vp->setPaused(true);
                s.vp->setOutputMuted(true);
                s.state = SlotState::Ready;
                s.path = path;
                h->touch(existing);
            }
            return;
        }

        int slot = acquireStandbySlot(h, lk);
        if (slot == -2) {
            lk.unlock();
            slot = createStandbySlotUnlocked(h);
            if (slot < 0) return;
            lk.lock();
            if (slot >= (int)h->slots.size() ||
                h->workerStop.load(std::memory_order_acquire) ||
                epochAtStart != h->prefetchEpoch.load(std::memory_order_relaxed)) {
                return;
            }
        } else if (slot < 0) {
            return;
        }

        vp = h->slots[slot].vp;
        if (!vp) return;
        myLoadId = ++h->slots[slot].loadId;
        h->slots[slot].state = SlotState::Loading;
        h->slots[slot].path = path;
    }

    if (!vp || h->workerStop.load(std::memory_order_acquire) ||
        epochAtStart != h->prefetchEpoch.load(std::memory_order_acquire)) {
        if (vp) {
            try { vp->stop(); } catch (...) { LOGW("[mpv] 预读放弃(worker停/epoch变): vp->stop 异常\n"); }
            std::lock_guard<std::mutex> lk(h->poolMu);
            markSlotIdleLocked(h, vp);
        }
        return;
    }

    // Option A 重建已移除：复用槽加载不同文件时不再 shutdown+new VideoPlayer，
    // 避免每次预读都付出 mpv_create+init (~50-150ms) → 快速←→ 时队列堆积 → 卡顿。
    // 串帧防御改由 VideoPlayer 内部的五道 publish-time 闸门承担（原子
    // m_sawFirstReconfigAfterLoad + m_loadedPath==m_currentPath + mpv filename
    // basename 校验 + invalidatePublishedSW 物理清空 + pathEpoch 校验）。
    // 预读槽即便短暂持有旧文件残留像素，也仅写进自己的 triple buffer，
    // 而预读槽不是活跃槽，其像素从不被主线程 blit——只有 promote 后的活跃槽
    // 才会走 copyLatestSW/renderToSW，此时它的 path 已与新文件一致。

    // (#2608) 冷加载接管重查 — 本任务在文件头前置去重检查通过后、真正
    // loadFile 之前, 主线程 #1918 冷加载可能已把同路径交给活跃槽(挂起受理
    // 即预写 currentPath)。若继续, 池槽 rc 完成后会补发同文件第二次
    // loadfile → 双 mpv 核并发加载+并发开 AO, 实测首帧 0.6s→4.8s。放弃。
    {
        VideoPlayer* active = h->active();
        if (active &&
            (active->currentPath() == path ||
             (active->hasPendingLoadAfterRc() &&
              active->pendingLoadMatches(path.c_str())))) {
            dbgPrint("[视频] 预读放弃: 活跃槽已接管同路径: %s\n", path.c_str());
            try { vp->stop(); } catch (...) { LOGW("[mpv] 预读放弃(活跃槽已接管同路径): vp->stop 异常\n"); }
            std::lock_guard<std::mutex> lk(h->poolMu);
            markSlotIdleLocked(h, vp);
            return;
        }
    }

    // 锁外 loadFile。驱逐可能移动槽下标，完成后必须按 vp 回查。
    vp->setStandbyMode(true);
    // (#2608) v5: 仅活跃槽为空(冷启动首个装载)时保真AO — 装载顺带开好
    // (~300ms单开无争用), promote 零等待。其余(邻居/切换目标/活跃装载在途)
    // 一律钉null：本机实测 wasapi 第二次打开会重置音频图，后续打开与刚晋升
    // 播放并发时播放时钟被饿死(画面冻结秒级)。钉null槽 Ready 后由 worker 到期
    // 后台重建真AO(aoPrewarms)，用户切过去前已就绪。
    {
        VideoPlayer* act = h->active();
        const bool nullAo = act && !act->currentPath().empty();
        vp->setStandbyAudioNull(nullAo);
    }
    vp->setDemuxerProfile(false);
    vp->setOutputMuted(true); // FILE_LOADED 不得把预读槽恢复成有声
    // 预读槽加载文件时设 loop=false：FILE_LOADED 会用 m_loop 设置 loop-file，
    // 若保留默认 m_loop=true 则 loop-file=inf → 列表循环无法检测 EOF → 歌曲重复。
    // promoteSlot 中会从旧槽继承正确的 loop 值并覆盖。
    vp->setLoop(false);
    bool ok = false;
    try {
        ok = vp->loadFile(path, startTime, true);
    } catch (...) {
        ok = false;
    }
    if (ok)
        vp->setOutputMuted(true);

    std::unique_lock<std::mutex> lk(h->poolMu);
    const int idx = findSlotIndexByVp(h, vp);
    if (idx < 0)
        return; // 已从池移除（关机）；勿再碰 vp
    const bool stale =
        h->workerStop.load(std::memory_order_acquire) ||
        epochAtStart != h->prefetchEpoch.load(std::memory_order_relaxed) ||
        h->slots[idx].loadId != myLoadId ||
        h->slots[idx].path != path;
    if (stale || !ok) {
        try { vp->stop(); } catch (...) { LOGW("[mpv] 预读stale或loadFile失败: vp->stop 异常\n"); }
        markSlotIdleLocked(h, vp);
        return;
    }
    // 尽量等首帧锁存后再标 Ready（有画面秒切）；音频-only 等不到也照样 Ready
    // 且无任何可等帧(跳过等待, 300ms白拖预读worker串行吞吐)
    // 等待上限 300ms — Ready 标记本就不依赖首帧(锁存由渲染线程
    // 异步完成, promote 后 GPU 帧接管)；1s 等待是 worker 串行吞吐瓶颈
    // (1.5s/文件 × 每次切换 focus 清队列重来 → Ready 槽稳态为空 →
    // 每次切换都 pending 兜底)。300ms 平衡锁存率与吞吐。
    // #9640续: 挂起加载未补发(懒rc进行中)不得标 Ready — mpv 内尚无文件,
    // promoteSlot 的 mpvFileMatchesCurrent 校验必失败 → 拒绝+clearPathState
    // 拆槽 → 僵尸补发与二次预读交织成双加载(实测 EOF 切歌后活跃槽 paused+
    // volume=0 静音卡死)。与首帧等待合并等待(同 300ms 上限); 超时保持
    // Loading 不标 Ready, 主线程冷加载兜底接管(该槽后续可被抢占复用)。
    const bool audioOnly = VideoPlayer::isAudioOnlyPath(path);
    const bool needFrame = !vp->firstFrameReady() && !audioOnly;
    if (needFrame || vp->hasPendingLoadAfterRc()) {
        lk.unlock();
        for (int i = 0; i < 60 && ((!vp->firstFrameReady() && !audioOnly) ||
                                   vp->hasPendingLoadAfterRc()); ++i) {
            if (h->workerStop.load(std::memory_order_acquire)) break;
            // 等待期发现本 load 已过时(焦点移走/epoch 变化) → 立即中止。
            // 否则过时邻居的加载+等待串行挡在目标前面, 远跳出画比新开还慢。
            if ((i % 5) == 4) { // 每 25ms 检查一次(轻锁: focusMu/原子, 无嵌套)
                if (epochAtStart != h->prefetchEpoch.load(std::memory_order_acquire))
                    break;
                if (!pathInFocus(h, path))
                    break;
                // #2599 兜底: rc已建好但挂起仍未补发(渲染线程rc出口flush与
                // 本等待窗口错拍的残余场景) — worker主动补发, 保证装载启动
                if (vp->hasPendingLoadAfterRc() && !vp->rcCreateInFlight())
                    vp->flushPendingLoadAfterRc();
            }
#ifdef _WIN32
            Sleep(5);
#else
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
#endif
        }
        lk.lock();
        const int idx2 = findSlotIndexByVp(h, vp);
        if (idx2 < 0) return;
        const bool stale2 =
            h->workerStop.load(std::memory_order_acquire) ||
            epochAtStart != h->prefetchEpoch.load(std::memory_order_relaxed) ||
            h->slots[idx2].loadId != myLoadId ||
            h->slots[idx2].path != path;
        if (stale2) {
            try { vp->stop(); } catch (...) { LOGW("[mpv] 首帧等待后stale: vp->stop 异常\n"); }
            markSlotIdleLocked(h, vp);
            return;
        }
        // 挂起仍未落盘(懒rc超时) — 不标 Ready, 留 Loading 由冷加载兜底
        if (vp->hasPendingLoadAfterRc()) {
            dbgPrint("[视频] 预读挂起未落盘(懒rc未完成) — 暂不标Ready: %s\n",
                     path.c_str());
            return;
        }
    }
    const int readyIdx = findSlotIndexByVp(h, vp);
    if (readyIdx < 0) return;

    // 焦点丢弃：当前 focus 集合（current±1 等）若已不含本路径，
    // 说明此 load 完成时用户已远跳到别处——把它标 Idle 而不是 Ready，
    // 这样不会占用一个 Ready 名额，下次 acquireStandbySlot 立刻可复用。
    if (!pathInFocus(h, path)) {
        lk.unlock();
        try { vp->stop(); } catch (...) { LOGW("[mpv] 预读完成但离开焦点丢弃: vp->stop 异常\n"); }
        lk.lock();
        const int dropIdx = findSlotIndexByVp(h, vp);
        if (dropIdx >= 0) {
            markSlotIdleLocked(h, vp);
            dbgPrint("[视频] 预读完成但已离开焦点 → 标 Idle #%d %s\n",
                     dropIdx, path.c_str());
        }
        return;
    }

    h->slots[readyIdx].state = SlotState::Ready;
    h->slots[readyIdx].path = path;
    h->touch(readyIdx);
    // Ready 后自停靠渲染线程(首帧已锁存) — 空闲槽不再空转轮询
    // mpv 事件(省 CPU), 且 promote 时 parkRenderThreadKeepFrames join≈0。
    // 已发布帧保留, 供秒切 SW 显示。
    vp->requestRenderPark();
    if (!systemMemoryOk(h)) {
        h->slots[readyIdx].lastUsedMs = UINT64_MAX / 2;
        evictLruUntilMemoryOk(h, lk);
    }
    dbgPrint("[视频] 预读就绪 #%d %s @%.2f inst=%.1fMB\n",
             readyIdx, path.c_str(), startTime,
             vp->estimateMemoryBytes() / (1024.0 * 1024.0));
    // (#2608) 钉过null的Ready槽登记延迟AO预恢复 — worker到期在槽自己的核心
    // 线程后台重建真AO链(不可见), 用户切过去时AO已就绪 → promote零等待。
    if (vp->audioNulled()) {
        const int64_t nowMs = (int64_t)std::chrono::duration_cast<
            std::chrono::milliseconds>(std::chrono::steady_clock::now()
                                           .time_since_epoch()).count();
        const uint64_t readyLoadId = h->slots[readyIdx].loadId;
        lk.unlock();
        std::lock_guard<std::mutex> qlk(h->qMu);
        // (#2608) 2.5s 延迟: 让刚晋升的视频先稳定播放(真AO链重建/wasapi开
        // 会短暂重置音频图, 过早触发会拖慢刚出画的播放)。
        h->aoPrewarms.push_back({nowMs + 2500, readyIdx, readyLoadId});
    }
}

static void prefetchWorkerMain(VideoPluginHandle* h) {
#ifdef _WIN32
    // 低于 UI，但高于 IDLE，避免预读太慢导致切过去一直停在上一帧
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
#endif
    // #9707/#9711: 预读worker心跳(500ms纪律; 整文件装载是已知长操作用
    // 预算窗口覆盖; 空闲=200ms cv等待+beat 每轮循环)
    static std::atomic<int> s_pfSeq{0};
    char wdName[32];
    snprintf(wdName, sizeof(wdName), "mpv-prefetch#%d",
             s_pfSeq.fetch_add(1) + 1);
    const int wdSlot = fccWatchdogRegister(wdName, "prefetchWorkerMain", 500);
    struct WdSlotGuard {
        int slot;
        ~WdSlotGuard() { fccWatchdogUnregister(slot); }
    } wdGuard{wdSlot};
    while (!h->workerStop.load(std::memory_order_acquire)) {
        fccWatchdogBeat(wdSlot);
        // 先排空延迟销毁队列（evict 移交的实例, mpv_terminate_destroy
        // 50-150ms 在此后台执行; 200ms 空闲轮询保证销毁延迟上界）。
        // 多实例销毁可长 — 预算窗口(#9711)
        fccWatchdogSetTimeout(wdSlot, 8000);
        drainDisposeQueue(h);
        fccWatchdogSetTimeout(wdSlot, 500);
        // (#2608) 到期AO预恢复 — 钉null的Ready槽在后台重建真AO链(链重建
        // ~800ms跑在槽自己核心线程上, 不阻塞任何可见路径)。slotIdx+loadId
        // 双键校验, 槽被复用/驱逐即放弃。
        {
            std::vector<VideoPluginHandle::AoPrewarm> due;
            {
                std::lock_guard<std::mutex> qlk(h->qMu);
                const int64_t nowMs = (int64_t)std::chrono::duration_cast<
                    std::chrono::milliseconds>(std::chrono::steady_clock::now()
                                                   .time_since_epoch()).count();
                for (size_t i = 0; i < h->aoPrewarms.size();) {
                    if (h->aoPrewarms[i].dueMs <= nowMs) {
                        due.push_back(h->aoPrewarms[i]);
                        h->aoPrewarms.erase(h->aoPrewarms.begin() + (ptrdiff_t)i);
                    } else {
                        ++i;
                    }
                }
            }
            for (const auto& pw : due) {
                std::lock_guard<std::mutex> plk(h->poolMu);
                if (pw.slotIdx < 0 || pw.slotIdx >= (int)h->slots.size())
                    continue;
                PrefetchSlot& s = h->slots[pw.slotIdx];
                if (!s.vp || s.loadId != pw.loadId ||
                    s.state != SlotState::Ready)
                    continue;  // 槽已复用/驱逐/非Ready — 放弃
                s.vp->setStandbyAudioNull(false);
                dbgPrint("[视频] Ready槽#%d后台AO预恢复完成(切换零等待)\n",
                         pw.slotIdx);
            }
        }
        // (#2608) 延迟IMM声卡监听启动 — 本机 IMM 初始化 ~427ms, 在 worker
        // 后台跑(收集候选后锁外执行; 槽销毁只会发生在本worker线程, 指针安全)。
        {
            std::vector<VideoPlayer*> cand;
            {
                std::lock_guard<std::mutex> plk(h->poolMu);
                for (auto& s : h->slots)
                    if (s.vp && s.vp->audioWatchStartPending() && !s.vp->standbyMode())
                        cand.push_back(s.vp);
            }
            for (auto* v : cand) v->tryStartDeferredAudioWatch();
        }
        PrefetchReq req;
        bool have = false;
        {
            std::unique_lock<std::mutex> lk(h->qMu);
            h->qCv.wait_for(lk, std::chrono::milliseconds(200),
                [&] {
                    return h->workerStop.load(std::memory_order_acquire) || !h->q.empty();
                });
            if (h->workerStop.load(std::memory_order_acquire)) break;
            if (!h->q.empty()) {
                req = std::move(h->q.front());
                h->q.pop_front();
                have = true;
            }
        }
        if (!have) continue;
        // 出队 focus 预检 — 过时请求（focus 已移走的远邻）直接丢弃，
        // 省去完整 loadFile(~500ms)+等首帧; 避免过时请求逐个加载
        // 吞光 worker 串行吞吐（1.5s/个），Ready 槽稳态
        // 为空，每次切换都落到 pending 兜底。
        {
            std::lock_guard<std::mutex> flk(h->focusMu);
            bool inFocus = false;
            for (const auto& p : h->focusPaths) {
                if (p == req.path) { inFocus = true; break; }
            }
            if (!inFocus) continue;
        }
        try {
            // 整文件装载+等首帧(~1.5s/个, 大文件更长) — 预算窗口(#9711)
            fccWatchdogSetTimeout(wdSlot, 30000);
            prefetchDoSync(h, req.path, req.startTime);
        } catch (...) {
            dbgPrint("[视频] 预读线程异常\n");
        }
        fccWatchdogSetTimeout(wdSlot, 500);
    }
}

static void ensurePrefetchWorker(VideoPluginHandle* h) {
    if (!h || h->workerStarted.load(std::memory_order_acquire)) return;
    bool expected = false;
    if (!h->workerStarted.compare_exchange_strong(expected, true)) return;
    h->workerStop.store(false, std::memory_order_release);
    h->worker = std::thread(prefetchWorkerMain, h);
}

static void stopPrefetchWorker(VideoPluginHandle* h) {
    if (!h || !h->workerStarted.load(std::memory_order_acquire)) return;
    h->workerStop.store(true, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lk(h->qMu);
        h->q.clear();
    }
    h->qCv.notify_all();

    // 尽量打断进行中的 load（勿在持 poolMu 时 join worker）
    std::vector<VideoPlayer*> abortList;
    {
        std::unique_lock<std::mutex> lk(h->poolMu, std::try_to_lock);
        if (lk.owns_lock()) {
            for (auto& s : h->slots) {
                if (s.state == SlotState::Loading && s.vp)
                    abortList.push_back(s.vp);
            }
        }
    }
    for (VideoPlayer* vp : abortList) {
        try { vp->stop(); } catch (...) { LOGW("[mpv] 停预读worker打断在途load: vp->stop 异常\n"); }
    }

    if (h->worker.joinable()) h->worker.join();
    h->workerStarted.store(false, std::memory_order_release);
}

extern "C" {

VideoPluginHandle* vp_create() {
    auto* h = new VideoPluginHandle;
    PrefetchSlot s;
    s.vp = new VideoPlayer();
    s.lastUsedMs = nowMs();
    h->slots.push_back(s);
    h->activeIdx = 0;
    h->syncPlayerPtr();
    if (!s_activeHandle)
        s_activeHandle = h;
    return h;
}

void vp_activate(VideoPluginHandle* h) {
    if (h && h->player)
        s_activeHandle = h;
}

void vp_destroy(VideoPluginHandle* h) {
    if (!h) return;
    if (s_activeHandle == h)
        s_activeHandle = nullptr;
    try {
        h->inited = false;
        stopPrefetchWorker(h);
        drainDisposeQueue(h); // 排空延迟销毁队列(退出路径, 防泄漏)
        std::vector<VideoPlayer*> players;
        {
            std::lock_guard<std::mutex> lk(h->poolMu);
            for (auto& s : h->slots) {
                players.push_back(s.vp);
                s.vp = nullptr;
            }
            h->slots.clear();
            h->player = nullptr;
        }
        for (VideoPlayer* vp : players) {
            if (!vp) continue;
            try { vp->shutdown(); } catch (...) { LOGW("[mpv] vp_destroy全部槽: vp->shutdown 异常\n"); }
            delete vp;
        }
    } catch (...) {
        dbgPrint("[插件] vp_destroy 异常(已捕获)\n");
    }
    delete h;
}

bool vp_init(VideoPluginHandle* h, bool useDx11) {
    if (!h || h->slots.empty() || !h->slots[0].vp) {
        // 诊断: 前置检查失败时输出日志(否则media::init失败无日志可查)
        dbgPrint("[插件] vp_init 前置检查失败: h=%p slots=%zu slots[0].vp=%p\n",
                 (const void*)h, h ? h->slots.size() : 0,
                 (h && !h->slots.empty()) ? (const void*)h->slots[0].vp : nullptr);
        return false;
    }
    try {
        h->useDx11 = useDx11;
        if (!h->slots[0].vp->init(useDx11, false))
            return false;
        h->activeIdx = 0;
        h->syncPlayerPtr();
        h->touch(0);
        h->inited = true;
        ensurePrefetchWorker(h);
        dbgPrint("[视频] 播放实例已初始化；预读池槽=%d 内存预算=一半空闲(当前%.1fMB)\n",
                 videoPrefetchPoolCapacity(),
                 videoPrefetchMemBudgetBytes() / (1024.0 * 1024.0));
        return true;
    } catch (const std::exception& e) {
        dbgPrint("[插件] vp_init 异常: %s\n", e.what());
        return false;
    } catch (...) {
        dbgPrint("[插件] vp_init 未知异常\n");
        return false;
    }
}

// #9640 两阶段init: 播放槽 begin(主线程)→core后台→finish(主线程)。
// finish成功才置 h->inited/启动预读worker(等价原 vp_init 完成语义)。
bool vp_init_begin(VideoPluginHandle* h, bool useDx11) {
    if (!h || h->slots.empty() || !h->slots[0].vp) return false;
    try {
        h->useDx11 = useDx11;
        return h->slots[0].vp->initBegin(useDx11, false);
    } catch (...) { return false; }
}
bool vp_init_core_done(VideoPluginHandle* h) {
    return h && !h->slots.empty() && h->slots[0].vp
               ? h->slots[0].vp->initCoreDone() : false;
}
bool vp_init_core_failed(VideoPluginHandle* h) {
    return h && !h->slots.empty() && h->slots[0].vp
               ? h->slots[0].vp->initCoreFailed() : false;
}
bool vp_init_finish(VideoPluginHandle* h) {
    if (!h || h->slots.empty() || !h->slots[0].vp) return false;
    try {
        if (!h->slots[0].vp->initFinish())
            return false;
        h->activeIdx = 0;
        h->syncPlayerPtr();
        h->touch(0);
        h->inited = true;
        ensurePrefetchWorker(h);
        dbgPrint("[视频] 播放实例已初始化(两阶段)；预读池槽=%d 内存预算=一半空闲(当前%.1fMB)\n",
                 videoPrefetchPoolCapacity(),
                 videoPrefetchMemBudgetBytes() / (1024.0 * 1024.0));
        return true;
    } catch (const std::exception& e) {
        dbgPrint("[插件] vp_init_finish 异常: %s\n", e.what());
        return false;
    } catch (...) {
        dbgPrint("[插件] vp_init_finish 未知异常\n");
        return false;
    }
}

void vp_shutdown(VideoPluginHandle* h) {
    if (!h) return;
    try {
        h->inited = false;
        stopPrefetchWorker(h);
        drainDisposeQueue(h); // 排空延迟销毁队列(防泄漏)
        // 只保留活跃槽对象，其余预读实例在锁外销毁，避免持锁 join 渲染线程
        std::vector<VideoPlayer*> extras;
        VideoPlayer* keep = nullptr;
        {
            std::lock_guard<std::mutex> lk(h->poolMu);
            if (!h->slots.empty()) {
                int keepIdx = h->activeIdx;
                if (keepIdx < 0 || keepIdx >= (int)h->slots.size())
                    keepIdx = 0;
                keep = h->slots[keepIdx].vp;
                h->slots[keepIdx].vp = nullptr;
                for (int i = 0; i < (int)h->slots.size(); ++i) {
                    if (h->slots[i].vp) {
                        extras.push_back(h->slots[i].vp);
                        h->slots[i].vp = nullptr;
                    }
                }
                h->slots.clear();
                PrefetchSlot s;
                s.vp = keep;
                s.state = SlotState::Idle;
                s.path.clear();
                s.lastUsedMs = nowMs();
                h->slots.push_back(s);
                h->activeIdx = 0;
                h->syncPlayerPtr();
            }
        }
        for (VideoPlayer* vp : extras) {
            if (!vp) continue;
            try { vp->shutdown(); } catch (...) { LOGW("[mpv] vp_shutdown非活跃槽: vp->shutdown 异常\n"); }
            delete vp;
        }
        if (keep) {
            try { keep->shutdown(); } catch (...) { LOGW("[mpv] vp_shutdown保留活跃槽: keep->shutdown 异常\n"); }
        }
    } catch (...) { dbgPrint("[插件] vp_shutdown 异常(已捕获)\n"); }
}

bool vp_load_file(VideoPluginHandle* h, const char* path, double startTime, bool startPaused) {
    if (!h || !h->player || !path) return false;
    try {
        // (#2665) wid嵌入实验(FCC_WID_EMBED=1): initBegin阶段已对播放槽
        // 设wid/vo=gpu/d3d11/hwdec=d3d11va(mpv_initialize前, 无rc概念),
        // 此处无需运行时干预(完整版将在此整合主窗位置同步)。
        // MIDI 文件: 绕过预读槽/promote 机制, 直接在 active 槽加载。
        // 原因: MCI 播放器无帧、轻量, 预读/promote 的并发竞态会导致
        // promote 先于 loadFile 完成时 MCI 设备未就绪 (seek/play 报 263)。
        // MIDI 加载本身极快 (open+set+length <50ms), 无需预读。
        if (midi::isMidiFile(path)) {
            s_activeHandle = h;
            bool ok = h->player->loadFile(path, startTime, startPaused);
            if (ok) {
                std::lock_guard<std::mutex> lk(h->poolMu);
                h->slots[h->activeIdx].path = path;
                h->slots[h->activeIdx].state = SlotState::Idle;
                h->touch(h->activeIdx);
            }
            return ok;
        }
        // 非MIDI文件: 在 active 槽 loadFile 之前，先关闭全局活跃MIDI实例。
        // （不能在 VideoPlayer::loadFile 内部做，因为预读线程也调用 loadFile，
        // 会在后台加载非MIDI邻居时误关正在播放的MIDI设备。）
        vp_forceCloseGlobalMidi();
        s_activeHandle = h;
        {
            std::unique_lock<std::mutex> lk(h->poolMu);
            // 仅 Ready 槽可秒切；Loading 中则冷加载，避免等预读线程
            int hit = findSlotByPathLocked(h, path, false, true);
            if (hit >= 0 && promoteSlot(h, lk, hit, startTime, startPaused)) {
                evictLruUntilMemoryOk(h, lk);
                return true;
            }
        }
        h->player->setDemuxerProfile(true);
        // 主线程零 GL — 只发原子请求, loadFile 拉起渲染
        // 线程后由它 in-thread 执行(vd-lavc-threads=0 + interop 升级 + 看门狗)。
        h->player->requestGpuUpgrade();
        bool ok = h->player->loadFile(path, startTime, startPaused);
        if (ok) {
            // (#2608) 冷加载接管 — 活跃槽已受理同路径, 清除队列中该路径的
            // 待预读任务, 并使池内 Loading 槽的挂起加载失效(dropPendingLoad,
            // rc 完成后不再补发)。否则池槽 rc 建好(~0.5-1.5s)后会对同一文件
            // 补发第二次 loadfile → 双核并发加载+并发开 AO, 首帧被拖数秒。
            // 注意: 此处禁 vp->stop() — 槽 rc 创建在途时 stop 的命令会被
            // rc_create 内部 mpv 锁阻塞(实测可达 28s), 而本函数在主线程。
            // 已实际提交 loadfile 的槽不受影响: worker 事后 stale 清理, 槽
            // 沦为 Ready 缓存无害(用户切回时秒切)。
            {   // 先清队列(独立作用域, 勿与 poolMu 嵌套)
                std::lock_guard<std::mutex> qlk(h->qMu);
                h->q.erase(std::remove_if(h->q.begin(), h->q.end(),
                                          [&](const PrefetchReq& r) {
                                              return r.path == path;
                                          }),
                           h->q.end());
            }
            h->qCv.notify_all();
            std::unique_lock<std::mutex> lk(h->poolMu);
            for (size_t i = 0; i < h->slots.size(); ++i) {
                PrefetchSlot& s = h->slots[i];
                if ((int)i == h->activeIdx || !s.vp) continue;
                if (s.state != SlotState::Loading) continue;  // Ready 缓存保留
                bool mine = (s.path == path) || (s.vp->currentPath() == path) ||
                            (s.vp->hasPendingLoadAfterRc() &&
                             s.vp->pendingLoadMatches(path));
                if (!mine) continue;
                s.vp->dropPendingLoad();
                s.loadId++;       // worker 的 stale 判定据此失效本任务
                s.state = SlotState::Idle;
                s.path.clear();
                dbgPrint("[视频] 冷加载接管: 池槽%zu挂起预读已失效: %s\n",
                         i, path);
            }
            h->slots[h->activeIdx].path = path;
            h->slots[h->activeIdx].state = SlotState::Idle;
            h->touch(h->activeIdx);
            evictLruUntilMemoryOk(h, lk);
        }
        return ok;
    } catch (const std::exception& e) {
        dbgPrint("[插件] vp_load_file 异常: %s\n", e.what());
        return false;
    } catch (...) {
        dbgPrint("[插件] vp_load_file 未知异常\n");
        return false;
    }
}

bool vp_try_promote(VideoPluginHandle* h, const char* path, double startTime, bool startPaused) {
    if (!h || !h->player || !path) return false;
    try {
        // MIDI 文件: 不走预读槽 promote。已在 active 槽则恢复位置/暂停态,
        // 否则直接加载 (MIDI 加载快, 无需异步预读)。
        if (midi::isMidiFile(path)) {
            s_activeHandle = h;
            std::unique_lock<std::mutex> lk(h->poolMu);
            if (h->player->currentPath() == path && h->player->isReady()) {
                // 同一首 MIDI 且设备仍活跃: 恢复位置/暂停态
                applyResumePosition(h->player, startTime, false);
                h->player->setPaused(startPaused);
                if (!startPaused) h->player->setPaused(false);
                h->slots[h->activeIdx].path = path;
                h->touch(h->activeIdx);
                return true;
            }
            lk.unlock();
            // 设备已关闭（被切到非MIDI时关闭）或切到不同的MIDI文件: 重新加载
            return vp_load_file(h, path, startTime, startPaused);
        }
        s_activeHandle = h;
        // 非MIDI promote: 先关闭全局活跃MIDI（如果有）
        vp_forceCloseGlobalMidi();
        std::unique_lock<std::mutex> lk(h->poolMu);
        if (h->player && h->player->currentPath() == path) {
            // (#2608) 预热软解/hwdec 切换不再阻断 promote: 渲染线程在"起播意图"
            // 确立后即放弃硬解切换(保持软解播放), 播放中永不重建解码器 —
            // 门拒绝只会让宿主冷加载重载(丢弃预热+二次装载, 风主实测卡顿变长)。
            dbgPrint("[视频] #2608 promote命中: active player=%p pending=%d swRecent=%d playIntent=%d path=%s\n",
                     (void*)h->player, (int)h->player->warmupHwdecPending(),
                     (int)h->player->hwdecSwitchRecent(),
                     (int)h->player->playIntent(), path);
            applyResumePosition(h->player, startTime, false);
            h->player->setPaused(startPaused);
            if (!startPaused) h->player->setPaused(false);
            h->slots[h->activeIdx].path = path;
            h->touch(h->activeIdx);
            return true;
        }
        int hit = findSlotByPathLocked(h, path, false, true);
        // (#2608) 预读槽同策略: 不阻断 promote(阻断=宿主冷加载重载, 卡顿变长)
        if (hit >= 0 && h->slots[hit].vp) {
            dbgPrint("[视频] #2608 promote命中: 槽#%d player=%p pending=%d swRecent=%d playIntent=%d\n",
                     hit, (void*)h->slots[hit].vp,
                     (int)h->slots[hit].vp->warmupHwdecPending(),
                     (int)h->slots[hit].vp->hwdecSwitchRecent(),
                     (int)h->slots[hit].vp->playIntent());
        }
        if (hit >= 0 && promoteSlot(h, lk, hit, startTime, startPaused)) {
            evictLruUntilMemoryOk(h, lk);
            return true;
        }
        return false;
    } catch (...) {
        return false;
    }
}

// (#2608) 池内是否有 Loading 槽正在装载 path（含挂起未提交）— 供宿主延长
// 预读耐心，杜绝冷加载与预读双核并发装载同一文件（双开 wasapi 互相拖垮播放）。
bool vp_is_prefetching(VideoPluginHandle* h, const char* path) {
    if (!h || !path) return false;
    const std::string spath = path;
    std::lock_guard<std::mutex> lk(h->poolMu);
    for (size_t i = 0; i < h->slots.size(); ++i) {
        const PrefetchSlot& s = h->slots[i];
        if ((int)i == h->activeIdx || !s.vp) continue;
        if (s.state != SlotState::Loading) continue;
        if (s.path == spath || s.vp->currentPath() == spath ||
            (s.vp->hasPendingLoadAfterRc() &&
             s.vp->pendingLoadMatches(spath.c_str())))
            return true;
    }
    return false;
}

void vp_prefetch_clear(VideoPluginHandle* h) {
    if (!h) return;
    // 只清队列、不 bump epoch / 不中止 Loading：
    // 邻居刷新要丢掉远距排队项，但胶片条已 kick 的目标与 ±1 进行中预读必须保留。
    // 过期 Loading 由 acquireStandbySlot 在槽位紧张时抢占。
    {
        std::lock_guard<std::mutex> lk(h->qMu);
        h->q.clear();
    }
    h->qCv.notify_all();
}

void vp_prefetch_focus(VideoPluginHandle* h, const char* const* keepPaths, int keepCount) {
    if (!h) return;
    // 1) 清空预读队列（与 vp_prefetch_clear 相同，丢掉所有远距排队）
    // 2) 更新焦点集合；prefetchDoSync 完成时会读此集合，
    //    若加载的路径已不在焦点内，把槽位标 Idle 而不是 Ready。
    //    这样可以避免「胶片条远跳前启动的远处 Loading 完成后占着 Ready 名额」，
    //    让新的 ±1 邻居加载结果立即被采纳。
    //
    // 锁顺序约定：qMu 先于 focusMu（避免与 worker / prefetch 调用点交叉死锁）。
    // worker 在 prefetchDoSync 里读取 focus 时仅持 focusMu，不与 qMu 嵌套。
    {
        std::lock_guard<std::mutex> qlk(h->qMu);
        h->q.clear();
        std::vector<std::string> newFocus;
        if (keepPaths && keepCount > 0) {
            newFocus.reserve((size_t)keepCount);
            for (int i = 0; i < keepCount; ++i) {
                if (keepPaths[i] && keepPaths[i][0])
                    newFocus.emplace_back(keepPaths[i]);
            }
        }
        std::lock_guard<std::mutex> flk(h->focusMu);
        h->focusPaths = std::move(newFocus);
    }
    h->focusGen.fetch_add(1, std::memory_order_acq_rel);
    h->qCv.notify_all();
    dbgPrint("[视频] focus 更新: %d 路径\n", (int)(keepPaths ? keepCount : 0));
}

void vp_release_path(VideoPluginHandle* h, const char* path) {
    if (!h || !path || !path[0]) return;
    const std::string spath(path);
    h->prefetchEpoch.fetch_add(1, std::memory_order_acq_rel);
    {
        std::lock_guard<std::mutex> lk(h->qMu);
        h->q.erase(std::remove_if(h->q.begin(), h->q.end(),
                                  [&](const PrefetchReq& r) { return r.path == spath; }),
                   h->q.end());
    }
    h->qCv.notify_all();

    // Busy 钉住直到 stop 完成，避免预读在 stop 前复用同一实例（Del→切→Del UAF）
    std::vector<std::pair<int, VideoPlayer*>> toStop;
    {
        std::lock_guard<std::mutex> lk(h->poolMu);
        for (int i = 0; i < (int)h->slots.size(); ++i) {
            PrefetchSlot& s = h->slots[i];
            if (!s.vp) continue;
            const bool match = (s.path == spath) || (s.vp->currentPath() == spath);
            if (!match) continue;
            toStop.push_back({i, s.vp});
            s.loadId++;
            s.state = SlotState::Busy;
            s.path.clear();
        }
    }
    for (auto& [idx, vp] : toStop) {
        try { vp->stop(); } catch (...) { LOGW("[mpv] 按路径停匹配预读槽: vp->stop 异常\n"); }
        std::lock_guard<std::mutex> lk(h->poolMu);
        if (idx >= 0 && idx < (int)h->slots.size() && h->slots[idx].vp == vp) {
            h->slots[idx].state = SlotState::Idle;
            h->slots[idx].path.clear();
        }
    }
}

void vp_prefetch(VideoPluginHandle* h, const char* path, double startTime) {
    if (!h || !h->inited || !path || !path[0]) return;
    ensurePrefetchWorker(h);
    try {
        // Ready/Loading 已命中：刷新 LRU，勿重复入队（避免挤掉 ±1）
        {
            std::lock_guard<std::mutex> lk(h->poolMu);
            int hit = findSlotByPath(h, path, false);
            if (hit >= 0) {
                PrefetchSlot& s = h->slots[hit];
                if (s.state == SlotState::Ready || s.state == SlotState::Loading) {
                    h->touch(hit);
                    if (s.state == SlotState::Ready && s.vp)
                        applyResumePosition(s.vp, startTime);
                    return;
                }
            }
            if (h->active() && h->active()->currentPath() == path) {
                h->touch(h->activeIdx);
                return;
            }
        }
        PrefetchReq req{std::string(path), startTime};
        std::lock_guard<std::mutex> lk(h->qMu);
        for (auto it = h->q.begin(); it != h->q.end(); ++it) {
            if (it->path == path) {
                it->startTime = startTime;
                PrefetchReq moved = std::move(*it);
                h->q.erase(it);
                h->q.push_front(std::move(moved));
                h->qCv.notify_one();
                return;
            }
        }
        h->q.push_front(std::move(req));
        while (h->q.size() > 8)
            h->q.pop_back();
        h->qCv.notify_one();
    } catch (...) {
        dbgPrint("[插件] vp_prefetch 未知异常\n");
    }
}

void vp_stop(VideoPluginHandle* h) {
    if (!h) return;
    try {
        // 切到静止图：停活跃；预读槽保留（仍受内存驱逐）
        if (h->player) h->player->stop();
    } catch (...) { LOGW("[mpv] vp_stop活跃播放器: player->stop 异常\n"); }
}

bool vp_render_to_fbo(VideoPluginHandle* h, unsigned int fbo, int w, int hgt) {
    if (!h || !h->player) return false;
    try {
        return h->player->renderToFBO(fbo, w, hgt);
    } catch (...) {
        dbgPrint("[插件] vp_render_to_fbo 异常(已捕获)\n");
        return false;
    }
}

bool vp_render_to_sw(VideoPluginHandle* h, uint8_t* outPixels, int w, int hgt) {
    if (!h || !h->player) return false;
    try {
        return h->player->renderToSW(outPixels, w, hgt);
    } catch (...) {
        dbgPrint("[插件] vp_render_to_sw 异常(已捕获)\n");
        return false;
    }
}

bool vp_acquire_new_sw(VideoPluginHandle* h, const uint8_t** outPixels, int* outW, int* outH) {
    if (!h || !h->player || !outPixels || !outW || !outH) return false;
    try {
        return h->player->acquireNewSWFrame(outPixels, outW, outH);
    } catch (...) {
        dbgPrint("[插件] vp_acquire_new_sw 异常(已捕获)\n");
        return false;
    }
}

void vp_release_sw(VideoPluginHandle* h) {
    if (!h || !h->player) return;
    try {
        h->player->releaseSWFrame();
    } catch (...) { LOGW("[mpv] vp_release_sw: releaseSWFrame 异常\n"); }
}

bool vp_copy_latest_sw(VideoPluginHandle* h, uint8_t* outPixels, int* outW, int* outH) {
    if (!h || !h->player) return false;
    try {
        return h->player->copyLatestSW(outPixels, outW, outH);
    } catch (...) {
        dbgPrint("[插件] vp_copy_latest_sw 异常(已捕获)\n");
        return false;
    }
}

bool vp_gpu_path_active(VideoPluginHandle* h) {
    return h && h->player && h->player->gpuInteropActive();
}

bool vp_acquire_gpu_frame(VideoPluginHandle* h, void** outD3dTex, int* outW, int* outH) {
    if (!h || !h->player || !outD3dTex || !outW || !outH) return false;
    try {
        // GL 队列楔死自恢复 hook — 渲染线程检测到连续双 fence 超时后
        // 已停靠（本函数由主线程每帧调用，gpuPathActive 为真期间必达）。
        // 在此执行拆 interop + SW 渲染上下文重建（主线程才能安全停/起渲染
        // 线程），随后返回 false 让 renderer 本帧落 SW 分支继续播放。
        if (h->player->gpuWedgeTripped())
            h->player->recoverFromGpuWedge();
        return h->player->acquireGpuFrame(outD3dTex, outW, outH);
    } catch (...) {
        dbgPrint("[插件] vp_acquire_gpu_frame 异常(已捕获)\n");
        return false;
    }
}

void vp_release_gpu_frame(VideoPluginHandle* h) {
    if (!h || !h->player) return;
    try {
        h->player->releaseGpuFrame();
    } catch (...) { LOGW("[mpv] vp_release_gpu_frame: releaseGpuFrame 异常\n"); }
}

bool vp_is_ready(VideoPluginHandle* h) {
    return h && h->player ? h->player->isReady() : false;
}

bool vp_has_video(VideoPluginHandle* h) {
    return h && h->player ? h->player->hasVideo() : false;
}

bool vp_has_audio(VideoPluginHandle* h) {
    return h && h->player ? h->player->hasAudio() : false;
}

bool vp_first_frame_ready(VideoPluginHandle* h) {
    return h && h->player ? h->player->firstFrameReady() : false;
}

// (#2635) 装载请求在途(已受理未出首帧) — DLL 导出, host 并发调度用
bool vp_load_in_flight(VideoPluginHandle* h) {
    return h && h->player ? h->player->loadReqPending() : false;
}

bool vp_file_changed(VideoPluginHandle* h) {
    return h && h->player ? h->player->fileChanged() : false;
}

int vp_frame_w(VideoPluginHandle* h) {
    return h && h->player ? h->player->frameW() : 0;
}

int vp_frame_h(VideoPluginHandle* h) {
    return h && h->player ? h->player->frameH() : 0;
}

double vp_estimated_vf_fps(VideoPluginHandle* h) {
    return h && h->player ? h->player->estimatedVfFps() : 0.0;
}

// (#2654) 内容帧率: container-fps优先(稳定), 回落estimated-vf-fps
double vp_content_fps(VideoPluginHandle* h) {
    if (!h || !h->player) return 0.0;
    double c = h->player->containerFps();
    if (c > 5.0 && c < 240.0) return c;
    return h->player->estimatedVfFps();
}

// (#2665) wid嵌入状态 — mpv独立呈现(宿主无帧可取), 宿主尺寸链路据此
// 按frame_w/frame_h直接更新视频显示矩形
bool vp_wid_embed(VideoPluginHandle* h) {
    return h && h->player && h->player->widEmbed();
}

// (#2665无缝切换) wid呈现接管 = 嵌入且装载完成 — 宿主呈现链交接(DComp/
// 挖洞/vid窗SHOW)据此门控, 装载完成前旧GL帧保留冻结显示=无空窗
bool vp_wid_ready(VideoPluginHandle* h) {
    return h && h->player && h->player->widReady();
}

// (#2665 P1b) wid旋转/翻转直通(仅wid模式生效, 其余no-op; 任意角) — 宿主在
// isVideo&&widEmbed的旋转/翻转动作点调用; mpv GPU着色器实现零帧率代价
void vp_set_transform(VideoPluginHandle* h, double deg, bool flipH) {
    if (h && h->player) h->player->applyWidTransform(deg, flipH);
}

// (#2665根修) wid视频窗跟随 — 宿主主线程每帧Present后调用一次(内部矩形去抖
// +层序维护); 插件泵线程不再移动该窗(旧版=跨线程序列化, 拖动迭代掉3Hz)
void vp_wid_sync(VideoPluginHandle* h) {
    if (h && h->player) h->player->widSyncWindow();
}

// (#2665风主令) 硬件直通开关(进程级默认) — 宿主config下发, initBegin裁定wid嵌入
void vp_set_direct_default(bool on) {
    VideoPlayer::setDirectDefault(on);
}

// (#2665根修) 直通切换=重建播放器走首航路径 — 运行时libmpv↔gpu切换输出链
// 中毒(只出首帧后冻结, 0.36.8对照实验铁证), 主线程shutdown+init+保位置重载
void vp_rebuild_player(VideoPluginHandle* h, bool on) {
    if (h && h->player) h->player->rebuildPlayerForDirect(on);
}

// (#2654) 新帧发布唤醒事件句柄(主循环节流等待) — 晋升/换槽后句柄随 active 实例变,
// 调用方每帧重新取即可(promote 秒切无需通知宿主)。
void* vp_frame_event(VideoPluginHandle* h) {
    return h && h->player ? h->player->frameEventHandle() : nullptr;
}

// (#2654) 有已发布未被消费的帧 — 主循环"有货即渲染"(节拍错位漏帧根修)
bool vp_has_new_frame(VideoPluginHandle* h) {
    return h && h->player ? h->player->hasUnconsumedFrame() : false;
}

void vp_set_volume(VideoPluginHandle* h, int vol) {
    if (h && h->player) try { h->player->setVolume(vol); } catch(...) { LOGW("[mpv] vp_set_volume→setVolume 异常\n"); }
}

int vp_volume(VideoPluginHandle* h) {
    return h && h->player ? h->player->volume() : 0;
}

void vp_seek(VideoPluginHandle* h, double seconds) {
    if (h && h->player) try { h->player->seek(seconds); } catch(...) { LOGW("[mpv] vp_seek→seek 异常\n"); }
}

void vp_seek_relative(VideoPluginHandle* h, double delta) {
    if (h && h->player) try { h->player->seekRelative(delta); } catch(...) { LOGW("[mpv] vp_seek_relative→seekRelative 异常\n"); }
}

void vp_set_speed(VideoPluginHandle* h, double speed) {
    if (h && h->player) try { h->player->setSpeed(speed); } catch(...) { LOGW("[mpv] vp_set_speed→setSpeed 异常\n"); }
}

double vp_speed(VideoPluginHandle* h) {
    if (!h || !h->player) return 1.0;
    try { return h->player->speed(); } catch(...) { return 1.0; }
}

void vp_toggle_pause(VideoPluginHandle* h) {
    if (h && h->player) try { h->player->togglePause(); } catch(...) { LOGW("[mpv] vp_toggle_pause→togglePause 异常\n"); }
}

void vp_set_paused(VideoPluginHandle* h, bool paused) {
    if (h && h->player) try { h->player->setPaused(paused); } catch(...) { LOGW("[mpv] vp_set_paused→setPaused 异常\n"); }
}

bool vp_is_paused(VideoPluginHandle* h) {
    if (!h || !h->player) return false;
    try { return h->player->isPaused(); } catch(...) { return false; }
}

double vp_duration(VideoPluginHandle* h) {
    if (!h || !h->player) return 0;
    try { return h->player->duration(); } catch(...) { return 0; }
}

double vp_position(VideoPluginHandle* h) {
    if (!h || !h->player) return 0;
    try { return h->player->position(); } catch(...) { return 0; }
}

void vp_set_loop(VideoPluginHandle* h, bool loop) {
    if (h && h->player) try { h->player->setLoop(loop); } catch(...) { LOGW("[mpv] vp_set_loop→setLoop 异常\n"); }
}

bool vp_loop(VideoPluginHandle* h) {
    return h && h->player ? h->player->loop() : false;
}

bool vp_eof_reached(VideoPluginHandle* h) {
    return h && h->player ? h->player->eofReached() : false;
}

// ---- Track list ----
int vp_track_count(VideoPluginHandle* h) {
    if (!h || !h->player) return 0;
    try { return h->player->trackCount(); } catch(...) { return 0; }
}

bool vp_track_info(VideoPluginHandle* h, int idx,
                   char* type, int type_sz, int* id,
                   char* title, int title_sz, char* lang, int lang_sz, bool* selected) {
    if (!h || !h->player) return false;
    try {
        return h->player->trackInfo(idx, type, type_sz, id, title, title_sz, lang, lang_sz, selected);
    } catch(...) { return false; }
}

void vp_set_sid(VideoPluginHandle* h, int id) {
    if (h && h->player) try { h->player->setSid(id); } catch(...) { LOGW("[mpv] vp_set_sid→setSid 异常\n"); }
}
int vp_get_sid(VideoPluginHandle* h) {
    if (!h || !h->player) return 0;
    try { return h->player->getSid(); } catch(...) { return 0; }
}
void vp_set_aid(VideoPluginHandle* h, int id) {
    if (h && h->player) try { h->player->setAid(id); } catch(...) { LOGW("[mpv] vp_set_aid→setAid 异常\n"); }
}
int vp_get_aid(VideoPluginHandle* h) {
    if (!h || !h->player) return 0;
    try { return h->player->getAid(); } catch(...) { return 0; }
}

int vp_audio_channels(VideoPluginHandle* h) {
    if (!h || !h->player) return 2;
    try { return h->player->getAudioChannels(); } catch(...) { return 2; }
}
void vp_set_audio_channels(VideoPluginHandle* h, const char* mode) {
    if (h && h->player) try { h->player->setAudioChannels(mode); } catch(...) { LOGW("[mpv] vp_set_audio_channels→setAudioChannels 异常\n"); }
}
void vp_audio_channel_mode(VideoPluginHandle* h, char* buf, int buf_sz) {
    if (!h || !h->player || !buf || buf_sz <= 0) { if (buf && buf_sz>0) buf[0]=0; return; }
    try {
        auto s = h->player->getAudioChannelMode();
        strncpy_s(buf, (size_t)buf_sz, s.c_str(), _TRUNCATE);
    } catch(...) { buf[0] = 0; }
}

// ---- Audio balance (stereo pan) ----
void vp_set_audio_balance(VideoPluginHandle* h, float balance) {
    if (h && h->player) try { h->player->setAudioBalance(balance); } catch(...) { LOGW("[mpv] vp_set_audio_balance→setAudioBalance 异常\n"); }
}
float vp_get_audio_balance(VideoPluginHandle* h) {
    if (!h || !h->player) return 0.0f;
    try { return h->player->getAudioBalance(); } catch(...) { return 0.0f; }
}

// ---- Equalizer (multi-band) ----
void vp_set_equalizer(VideoPluginHandle* h, const float* freqs, const float* gains, int count) {
    if (h && h->player) try { h->player->setEqualizer(freqs, gains, count); } catch(...) { LOGW("[mpv] vp_set_equalizer→setEqualizer 异常\n"); }
}

// ---- VR stereo mode (video filter chain) ----
void vp_set_stereo_mode(VideoPluginHandle* h, int mode) {
    if (h && h->player) try { h->player->setStereoMode(mode); } catch(...) { LOGW("[mpv] vp_set_stereo_mode→setStereoMode 异常\n"); }
}

// ---- Music cover browsing ----

// (异步构建轮询已移除: 封面列表构建为同步零解码操作，无异步结果)

int vp_music_cover_build(VideoPluginHandle* h, const char* musicPath) {
    if (!musicPath) return 0;
    try {
        // 相同路径且已有列表：直接返回（避免重复构建）
        if (s_coverBrowser.lastPath() == musicPath && s_coverBrowser.count() > 0)
            return s_coverBrowser.count();

        // 同步构建（零解码：提取内嵌字节+魔数校验+目录扫描，典型<50ms）。
        // 切歌同帧完成 构建→恢复选择(.fcc.json>内嵌cover>fcc.jpg)→一次性推送。
        uint64_t t0 = nowMs();
        int cnt = s_coverBrowser.build(musicPath);
        uint64_t t1 = nowMs();
        pluginLog("[封面] 同步构建完成: %d 项, 耗时 %llu ms\n",
                  cnt, (unsigned long long)(t1 - t0));
        return cnt;
    }
    catch(...) { return 0; }
}
int vp_music_cover_navigate(VideoPluginHandle* h, int direction) {
    try { return s_coverBrowser.navigate(direction); }
    catch(...) { return 0; }
}
bool vp_music_cover_get_pixels(VideoPluginHandle* h, const uint8_t** outPx, int* outW, int* outH) {
    if (!outPx || !outW || !outH) return false;
    try { return s_coverBrowser.getPixels(outPx, outW, outH); }
    catch(...) { return false; }
}
int vp_music_cover_index(VideoPluginHandle* h) {
    return s_coverBrowser.index();
}
int vp_music_cover_count(VideoPluginHandle* h) {
    return s_coverBrowser.count();
}
void vp_music_cover_label(VideoPluginHandle* h, char* buf, int buf_sz) {
    if (!buf || buf_sz <= 0) return;
    try {
        auto& s = s_coverBrowser.label();
        strncpy_s(buf, (size_t)buf_sz, s.c_str(), _TRUNCATE);
    } catch(...) { buf[0]=0; }
}
void vp_music_cover_reset(VideoPluginHandle* h) {
    try { s_coverBrowser.reset(); }
    catch(...) { LOGW("[mpv] vp_music_cover_reset→CoverBrowser.reset 异常\n"); }
}
bool vp_music_cover_source_path(VideoPluginHandle* h, char* buf, int buf_sz) {
    if (!buf || buf_sz <= 0) return false;
    try {
        if (!s_coverBrowser.isDirectoryFile()) return false;
        auto& s = s_coverBrowser.sourcePath();
        if (s.empty()) return false;
        strncpy_s(buf, (size_t)buf_sz, s.c_str(), _TRUNCATE);
        return true;
    } catch(...) { return false; }
}
bool vp_music_cover_raw_data(VideoPluginHandle* h, const uint8_t** outData, int* outSize) {
    if (!outData || !outSize) return false;
    try {
        return s_coverBrowser.getRawData(outData, outSize);
    } catch(...) { return false; }
}
void vp_music_cover_select(VideoPluginHandle* h, int idx) {
    try { s_coverBrowser.select(idx); }
    catch(...) { LOGW("[mpv] vp_music_cover_select→CoverBrowser.select 异常\n"); }
    // 用户从封面弹出框主动选择 → 标记需要持久化
    s_userSelectedCover = true;
}
int vp_music_cover_item_source(VideoPluginHandle* h, int idx) {
    try { return s_coverBrowser.itemSourceAt(idx); }
    catch(...) { return 0; }
}
void vp_music_cover_item_label(VideoPluginHandle* h, int idx, char* buf, int buf_sz) {
    if (!buf || buf_sz <= 0) return;
    try {
        auto& s = s_coverBrowser.itemLabelAt(idx);
        strncpy_s(buf, (size_t)buf_sz, s.c_str(), _TRUNCATE);
    } catch(...) { buf[0]=0; }
}
bool vp_music_cover_load_file(VideoPluginHandle* h, const char* path) {
    if (!path) return false;
    bool ok;
    try { ok = s_coverBrowser.loadExternalFile(path); }
    catch(...) { ok = false; }
    // 用户从封面弹出框主动加载外部图片 → 标记需要持久化
    if (ok) s_userSelectedCover = true;
    return ok;
}
void vp_music_cover_set_none_mode(VideoPluginHandle* h, bool enabled) {
    s_coverForceNone = enabled;
    // Persist to config
    if (s_hostApi && s_hostApi->config_set_bool)
        s_hostApi->config_set_bool("musicCoverForceNone", enabled);
}
bool vp_music_cover_get_none_mode(VideoPluginHandle* h) {
    return s_coverForceNone;
}

bool vp_music_cover_thumbnail(const char* musicPath, const char* savedLabel, int maxDim,
                              uint8_t** outPx, int* outW, int* outH,
                              int* outOrigW, int* outOrigH) {
    if (!musicPath || !outPx || !outW || !outH) return false;
    *outPx = nullptr;
    *outW = *outH = 0;
    if (outOrigW) *outOrigW = 0;
    if (outOrigH) *outOrigH = 0;
    try {
        std::string label = savedLabel ? savedLabel : "";
        auto r = MusicCover::resolveThumbnail(musicPath, label, maxDim);
        if (!r.ok || r.rgba.empty()) return false;
        size_t n = r.rgba.size();
        uint8_t* buf = (uint8_t*)malloc(n);
        if (!buf) return false;
        memcpy(buf, r.rgba.data(), n);
        *outPx = buf;
        *outW = r.w;
        *outH = r.h;
        if (outOrigW) *outOrigW = r.origW;
        if (outOrigH) *outOrigH = r.origH;
        return true;
    } catch (...) {
        return false;
    }
}

double vp_probe_duration(const char* path) {
    if (!path || !path[0]) return -1.0;
    try {
        return VideoPlayer::probeDuration(path);
    } catch (...) {
        return -1.0;
    }
}

bool vp_video_thumbnail(const char* path, int maxDim,
                        uint8_t** outPx, int* outW, int* outH,
                        int* outOrigW, int* outOrigH) {
    pluginLog("[thumbx] vp_video_thumbnail entry path=%s maxDim=%d\n",
              path ? path : "(null)", maxDim);
    return vp_video_thumbnail_at(path, maxDim, -1.0, outPx, outW, outH, outOrigW, outOrigH);
}

bool vp_video_thumbnail_at(const char* path, int maxDim, double seekSec,
                           uint8_t** outPx, int* outW, int* outH,
                           int* outOrigW, int* outOrigH) {
    if (outPx) *outPx = nullptr;
    if (outW) *outW = 0;
    if (outH) *outH = 0;
    if (outOrigW) *outOrigW = 0;
    if (outOrigH) *outOrigH = 0;
    if (!path || !path[0] || maxDim <= 0 || !outPx || !outW || !outH) return false;
    try {
        std::vector<uint8_t> rgba;
        int w = 0, h = 0, ow = 0, oh = 0;
        if (!VideoPlayer::extractVideoThumb(path, maxDim, rgba, w, h, ow, oh, seekSec) || rgba.empty())
            return false;
        uint8_t* buf = (uint8_t*)malloc(rgba.size());
        if (!buf) return false;
        memcpy(buf, rgba.data(), rgba.size());
        *outPx = buf;
        *outW = w;
        *outH = h;
        if (outOrigW) *outOrigW = ow;
        if (outOrigH) *outOrigH = oh;
        return true;
    } catch (...) {
        return false;
    }
}

// ---- Music lyrics ----
bool vp_music_lyrics_build(VideoPluginHandle* h, const char* musicPath) {
    if (!musicPath) return false;
    try {
        VideoPlayer* player = (h && h->player) ? h->player : nullptr;
        pluginLog("[歌词] vp_music_lyrics_build: path=%s handle=%p player=%p\n",
                  musicPath, (void*)h, (void*)player);
        s_lyrics.build(musicPath, player);
        bool has = s_lyrics.hasLyrics();
        pluginLog("[歌词] vp_music_lyrics_build 结果: hasLyrics=%d sources=%d\n",
                  (int)has, s_lyrics.sourceCount() - 1);
        return has;
    } catch(...) { return false; }
}
bool vp_music_lyrics_has(VideoPluginHandle* h) {
    return s_lyrics.hasLyrics();
}
bool vp_music_lyrics_synced(VideoPluginHandle* h) {
    return s_lyrics.isSynced();
}
int vp_music_lyrics_count(VideoPluginHandle* h) {
    return s_lyrics.count();
}
void vp_music_lyrics_current_line(VideoPluginHandle* h, double pos, char* buf, int buf_sz) {
    if (!buf || buf_sz <= 0) return;
    buf[0] = 0;
    try {
        std::string line = s_lyrics.currentLine(pos);
        strncpy_s(buf, (size_t)buf_sz, line.c_str(), _TRUNCATE);
    } catch(...) { LOGW("[mpv] vp_music_lyrics_current_line→Lyrics.currentLine 异常\n"); }
}
void vp_music_lyrics_line_at_offset(VideoPluginHandle* h, double pos, int offset, char* buf, int buf_sz) {
    if (!buf || buf_sz <= 0) return;
    buf[0] = 0;
    try {
        std::string line = s_lyrics.lineAtOffset(pos, offset);
        strncpy_s(buf, (size_t)buf_sz, line.c_str(), _TRUNCATE);
    } catch(...) { LOGW("[mpv] vp_music_lyrics_line_at_offset→Lyrics.lineAtOffset 异常\n"); }
}

// ---- Music lyrics multi-source ----
int vp_music_lyrics_source_count(VideoPluginHandle* h) {
    return s_lyrics.sourceCount();
}
void vp_music_lyrics_source_label(VideoPluginHandle* h, int idx, char* buf, int buf_sz) {
    if (!buf || buf_sz <= 0) return;
    buf[0] = 0;
    try {
        std::string label = s_lyrics.sourceLabel(idx);
        strncpy_s(buf, (size_t)buf_sz, label.c_str(), _TRUNCATE);
    } catch(...) { LOGW("[mpv] vp_music_lyrics_source_label→Lyrics.sourceLabel 异常\n"); }
}
int vp_music_lyrics_selected_source(VideoPluginHandle* h) {
    return s_lyrics.selectedSource();
}
void vp_music_lyrics_select_source(VideoPluginHandle* h, int idx) {
    s_lyrics.selectSource(idx);
}

// ---- Save lyrics embedded into music file ----
// Implemented in tag_writer.cpp (pure file I/O, no ffmpeg)
// Forward declaration for the C++ function in tag_writer.cpp
} // extern "C"
bool saveLyricsEmbedded(const std::string& musicPath, const std::string& lrcText);
bool saveCoverEmbedded(const std::string& musicPath, const uint8_t* coverData, size_t coverSize);
extern "C" {

bool vp_music_lyrics_save_embedded(const char* musicPath, const char* lrcText) {
    if (!musicPath || !lrcText) return false;
    try {
        std::string path(musicPath);
        std::string lyrics(lrcText);

        // Record playback state for restoration after save
        double savedPos = 0;
        bool wasPaused = false;
        VideoPlayer* player = (s_activeHandle && s_activeHandle->player) ? s_activeHandle->player : nullptr;

        if (player) {
            savedPos = player->position();
            wasPaused = player->isPaused();
            // Stop playback to release the file handle
            player->stop();
            // Small delay to let mpv release the file handle
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
        }

        pluginLog("[歌词] 保存内嵌歌词: %s (%zu bytes)\n", path.c_str(), lyrics.size());
        bool ok = saveLyricsEmbedded(path, lyrics);

        if (player) {
            // Reload the file and restore position
            pluginLog("[歌词] 重新加载文件并恢复播放位置: %.1f\n", savedPos);
            player->loadFile(path, savedPos, wasPaused);
        }

        return ok;
    } catch(...) { return false; }
}

// ---- Save embedded cover art into music file ----
// Saves the currently displayed cover image with injected .fcc.json overlay data
// into the music file's tag (MP3: APIC, FLAC: PICTURE).
// Forward declarations for functions in tag_writer.cpp and host-provided helpers

bool vp_music_cover_save_embedded(const char* musicPath) {
    if (!musicPath) return false;
    try {
        std::string path(musicPath);

        // 1. Get current cover raw image data (JPEG/PNG bytes)
        const uint8_t* coverRaw = nullptr;
        int coverSize = 0;
        if (!s_coverBrowser.getRawData(&coverRaw, &coverSize) || !coverRaw || coverSize <= 0) {
            pluginLog("[封面] 保存内嵌封面: 无法获取当前封面原始数据\n");
            return false;
        }

        // 2. Get the current overlay key to read .fcc.json data for this cover
        //    The overlay key is computed by syncMusicOverlayKey() in the host.
        //    For embedded covers: musicPath#CoverLabel (e.g. "song.mp3#Cover 1")
        //    For fcc.jpg: dir/#fcc.jpg
        //    For directory files: the image path directly
        //    We need the host to provide the overlay data JSON.
        std::string coverMetaJson;
        if (s_hostApi && s_hostApi->get_current_file_path) {
            // Build overlay key the same way as computeMusicOverlayKey()
            std::string overlayKey;
            std::string coverLabel = s_coverBrowser.label();
            std::string musicPathNorm = path;
            for (auto& c : musicPathNorm) if (c == '\\') c = '/';
            if (coverLabel == "fcc.jpg") {
                size_t pos = musicPathNorm.find_last_of('/');
                std::string dir = (pos != std::string::npos) ? musicPathNorm.substr(0, pos) : "";
                if (!dir.empty())
                    overlayKey = dir + "/#fcc.jpg";
                else
                    overlayKey = "#fcc.jpg";
            } else {
                // Check if it's a directory file
                if (s_coverBrowser.isDirectoryFile()) {
                    overlayKey = s_coverBrowser.sourcePath();
                } else {
                    overlayKey = musicPathNorm + "#" + coverLabel;
                }
            }

            // Read overlay data for this key from .fcc_cache split file
            if (!overlayKey.empty()) {
                // Extract dir and filename from overlayKey
                std::string dir;
                size_t slashPos = overlayKey.find_last_of('/');
                std::string fname = (slashPos != std::string::npos) ? overlayKey.substr(slashPos + 1) : overlayKey;
                dir = (slashPos != std::string::npos) ? overlayKey.substr(0, slashPos) : "";

                std::string cachePath = dir.empty()
                    ? (".fcc_cache/" + fname + ".fcc.json")
                    : (dir + "/.fcc_cache/" + fname + ".fcc.json");

                // Read split file (entire file IS the image JSON object)
#ifdef _WIN32
                {
                    int wlen = MultiByteToWideChar(CP_UTF8, 0, cachePath.c_str(), -1, nullptr, 0);
                    if (wlen > 1) {
                        std::wstring wpath(wlen - 1, 0);
                        MultiByteToWideChar(CP_UTF8, 0, cachePath.c_str(), -1, wpath.data(), wlen);
                        std::ifstream jf(wpath);
                        if (jf) {
                            coverMetaJson.assign((std::istreambuf_iterator<char>(jf)),
                                                 std::istreambuf_iterator<char>());
                        }
                    }
                }
#else
                {
                    std::ifstream jf(cachePath);
                    if (jf) {
                        coverMetaJson.assign((std::istreambuf_iterator<char>(jf)),
                                             std::istreambuf_iterator<char>());
                    }
                }
#endif
            }
        }

        // 3. Inject metadata into cover image bytes
        std::vector<uint8_t> finalCoverData;
        if (!coverMetaJson.empty() && coverMetaJson != "{}") {
            auto injected = image_meta::writeMetaToMemory(coverRaw, (size_t)coverSize, coverMetaJson);
            if (!injected.empty()) {
                finalCoverData = std::move(injected);
                pluginLog("[封面] 注入元数据成功: %zu → %zu bytes\n",
                          (size_t)coverSize, finalCoverData.size());
            } else {
                pluginLog("[封面] 元数据注入失败，使用原始图片\n");
                finalCoverData.assign(coverRaw, coverRaw + coverSize);
            }
        } else {
            pluginLog("[封面] 无拆分文件数据，使用原始图片\n");
            finalCoverData.assign(coverRaw, coverRaw + coverSize);
        }

        // 4. Record playback state for restoration after save
        double savedPos = 0;
        bool wasPaused = false;
        VideoPlayer* player = (s_activeHandle && s_activeHandle->player) ? s_activeHandle->player : nullptr;

        if (player) {
            savedPos = player->position();
            wasPaused = player->isPaused();
            player->stop();
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
        }

        pluginLog("[封面] 保存内嵌封面: %s (%zu bytes cover)\n", path.c_str(), finalCoverData.size());
        bool ok = saveCoverEmbedded(path, finalCoverData.data(), finalCoverData.size());

        if (player) {
            pluginLog("[封面] 重新加载文件并恢复播放位置: %.1f\n", savedPos);
            player->loadFile(path, savedPos, wasPaused);
        }

        return ok;
    } catch(...) { return false; }
}

} // extern "C"

// ============================================================================
// Standard fcc Plugin API — fcc_plugin_get_api()
// Allows this DLL to be loaded as a standard third-party plugin
// ============================================================================

// Standard API video funcs table — wraps the same VideoPlayer
static void* std_create() {
    return vp_create();
}
static void std_destroy(void* handle) {
    vp_destroy((VideoPluginHandle*)handle);
}
static bool std_init(void* handle, bool useDx11) {
    return vp_init((VideoPluginHandle*)handle, useDx11);
}
static void std_shutdown(void* handle) {
    vp_shutdown((VideoPluginHandle*)handle);
}
static bool std_load_file(void* handle, const char* path, double startTime, bool paused) {
    return vp_load_file((VideoPluginHandle*)handle, path, startTime, paused);
}
static bool std_render_to_sw(void* handle, uint8_t* out, int w, int h) {
    return vp_render_to_sw((VideoPluginHandle*)handle, out, w, h);
}
static bool std_render_to_fbo(void* handle, unsigned int fbo, int w, int h) {
    return vp_render_to_fbo((VideoPluginHandle*)handle, fbo, w, h);
}
static bool std_is_ready(void* handle) {
    return vp_is_ready((VideoPluginHandle*)handle);
}
static bool std_has_video(void* handle) {
    return vp_has_video((VideoPluginHandle*)handle);
}
static bool std_has_audio(void* handle) {
    return vp_has_audio((VideoPluginHandle*)handle);
}
static bool std_first_frame_ready(void* handle) {
    return vp_first_frame_ready((VideoPluginHandle*)handle);
}
// (#2635) 装载请求在途 — 宿主缩略图并发调度区分「主媒体装载期(让路)」与
// 「无主媒体(CLI/看图模式, 全速)」。见 video_player.h loadReqPending()。
static bool std_has_load_in_flight(void* handle) {
    return vp_load_in_flight((VideoPluginHandle*)handle);
}
static bool std_file_changed(void* handle) {
    return vp_file_changed((VideoPluginHandle*)handle);
}
static int std_frame_w(void* handle) {
    return vp_frame_w((VideoPluginHandle*)handle);
}
static int std_frame_h(void* handle) {
    return vp_frame_h((VideoPluginHandle*)handle);
}
static void std_set_volume(void* handle, int vol) {
    vp_set_volume((VideoPluginHandle*)handle, vol);
}
static int std_volume(void* handle) {
    return vp_volume((VideoPluginHandle*)handle);
}
static void std_seek(void* handle, double seconds) {
    vp_seek((VideoPluginHandle*)handle, seconds);
}
static void std_seek_relative(void* handle, double delta) {
    vp_seek_relative((VideoPluginHandle*)handle, delta);
}
static void std_set_speed(void* handle, double speed) {
    vp_set_speed((VideoPluginHandle*)handle, speed);
}
static double std_speed(void* handle) {
    return vp_speed((VideoPluginHandle*)handle);
}
static void std_toggle_pause(void* handle) {
    vp_toggle_pause((VideoPluginHandle*)handle);
}
static void std_set_paused(void* handle, bool paused) {
    vp_set_paused((VideoPluginHandle*)handle, paused);
}
static bool std_is_paused(void* handle) {
    return vp_is_paused((VideoPluginHandle*)handle);
}
static double std_duration(void* handle) {
    return vp_duration((VideoPluginHandle*)handle);
}
static double std_position(void* handle) {
    return vp_position((VideoPluginHandle*)handle);
}
static void std_set_loop(void* handle, bool loop) {
    vp_set_loop((VideoPluginHandle*)handle, loop);
}
static bool std_loop(void* handle) {
    return vp_loop((VideoPluginHandle*)handle);
}
static int std_track_count(void* handle) {
    return vp_track_count((VideoPluginHandle*)handle);
}
static bool std_track_info(void* handle, int idx,
                           char* type, int type_sz, int* id,
                           char* title, int title_sz, char* lang, int lang_sz, bool* selected) {
    return vp_track_info((VideoPluginHandle*)handle, idx, type, type_sz, id, title, title_sz, lang, lang_sz, selected);
}
static void std_set_sid(void* handle, int id) {
    vp_set_sid((VideoPluginHandle*)handle, id);
}
static int std_get_sid(void* handle) {
    return vp_get_sid((VideoPluginHandle*)handle);
}
static void std_set_aid(void* handle, int id) {
    vp_set_aid((VideoPluginHandle*)handle, id);
}
static int std_get_aid(void* handle) {
    return vp_get_aid((VideoPluginHandle*)handle);
}
static int std_audio_channels(void* handle) {
    return vp_audio_channels((VideoPluginHandle*)handle);
}
static void std_set_audio_channels(void* handle, const char* mode) {
    vp_set_audio_channels((VideoPluginHandle*)handle, mode);
}
static void std_audio_channel_mode(void* handle, char* buf, int sz) {
    vp_audio_channel_mode((VideoPluginHandle*)handle, buf, sz);
}

// #9640 两阶段init包装
static bool std_init_begin(void* handle, bool useDx11) {
    return vp_init_begin((VideoPluginHandle*)handle, useDx11);
}
static bool std_init_core_done(void* handle) {
    return vp_init_core_done((VideoPluginHandle*)handle);
}
static bool std_init_core_failed(void* handle) {
    return vp_init_core_failed((VideoPluginHandle*)handle);
}
static bool std_init_finish(void* handle) {
    return vp_init_finish((VideoPluginHandle*)handle);
}
// #9640 挂起加载包装(播放槽 — h->player=当前活跃槽, promote后activeIdx
// 会移动, 不能硬编码slots[0])
static bool std_has_pending_load(void* handle) {
    auto* h = (VideoPluginHandle*)handle;
    return h && h->player ? h->player->hasPendingLoadAfterRc() : false;
}
static void std_flush_pending_load(void* handle) {
    auto* h = (VideoPluginHandle*)handle;
    if (h && h->player) h->player->flushPendingLoadAfterRc();
}
// 挂起路径校验/过期丢弃 — 补发前校验仍是当前文件, 已切走则丢弃
static bool std_pending_load_matches(void* handle, const char* path) {
    auto* h = (VideoPluginHandle*)handle;
    return h && h->player ? h->player->pendingLoadMatches(path) : false;
}
static void std_drop_pending_load(void* handle) {
    auto* h = (VideoPluginHandle*)handle;
    if (h && h->player) h->player->dropPendingLoad();
}

static FccVideoPluginFuncs s_videoFuncs = {
    std_create, std_destroy, std_init, std_shutdown,
    std_load_file, std_render_to_sw, std_render_to_fbo,
    std_is_ready, std_has_video, std_has_audio,
    std_first_frame_ready, std_file_changed,
    std_frame_w, std_frame_h,
    std_set_volume, std_volume,
    std_seek, std_seek_relative,
    std_set_speed, std_speed,
    std_toggle_pause, std_set_paused, std_is_paused,
    std_duration, std_position,
    std_set_loop, std_loop,
    std_track_count, std_track_info,
    std_set_sid, std_get_sid,
    std_set_aid, std_get_aid,
    std_audio_channels, std_set_audio_channels, std_audio_channel_mode,
    // #9640 两阶段init(尾部追加)
    std_init_begin, std_init_core_done, std_init_core_failed, std_init_finish,
    std_has_pending_load, std_flush_pending_load,
    // #9640续: 挂起路径校验/过期丢弃(尾部追加)
    std_pending_load_matches, std_drop_pending_load,
    // (#2635) 装载在途查询(尾部追加) — 缩略图并发调度防死锁
    std_has_load_in_flight
};

// 音乐模式双击不触发全屏（仅F键/菜单可切换）
// 插件不处理双击，避免状态冲突

static bool std_plugin_init(const FccHostApi* host) {
    s_hostApi = host;

    // DLL 编译了独立的 log.cpp 副本(static g_debugEnabled=false),
    // video_player.cpp 的所有 dbgPrint(渲染线程心跳/SW发布率自适应/FILE_LOADED
    // 状态机)在插件内会被静默吞掉。这里镜像 host 的调试开关: --debug/--log 时
    // 开启 DLL 侧日志(写同一 %TEMP%\fcc_log.txt, 与主程序日志汇合)。
    if (host && host->has_arg && (host->has_arg("--debug") || host->has_arg("--log"))) {
        setDebugEnabled(true);
    }

    // 音乐封面图片解码完全由主体 API 提供
    // （music_cover.cpp 已删除插件私有 stb/libwebp/WIC 解码栈）
    if (host) {
        MusicCoverHostDecoders decoders;
        decoders.decodeMem = host->decode_image_memory;
        decoders.decodeFile = host->decode_image_file;
        setMusicCoverHostDecoders(decoders);
    }

    // Restore persisted cover "none" mode
    if (host && host->config_get_bool)
        s_coverForceNone = host->config_get_bool("musicCoverForceNone");

    // Register plugin keybind actions for music cover navigation
    if (host && host->keybind_register_action && host->keybind_register_binding) {
        // Cover navigation callback
        auto coverNavCb = [](const char* actionId, void* /*userdata*/) {
            if (!s_hostApi) return;
            if (s_coverBrowser.count() <= 1) return;
            int dir = (strcmp(actionId, "music_next_cover") == 0) ? 1 : -1;
            s_coverBrowser.navigate(dir);
            // 持久化由 std_plugin_update 统一延迟处理
            if (s_hostApi->sync_music_overlay)
                s_hostApi->sync_music_overlay();
        };

        host->keybind_register_action(
            "music_next_cover", "音乐模式下一张封面", "音乐封面",
            coverNavCb, nullptr);
        host->keybind_register_action(
            "music_prev_cover", "音乐模式上一张封面", "音乐封面",
            coverNavCb, nullptr);

        // Default bindings: Ctrl+Shift+→ / Ctrl+Shift+←
        // FCC_KEY_RIGHT=262, FCC_KEY_LEFT=263, FCC_MOD_CTRL=1, FCC_MOD_SHIFT=2
        host->keybind_register_binding(
            "music_next_cover", 0 /*FCC_INPUT_KEYBOARD*/,
            262 /*FCC_KEY_RIGHT*/, 1|2 /*Ctrl+Shift*/, "Ctrl+Shift+\xe2\x86\x92"/*→*/);
        host->keybind_register_binding(
            "music_prev_cover", 0 /*FCC_INPUT_KEYBOARD*/,
            263 /*FCC_KEY_LEFT*/, 1|2 /*Ctrl+Shift*/, "Ctrl+Shift+\xe2\x86\x90"/*←*/);
    }

    // 音乐模式双击不触发全屏（仅F键/菜单可切换），插件不注册双击检测

    return true;
}
static void std_plugin_shutdown() {
    // #3115: 先回收 DLL 内后台线程（封面预取 / mpv 退役销毁池），再清 host 解码注入。
    // 宿主随后 FreeLibrary — 线程若仍在 DLL/libmpv 代码中执行 = use-after-free；
    // s_coverBrowser 静态析构后线程持已析构 m_itemMtx 同理。
    musicCoverJoinBackground(3000);
    vpJoinBackgroundThreads(3000);
    s_hostApi = nullptr;
    // 清空 host 解码注入
    MusicCoverHostDecoders emptyDecoders;
    setMusicCoverHostDecoders(emptyDecoders);
}
static void std_plugin_update(double curTime) {
    if (!s_hostApi) return;

    static int s_lastSentIdx = -2;
    static std::string s_lastMusicPath;
    static uint32_t s_lastBuildGen = 0;
    static std::string s_lastFingerprint;  // 上次实际送显的封面指纹

    int curIdx = s_coverBrowser.index();
    int curCount = s_coverBrowser.count();
    uint32_t curBuildGen = s_coverBrowser.buildGen();

    static int s_lastCount = -1;
    static std::string s_lastCoverPath;
    std::string curLabel = s_coverBrowser.label();
    std::string curMusicPath = s_coverBrowser.lastPath();
    bool pathChanged = (curMusicPath != s_lastMusicPath);
    bool buildChanged = (curBuildGen != s_lastBuildGen);
    bool listChanged = (curCount != s_lastCount) || (curLabel != s_lastCoverPath);
    bool needUpdate = (curIdx != s_lastSentIdx) || listChanged || pathChanged || buildChanged;

    // 切歌后恢复用户上次查看的封面
    if ((pathChanged || buildChanged) && !curMusicPath.empty() && curCount > 1) {
        // 切歌是自动行为，清除用户主动选择标志
        s_userSelectedCover = false;
        // 检查切歌前实际显示的封面是否为 fcc.jpg
        // 注意：build() 会 reset() 将 m_idx 清零，此时 curLabel 已是新歌曲的第一张封面，
        // 不能用 curLabel 判断切歌前的状态，必须用 s_lastFingerprint 追溯
        bool wasFccJpg = (s_lastFingerprint == "fcc.jpg");
        // 切歌前是否有实际显示的封面（首次打开时 s_lastFingerprint 为空）
        bool hadPrevCover = !s_lastFingerprint.empty();
        if (s_coverForceNone || wasFccJpg) {
            // "无"/默认封面模式：切歌时始终选中 fcc.jpg，不恢复上次封面
            if (s_coverBrowser.navigateToLabel("fcc.jpg")) {
                pluginLog("[封面] none模式: 切歌选中 fcc.jpg\n");
                curIdx = s_coverBrowser.index();
                curLabel = s_coverBrowser.label();
                needUpdate = true;
                if (s_hostApi->sync_music_overlay)
                    s_hostApi->sync_music_overlay();
            }
        } else {
            // 切歌前不是 fcc.jpg，且 none 模式关闭
            // 优先从 .fcc.json 恢复上次保存的封面标签
            bool restored = false;
            if (s_hostApi->get_music_cover_label) {
                char savedLabel[256];
                bool found = s_hostApi->get_music_cover_label(curMusicPath.c_str(), savedLabel, sizeof(savedLabel));
                pluginLog("[封面] 恢复检查: pathChg=%d buildChg=%d path='%s' found=%d label='%s'\n",
                          (int)pathChanged, (int)buildChanged, curMusicPath.c_str(), (int)found,
                          found ? savedLabel : "(none)");
                if (found && s_coverBrowser.navigateToLabel(savedLabel)) {
                    pluginLog("[封面] 恢复上次封面: '%s'\n", savedLabel);
                    restored = true;
                }
            }
            // .fcc.json 无记录或恢复失败
            if (!restored) {
                if (hadPrevCover) {
                    // 切歌（非首次打开）：切歌前不是 fcc.jpg，
                    // 不应停留在 build() 默认的 fcc.jpg，改为选中第一张音乐内嵌封面
                    if (s_coverBrowser.navigateToFirstMusicEmbedded()) {
                        pluginLog("[封面] 切歌前非fcc封面，自动选中音乐内嵌封面\n");
                        curIdx = s_coverBrowser.index();
                        curLabel = s_coverBrowser.label();
                        needUpdate = true;
                        if (s_hostApi->sync_music_overlay)
                            s_hostApi->sync_music_overlay();
                    }
                }
                // 首次打开（hadPrevCover=false）：保持 build() 默认选中 fcc.jpg
            } else {
                curIdx = s_coverBrowser.index();
                curLabel = s_coverBrowser.label();
                needUpdate = true;
                if (s_hostApi->sync_music_overlay)
                    s_hostApi->sync_music_overlay();
            }
        }
    }

    if (curCount >= 1) {
        if (needUpdate) {
            // 指纹对比：如果新封面与当前显示的封面完全相同，跳过切图流程
            const std::string& curFp = s_coverBrowser.fingerprint();
            if (!s_lastFingerprint.empty() && curFp == s_lastFingerprint
                && s_coverOverrideActive
                && s_hostApi->is_display_overridden
                && s_hostApi->is_display_overridden()) {
                pluginLog("[封面] 跳过切图(相同封面): fp='%s' idx=%d label='%s' path='%s'\n",
                          curFp.c_str(), curIdx, curLabel.c_str(), curMusicPath.c_str());
                if (s_activeHandle && s_activeHandle->player)
                    s_activeHandle->player->setVideoEnabled(false);
                // 封面像素未变，但 label/path 可能变了 → 仍需同步 overlay key
                // 以确保正确的物理曲线(.fcc.json)被加载
                if (s_hostApi->sync_music_overlay)
                    s_hostApi->sync_music_overlay();
                if (s_userSelectedCover && !curMusicPath.empty() && !curLabel.empty()) {
                    s_pendingSaveLabel.first = curMusicPath;
                    s_pendingSaveLabel.second = curLabel;
                    s_saveLabelTimer = 1.0;
                }
                s_userSelectedCover = false;
                s_lastSentIdx = curIdx;
                s_lastCount = curCount;
                s_lastCoverPath = curLabel;
                s_lastMusicPath = curMusicPath;
                s_lastBuildGen = curBuildGen;
            } else {
                // #2269 新封面像素解码移后台(host解码器thread_local, 线程安全):
                // 未解码本帧只预热不推送(消除主线程~90ms解码卡顿),
                // 不更新跟踪变量 → 下一帧重进 needUpdate 命中缓存推送。
                // 每(idx+label)只spawn一次: 解码失败下帧走同步兜底, 防线程风暴
                static int s_warmTriedIdx = -2;
                static std::string s_warmTriedLabel;
                if (s_coverBrowser.currentNeedsDecode() &&
                    (s_warmTriedIdx != curIdx || s_warmTriedLabel != curLabel)) {
                    s_warmTriedIdx = curIdx;
                    s_warmTriedLabel = curLabel;
                    s_coverBrowser.prefetchCurrentAsync();
                    pluginLog("[封面] 像素后台预热启动: idx=%d label='%s'\n",
                              curIdx, curLabel.c_str());
                    s_lastSentIdx = curIdx;  // 防同帧重复; 下帧靠listChanged重进
                } else {
                const uint8_t* px = nullptr;
                int w = 0, h = 0;
                if (s_coverBrowser.getPixels(&px, &w, &h) && px && w > 0 && h > 0) {
                    // 推送首帧像素 + 封面源路径（一次性）。
                    // 显示形式（静态/动画/透明）完全由主体决定:
                    //   - EMBEDDED(音乐内嵌/fcc.jpg): 无源文件 → 主体按静态像素显示
                    //   - DIRECTORY_FILE: 携带文件路径 → 主体自行判定是否动画接管播放
                    const char* coverSrc = s_coverBrowser.isDirectoryFile()
                                               ? s_coverBrowser.sourcePath().c_str()
                                               : nullptr;
                    if (s_hostApi->set_display_override_src)
                        s_hostApi->set_display_override_src(px, w, h, coverSrc);
                    else
                        s_hostApi->set_display_override(px, w, h);
                    s_coverOverrideActive = true;
                    // 封面已由 display override 提供：关掉 mpv 视频轨，避免 album-art
                    // 解码 + SW 渲染与 DX11/粒子抢 GPU（图片模式无此开销 → 4000+fps）
                    if (s_activeHandle && s_activeHandle->player)
                        s_activeHandle->player->setVideoEnabled(false);
                    s_lastFingerprint = curFp;
                    pluginLog("[封面] 更新封面: idx=%d gen=%d pathChg=%d buildChg=%d label='%s' path='%s' %dx%d\n",
                              curIdx, curBuildGen, (int)pathChanged, (int)buildChanged,
                              curLabel.c_str(), curMusicPath.c_str(), w, h);
                    // 同步 overlay key: 更新 g_overlay.currentImage 为封面对应的 key
                    // → 触发 checkSoftBodyRebuild() 从 .fcc.json 加载物理曲线
                    // → 柔体重建 → 声浪 physics_set_direct_wind 才能生效
                    if (s_hostApi->sync_music_overlay)
                        s_hostApi->sync_music_overlay();
                    if (s_userSelectedCover && !curMusicPath.empty() && !curLabel.empty()) {
                        s_pendingSaveLabel.first = curMusicPath;
                        s_pendingSaveLabel.second = curLabel;
                        s_saveLabelTimer = 1.0;
                    }
                    s_userSelectedCover = false;
                    // 成功才更新跟踪变量：避免 getPixels 失败时 display override 永远不更新
                    s_lastSentIdx = curIdx;
                    s_lastCount = curCount;
                    s_lastCoverPath = curLabel;
                    s_lastMusicPath = curMusicPath;
                    s_lastBuildGen = curBuildGen;
                } else {
                    pluginLog("[封面] getPixels失败: idx=%d gen=%d count=%d (不更新跟踪变量，下帧重试)\n",
                              curIdx, curBuildGen, curCount);
                    // 不更新 s_lastMusicPath/s_lastBuildGen，下一帧自动重试
                }
                } // #2269 预热分支闭合: 推送路径(解码已就绪或同步兜底)
            }
        }
    } else if (s_coverOverrideActive) {
        s_hostApi->clear_display_override();
        s_coverOverrideActive = false;
        if (s_activeHandle && s_activeHandle->player)
            s_activeHandle->player->setVideoEnabled(true);
        s_lastSentIdx = -2;
        s_lastMusicPath.clear();
        s_lastBuildGen = 0;
        s_lastFingerprint.clear();
    }

    // ── 歌词重试：mpv metadata可能延迟可用 ──
    if (s_lyrics.needsRetry() && s_activeHandle && s_activeHandle->player) {
        s_lyrics.tryEmbedded(s_activeHandle->player);
    }

    // 延迟持久化封面标签
    if (s_saveLabelTimer > 0) {
        s_saveLabelTimer -= curTime - s_lastPluginUpdateTime;
        s_lastPluginUpdateTime = curTime;
        if (s_saveLabelTimer <= 0) {
            s_saveLabelTimer = 0;
            if (s_hostApi->set_music_cover_label && !s_pendingSaveLabel.first.empty())
                s_hostApi->set_music_cover_label(s_pendingSaveLabel.first.c_str(),
                                                 s_pendingSaveLabel.second.c_str());
            s_pendingSaveLabel.first.clear();
            s_pendingSaveLabel.second.clear();
        }
    } else {
        s_lastPluginUpdateTime = curTime;
    }
}

static FccPluginApi s_pluginApi = {
    FCC_PLUGIN_API_VERSION,
    FCC_CAT_VIDEO,
    "mpv_player",
    "MPV-based video playback plugin (standard API)",
    std_plugin_init,
    std_plugin_shutdown,
    std_plugin_update,
    &s_videoFuncs,
    nullptr,  // handle_command (mpv doesn't handle CLI subcommands)
    {nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr}
};

extern "C" {
const FccPluginApi* fcc_plugin_get_api(void) {
    return &s_pluginApi;
}
} // extern "C"
