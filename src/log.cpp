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

    char msg[4096];
    char buf[4200];

    // 时间戳前缀
#ifdef _WIN32
    SYSTEMTIME st;
    GetLocalTime(&st);
    int prefixLen = snprintf(msg, sizeof(msg), "%02d:%02d:%02d.%03d ",
        st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
#else
    int prefixLen = snprintf(msg, sizeof(msg), "");
#endif

    va_list args;
    va_start(args, fmt);
    int n = vsnprintf(msg + prefixLen, sizeof(msg) - prefixLen, fmt, args);
    va_end(args);
    if (n <= 0) return;
    n += prefixLen;

#ifdef _WIN32
    OutputDebugStringA(msg);
    static FILE* s_log = nullptr;
    if (!s_log) {
        char tmp[512];
        DWORD len = GetTempPathA(sizeof(tmp), tmp);
        if (len > 0 && len < sizeof(tmp) - 20) {
            strcpy(tmp + len, "icc_debug.log");
            s_log = fopen(tmp, "a");
        }
    }
    if (s_log) { fwrite(msg, 1, (size_t)n, s_log); fflush(s_log); }
#endif

    fwrite(msg, 1, (size_t)n, stderr);
}
