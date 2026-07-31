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
