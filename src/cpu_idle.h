#pragma once
// ============================================================================
// 估算当前空闲逻辑核心数（Windows GetSystemTimes）
// 并行预算 = max(1, idleCores / 2) —— 一半的空闲核心，不是全部核心的一半。
// ============================================================================
#include <algorithm>
#include <cmath>
#include <thread>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

inline int estimateIdleLogicalCores() {
    const int hw = std::max(1, (int)std::thread::hardware_concurrency());
#ifdef _WIN32
    static ULARGE_INTEGER s_prevIdle{}, s_prevKernel{}, s_prevUser{};
    static bool s_havePrev = false;

    FILETIME ftIdle{}, ftKernel{}, ftUser{};
    if (!GetSystemTimes(&ftIdle, &ftKernel, &ftUser))
        return std::max(1, hw / 4);

    ULARGE_INTEGER idle{}, kernel{}, user{};
    idle.LowPart = ftIdle.dwLowDateTime;
    idle.HighPart = ftIdle.dwHighDateTime;
    kernel.LowPart = ftKernel.dwLowDateTime;
    kernel.HighPart = ftKernel.dwHighDateTime;
    user.LowPart = ftUser.dwLowDateTime;
    user.HighPart = ftUser.dwHighDateTime;

    if (!s_havePrev) {
        s_prevIdle = idle;
        s_prevKernel = kernel;
        s_prevUser = user;
        s_havePrev = true;
        return std::max(1, hw / 2); // 首次尚无差分，用温和默认
    }

    // Windows: KernelTime 包含 IdleTime
    const unsigned long long dIdle = idle.QuadPart - s_prevIdle.QuadPart;
    const unsigned long long dKernel = kernel.QuadPart - s_prevKernel.QuadPart;
    const unsigned long long dUser = user.QuadPart - s_prevUser.QuadPart;
    s_prevIdle = idle;
    s_prevKernel = kernel;
    s_prevUser = user;

    const unsigned long long dTotal = dKernel + dUser;
    if (dTotal == 0)
        return std::max(1, hw / 2);

    const double idleFrac = (double)dIdle / (double)dTotal;
    int idleCores = (int)std::lround((double)hw * idleFrac);
    if (idleCores < 0) idleCores = 0;
    if (idleCores > hw) idleCores = hw;
    return idleCores;
#else
    return std::max(1, hw / 2);
#endif
}

/// 可用并行度：当前空闲逻辑核的一半（至少 1，至多留一核给 UI/播放）
inline int parallelBudgetFromIdleCores() {
    const int hw = std::max(1, (int)std::thread::hardware_concurrency());
    const int idle = estimateIdleLogicalCores();
    int n = idle / 2;
    if (n < 1) n = 1;
    const int cap = (hw > 1) ? (hw - 1) : 1;
    if (n > cap) n = cap;
    return n;
}

/// 缩略图/抽帧并发：与全局原则相同 —— 一半空闲核
inline int thumbParallelBudget() {
    return parallelBudgetFromIdleCores();
}

/// 抽帧池容量上限：全空闲时「一半空闲核」能达到的峰值（惰性创建实例）
inline int thumbPoolCapacity() {
    const int hw = std::max(1, (int)std::thread::hardware_concurrency());
    int n = hw / 2;
    if (n < 2) n = std::min(2, hw);
    const int cap = (hw > 1) ? (hw - 1) : 1;
    if (n > cap) n = cap;
    return n;
}

/// 视频预读池总槽数（含当前播放实例）：随当前空闲核变化，禁止写死常数。
/// = max(2, 一半空闲核)，且不超过全空闲峰值（thumbPoolCapacity）。
/// 硬上限 4：焦点集合只有 current±1 —— 1 活跃 + 2 邻居 + 1 冗余已足够。
/// 必须加硬上限：多核机器「一半空闲核」可达 31+，而每槽是完整 mpv 实例
/// (~150 线程 + NVDEC 会话 + VRAM 解码面)，超量会拖垮显存/WDDM 导致播放卡顿。
inline int videoPrefetchPoolCapacity() {
    int n = parallelBudgetFromIdleCores();
    if (n < 2) n = 2; // 至少当前 + 一个邻居
    constexpr int kHardCap = 4; // 1 active + ±1 neighbors + 1 spare
    if (n > kHardCap) n = kHardCap;
    const int peak = thumbPoolCapacity();
    if (n > peak) n = peak;
    return n;
}

// ---- 内存：与「一半空闲核」对称 —— 预算 = 当前空闲物理内存的一半（不写死 GB）----

inline size_t systemAvailPhysBytes() {
#ifdef _WIN32
    MEMORYSTATUSEX mi{};
    mi.dwLength = sizeof(mi);
    if (GlobalMemoryStatusEx(&mi))
        return (size_t)mi.ullAvailPhys;
#endif
    return 0;
}

inline size_t systemTotalPhysBytes() {
#ifdef _WIN32
    MEMORYSTATUSEX mi{};
    mi.dwLength = sizeof(mi);
    if (GlobalMemoryStatusEx(&mi))
        return (size_t)mi.ullTotalPhys;
#endif
    return 0;
}

/// 预读池可用内存预算 = 当前空闲物理内存的一半
inline size_t videoPrefetchMemBudgetBytes() {
    return systemAvailPhysBytes() / 2;
}

/// 池已跟踪占用是否仍在预算内（跟踪值偏小则仍靠 OS avail 间接收紧）
inline bool videoPrefetchMemoryOk(size_t poolTrackedBytes) {
    const size_t budget = videoPrefetchMemBudgetBytes();
    if (budget == 0)
        return poolTrackedBytes == 0;
    return poolTrackedBytes <= budget;
}

/// 单槽 demux 预算：总预算 / 池容量；playback 用满份额，standby 用 1/4
inline size_t videoDemuxBudgetBytes(bool playback) {
    const size_t budget = videoPrefetchMemBudgetBytes();
    const int slots = std::max(1, videoPrefetchPoolCapacity());
    size_t per = budget / (size_t)slots;
    if (per < (1ull << 20))
        per = 1ull << 20; // mpv 至少给 1MiB，避免 0
    if (playback) {
        // 播放槽绝对封顶: avail/2÷槽数在大内存集显机可达数GB/槽, 高码率4K
        // 会把整机可用内存(集显无独显, D3D11纹理/解码面也从系统内存分)吃穿
        // → D3D分配失败/驱动TDR=播放卡死。256MiB覆盖800Mbps×5s读前+GOP回退,
        // 普通视频(≤50Mbps)31MiB即满, 余量8倍。
        constexpr size_t kDemuxCap = 256ull << 20;
        if (per > kDemuxCap) per = kDemuxCap;
        return per;
    }
    size_t stand = per / 4;
    if (stand < (1ull << 20))
        stand = 1ull << 20;
    return stand;
}
