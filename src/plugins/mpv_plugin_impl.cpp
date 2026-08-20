// ============================================================================
// fcc MPV Plugin Implementation — wraps VideoPlayer with C API
// This file is compiled into fcc_mpv_plugin.dll
// ============================================================================
#include "mpv_plugin_api.h"
#include "fcc_plugin_api.h"
#include "video_player.h"
#include "music_cover.h"
#include "music_lyrics.h"
#include "airwave.h"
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
static bool s_airwavePanelJustOpened = false;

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
// (--debug/--log/--test-all/--auto-test), matching requirement #1591:
// no log output by default.
static FILE* getPluginLogFile() {
    static FILE* s_logFile = []() -> FILE* {
        // Follow host log switch: the DLL's own g_debugEnabled copy is
        // independent from the exe, so query the host via has_arg().
        if (s_hostApi && s_hostApi->has_arg) {
            bool on = s_hostApi->has_arg("--debug") || s_hostApi->has_arg("--log") ||
                      s_hostApi->has_arg("--test-all") || s_hostApi->has_arg("--auto-test");
            if (!on) return nullptr;
        } else {
            return nullptr; // no host API yet -> no logging
        }
        char tmpDir[MAX_PATH];
        if (!GetTempPathA(MAX_PATH, tmpDir)) return nullptr;
        char logPath[MAX_PATH];
        snprintf(logPath, sizeof(logPath), "%sfcc_plugin.log", tmpDir);
        return fopen(logPath, "a");
    }();
    return s_logFile;
}

// Host log switch (same flags as getPluginLogFile). Checked per call so
// pluginLog called before init() stays silent.
static bool pluginLogEnabled() {
    if (!s_hostApi || !s_hostApi->has_arg) return false;
    return s_hostApi->has_arg("--debug") || s_hostApi->has_arg("--log") ||
           s_hostApi->has_arg("--test-all") || s_hostApi->has_arg("--auto-test");
}

// Write UTF-8 buf to stderr. Pipe protocol is unified UTF-8 (#1591):
// fcc_cli.exe decodes with CP_UTF8 and renders via WriteConsoleW (code-page
// independent). This replaces the old UTF-8->ACP conversion which broke when
// the console was not GBK or when mixed with other UTF-8 writers.
static void pluginLogWriteStderr(const char* buf, int n) {
    fwrite(buf, 1, (size_t)n, stderr);
    fflush(stderr);
}

void pluginLog(const char* fmt, ...) {
    // Default OFF (#1591): only log when host command line has a log flag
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

    // 异步预读队列（仅非活跃槽；主线程只 enqueue）
    std::mutex qMu;
    std::condition_variable qCv;
    std::deque<PrefetchReq> q;
    std::thread worker;
    std::atomic<bool> workerStop{false};
    std::atomic<bool> workerStarted{false};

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

/// 驱逐最久未用的非活跃槽。持锁进入；shutdown/delete 必须在锁外，避免与退出 join 死锁。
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
        lk.unlock();
        if (doomed) {
            try { doomed->shutdown(); } catch (...) {}
            delete doomed;
        }
        lk.lock();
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
            try { if (vp) vp->stop(); } catch (...) {}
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

    const int vol = from->volume();
    const bool loop = from->loop();
    const double speed = from->speed();
    const int demotedIdx = h->activeIdx;

    // 钉住两端：解锁后预读/驱逐不得复用或 delete 这两个实例（否则 UAF → Del 二次崩）
    h->slots[demotedIdx].state = SlotState::Busy;
    h->slots[toIdx].state = SlotState::Busy;
    h->activeIdx = toIdx;
    h->syncPlayerPtr();
    s_activeHandle = h;
    h->touch(demotedIdx);
    h->touch(toIdx);

    lk.unlock();
    from->setPaused(true);
    from->setOutputMuted(true);
    // 关键：彻底停掉降级槽的渲染线程。仅 setStandbyMode 只降优先级、不 join，
    // 旧线程会继续 processMpvEvents + publish 帧——快速切视频时这些帧可能在后续
    // 切换之间闪现。pauseRenderThread join 线程并作废已发布帧，确保该槽静止。
    from->pauseRenderThread();
    // 关键修复：setPaused(true) 只是把 pause 命令塞进 pending 队列，而该队列由
    // 渲染线程 flush；pauseRenderThread 已经 join 了渲染线程 → 排队的 pause 永远
    // 不会下发到 mpv，降级槽的 AO 继续播上一视频的声音。这里在 gate 内直接对
    // mpv 下达 pause + volume=0，音频立刻停。
    from->applyDemotePauseMute();
    from->setStandbyMode(true, true);

    to->setStandbyMode(false, true);
    to->setDemuxerProfile(true);
    // 串帧防御：promote 秒切回曾降级的槽时，该实例在待命期间其 mpv 内部状态
    // 可能已被别的文件污染（keep-on 继续解码、迟到的 loadfile 事件、teardown
    // reconfig 等）。先停掉它的渲染线程（幂等：已停则空操作），持 mpvGate 主动
    // 校验 mpv 当前 filename 是否真的等于 m_currentPath 的 basename。
    // 不一致 → 拒绝本次 promote（返回 false），让上层改走 cold loadFile 重新加载，
    // 确保屏幕上显示的永远是「实例内部确实正在播放的那个文件」。
    to->pauseRenderThread();
    // 晋升为播放槽：从 standby 的 hwdec=no 切回硬解。
    // 必须在 pauseRenderThread（join 渲染线程）之后调用：渲染线程活时主线程
    // 直接 mpv_set_property 与其 mpv_render_context_render 并发竞争 mpv 内部
    // 状态/锁——hwdec 切换触发 decoder reinit，reinit 事件打进正在渲染的线程，
    // 中间态渲染出 vo 残留的其他文件旧帧 → 概率性串帧。
    to->enableHardwareDecode();
    if (to->isMidiMode())
        pluginLog("[视频] promote MIDI槽: path=%s paused=%d\n",
                  to->currentPath().c_str(), (int)to->m_midiPaused);
    if (!to->mpvFileMatchesCurrent()) {
        dbgPrint("[视频] promote 拒绝：槽内 mpv 文件与目标不一致，改走 cold load: %s\n",
                 to->currentPath().c_str());
        to->clearPathState();
        // 回滚：to 保持 Idle（path 已不可信），from 复位为原 active
        h->activeIdx = demotedIdx;
        h->syncPlayerPtr();
        s_activeHandle = h;
        h->slots[toIdx].state = SlotState::Idle;
        h->slots[toIdx].path.clear();
        h->slots[demotedIdx].state = from->currentPath().empty() ? SlotState::Idle : SlotState::Ready;
        if (!from->currentPath().empty())
            h->slots[demotedIdx].path = from->currentPath();
        // from 的渲染线程在 437 行已被 pause；若它仍是有画面的当前文件，拉回来
        if (!from->currentPath().empty()) {
            from->setStandbyMode(false, true); // 恢复播放级 demux 配置（468 行曾降为 standby）
            from->setOutputMuted(false);
            from->resumeRenderThread();
        }
        return false;
    }
    // 降级过的槽渲染线程可能已 pause；晋升时确保拉起（已是 Ready 但曾被 demote 过）。
    to->resumeRenderThread();
    to->setOutputMuted(false);
    to->applyVolumeNow(vol);
    to->setLoop(loop);
    to->setSpeed(speed);
    to->markFileChanged();
    applyResumePosition(to, startTime, false);
    to->setPaused(startPaused);
    if (!startPaused)
        to->setPaused(false);
    lk.lock();

    const int fromIdx = findSlotIndexByVp(h, from);
    const int newToIdx = findSlotIndexByVp(h, to);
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
            from->setStandbyMode(false, true);
            from->setOutputMuted(false);
            from->resumeRenderThread();
        }
        return false;
    }
    if (h->slots[newToIdx].vp == to) {
        h->activeIdx = newToIdx;
        h->syncPlayerPtr();
        s_activeHandle = h;
    }

    // 降级槽立即释放资源（stop 而非留 Ready）：prefetch 马上会以 standby 模式
    // 重新加载新 current 的 ±1 邻居（若旧 active 恰好仍是邻居会立即重载回来）。
    // 留 Ready 的问题：连续切换视频时降级实例持有 demux 缓存/句柄/解码面，
    // 旧逻辑只在池满时才覆盖它 → 实例越积越多（线程/NVDEC/VRAM 累积）。
    // 停止后槽标 Idle，步骤1（复用 Idle 槽）优先复用它 → 池规模稳定。
    if (!from->currentPath().empty()) {
        lk.unlock();
        try { from->stop(); } catch (...) {}
        lk.lock();
    }
    const int fromIdx2 = findSlotIndexByVp(h, from);
    if (fromIdx2 >= 0 && h->slots[fromIdx2].vp == from) {
        h->slots[fromIdx2].path.clear();
        h->slots[fromIdx2].state = SlotState::Idle;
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
            try { vp->stop(); } catch (...) {}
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

    // 锁外 loadFile。驱逐可能移动槽下标，完成后必须按 vp 回查。
    vp->setStandbyMode(true);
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
        try { vp->stop(); } catch (...) {}
        markSlotIdleLocked(h, vp);
        return;
    }
    // 尽量等首帧锁存后再标 Ready（有画面秒切）；音频-only 等不到也照样 Ready
    if (!vp->firstFrameReady()) {
        lk.unlock();
        for (int i = 0; i < 200 && !vp->firstFrameReady(); ++i) {
            if (h->workerStop.load(std::memory_order_acquire)) break;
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
            try { vp->stop(); } catch (...) {}
            markSlotIdleLocked(h, vp);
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
        try { vp->stop(); } catch (...) {}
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
    if (!systemMemoryOk(h)) {
        h->slots[readyIdx].lastUsedMs = UINT64_MAX / 2;
        evictLruUntilMemoryOk(h, lk);
    }
    dbgPrint("[视频] 预读就绪 #%d %s @%.2f inst=%.1fMB\n",
             readyIdx, path.c_str(), startTime,
             vp->estimateMemoryBytes() / (1024.0 * 1024.0));
}

static void prefetchWorkerMain(VideoPluginHandle* h) {
#ifdef _WIN32
    // 低于 UI，但高于 IDLE，避免预读太慢导致切过去一直停在上一帧
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
#endif
    while (!h->workerStop.load(std::memory_order_acquire)) {
        PrefetchReq req;
        {
            std::unique_lock<std::mutex> lk(h->qMu);
            h->qCv.wait(lk, [&] {
                return h->workerStop.load(std::memory_order_acquire) || !h->q.empty();
            });
            if (h->workerStop.load(std::memory_order_acquire)) break;
            req = std::move(h->q.front());
            h->q.pop_front();
        }
        try {
            prefetchDoSync(h, req.path, req.startTime);
        } catch (...) {
            dbgPrint("[视频] 预读线程异常\n");
        }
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
        try { vp->stop(); } catch (...) {}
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
            try { vp->shutdown(); } catch (...) {}
            delete vp;
        }
    } catch (...) {
        dbgPrint("[插件] vp_destroy 异常(已捕获)\n");
    }
    delete h;
}

