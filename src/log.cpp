// ============================================================================
// icc — 统一调试日志实现
// ============================================================================
#include "log.h"

#include <cstdio>
#include <cstring>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

void dbgPrint(const char* fmt, ...) {
    char buf[4096];
    va_list args;
    va_start(args, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);

#ifdef _WIN32
    OutputDebugStringA(buf);
    // 同时写入临时日志文件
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

    // 始终写入 stderr（所有平台均有效，测试自动化捕获）
    if (n > 0) fwrite(buf, 1, (size_t)n, stderr);
}
