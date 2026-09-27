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
#include <vector>

#include "../str_convert.h"
#include "net/net_http.h"
#include "mpv_fetch.h"

namespace fs = std::filesystem;

namespace mpvfetch {

// 公开仓库 fcc-3rd-mpv 的 release "latest" 资产直链(主仓库fcc为私有,
// 匿名下载会404)。直连 objects.githubusercontent.com 在部分地区极慢,
// 失败后自动尝试镜像; 覆盖方式: set FCC_LIBMPV_URL=...(仅此一个则不再回退)
// 下载源候选: gh-proxy.com镜像优先(实测119MB/33s; 直连在本机路由被
// 限至~9KB/s且WinHTTP按块超时无法打断慢速流), GitHub直连与ghproxy.net
// 作后备。镜像为字节透传代理; 对完整性有更高要求者可设 FCC_LIBMPV_URL
// 指向直连。主仓库fcc为私有(匿名404), 资产挂在公开仓库fcc-3rd-mpv。
static const char* const kUrlCandidates[] = {
    "https://gh-proxy.com/https://github.com/baowuchen/fcc-3rd-mpv/releases/latest/download/libmpv-2.dll",
    "https://github.com/baowuchen/fcc-3rd-mpv/releases/latest/download/libmpv-2.dll",
    "https://ghproxy.net/https://github.com/baowuchen/fcc-3rd-mpv/releases/latest/download/libmpv-2.dll",
};

const char* downloadUrl() {
    static std::string s_url;
    if (s_url.empty()) {
        char buf[1024];
        DWORD n = GetEnvironmentVariableA("FCC_LIBMPV_URL", buf, (DWORD)sizeof(buf));
        s_url = (n > 0 && n < sizeof(buf)) ? std::string(buf, n) : kUrlCandidates[0];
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
    // net::downloadToFile 自带 .part 临时文件+成功后原子改名; 此处先落到
    // *.new, 校验大小合法后再替换正式名 — 失败绝不破坏已有的旧 dll。
    // (下载失败/超时可能残留 *.new.part, 下方统一清理)
    fs::path tmp = dir / L"libmpv-2.dll.new";
    fs::remove(tmp, ec);
    fs::remove(fs::path(tmp) += L".part", ec);

    // 候选源逐个尝试: 环境变量(单个, 不回退) → 直连 → 镜像。
    // 每源 3 分钟接收超时(慢速 trickle 会无限拖长, 及早换下一源)。
    std::vector<std::string> urls;
    const char* envUrl = downloadUrl();
    urls.push_back(envUrl);
    if (envUrl != std::string(kUrlCandidates[0]))  // env 覆盖时不加回退
        for (const char* u : kUrlCandidates) urls.push_back(u);

    bool got = false;
    for (const auto& u : urls) {
        if (net::downloadToFile(u, tmp.wstring(), 180000)) { got = true; break; }
        fs::remove(fs::path(tmp) += L".part", ec);  // 换源前清理残留
    }
    if (!got) {
        fs::remove(tmp, ec);
        fs::remove(fs::path(tmp) += L".part", ec);
        if (errUtf8) *errUtf8 = "下载失败，请检查网络后重试";
        return false;
    }
    uintmax_t sz = fs::file_size(tmp, ec);
    if (ec || sz <= 1024 * 1024) {
        fs::remove(tmp, ec);
        if (errUtf8) *errUtf8 = "下载内容异常(文件过小)，已放弃";
        return false;
    }
    if (!MoveFileExW(tmp.c_str(), dst.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        fs::remove(tmp, ec);
        if (errUtf8) *errUtf8 = "写入 libmpv-2.dll 失败(文件可能被占用)";
        return false;
    }
    return true;
}

}  // namespace mpvfetch

#endif  // _WIN32