bool vp_init(VideoPluginHandle* h, bool useDx11) {
    if (!h || h->slots.empty() || !h->slots[0].vp) return false;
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

void vp_shutdown(VideoPluginHandle* h) {
    if (!h) return;
    try {
        h->inited = false;
        stopPrefetchWorker(h);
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
            try { vp->shutdown(); } catch (...) {}
            delete vp;
        }
        if (keep) {
            try { keep->shutdown(); } catch (...) {}
        }
    } catch (...) { dbgPrint("[插件] vp_shutdown 异常(已捕获)\n"); }
}

bool vp_load_file(VideoPluginHandle* h, const char* path, double startTime, bool startPaused) {
    if (!h || !h->player || !path) return false;
    try {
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
        bool ok = h->player->loadFile(path, startTime, startPaused);
        if (ok) {
            std::unique_lock<std::mutex> lk(h->poolMu);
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
            applyResumePosition(h->player, startTime, false);
            h->player->setPaused(startPaused);
            if (!startPaused) h->player->setPaused(false);
            h->slots[h->activeIdx].path = path;
            h->touch(h->activeIdx);
            return true;
        }
        int hit = findSlotByPathLocked(h, path, false, true);
        if (hit >= 0 && promoteSlot(h, lk, hit, startTime, startPaused)) {
            evictLruUntilMemoryOk(h, lk);
            return true;
        }
        return false;
    } catch (...) {
        return false;
    }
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
        try { vp->stop(); } catch (...) {}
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
    } catch (...) {}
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

