// ============================================================================
// icc — 统一调试日志实现
// 仅在 --debug 模式下输出日志，否则空操作（零开销）
// ============================================================================
#include "log.h"

#include <cstdio>
#include <cstring>
#include <atomic>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

static std::atomic<bool> g_debugEnabled{false};

void setDebugEnabled(bool enabled) {
    g_debugEnabled.store(enabled);
#ifdef _WIN32
    if (enabled) {
        // debug模式开启时清空旧日志，重新开始
        char tmp[512];
        DWORD len = GetTempPathA(sizeof(tmp), tmp);
        if (len > 0 && len < sizeof(tmp) - 20) {
            strcpy(tmp + len, "icc_debug.log");
            FILE* f = fopen(tmp, "w");
            if (f) fclose(f);
        }
    }
#endif
}

void dbgPrint(const char* fmt, ...) {
    if (!g_debugEnabled.load()) return;

    char buf[4096];
    va_list args;
    va_start(args, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    if (n <= 0) return;

#ifdef _WIN32
    OutputDebugStringA(buf);
    // 写入临时日志文件
    static FILE* s_log = nullptr;
    if (!s_log) {
        char tmp[512];
        DWORD len = GetTempPathA(sizeof(tmp), tmp);
        if (len > 0 && len < sizeof(tmp) - 20) {
            strcpy(tmp + len, "icc_debug.log");
            s_log = fopen(tmp, "a");
        }
    }
    if (s_log) { fwrite(buf, 1, (size_t)n, s_log); fflush(s_log); }
#endif

    fwrite(buf, 1, (size_t)n, stderr);
}
