#pragma once
// ============================================================================
// 进程内「正在写文件」计数：退出时只等写完，然后可立刻 ExitProcess，无需其它清理。
// ============================================================================
#include <atomic>
#include <cstdint>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <thread>
#include <chrono>
#endif

inline std::atomic<int>& fileWriteInFlight() {
    static std::atomic<int> n{0};
    return n;
}

struct FileWriteGuard {
    FileWriteGuard() { fileWriteInFlight().fetch_add(1, std::memory_order_acq_rel); }
    ~FileWriteGuard() { fileWriteInFlight().fetch_sub(1, std::memory_order_acq_rel); }
    FileWriteGuard(const FileWriteGuard&) = delete;
    FileWriteGuard& operator=(const FileWriteGuard&) = delete;
};

/// 等到无进行中的写文件（最多 timeoutMs）。返回是否已空闲。
inline bool waitFileWritesIdle(int timeoutMs = 5000) {
    const int step = 10;
    int waited = 0;
    while (fileWriteInFlight().load(std::memory_order_acquire) > 0) {
        if (waited >= timeoutMs) return false;
#ifdef _WIN32
        Sleep((DWORD)step);
#else
        std::this_thread::sleep_for(std::chrono::milliseconds(step));
#endif
        waited += step;
    }
    return true;
}
