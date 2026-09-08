// ============================================================================
// fcc — 统一日志实现
// debug 模式下写入 fcc_log.txt + stderr + OutputDebugString
// 支持Unicode路径（emoji等特殊字符）
// ============================================================================
#include "log.h"

#include <cstdio>
#include <cstdarg>
#include <cstring>
#include <atomic>
#include <string>
#include <ctime>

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
static std::string g_logDir;
static bool g_logReady = false;

void setDebugEnabled(bool enabled, const std::string& logDir) {
    g_debugEnabled.store(enabled);
#ifdef _WIN32
    if (!enabled) return;  // 非 debug 模式不创建日志文件
    // 日志路径: 指定目录(图片所在目录)，否则用TEMP
    if (!logDir.empty()) {
        g_logDir = logDir;
    } else {
        char tmp[512];
        DWORD len = GetTempPathA(sizeof(tmp), tmp);
        if (len > 0) g_logDir = tmp;
    }
    if (!g_logDir.empty()) {
        g_logPath = (fs::path(g_logDir) / "fcc_log.txt").string();
        // 追加模式打开，写入分隔线（不清空旧日志，保留崩溃前记录）
        int wlen = MultiByteToWideChar(CP_UTF8, 0, g_logPath.c_str(), -1, nullptr, 0);
        if (wlen > 0) {
            std::wstring wpath(wlen, 0);
            MultiByteToWideChar(CP_UTF8, 0, g_logPath.c_str(), -1, wpath.data(), wlen);
            // 先检查文件大小，超过 5MB 则清空（防止无限增长）
            HANDLE hFile = CreateFileW(wpath.c_str(), GENERIC_WRITE, FILE_SHARE_READ,
                nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (hFile != INVALID_HANDLE_VALUE) {
                LARGE_INTEGER sz;
                if (GetFileSizeEx(hFile, &sz) && sz.QuadPart > 5 * 1024 * 1024) {
                    SetEndOfFile(hFile);  // 文件太大，截断
                    sz.QuadPart = 0;      // #1824: 截断后为空, 补写 BOM
                }
                LARGE_INTEGER zero{};
                SetFilePointerEx(hFile, zero, nullptr, FILE_END);
                // #1824: 新建/空文件写 UTF-8 BOM — 中文 Windows 记事本等默认按
                // ANSI(GBK) 解码无 BOM 的 UTF-8, 中文日志全乱码(旧文件不迁移,
                // 删除后自然重建)。
                if (sz.QuadPart == 0) {
                    DWORD bomWritten = 0;
                    WriteFile(hFile, "\xEF\xBB\xBF", 3, &bomWritten, nullptr);
                }
                // 写入会话分隔线
                time_t now = time(nullptr);
                struct tm lt;
                localtime_s(&lt, &now);
                char header[128];
                int hn = snprintf(header, sizeof(header),
                    "\n======== fcc session %04d-%02d-%02d %02d:%02d:%02d ========\n",
                    lt.tm_year + 1900, lt.tm_mon + 1, lt.tm_mday,
                    lt.tm_hour, lt.tm_min, lt.tm_sec);
                if (hn > 0) {
                    DWORD written;
                    WriteFile(hFile, header, hn, &written, nullptr);
                }
                CloseHandle(hFile);
                g_logReady = true;
            }
        }
    }
#endif
}

std::string getLogDir() {
    return g_logDir;
}

bool logDebugEnabled() {
    return g_debugEnabled.load();
}

// #1797 C2: va_list 版核心(供 dbgPrint/dbgPrintLevel 转发 — 可变参数函数
// 无法直接转发 va_list 给另一个可变参数函数, 必须经 V 版本)
static void dbgPrintLevelV(int level, const char* fmt, va_list args) {
    char buf[4096];
    int n = 0;
    if (level == 2) {
        // LOGW: 带 [WARN] 前缀便于日志检索/过滤
        memcpy(buf, "[WARN] ", 7);
        n = vsnprintf(buf + 7, sizeof(buf) - 7, fmt, args);
        if (n > 0) n += 7;
        else n = 7; // 格式化失败也保留前缀
    } else {
        n = vsnprintf(buf, sizeof(buf), fmt, args);
    }
    if (n <= 0) return;
    if (n > (int)sizeof(buf) - 1) n = (int)sizeof(buf) - 1;

#ifdef _WIN32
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
    // stderr 管道协议统一 UTF-8（#1591，与 cliPrint 一致；fcc_cli 用 CP_UTF8 解码。
    // Visual Studio 调试输出窗等 ACP 消费者通过 OutputDebugStringA 已覆盖）。
    fwrite(buf, 1, (size_t)n, stderr);
    fflush(stderr);
#else
    fwrite(buf, 1, (size_t)n, stderr);
#endif
}

void dbgPrint(const char* fmt, ...) {
    // #1797 C2: 开关检查提前 — 原实现在 vsnprintf(4KB栈buffer格式化)之后才
    // 判断开关, 非 debug 模式(默认状态/Release日常)每条日志白做一次格式化。
    if (!g_debugEnabled.load()) return;
    va_list args;
    va_start(args, fmt);
    dbgPrintLevelV(1, fmt, args);
    va_end(args);
}

void dbgPrintLevel(int level, const char* fmt, ...) {
    // #1797 C2: 分级日志 — level 0=LOGD 1=LOGI 2=LOGW
    if (!g_debugEnabled.load()) return;
    va_list args;
    va_start(args, fmt);
    dbgPrintLevelV(level, fmt, args);
    va_end(args);
}
