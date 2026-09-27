// ============================================================================
// mpv_fetch.cpp — libmpv-2.dll 按需下载实现(仅 Windows)
// ============================================================================
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <cstdint>
#include <filesystem>
#include <string>

#include "../str_convert.h"
#include "net/net_http.h"
#include "mpv_fetch.h"

namespace fs = std::filesystem;

namespace mpvfetch {

// GitHub release "latest" 资产直链; 覆盖方式: set FCC_LIBMPV_URL=...
const char* downloadUrl() {
    static std::string s_url;
    if (s_url.empty()) {
        char buf[1024];
        DWORD n = GetEnvironmentVariableA("FCC_LIBMPV_URL", buf, (DWORD)sizeof(buf));
        s_url = (n > 0 && n < sizeof(buf)) ? std::string(buf, n)
             : "https://github.com/baowuchen/fcc/releases/latest/download/libmpv-2.dll";
    }
    return s_url.c_str();
}

std::string exePluginsDirUtf8() {
    wchar_t wpath[MAX_PATH * 4];
    DWORD n = GetModuleFileNameW(nullptr, wpath, MAX_PATH * 4);
    if (n == 0 || n >= MAX_PATH * 4) return "plugins";
    fs::path exe(wpath);
    return fcc::pathToUtf8(exe.parent_path() / "plugins");
}

bool dllPresentIn(const std::string& dirUtf8) {
    std::error_code ec;
    fs::path p = fcc::utf8ToPath(dirUtf8) / L"libmpv-2.dll";
    if (!fs::exists(p, ec) || !fs::is_regular_file(p, ec)) return false;
    uintmax_t sz = fs::file_size(p, ec);
    return !ec && sz > 1024 * 1024;  // 合法 dll 远大于 1MB
}

bool fetchTo(const std::string& dirUtf8, std::string* errUtf8) {
    if (errUtf8) errUtf8->clear();
    std::error_code ec;
    fs::path dir = fcc::utf8ToPath(dirUtf8);
    fs::path dst = dir / L"libmpv-2.dll";
    fs::create_directories(dir, ec);  // 幂等
    fs::path part = dst;
    part += L".part";
    fs::remove(part, ec);  // 清理上次残留

    // 117MB @ 慢网络 → 10 分钟总超时(net_http 接收超时按块计)
    if (!net::downloadToFile(downloadUrl(), part.wstring(), 600000)) {
        fs::remove(part, ec);
        if (errUtf8) *errUtf8 = "下载失败，请检查网络后重试";
        return false;
    }
    uintmax_t sz = fs::file_size(part, ec);
    if (ec || sz <= 1024 * 1024) {
        fs::remove(part, ec);
        if (errUtf8) *errUtf8 = "下载内容异常(文件过小)，已放弃";
        return false;
    }
    if (!MoveFileExW(part.c_str(), dst.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        fs::remove(part, ec);
        if (errUtf8) *errUtf8 = "写入 libmpv-2.dll 失败(文件可能被占用)";
        return false;
    }
    return true;
}

}  // namespace mpvfetch

#endif  // _WIN32