bool vp_copy_latest_sw(VideoPluginHandle* h, uint8_t* outPixels, int* outW, int* outH) {
    if (!h || !h->player) return false;
    try {
        return h->player->copyLatestSW(outPixels, outW, outH);
    } catch (...) {
        dbgPrint("[插件] vp_copy_latest_sw 异常(已捕获)\n");
        return false;
    }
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

bool vp_file_changed(VideoPluginHandle* h) {
    return h && h->player ? h->player->fileChanged() : false;
}

int vp_frame_w(VideoPluginHandle* h) {
    return h && h->player ? h->player->frameW() : 0;
}

int vp_frame_h(VideoPluginHandle* h) {
    return h && h->player ? h->player->frameH() : 0;
}

void vp_set_volume(VideoPluginHandle* h, int vol) {
    if (h && h->player) try { h->player->setVolume(vol); } catch(...) {}
}

int vp_volume(VideoPluginHandle* h) {
    return h && h->player ? h->player->volume() : 0;
}

void vp_seek(VideoPluginHandle* h, double seconds) {
    if (h && h->player) try { h->player->seek(seconds); } catch(...) {}
}

void vp_seek_relative(VideoPluginHandle* h, double delta) {
    if (h && h->player) try { h->player->seekRelative(delta); } catch(...) {}
}

void vp_set_speed(VideoPluginHandle* h, double speed) {
    if (h && h->player) try { h->player->setSpeed(speed); } catch(...) {}
}

double vp_speed(VideoPluginHandle* h) {
    if (!h || !h->player) return 1.0;
    try { return h->player->speed(); } catch(...) { return 1.0; }
}

void vp_toggle_pause(VideoPluginHandle* h) {
    if (h && h->player) try { h->player->togglePause(); } catch(...) {}
}

void vp_set_paused(VideoPluginHandle* h, bool paused) {
    if (h && h->player) try { h->player->setPaused(paused); } catch(...) {}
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
    if (h && h->player) try { h->player->setLoop(loop); } catch(...) {}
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
    if (h && h->player) try { h->player->setSid(id); } catch(...) {}
}
int vp_get_sid(VideoPluginHandle* h) {
    if (!h || !h->player) return 0;
    try { return h->player->getSid(); } catch(...) { return 0; }
}
void vp_set_aid(VideoPluginHandle* h, int id) {
    if (h && h->player) try { h->player->setAid(id); } catch(...) {}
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
    if (h && h->player) try { h->player->setAudioChannels(mode); } catch(...) {}
}
void vp_audio_channel_mode(VideoPluginHandle* h, char* buf, int buf_sz) {
    if (!h || !h->player || !buf || buf_sz <= 0) { if (buf && buf_sz>0) buf[0]=0; return; }
    try {
        auto s = h->player->getAudioChannelMode();
        strncpy(buf, s.c_str(), buf_sz-1); buf[buf_sz-1]=0;
    } catch(...) { buf[0] = 0; }
}

// ---- Audio balance (stereo pan) ----
void vp_set_audio_balance(VideoPluginHandle* h, float balance) {
    if (h && h->player) try { h->player->setAudioBalance(balance); } catch(...) {}
}
float vp_get_audio_balance(VideoPluginHandle* h) {
    if (!h || !h->player) return 0.0f;
    try { return h->player->getAudioBalance(); } catch(...) { return 0.0f; }
}

// ---- Equalizer (multi-band) ----
void vp_set_equalizer(VideoPluginHandle* h, const float* freqs, const float* gains, int count) {
    if (h && h->player) try { h->player->setEqualizer(freqs, gains, count); } catch(...) {}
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
        strncpy(buf, s.c_str(), buf_sz-1); buf[buf_sz-1]=0;
    } catch(...) { buf[0]=0; }
}
void vp_music_cover_reset(VideoPluginHandle* h) {
    try { s_coverBrowser.reset(); }
    catch(...) {}
}
bool vp_music_cover_source_path(VideoPluginHandle* h, char* buf, int buf_sz) {
    if (!buf || buf_sz <= 0) return false;
    try {
        if (!s_coverBrowser.isDirectoryFile()) return false;
        auto& s = s_coverBrowser.sourcePath();
        if (s.empty()) return false;
        strncpy(buf, s.c_str(), buf_sz-1); buf[buf_sz-1]=0;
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
    catch(...) {}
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
        strncpy(buf, s.c_str(), buf_sz-1); buf[buf_sz-1]=0;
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
        strncpy(buf, line.c_str(), buf_sz - 1);
        buf[buf_sz - 1] = 0;
    } catch(...) {}
}
void vp_music_lyrics_line_at_offset(VideoPluginHandle* h, double pos, int offset, char* buf, int buf_sz) {
    if (!buf || buf_sz <= 0) return;
    buf[0] = 0;
    try {
        std::string line = s_lyrics.lineAtOffset(pos, offset);
        strncpy(buf, line.c_str(), buf_sz - 1);
        buf[buf_sz - 1] = 0;
    } catch(...) {}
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
        strncpy(buf, label.c_str(), buf_sz - 1);
        buf[buf_sz - 1] = 0;
    } catch(...) {}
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
    std_audio_channels, std_set_audio_channels, std_audio_channel_mode
};

// 音乐模式双击不触发全屏（仅F键/菜单可切换）
// 插件不处理双击，避免状态冲突

