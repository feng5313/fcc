// ============================================================================
// icc — 统一日志实现
// 仅 --debug 模式下写入 icc_log.txt + stderr + OutputDebugString
// 支持Unicode路径（emoji等特殊字符）
// ============================================================================
#include "log.h"

#include <cstdio>
#include <cstdarg>
#include <atomic>
#include <string>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <filesystem>
namespace fs = std::filesystem;
#endif

static std::atomic<bool> g_debugEnabled{false};
static std::string g_logPath;
static bool g_logReady = false;

void setDebugEnabled(bool enabled, const std::string& logDir) {
    g_debugEnabled.store(enabled);
#ifdef _WIN32
    if (!enabled) return;  // 非 debug 模式不创建日志文件
    // 日志路径: 指定目录(图片所在目录)，否则用TEMP
    fs::path dir;
    if (!logDir.empty()) {
        dir = logDir;
    } else {
        char tmp[512];
        DWORD len = GetTempPathA(sizeof(tmp), tmp);
        if (len > 0) dir = tmp;
    }
    if (!dir.empty()) {
        g_logPath = (dir / "icc_log.txt").string();
        // 用宽字符API创建/清空日志文件（支持Unicode路径）
        int wlen = MultiByteToWideChar(CP_UTF8, 0, g_logPath.c_str(), -1, nullptr, 0);
        if (wlen > 0) {
            std::wstring wpath(wlen, 0);
            MultiByteToWideChar(CP_UTF8, 0, g_logPath.c_str(), -1, wpath.data(), wlen);
            FILE* f = _wfopen(wpath.c_str(), L"w");
            if (f) { fclose(f); g_logReady = true; }
        }
    }
#endif
}

void dbgPrint(const char* fmt, ...) {
    char buf[4096];
    va_list args;
    va_start(args, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    if (n <= 0) return;

#ifdef _WIN32
    // 仅 debug 模式输出
    if (!g_debugEnabled.load()) return;
    // 写日志文件（用宽字符API支持Unicode路径）
    if (g_logReady && !g_logPath.empty()) {
        int wlen = MultiByteToWideChar(CP_UTF8, 0, g_logPath.c_str(), -1, nullptr, 0);
        if (wlen > 0) {
            std::wstring wpath(wlen, 0);
            MultiByteToWideChar(CP_UTF8, 0, g_logPath.c_str(), -1, wpath.data(), wlen);
            FILE* f = _wfopen(wpath.c_str(), L"a");
            if (f) { fwrite(buf, 1, (size_t)n, f); fclose(f); }
        }
    }
    OutputDebugStringA(buf);
    fwrite(buf, 1, (size_t)n, stderr);
#else
    if (g_debugEnabled.load())
        fwrite(buf, 1, (size_t)n, stderr);
#endif
}
