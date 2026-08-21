// ============================================================================
// str_convert.cpp — 宽窄字符/路径编码转换实现（事务#1631 Q2 收敛）
// 语义与被收敛的 12 处原 static 实现逐一等价，见 str_convert.h 头注释。
// ============================================================================
#include "str_convert.h"

#include <string>
#include <filesystem>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace fs = std::filesystem;

namespace fcc {

std::string wideToUtf8(const std::wstring& ws) {
#ifdef _WIN32
    if (ws.empty()) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), (int)ws.size(),
                                  nullptr, 0, nullptr, nullptr);
    if (len <= 0) return {};
    std::string s(len, '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), (int)ws.size(), s.data(), len,
                        nullptr, nullptr);
    return s;
#else
    // 非 Windows: wchar_t 路径不参与；保守等价（原各实现此分支只处理 path）
    return std::string(ws.begin(), ws.end());
#endif
}

std::wstring utf8ToWide(const std::string& s) {
#ifdef _WIN32
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(),
                                nullptr, 0);
    if (n <= 0) return L"";
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), w.data(), n);
    return w;
#else
    return std::wstring(s.begin(), s.end());
#endif
}

std::string wideToUtf8(const wchar_t* ws) {
    if (!ws || !*ws) return {};
    return wideToUtf8(std::wstring(ws));
}

std::wstring utf8ToWide(const char* utf8) {
    if (!utf8 || !*utf8) return {};
    return utf8ToWide(std::string(utf8));
}

std::string pathToUtf8(const fs::path& p) {
#ifdef _WIN32
    std::wstring ws = p.wstring();
    if (ws.empty()) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), -1, nullptr, 0,
                                  nullptr, nullptr);
    if (len <= 0) return p.string();
    std::string s(len - 1, 0);
    WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), -1, s.data(), len, nullptr,
                        nullptr);
    return s;
#else
    return p.string();
#endif
}

std::string pathFilenameToUtf8(const fs::path& p) {
    return pathToUtf8(p.filename());
}

fs::path utf8ToPath(const std::string& utf8) {
#ifdef _WIN32
    if (utf8.empty()) return fs::path();
    int wlen = MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, nullptr, 0);
    if (wlen <= 0) return fs::path();
    std::wstring ws(wlen - 1, 0);
    MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, ws.data(), wlen);
    return fs::path(ws);
#else
    return fs::path(utf8);
#endif
}

}  // namespace fcc