static bool std_plugin_init(const FccHostApi* host) {
    s_hostApi = host;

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

    // 声浪系统初始化
    if (host) {
        // 从配置加载参数
        bool awEnabled = host->config_get_bool ? host->config_get_bool("airwaveEnabled") : true;
        float awBeat = host->config_get_float ? host->config_get_float("airwaveBeatMult") : 50.0f;
        float awBass = host->config_get_float ? host->config_get_float("airwaveBassMult") : 500.0f;
        float awIdle = host->config_get_float ? host->config_get_float("airwaveIdleMult") : 1.0f;
        float awVol = host->config_get_float ? host->config_get_float("airwaveVolume") : 1.0f;
        float awDur = host->config_get_float ? host->config_get_float("airwaveDuration") : 0.5f;
        float awWL = host->config_get_float ? host->config_get_float("airwaveWavelength") : 0.4f;
        float awFreq = host->config_get_float ? host->config_get_float("airwaveFrequency") : 2.0f;

        airwave::g_airwave.setEnabled(awEnabled);
        airwave::g_airwave.setMultipliers(awBeat, awBass, awIdle);
        airwave::g_airwave.setVolume(awVol);
        airwave::g_airwave.setDuration(awDur);
        airwave::g_airwave.setWavelength(awWL);
        airwave::g_airwave.setFrequency(awFreq);
        airwave::g_airwave.setHostApi(host);

        // 声场模式开关
        bool awSoundField = host->config_get_bool ? host->config_get_bool("airwaveSoundField") : true;
        airwave::g_airwave.setSoundField(awSoundField);

        // 声浪基础力度 = airwaveBaseForce × forceFactor
        float awBaseForce = host->config_get_float ? host->config_get_float("airwaveBaseForce") : 0.03f;
        float forceFactor = host->config_get_float ? host->config_get_float("forceFactor") : 0.001f;
        airwave::g_airwave.setBaseWindForce(awBaseForce * forceFactor);

        // GPU 初始化 (获取 DX11 device)
        if (host->get_dx11_device) {
            void* device = nullptr;
            void* context = nullptr;
            host->get_dx11_device(&device, &context);
            if (device && context) {
                airwave::g_airwave.init(device, context);
            }
        }
    }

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

        // 声浪监控面板切换: J键
        // J键行为: 仅切换声浪面板显示/隐藏, 不影响声浪开关
        auto airwavePanelCb = [](const char* /*actionId*/, void* /*userdata*/) {
            bool panelOpen = s_hostApi && s_hostApi->config_get_bool &&
                             s_hostApi->config_get_bool("airwavePanelOpen");
            if (s_hostApi && s_hostApi->config_set_bool)
                s_hostApi->config_set_bool("airwavePanelOpen", !panelOpen);
            if (!panelOpen)
                s_airwavePanelJustOpened = true;
            pluginLog("[声浪] J键回调: 面板=%s\n", !panelOpen ? "打开" : "关闭");
        };
        host->keybind_register_action(
            "toggle_airwave_panel", "声浪监控面板", "物理模拟",
            airwavePanelCb, nullptr);
        // GLFW_KEY_J = 74, no mods
        host->keybind_register_binding(
            "toggle_airwave_panel", 0 /*FCC_INPUT_KEYBOARD*/,
            74 /*J*/, 0 /*no mods*/, "J");
    }

    // 音乐模式双击不触发全屏（仅F键/菜单可切换），插件不注册双击检测

    // 注册声浪面板 UI (所有情况统一系统音频模式, J键开关)
    if (host && host->ui_register_draw) {
        host->ui_register_draw([](void* /*userdata*/) {
            if (!s_hostApi) return;
            // 面板在音乐模式下显示，或系统音频捕获可用时显示(图片模式)
            bool isMusic = s_hostApi->viewer_get_is_music && s_hostApi->viewer_get_is_music();
            bool isSystemMode = airwave::g_airwave.isSystemMode();
            if (!isMusic && !isSystemMode)
                return;
            // 面板可见性由 airwavePanelOpen 决定 (与声浪开关独立)
            bool panelVisible = s_hostApi->config_get_bool &&
                                s_hostApi->config_get_bool("airwavePanelOpen");
            if (!panelVisible) return;
            if (!s_hostApi->ui_begin) return;

            // ── 面板定位: 跟随图片 + 可拖拽 + 边缘吸附 ──
            // 核心原理: 区分"用户拖拽面板" vs "图片移动导致跟随目标变化"
            //   记录每帧SetWindowPos设置的坐标(lastSetX/Y), 下一帧比较面板实际位置:
            //   - 实际位置 ≈ lastSet → 无人拖面板 → 继续跟随(即使图片在快速移动)
            //   - 实际位置 ≠ lastSet → 用户拖了面板 → 切换自由模式
            static float s_lastSetX = -1e9f, s_lastSetY = -1e9f;
            static bool s_userDragged = false;

            // J键刚打开: 重置到跟随模式 (面板初始位置在图片右侧)
            bool justOpened = s_airwavePanelJustOpened;
            if (s_airwavePanelJustOpened) {
                s_airwavePanelJustOpened = false;
                s_userDragged = false;
                s_lastSetX = -1e9f;
                s_lastSetY = -1e9f;
            }

            // ── 语言切换检测: 窗口标题翻译变化 → 重置跟随状态, 面板回到图片右侧 ──
            // (host的ui_begin已用###稳定窗口ID, 不会重建窗口; 此处为双保险:
            //  切语言瞬间若面板恰被拖离过, 也立即恢复跟随而非停在旧位置)
            if (s_hostApi->get_language) {
                static std::string s_lastLang;
                const char* curLang = s_hostApi->get_language();
                if (curLang && (!s_lastLang.empty() && s_lastLang != curLang)) {
                    s_userDragged = false;      // 恢复跟随模式
                    s_lastSetX = -1e9f;         // 清除基准 → 本帧直接吸附到图片右侧
                    s_lastSetY = -1e9f;
                }
                if (curLang) s_lastLang = curLang;
            }

            float imgX = 20, imgY = 100, imgW = 300, imgH = 400;
            if (s_hostApi->image_get_rect)
                s_hostApi->image_get_rect(&imgX, &imgY, &imgW, &imgH);
            float screenW = 1920, screenH = 1080;
            if (s_hostApi->viewer_get_screen_size) {
                int sw, sh;
                s_hostApi->viewer_get_screen_size(&sw, &sh);
                screenW = (float)sw;
                screenH = (float)sh;
            }

            // ── 面板高度跟随图片显示高度 ──
            float desiredPanelH = imgH;

            // 自动关闭: 仅在图片尺寸变化时触发 (避免静态时反复关闭)
            static float s_prevImgW = -1.0f;
            bool imgWChanged = (s_prevImgW >= 0.0f && std::abs(imgW - s_prevImgW) > 1.0f);
            s_prevImgW = imgW;

            static float s_prevImgH = -1.0f;
            bool imgHChanged = (s_prevImgH >= 0.0f && std::abs(imgH - s_prevImgH) > 1.0f);
            s_prevImgH = imgH;
            bool imgScaleChanged = imgWChanged || imgHChanged;

            // ── 面板宽度自适应(语言+字号): 全部按"实测翻译后文本宽度"计算, 任何语言不溢出 ──
            // ui_calc_text_size已含i18n翻译, 且全局PushFont覆盖插件绘制 → 测量=实际渲染宽度。
            // ImGui默认样式与字号等比(DPI的ScaleAllSizes线性缩放, 比例恒定):
            //   WindowPadding.x=0.62H FramePadding.x=0.31H ItemSpacing.x=0.62H
            //   ItemInnerSpacing.x=0.31H 滚动条≈1.2H
            const float PANEL_W_BASE = s_hostApi->ui_px ? s_hostApi->ui_px(280) : 280.0f;
            float PANEL_W = PANEL_W_BASE;
            float maxSliderLabelW = 0;   // 本帧最长滑条label宽(翻译后), 供滑框宽度自适应
            float itemGap = 9.0f;        // 滑框-label间距兜底(ItemInnerSpacing.x估算)
            if (s_hostApi->ui_calc_text_size) {
                // 控件行: [声浪checkbox] [声场checkbox] [恢复默认button] 并排
                float wSw = 0, wSf = 0, wRb = 0, hTmp = 0;
                s_hostApi->ui_calc_text_size("声浪", &wSw, &hTmp);
                s_hostApi->ui_calc_text_size("声场", &wSf, &hTmp);
                s_hostApi->ui_calc_text_size("恢复默认", &wRb, &hTmp);
                // 底部指示器行: [律动] gap [重低音] 并排文本(法语Explosion de basses很长)
                float wBt = 0, wBs = 0, hTmp2 = 0;
                s_hostApi->ui_calc_text_size("律动", &wBt, &hTmp2);
                s_hostApi->ui_calc_text_size("重低音", &wBs, &hTmp2);
                float fontH = hTmp > 0 ? hTmp : 15.0f;
                float framePad = fontH * 0.31f;
                float itemSp = fontH * 0.62f;      // ItemSpacing.x (控件之间)
                float innerGap = fontH * 0.31f;    // ItemInnerSpacing.x (滑框/图框与label之间)
                float winPadX = fontH * 0.62f;     // WindowPadding.x
                float scrollReserve = fontH * 1.2f; // 垂直滚动条占用的内容区宽度
                float cbBox = fontH * 1.5f;  // checkbox勾选框边长(FrameHeight近似)
                float rowW = (cbBox + innerGap + wSw) + (cbBox + innerGap + wSf) +
                             (wRb + framePad * 2) + itemSp * 2 + winPadX * 2 +
                             scrollReserve + 4.0f;
                float indicRowW = wBt + wBs + itemSp + winPadX * 2 + scrollReserve + 4.0f;
                if (indicRowW > rowW) rowW = indicRowW;
                // 滑条行/曲线图行: [框] innerGap [label] — label渲染在框右侧(滑条与PlotEx同构,
                // imgui_widgets.cpp:8923 total_bb含ItemInnerSpacing.x+label宽), 取最长翻译label。
                // 各语言label长度差异大(如 全图气动→Full-image air drive/Schallwellenkraft)
                for (const char* lbl : {"力度系数", "力度方向", "持续时间", "波纹波长",
                                        "波纹频率", "律动力度", "重低音力度", "全图气动",
                                        "气动方向", "声浪力度", "低音能量", "综合强度"}) {
                    float wLbl = 0, hLbl = 0;
                    s_hostApi->ui_calc_text_size(lbl, &wLbl, &hLbl);
                    if (wLbl > maxSliderLabelW) maxSliderLabelW = wLbl;
                }
                float minSliderFrame = s_hostApi->ui_px ? s_hostApi->ui_px(90) : 90.0f;
                // 滚动条必须计入: 窗口未禁用滚动条, 忽略时大字号下PANEL_W偏小,
                // sliderFrameW触及下限后 label仍会伸进滚动条区域被裁。
                float sliderRowW = maxSliderLabelW + innerGap + minSliderFrame +
                                   winPadX * 2 + scrollReserve + 4.0f;
                if (sliderRowW > rowW) rowW = sliderRowW;
                if (rowW > PANEL_W) PANEL_W = rowW;
                // 滑框宽度计算用innerGap: label紧贴滑框(ItemInnerSpacing.x), 非ItemSpacing.x
                itemGap = innerGap;
            }
            const float PANEL_MARGIN = 8;
            // 自动关闭高度阈值也随字号缩放 (字体大时同样内容更高)
            const float PANEL_CLOSE_HEIGHT = s_hostApi->ui_px ? s_hostApi->ui_px(200) : 200.0f;

            // 检查水平空间: 右侧 imgX+imgW ~ screenW, 左侧 0 ~ imgX
            float rightSpace = screenW - (imgX + imgW);
            float leftSpace = imgX;
            bool horizontalFits = (rightSpace >= PANEL_W + PANEL_MARGIN) ||
                                  (leftSpace >= PANEL_W + PANEL_MARGIN);

            // 高度太小 或 水平空间不够 → 自动关闭 (仅在图片缩放变化时)
            if (imgScaleChanged && (imgH < PANEL_CLOSE_HEIGHT || !horizontalFits)) {
                if (s_hostApi->config_set_bool)
                    s_hostApi->config_set_bool("airwavePanelOpen", false);
                return;
            }

            // ── 预计算跟随位置 (在ui_begin之前, 用于消除首帧闪烁) ──
            float initPanelW = PANEL_W;
            float followX = imgX + imgW;
            float followY = imgY + imgH - desiredPanelH;
            if (followX + initPanelW > screenW) {
                followX = imgX - initPanelW - 8;
                if (followX < 4) followX = 4;
            }
            if (followY < 4) followY = 4;
            if (followY + desiredPanelH > screenH) followY = screenH - desiredPanelH - 4;

            // ui_begin: 刚打开时传入精确位置(无flag32→SetNextWindowPos在Begin内部生效, 消除首帧闪烁)
            //          正常运行时用flag32让位置由后续逻辑管理
            bool panelOpen;
            if (justOpened) {
                panelOpen = s_hostApi->ui_begin("声浪/声场设置##airwave", followX, followY, PANEL_W, desiredPanelH, 2);
            } else {
                panelOpen = s_hostApi->ui_begin("声浪/声场设置##airwave", 0, 0, PANEL_W, desiredPanelH, 2 | 32);
            }
            if (!panelOpen) {
                if (s_hostApi->config_set_bool)
                    s_hostApi->config_set_bool("airwavePanelOpen", false);
                return;
            }

            // 面板宽高
            // panelW优先用读回的实际宽度(用户resize后保留), 但跟随模式每帧
            // 用ui_set_window_size刷新为本帧PANEL_W(见下方), 读回值仅滞后一帧
            float panelW = initPanelW, panelH = desiredPanelH;
            if (!s_userDragged) {
                panelW = PANEL_W;  // 跟随模式: 用本帧自适应宽度, 语言切换即时生效
            } else if (s_hostApi->ui_get_window_size) {
                float pw, ph;
                s_hostApi->ui_get_window_size(&pw, &ph);
                if (pw > 50) panelW = pw;  // 自由模式: 保留用户实际宽度
            }

            // 重新计算跟随位置 (用实际面板宽度, 因为窗口可能比初始280宽)
            followX = imgX + imgW;
            followY = imgY + imgH - panelH;  // 底部对齐
            if (followX + panelW > screenW) {
                followX = imgX - panelW - 8;
                if (followX < 4) followX = 4;
            }
            if (followY < 4) followY = 4;
            if (followY + panelH > screenH) followY = screenH - panelH - 4;

            // ── 位置管理 ──
            if (s_hostApi->ui_get_window_pos && s_hostApi->ui_set_window_pos) {
                float curWX, curWY;
                s_hostApi->ui_get_window_pos(&curWX, &curWY);

                if (!s_userDragged) {
                    // 跟随模式: 检测用户是否拖拽了面板标题栏
                    // 比较 curWX vs 上次设置的跟随位置(lastSetX), 不是当前followX
                    // → 图片移动只改变followX, 不影响curWX, 因此不会误判
                    if (s_lastSetX > -1e8f) {
                        float dx = curWX - s_lastSetX;
                        float dy = curWY - s_lastSetY;
                        if (dx * dx + dy * dy > 10 * 10)
                            s_userDragged = true;
                    }
                    if (!s_userDragged) {
                        s_hostApi->ui_set_window_pos(followX, followY);
                        s_lastSetX = followX;
                        s_lastSetY = followY;
                    }
                } else {
                    // 自由模式: 检测面板是否被拖回图片附近 → 吸附恢复跟随
                    float dx = curWX - followX;
                    float dy = curWY - followY;
                    if (dx * dx + dy * dy < 120 * 120) {
                        s_userDragged = false;
                        s_hostApi->ui_set_window_pos(followX, followY);
                        s_lastSetX = followX;
                        s_lastSetY = followY;
                    }
                }
            }

            // ── 面板尺寸跟随 (仅跟随模式) ──
            // 宽度用本帧自适应目标PANEL_W(非读回的陈旧值): 语言/字号切换时
            // PANEL_W即时变化, 窗口宽度随之更新 → 长翻译label不再溢出。
            // (ui_begin传的PANEL_W仅Appearing生效, 运行期必须此处主动刷新)
            // 高度跟随图片显示高度。用户拖走面板(自由模式)后不再覆盖, 可自由放置。
            if (!s_userDragged && s_hostApi->ui_set_window_size) {
                s_hostApi->ui_set_window_size(PANEL_W, desiredPanelH);
            }
            // 获取实际面板高度 (用于后续布局)
            if (s_hostApi->ui_get_window_size) {
                float pw, ph;
                s_hostApi->ui_get_window_size(&pw, &ph);
                panelH = ph;
            }

                // 声浪开关 + 声场开关 + 恢复默认 (声浪分析统一使用系统音频模式, 无"系统"开关)
                bool awEnabled = airwave::g_airwave.isEnabled();
                if (s_hostApi->ui_checkbox("声浪", &awEnabled)) {
                    airwave::g_airwave.setEnabled(awEnabled);
                    if (s_hostApi->config_set_bool)
                        s_hostApi->config_set_bool("airwaveEnabled", awEnabled);
                }
                if (s_hostApi->ui_same_line) s_hostApi->ui_same_line();
                bool awSoundField = airwave::g_airwave.isSoundFieldEnabled();
                if (s_hostApi->ui_checkbox("声场", &awSoundField)) {
                    airwave::g_airwave.setSoundField(awSoundField);
                    if (s_hostApi->config_set_bool)
                        s_hostApi->config_set_bool("airwaveSoundField", awSoundField);
                }
                if (s_hostApi->ui_same_line) s_hostApi->ui_same_line();
                if (s_hostApi->ui_button("恢复默认")) {
                    // 全图气动: 有线框→0, 无线框→1 (与update逻辑一致)
                    bool hasCurves = s_hostApi->physics_has_curves ? s_hostApi->physics_has_curves() : false;
                    float defIdle = 0.0f;
                    const float defs[] = {1.0f, 0.16f, 0.4f, 2.0f, 50.0f, 100.0f, defIdle, 11.0f, 10.0f};
                    const char* keys[] = {"airwaveVolume","airwaveDuration","airwaveWavelength","airwaveFrequency","airwaveBeatMult","airwaveBassMult","airwaveIdleMult","airwaveDirection","airwaveAeroDirection"};
                    for (int i = 0; i < 9; i++)
                        if (s_hostApi->config_set_float) s_hostApi->config_set_float(keys[i], defs[i]);
                    airwave::g_airwave.setVolume(1.0f);
                    airwave::g_airwave.setDuration(0.16f);
                    airwave::g_airwave.setWavelength(0.4f);
                    airwave::g_airwave.setFrequency(2.0f);
                    airwave::g_airwave.setMultipliers(50.0f, 100.0f, defIdle);
                    airwave::g_airwave.setDirection(11.0f);
                    airwave::g_airwave.setAeroDirection(10.0f);
                    if (s_hostApi->config_set_bool) s_hostApi->config_set_bool("airwaveSoundField", true);
                    airwave::g_airwave.setSoundField(true);
                }

                s_hostApi->ui_separator();

                // ── 滑条宽度自适应(防文本溢出的根本手段) ──
                // ImGui滑条布局: [滑框(width)] gap(label宽) [label渲染在框右侧]
                // 默认滑框宽=窗口×0.65, 长翻译label(英/德语)叠加后超出内容区 → 文本溢出窗口被裁。
                // 显式指定: 滑框宽 = 内容区宽 - 本帧最长label宽 - 间隙 → 任何语言下
                // "滑框+最长label"恰好填满内容区, 文本永不溢出(短label行滑框偏宽, 视觉对齐)。
                float sliderFrameW = 0;
                if (s_hostApi->ui_set_next_item_width && s_hostApi->ui_get_content_region_avail) {
                    float availW = 0, availH = 0;
                    s_hostApi->ui_get_content_region_avail(&availW, &availH);
                    float minFrame = s_hostApi->ui_px ? s_hostApi->ui_px(60) : 60.0f;
                    sliderFrameW = availW - maxSliderLabelW - itemGap;
                    if (sliderFrameW < minFrame) sliderFrameW = minFrame;
                }

                // 声浪总体参数
                    float awVol = s_hostApi->config_get_float ? s_hostApi->config_get_float("airwaveVolume") : 1.0f;
                    if (s_hostApi->ui_set_next_item_width && sliderFrameW > 0)
                        s_hostApi->ui_set_next_item_width(sliderFrameW);
                    if (s_hostApi->ui_slider_float("力度系数", &awVol, 0, 2)) {
                        if (s_hostApi->config_set_float) s_hostApi->config_set_float("airwaveVolume", awVol);
                        airwave::g_airwave.setVolume(awVol);
                    }
                    float awDir = s_hostApi->config_get_float ? s_hostApi->config_get_float("airwaveDirection") : 11.0f;
                    if (s_hostApi->ui_set_next_item_width && sliderFrameW > 0)
                        s_hostApi->ui_set_next_item_width(sliderFrameW);
                    if (s_hostApi->ui_slider_float("力度方向", &awDir, 0, 12)) {
                        if (s_hostApi->config_set_float) s_hostApi->config_set_float("airwaveDirection", awDir);
                        airwave::g_airwave.setDirection(awDir);
                    }
                    float awDur = s_hostApi->config_get_float ? s_hostApi->config_get_float("airwaveDuration") : 0.16f;
                    if (s_hostApi->ui_set_next_item_width && sliderFrameW > 0)
                        s_hostApi->ui_set_next_item_width(sliderFrameW);
                    if (s_hostApi->ui_slider_float("持续时间", &awDur, 0, 0.5f)) {
                        if (s_hostApi->config_set_float) s_hostApi->config_set_float("airwaveDuration", awDur);
                        airwave::g_airwave.setDuration(awDur);
                    }
                    float awWL = s_hostApi->config_get_float ? s_hostApi->config_get_float("airwaveWavelength") : 0.4f;
                    if (s_hostApi->ui_set_next_item_width && sliderFrameW > 0)
                        s_hostApi->ui_set_next_item_width(sliderFrameW);
                    if (s_hostApi->ui_slider_float("波纹波长", &awWL, 0.01f, 2.0f)) {
                        if (s_hostApi->config_set_float) s_hostApi->config_set_float("airwaveWavelength", awWL);
                        airwave::g_airwave.setWavelength(awWL);
                    }
                    float awFreq = s_hostApi->config_get_float ? s_hostApi->config_get_float("airwaveFrequency") : 2.0f;
                    if (s_hostApi->ui_set_next_item_width && sliderFrameW > 0)
                        s_hostApi->ui_set_next_item_width(sliderFrameW);
                    if (s_hostApi->ui_slider_float("波纹频率", &awFreq, 0, 10)) {
                        if (s_hostApi->config_set_float) s_hostApi->config_set_float("airwaveFrequency", awFreq);
                        airwave::g_airwave.setFrequency(awFreq);
                    }

                    s_hostApi->ui_separator();

                    // 力度倍率设置
                    float beatMult = s_hostApi->config_get_float ? s_hostApi->config_get_float("airwaveBeatMult") : 50.0f;
                    if (s_hostApi->ui_set_next_item_width && sliderFrameW > 0)
                        s_hostApi->ui_set_next_item_width(sliderFrameW);
                    if (s_hostApi->ui_slider_float("律动力度", &beatMult, 0, 100)) {
                        if (s_hostApi->config_set_float) s_hostApi->config_set_float("airwaveBeatMult", beatMult);
                    }
                    float bassMult = s_hostApi->config_get_float ? s_hostApi->config_get_float("airwaveBassMult") : 100.0f;
                    if (s_hostApi->ui_set_next_item_width && sliderFrameW > 0)
                        s_hostApi->ui_set_next_item_width(sliderFrameW);
                    if (s_hostApi->ui_slider_float("重低音力度", &bassMult, 0, 200)) {
                        if (s_hostApi->config_set_float) s_hostApi->config_set_float("airwaveBassMult", bassMult);
                    }
                    // 全图气动: 始终可调, 有线框默认0但允许用户手动改
                    float idleMult = s_hostApi->config_get_float ? s_hostApi->config_get_float("airwaveIdleMult") : 1.0f;
                    if (s_hostApi->ui_set_next_item_width && sliderFrameW > 0)
                        s_hostApi->ui_set_next_item_width(sliderFrameW);
                    if (s_hostApi->ui_slider_float("全图气动", &idleMult, 0, 2)) {
                        if (s_hostApi->config_set_float)
                            s_hostApi->config_set_float("airwaveIdleMult", idleMult);
                    }
                    float awAeroDir = s_hostApi->config_get_float ? s_hostApi->config_get_float("airwaveAeroDirection") : 10.0f;
                    if (s_hostApi->ui_set_next_item_width && sliderFrameW > 0)
                        s_hostApi->ui_set_next_item_width(sliderFrameW);
                    if (s_hostApi->ui_slider_float("气动方向", &awAeroDir, 0, 12)) {
                        if (s_hostApi->config_set_float) s_hostApi->config_set_float("airwaveAeroDirection", awAeroDir);
                        airwave::g_airwave.setAeroDirection(awAeroDir);
                    }
                    airwave::g_airwave.setMultipliers(beatMult, bassMult, idleMult);

                    s_hostApi->ui_separator();

                    // 实时曲线图 — 自适应高度: 单个曲线 min 8px, max 120px
                    // 高度不够(单曲线<8px) → 隐藏所有曲线图, 仅保留控制面板
                    bool showCurves = false;
                    float plotH = 0;
                    int histCount = airwave::g_airwave.getHistoryCount();
                    int histOff = airwave::g_airwave.getHistoryOffset();

                    if (s_hostApi->ui_get_content_region_avail) {
                        float availW, availH;
                        s_hostApi->ui_get_content_region_avail(&availW, &availH);
                        // 底部指示器高度随字号缩放
                        float reservedBottom = s_hostApi->ui_px ? s_hostApi->ui_px(30) : 30.0f;
                        float usableH = availH - reservedBottom;
                        plotH = usableH / 3.0f;
                        float plotMaxH = s_hostApi->ui_px ? s_hostApi->ui_px(120) : 120.0f;
                        float plotMinH = s_hostApi->ui_px ? s_hostApi->ui_px(8) : 8.0f;
                        if (plotH > plotMaxH) plotH = plotMaxH;
                        if (plotH >= plotMinH) showCurves = true;
                    }

                    if (showCurves && s_hostApi->ui_plot_lines_sized) {
                        // 顺序: 声浪力度(上) → 低音能量(中) → 综合强度(下)
                        // 图框宽度自适应: PlotEx与滑条同构(label渲染在图框右侧,
                        // imgui_widgets.cpp:8923), 用与滑框相同的自适应宽度防翻译溢出。
                        if (s_hostApi->ui_set_next_item_width && sliderFrameW > 0)
                            s_hostApi->ui_set_next_item_width(sliderFrameW);

                        // 声浪力度: 自动scale
                        float maxForce = 0;
                        for (int i = 0; i < histCount; i++)
                            maxForce = std::max(maxForce, airwave::g_airwave.getForceHistory()[i]);
                        if (maxForce < 1e-10f) maxForce = 1e-5f;
                        s_hostApi->ui_plot_lines_sized("声浪力度", airwave::g_airwave.getForceHistory(),
                                                 histCount, 0.0f, maxForce * 1.2f, nullptr, histOff, plotH);

                        if (s_hostApi->ui_set_next_item_width && sliderFrameW > 0)
                            s_hostApi->ui_set_next_item_width(sliderFrameW);
                        // 低音能量: scale自动找最大值
                        float maxBass = 0;
                        for (int i = 0; i < histCount; i++)
                            maxBass = std::max(maxBass, airwave::g_airwave.getBassHistory()[i]);
                        if (maxBass < 1e-10f) maxBass = 1e-4f;
                        s_hostApi->ui_plot_lines_sized("低音能量", airwave::g_airwave.getBassHistory(),
                                                 histCount, 0.0f, maxBass * 1.2f, nullptr, histOff, plotH);

                        if (s_hostApi->ui_set_next_item_width && sliderFrameW > 0)
                            s_hostApi->ui_set_next_item_width(sliderFrameW);
                        s_hostApi->ui_plot_lines_sized("综合强度", airwave::g_airwave.getIntensityHistory(),
                                                 histCount, 0.0f, 1.0f, nullptr, histOff, plotH);
                    } else if (showCurves && s_hostApi->ui_plot_lines) {
                        // 回退: 旧API固定高度
                        // 声浪力度
                        float maxForce = 0;
                        for (int i = 0; i < histCount; i++)
                            maxForce = std::max(maxForce, airwave::g_airwave.getForceHistory()[i]);
                        if (maxForce < 1e-10f) maxForce = 1e-5f;
                        s_hostApi->ui_plot_lines("声浪力度", airwave::g_airwave.getForceHistory(),
                                                 histCount, 0.0f, maxForce * 1.2f, nullptr, histOff);

                        // 低音能量
                        float maxBass = 0;
                        for (int i = 0; i < histCount; i++)
                            maxBass = std::max(maxBass, airwave::g_airwave.getBassHistory()[i]);
                        if (maxBass < 1e-10f) maxBass = 1e-4f;
                        s_hostApi->ui_plot_lines("低音能量", airwave::g_airwave.getBassHistory(),
                                                 histCount, 0.0f, maxBass * 1.2f, nullptr, histOff);

                        s_hostApi->ui_plot_lines("综合强度", airwave::g_airwave.getIntensityHistory(),
                                                 histCount, 0.0f, 1.0f, nullptr, histOff);
                    }

                    // 事件指示器: 律动 / 重低音 固定位置并排显示
                    // 有事件→亮色, 无事件→暗色 (0.3秒平滑消退)
                    // 独立检测beatFlag和bassBurstFlag, 不再互斥
                    static double s_beatFlashTime = -10;
                    static double s_bassFlashTime = -10;
                    airwave::AnalysisResult aw = airwave::g_airwave.getAnalysis();
                    double nowT = s_hostApi->ui_get_time ? s_hostApi->ui_get_time() : 0;
                    if (aw.beatFlag)
                        s_beatFlashTime = nowT;
                    if (aw.bassBurstFlag)
                        s_bassFlashTime = nowT;

                    float beatAlpha = std::max(0.0f, 1.0f - (float)(nowT - s_beatFlashTime) / 0.3f);
                    float bassAlpha = std::max(0.0f, 1.0f - (float)(nowT - s_bassFlashTime) / 0.3f);
                    // 律动: 暗→亮 (0.2*0.4=暗灰 → 0.2*1=青蓝)
                    s_hostApi->ui_text_colored(0.2f * (0.4f + 0.6f * beatAlpha),
                                                0.8f * (0.4f + 0.6f * beatAlpha),
                                                1.0f * (0.4f + 0.6f * beatAlpha), 1.0f, "律动");
                    if (s_hostApi->ui_same_line) s_hostApi->ui_same_line();
                    // 重低音: 暗→亮 (1.0*0.4=暗红 → 1.0*1=红)
                    s_hostApi->ui_text_colored(1.0f * (0.4f + 0.6f * bassAlpha),
                                                0.2f * (0.4f + 0.6f * bassAlpha),
                                                0.1f * (0.4f + 0.6f * bassAlpha), 1.0f, "重低音");

                s_hostApi->ui_end();
        }, nullptr);
    }

    return true;
}
static void std_plugin_shutdown() {
    // (封面异步构建线程已移除，无 join 工作)
    airwave::g_airwave.shutdown();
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

    // ── 声浪系统更新 ──
    // 所有情况统一使用系统音频模式 (WASAPI Loopback 捕获系统声音) 分析产生物理效果
    // 不再从音乐文件转换PCM分析, 也不分析MIDI产生物理冲击
    static double s_lastUpdateTime = 0;
    static float s_airwaveAccumulator = 0;
    static bool s_prevPanelOpen = false;

    bool isMusicMode = s_hostApi && s_hostApi->viewer_get_is_music && s_hostApi->viewer_get_is_music();

    // 每帧从g_config同步参数到声浪系统（设置窗口/面板中的修改也生效）
    if (s_hostApi && s_hostApi->config_get_float && s_hostApi->config_get_bool) {
        airwave::g_airwave.setEnabled(s_hostApi->config_get_bool("airwaveEnabled"));
        airwave::g_airwave.setSoundField(s_hostApi->config_get_bool("airwaveSoundField"));
        airwave::g_airwave.setVolume(s_hostApi->config_get_float("airwaveVolume"));
        airwave::g_airwave.setDuration(s_hostApi->config_get_float("airwaveDuration"));
        airwave::g_airwave.setWavelength(s_hostApi->config_get_float("airwaveWavelength"));
        airwave::g_airwave.setFrequency(s_hostApi->config_get_float("airwaveFrequency"));
        float idleMult = s_hostApi->config_get_float("airwaveIdleMult");
        airwave::g_airwave.setMultipliers(
            s_hostApi->config_get_float("airwaveBeatMult"),
            s_hostApi->config_get_float("airwaveBassMult"),
            idleMult);
        float awBaseForce = s_hostApi->config_get_float("airwaveBaseForce");
        float forceFactor = s_hostApi->config_get_float("forceFactor");
        airwave::g_airwave.setBaseWindForce(awBaseForce * forceFactor);
        airwave::g_airwave.setDirection(s_hostApi->config_get_float("airwaveDirection"));
        airwave::g_airwave.setAeroDirection(s_hostApi->config_get_float("airwaveAeroDirection"));

        // 所有情况统一使用系统音频模式分析 (捕获窗口固定50ms, 无配置项)
        airwave::g_airwave.setSystemMode(true);
    }

    // 检测airwavePanelOpen变化: false→true时设置justOpened标记(重置面板跟随位置)
    if (s_hostApi && s_hostApi->config_get_bool) {
        bool curPanelOpen = s_hostApi->config_get_bool("airwavePanelOpen");
        if (curPanelOpen && !s_prevPanelOpen) {
            s_airwavePanelJustOpened = true;
        }
        s_prevPanelOpen = curPanelOpen;
    }

    bool awEnabled = airwave::g_airwave.isEnabled();
    bool isSystemMode = airwave::g_airwave.isSystemMode();

    // 声浪活跃 = 声浪开关开启 且 系统音频模式可用 (统一系统音频驱动)
    bool airwaveActive = awEnabled && isSystemMode;

    // 图片模式(非音乐模式): 无线框/粒子时不分析系统音频, 节省CPU
    if (airwaveActive && !isMusicMode) {
        bool hasCurves = s_hostApi->physics_has_curves ? s_hostApi->physics_has_curves() : false;
        int particleCount = s_hostApi->physics_get_particle_count ? s_hostApi->physics_get_particle_count() : 0;
        if (!hasCurves && particleCount <= 0)
            airwaveActive = false;
    }

    if (airwaveActive) {
        // ── 系统音频模式 (音乐/图片模式统一) ──
        // 系统音频不依赖播放位置, playbackPos 传 0
        double curTime = s_hostApi->ui_get_time ? s_hostApi->ui_get_time() : 0;
        float frameDt = (s_lastUpdateTime > 0)
            ? std::clamp((float)(curTime - s_lastUpdateTime), 0.001f, 0.1f)
            : 1.0f / 60.0f;
        s_lastUpdateTime = curTime;

        constexpr float AIRWAVE_FIXED_DT = 1.0f / 60.0f;
        s_airwaveAccumulator += frameDt;
        if (s_airwaveAccumulator > AIRWAVE_FIXED_DT * 4)
            s_airwaveAccumulator = AIRWAVE_FIXED_DT * 2;
        int maxSteps = 4;
        while (s_airwaveAccumulator >= AIRWAVE_FIXED_DT && maxSteps-- > 0) {
            s_airwaveAccumulator -= AIRWAVE_FIXED_DT;
            airwave::g_airwave.update(0.0, AIRWAVE_FIXED_DT);
        }
        if (airwave::g_airwave.isSoundFieldEnabled() && s_hostApi->soundfield_impact) {
            auto impacts = airwave::g_airwave.consumeSoundFieldImpacts();
            for (const auto& imp : impacts) {
                s_hostApi->soundfield_impact(imp.x, imp.y, imp.force);
            }
        }
    } else {
        // 声浪不活跃: 关闭直接风力+布料风力, 恢复布料override和forceDisable
        if (s_hostApi && s_hostApi->physics_set_direct_wind)
            s_hostApi->physics_set_direct_wind(false, 0, 0, 0, 0);
        if (s_hostApi && s_hostApi->physics_set_cloth_wind)
            s_hostApi->physics_set_cloth_wind(false, 0, 0);
        airwave::g_airwave.restoreClothOverride();
        if (s_hostApi && s_hostApi->physics_set_cloth_force_disable)
            s_hostApi->physics_set_cloth_force_disable(false);
        // 离开音乐模式: 恢复视频轨（视频播放需要）
        if (s_activeHandle && s_activeHandle->player)
            s_activeHandle->player->setVideoEnabled(true);
        s_lastUpdateTime = 0;
        s_airwaveAccumulator = 0;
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
