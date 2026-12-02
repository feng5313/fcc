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
#include <fstream>
#include <string>
#include <vector>

#include "../str_convert.h"
#include "net/net_http.h"
#include "mpv_fetch.h"

namespace fs = std::filesystem;

namespace mpvfetch {

// 下载源候选: gh-proxy.com镜像优先(实测119MB/33s; 直连在本机路由被
// 限至~9KB/s且WinHTTP按块超时无法打断慢速流), GitHub直连与ghproxy.net
// 作后备。镜像为字节透传代理; 对完整性有更高要求者可设 FCC_LIBMPV_URL
// 指向直连。资产挂在公开仓库fcc-3rd-mpv(主仓库私有→匿名404)。
static const char* const kUrlCandidates[] = {
    "https://gh-proxy.com/https://github.com/feng5313/fcc-3rd-mpv/releases/latest/download/libmpv-2.dll",
    "https://github.com/feng5313/fcc-3rd-mpv/releases/latest/download/libmpv-2.dll",
    "https://ghproxy.net/https://github.com/feng5313/fcc-3rd-mpv/releases/latest/download/libmpv-2.dll",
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

FetchResult fetchTo(const std::string& dirUtf8, std::string* errUtf8,
                    const std::function<void(uint64_t, uint64_t)>& onProgress,
                    const std::atomic<bool>* cancel) {
    if (errUtf8) errUtf8->clear();
    std::error_code ec;
    fs::path dir = fcc::utf8ToPath(dirUtf8);
    fs::path dst = dir / L"libmpv-2.dll";
    fs::create_directories(dir, ec);  // 幂等
    // 下载产物先落 libmpv-2.dll.new(内部再有 .part 原子层), 校验大小
    // 合法后再替换正式名 — 失败绝不破坏已有的旧 dll; dll 被本进程加载
    // 无法替换时保留 .new 待启动期换名(PendingRestart)。
    fs::path tmp = dir / L"libmpv-2.dll.new";
    fs::remove(tmp, ec);
    fs::remove(fs::path(tmp) += L".part", ec);

    // 候选源逐个尝试: 环境变量(单个, 不回退) → 镜像 → 直连 → 镜像2。
    // 每源 3 分钟接收超时(慢速 trickle 会无限拖长, 及早换下一源)。
    std::vector<std::string> urls;
    const char* envUrl = downloadUrl();
    urls.push_back(envUrl);
    if (envUrl != std::string(kUrlCandidates[0]))  // env 覆盖时不加回退
        for (const char* u : kUrlCandidates) urls.push_back(u);

    bool got = false;
    for (const auto& u : urls) {
        // (#10359) 取消: 置位后不再尝试后续源
        if (cancel && cancel->load(std::memory_order_relaxed)) break;
        if (net::downloadToFile(u, tmp.wstring(), 180000, onProgress, cancel)) {
            got = true;
            break;
        }
        fs::remove(fs::path(tmp) += L".part", ec);  // 换源前清理残留
    }
    if (!got) {
        fs::remove(tmp, ec);
        fs::remove(fs::path(tmp) += L".part", ec);
        if (errUtf8) *errUtf8 = "下载失败，请检查网络后重试";
        return FetchResult::Fail;
    }
    uintmax_t sz = fs::file_size(tmp, ec);
    if (ec || sz <= 1024 * 1024) {
        fs::remove(tmp, ec);
        if (errUtf8) *errUtf8 = "下载内容异常(文件过小)，已放弃";
        return FetchResult::Fail;
    }
    if (!MoveFileExW(tmp.c_str(), dst.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        DWORD e = GetLastError();
        if (e == ERROR_SHARING_VIOLATION || e == ERROR_ACCESS_DENIED ||
            e == ERROR_LOCK_VIOLATION) {
            // dll 正被本进程(fcc_mpv_plugin)或其他实例加载 — 保留 .new,
            // 重启后 applyPendingSwaps 换名生效
            return FetchResult::PendingRestart;
        }
        fs::remove(tmp, ec);
        if (errUtf8) *errUtf8 = "写入 libmpv-2.dll 失败";
        return FetchResult::Fail;
    }
    return FetchResult::Ok;
}

int applyPendingSwaps(const std::string& dirUtf8) {
    std::error_code ec;
    fs::path dir = fcc::utf8ToPath(dirUtf8);
    if (!fs::exists(dir, ec) || !fs::is_directory(dir, ec)) return 0;
    int swapped = 0;
    for (auto& entry : fs::directory_iterator(dir, ec)) {
        if (ec) break;
        if (!entry.is_regular_file(ec)) continue;
        std::wstring fn = entry.path().filename().wstring();
        // 仅处理 *.dll.new 占位(libmpv-2.dll.new 与插件市场下载的同构产物)
        // (#2981修复: ".dll.new"=8字符, 原偏移-9起点错位1字符致永假—
        //  市场插件dll被占用下载的占位重启后从未换名, 版本更新失效)
        if (fn.size() <= 8 || _wcsicmp(fn.c_str() + fn.size() - 8, L".dll.new") != 0)
            continue;
        uintmax_t sz = fs::file_size(entry.path(), ec);
        if (ec || sz == 0) {  // 空壳残留 — 清掉
            fs::remove(entry.path(), ec);
            continue;
        }
        fs::path dst = entry.path();
        dst.replace_extension();  // 去掉 .new → *.dll
        if (MoveFileExW(entry.path().c_str(), dst.c_str(),
                        MOVEFILE_REPLACE_EXISTING)) {
            swapped++;
        }  // 失败(仍被占用, 罕见) — 保留 .new 留待下次启动
    }
    return swapped;
}

int cleanDeletedPlugins(const std::string& dirUtf8) {
    std::error_code ec;
    fs::path dir = fcc::utf8ToPath(dirUtf8);
    if (!fs::exists(dir, ec) || !fs::is_directory(dir, ec)) return 0;
    int cleaned = 0;
    for (auto& entry : fs::directory_iterator(dir, ec)) {
        if (ec) break;
        if (!entry.is_regular_file(ec)) continue;
        std::wstring fn = entry.path().filename().wstring();
        if (fn.size() <= 12 ||
            _wcsicmp(fn.c_str() + fn.size() - 12, L".dll.deleted") != 0)
            continue;
        if (fs::remove(entry.path(), ec)) cleaned++;
    }
    return cleaned;
}

int cleanDeletedExtensions() {
    wchar_t wpath[MAX_PATH * 4];
    DWORD n = GetModuleFileNameW(nullptr, wpath, MAX_PATH * 4);
    if (n == 0 || n >= MAX_PATH * 4) return 0;
    fs::path extDir = fs::path(wpath).parent_path() / L"extensions";
    std::error_code ec;
    if (!fs::exists(extDir, ec) || !fs::is_directory(extDir, ec)) return 0;
    int cleaned = 0;
    for (auto& entry : fs::directory_iterator(extDir, ec)) {
        if (ec) break;
        if (!entry.is_directory(ec)) continue;
        std::wstring fn = entry.path().filename().wstring();
        bool isDeleted = fn.size() > 8 &&
                         _wcsicmp(fn.c_str() + fn.size() - 8, L".deleted") == 0;
        // 或含删除标记(运行期改名为锁阻断时的兜底; 点开头不触发watcher)
        if (!isDeleted) {
            std::error_code ec2;
            if (!fs::exists(entry.path() / L".__fcc_deleted__", ec2)) continue;
        }
        // 先清只读属性: git克隆的 .git/objects 为只读, 会阻断 remove_all
        {
            std::error_code pec;
            for (fs::recursive_directory_iterator rit(entry.path(), pec),
                 rend;
                 rit != rend; rit.increment(pec)) {
                if (pec) break;
                std::error_code ec3;
                fs::permissions(rit->path(), fs::perms::owner_write,
                                fs::perm_options::add, ec3);
            }
        }
        fs::remove_all(entry.path(), ec);
        // remove_all 部分成功(标记/内容已删)但目录本身被瞬时句柄
        // (Defender/索引)阻断时仍返回>0 — 以「目录已消失」为准:
        // 残留则重写标记, 下次启动重试, 防空壳目录永久遗留
        std::error_code ec2;
        if (fs::exists(entry.path(), ec2)) {
            std::ofstream mk(entry.path() / L".__fcc_deleted__",
                             std::ios::binary | std::ios::trunc);
            mk.close();
        } else {
            cleaned++;
        }
    }
    return cleaned;
}

}  // namespace mpvfetch

#endif  // _WIN32
