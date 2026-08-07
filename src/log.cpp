// ============================================================================
// fcc — 统一日志实现
// debug 模式下写入 fcc_log.txt + stderr + OutputDebugString
// 支持Unicode路径（emoji等特殊字符）
// ============================================================================
#include "log.h"

#include <cstdio>
#include <cstdarg>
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
                }
                LARGE_INTEGER zero{};
                SetFilePointerEx(hFile, zero, nullptr, FILE_END);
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
    // stderr 是管道/磁盘时转 GBK；是控制台时直接 UTF-8（chcp 65001）
    {
        HANDLE hErr = GetStdHandle(STD_ERROR_HANDLE);
        bool isPipe = hErr && hErr != INVALID_HANDLE_VALUE &&
                      GetFileType(hErr) != FILE_TYPE_CHAR;
        if (isPipe) {
            int wlen = MultiByteToWideChar(CP_UTF8, 0, buf, n, nullptr, 0);
            if (wlen > 0) {
                std::wstring w(wlen, 0);
                MultiByteToWideChar(CP_UTF8, 0, buf, n, w.data(), wlen);
                int alen = WideCharToMultiByte(CP_ACP, 0, w.c_str(), wlen,
                                               nullptr, 0, nullptr, nullptr);
                if (alen > 0) {
                    std::string a(alen, 0);
                    WideCharToMultiByte(CP_ACP, 0, w.c_str(), wlen,
                                        a.data(), alen, nullptr, nullptr);
                    fwrite(a.data(), 1, a.size(), stderr);
                    fflush(stderr);
                    return;
                }
            }
        }
        fwrite(buf, 1, (size_t)n, stderr);
        fflush(stderr);
    }
#else
    if (g_debugEnabled.load())
        fwrite(buf, 1, (size_t)n, stderr);
#endif
}
