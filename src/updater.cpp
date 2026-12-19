// ============================================================================
// updater.cpp — fcc 自动更新实现（#3550 VSCode 式静默后台更新）
// ============================================================================
// 明文白名单模块：纯下载与静默安装，无金额/资格语义；自含 SHA-256（不引
// pay_crypto）。全部网络在 worker 线程 / 独立 stage 进程（net_http 同步 API）；
// 失败静默。
//
// 检查链：GitHub API IP 直连（Host 头保持域名+忽略证书 CN 不匹配，绕 DNS
// 污染）×N → GitHub 域名 → fcc.zyfun.com /api/v1/update 回退（#13830）。
// 更新编排见 updater.h 文件头 —— 下载 stage（--update-download）只做
// 「下载→校验→ready」；安装 stage（--update-install）在进程退出时拉起，等本
// 进程退出后「复核→备份→/S 静默安装→校验版本→结果标记」，不重启；父进程
// watcher 线程轮询下载存活与阶段状态文件，「下载中...」+取消按钮+进度停滞
// 10 分钟自动取消（#13831）；失败按版本计数最多自动重试 5 次。
//
// 编译形态：
//   * fcc 主构建：全量（worker/Env/UI/编排）。
//   * 单测（-DUPDATER_TESTS -DUPDATER_CORE_ONLY）：纯逻辑核心 + 注入钩子
//     （http/目录/配置布尔），无 ImGui/Env/线程，绝不触碰真实
//     %LOCALAPPDATA% 与网络。
// ============================================================================
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define _WIN32_WINNT 0x0A00
#include <windows.h>
#include <shellapi.h>  // CommandLineToArgvW / ShellExecuteW
#include <shlobj.h>    // SHGetFolderPathW / CSIDL_LOCAL_APPDATA
#include <tlhelp32.h>  // CreateToolhelp32Snapshot（安装 stage 检测安装目录内其他主程序实例）

#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "updater.h"
#include "app_names.h"  // #3494: 主程序产物名
#include "fcc_version.h"
#include "log.h"
#include "worker_pool.h"   // #3115 命名线程生命周期（wake=requestCancel，退出屏障有界join）
#include "net/net_http.h"
#include "str_convert.h"

#include <nlohmann/json.hpp>

// stage 编排日志：主构建走 cliPrint（console 可见）；单测核心形态静默
#ifdef UPDATER_CORE_ONLY
#define UPD_LOG(...) do { } while (0)
#else
#define UPD_LOG(...) cliPrint(__VA_ARGS__)
#endif

#ifndef UPDATER_CORE_ONLY
#include "config.h"
#include "env.h"
#include "i18n.h"
#include "image_save.h"  // cliPrint（stage 编排诊断输出）
#include "imgui.h"
#include "ui_tooltip.h"  // uiTip: 悬浮提示自动换行(#2829)
#include "pay/pay_site.h"  // fetchSummaryAsync/lastSummary (更新检查合并拉取 #2800)
#include "platform_win32.h"  // dpi()
#include "self_installer.h"  // isInstallerMode: 安装程序版(尾部 payload)判定
#include "settings_ui.h"
#include "ui_theme.h"        // getAccentColor()
#include "viewer.h"
#endif

namespace upd {

// ============================================================================
// 常量
// ============================================================================
namespace {

const char* kApiUrl = "https://api.github.com/repos/feng5313/fcc/releases/latest";
const char* kApiHost = "api.github.com";  // IP 直连时的 Host 头（GitHub 按其路由）
// api.github.com 前端 IP（绕 DNS 污染直连；首批含亚洲端点+全球 anycast，
// 任一可达即可；全失效时自动回落域名与 fcc.zyfun.com）
const char* kApiIps[] = {"20.205.243.168", "140.82.112.5", "140.82.113.5",
                         "140.82.121.5"};
const char* kSiteUpdateUrl = "https://fcc.zyfun.com/api/v1/update";
const char* kSiteDlBase = "https://fcc.zyfun.com/dl/";  // 下载回退（CN 缓存直供）
const uint32_t kCheckTimeoutMs = 15000;    // GitHub API 检查（域名/站点回退）
const uint32_t kCheckIpTimeoutMs = 6000;   // 单个 IP 直连候选（快速试下一家）
const uint32_t kDownloadTimeoutMs = 60000; // 大文件下载每步接收超时
const DWORD kInstallerWaitMs = 10 * 60 * 1000;    // 安装器等待上限 10 分钟
const uint64_t kStallCancelMs = 10 * 60 * 1000;   // 下载进度停滞自动取消（#13831）
const DWORD kParentExitWaitMs = 15 * 1000;    // 安装 stage 等父进程退出上限
const DWORD kOtherInstanceWaitMs = 30 * 1000;  // 等 installDir 内其他主程序实例退出上限
const int64_t kRetryStartupGraceFt = 20LL * 10000000LL;  // 跨会话已到期的重试：启动 20s 后再发
const wchar_t* kPayUpdRegKey = L"Software\\FanSeeSee\\pay_upd";  // docs/pay.md §5.1

// ============================================================================
// 状态机（全部状态经互斥锁写入，UI/Env 读快照）
// ============================================================================
enum class St { Idle, Checking, Available, UpToDate, Failed, Downloading, Verifying, Ready, Installing };

const char* stName(St s) {
    switch (s) {
    case St::Idle: return "IDLE";
    case St::Checking: return "CHECKING";
    case St::Available: return "AVAILABLE";
    case St::UpToDate: return "UP_TO_DATE";
    case St::Failed: return "FAILED";
    case St::Downloading: return "DOWNLOADING";
    case St::Verifying: return "VERIFYING";
    case St::Ready: return "READY";
    case St::Installing: return "INSTALLING";
    }
    return "IDLE";
}

std::mutex g_mx;
St g_state = St::Idle;
std::string g_latest;      // 最近一次检查到的最新版本号（空=未知）
std::string g_lastError;   // FAILED 原因（Env/日志/UI 区分检查失败/下载失败用）
std::string g_notifiedVer; // 本会话已 Toast 提醒过的版本（每版本至多一次）
ReleaseInfo g_lastRi;      // 最近一次成功解析的 release（startDownload 用）

struct Snapshot {
    St state;
    std::string latest;
    std::string error;
};

Snapshot snap() {
    std::lock_guard<std::mutex> lk(g_mx);
    return Snapshot{g_state, g_latest, g_lastError};
}

void setState(St s, const std::string& err = std::string()) {
    std::lock_guard<std::mutex> lk(g_mx);
    g_state = s;
    g_lastError = err;
    LOGD("[updater] state=%s%s%s\n", stName(s),
         err.empty() ? "" : " (", err.empty() ? "" : err.c_str());
}

// 下载失败类错误（UI 显示「下载失败」；否则 FAILED=检查失败「未检查到新版本。」）
bool isDownloadError(const std::string& err) {
    return err.rfind("download", 0) == 0 || err == "sha_mismatch" ||
           err == "backup_failed" || err == "stage_copy_failed" ||
           err == "stage_start_failed" || err == "plan_write_failed" ||
           err == "installer_missing" || err == "plan_missing";
}

bool busyState() {
    std::lock_guard<std::mutex> lk(g_mx);
    return g_state == St::Checking || g_state == St::Downloading ||
           g_state == St::Verifying || g_state == St::Installing;
}

// ============================================================================
// 测试注入（-DUPDATER_TESTS；交付版编译为空）
// ============================================================================
#ifdef UPDATER_TESTS
const char* (*g_testHttp)(const char* url) = nullptr;
std::wstring g_testInstallDir, g_testBackupRoot, g_testTempDir;
std::string g_testCurVer;
bool g_testAuto = false, g_testRemind = false;
int64_t g_testLastCheckFt = 0;
#endif

bool mockEnabled() {
    char buf[8] = {};
    DWORD n = GetEnvironmentVariableA("FCC_UPD_MOCK", buf, sizeof(buf));
    return n > 0 && buf[0] == '1';
}

std::string currentVersion() {
#ifdef UPDATER_TESTS
    if (!g_testCurVer.empty()) return g_testCurVer;
#endif
    return std::string(FCC_VERSION_STR);
}

bool remindEnabled() {
#ifdef UPDATER_TESTS
    if (!g_testCurVer.empty()) return g_testRemind;
#endif
#ifndef UPDATER_CORE_ONLY
    return g_config.updateRemindEnabled;
#else
    return true;
#endif
}

bool autoEnabled() {
#ifdef UPDATER_TESTS
    if (!g_testCurVer.empty()) return g_testAuto;
#endif
#ifndef UPDATER_CORE_ONLY
    return g_config.updateAutoEnabled;
#else
    return false;
#endif
}

// ---- 目录（测试可注入；真实形态绝不触碰注入外的路径）----

std::wstring tempDirW() {
#ifdef UPDATER_TESTS
    if (!g_testTempDir.empty()) return g_testTempDir;
#endif
    wchar_t p[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, p);
    return std::wstring(p);
}

std::filesystem::path exeDirW() {
    wchar_t exe[MAX_PATH * 4] = {};
    UINT n = GetModuleFileNameW(nullptr, exe, MAX_PATH * 4);
    if (n == 0 || n >= MAX_PATH * 4) return std::filesystem::path();
    std::filesystem::path p(exe);
    return p.parent_path();
}

std::filesystem::path defaultInstallDirW() {
    wchar_t p[MAX_PATH] = {};
    if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA, nullptr, 0, p)))
        return std::filesystem::path(p) / L"FanSeeSee";
    return std::filesystem::path(tempDirW()) / L"FanSeeSee";
}

// 安装目标目录：exe 旁有 uninstall.exe（已安装布局）→ exe 目录；
// 否则（开发树运行）→ 默认 %LOCALAPPDATA%\FanSeeSee（与 /S 安装器一致）。
std::filesystem::path installDirW() {
#ifdef UPDATER_TESTS
    if (!g_testInstallDir.empty()) return std::filesystem::path(g_testInstallDir);
#endif
    std::error_code ec;
    auto exeDir = exeDirW();
    if (!exeDir.empty() &&
        std::filesystem::exists(exeDir / L"uninstall.exe", ec))
        return exeDir;
    return defaultInstallDirW();
}

// 备份根：%LOCALAPPDATA%\fcc\backup（#3476：原 FanSeeSee\backup 位于 installDir
// 内部 → backupPrograms 全量递归复制自我嵌套（program\backup\<ver>\program\...）
// → MAX_PATH/自写自读 ec 失败，安装阶段必炸；移出 installDir 根治）
std::filesystem::path backupRootW() {
#ifdef UPDATER_TESTS
    if (!g_testBackupRoot.empty()) return std::filesystem::path(g_testBackupRoot);
#endif
    return defaultInstallDirW().parent_path() / L"fcc" / L"backup";
}

// ============================================================================
// 自含 SHA-256（FIPS 180-4；白名单模块不依赖 pay_crypto）
// ============================================================================
struct Sha256 {
    uint32_t h[8];
    uint64_t len = 0;
    uint8_t buf[64];
    size_t bufLen = 0;

    Sha256() {
        static const uint32_t init[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372,
                                         0xa54ff53a, 0x510e527f, 0x9b05688c,
                                         0x1f83d9ab, 0x5be0cd19};
        memcpy(h, init, sizeof(h));
    }

    static uint32_t rotr(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }

    void block(const uint8_t* p) {
        static const uint32_t k[64] = {
            0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,
            0x923f82a4,0xab1c5ed5,0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,
            0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,0xe49b69c1,0xefbe4786,
            0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
            0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,
            0x06ca6351,0x14292967,0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,
            0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,0xa2bfe8a1,0xa81a664b,
            0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
            0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,
            0x5b9cca4f,0x682e6ff3,0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,
            0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2};
        uint32_t w[64];
        for (int i = 0; i < 16; i++)
            w[i] = ((uint32_t)p[i * 4] << 24) | ((uint32_t)p[i * 4 + 1] << 16) |
                   ((uint32_t)p[i * 4 + 2] << 8) | (uint32_t)p[i * 4 + 3];
        for (int i = 16; i < 64; i++) {
            uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
            uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3];
        uint32_t e = h[4], f = h[5], g = h[6], hh = h[7];
        for (int i = 0; i < 64; i++) {
            uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
            uint32_t ch = (e & f) ^ (~e & g);
            uint32_t t1 = hh + S1 + ch + k[i] + w[i];
            uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
            uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            uint32_t t2 = S0 + maj;
            hh = g; g = f; f = e; e = d + t1;
            d = c; c = b; b = a; a = t1 + t2;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d;
        h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
    }

    void update(const void* data, size_t n) {
        const uint8_t* p = (const uint8_t*)data;
        len += n;
        while (n > 0) {
            size_t take = 64 - bufLen;
            if (take > n) take = n;
            memcpy(buf + bufLen, p, take);
            bufLen += take;
            p += take;
            n -= take;
            if (bufLen == 64) {
                block(buf);
                bufLen = 0;
            }
        }
    }

    void final(uint8_t out[32]) {
        uint64_t bits = len * 8;
        uint8_t pad = 0x80;
        update(&pad, 1);
        uint8_t z = 0;
        while (bufLen != 56) update(&z, 1);
        uint8_t lenb[8];
        for (int i = 0; i < 8; i++) lenb[i] = (uint8_t)(bits >> (56 - 8 * i));
        update(lenb, 8);
        for (int i = 0; i < 8; i++) {
            out[i * 4] = (uint8_t)(h[i] >> 24);
            out[i * 4 + 1] = (uint8_t)(h[i] >> 16);
            out[i * 4 + 2] = (uint8_t)(h[i] >> 8);
            out[i * 4 + 3] = (uint8_t)h[i];
        }
    }
};

void toHexLower(const uint8_t in[32], char out[65]) {
    static const char* hexd = "0123456789abcdef";
    for (int i = 0; i < 32; i++) {
        out[i * 2] = hexd[in[i] >> 4];
        out[i * 2 + 1] = hexd[in[i] & 0xF];
    }
    out[64] = 0;
}

bool sha256FileW(const std::wstring& path, std::string& outHex) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                           OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    Sha256 h;
    uint8_t buf[64 * 1024];
    DWORD got = 0;
    for (;;) {
        if (!ReadFile(f, buf, sizeof(buf), &got, nullptr) || got == 0) break;
        h.update(buf, got);
    }
    DWORD le = GetLastError();
    CloseHandle(f);
    if (got != 0 || (le != ERROR_SUCCESS && le != ERROR_HANDLE_EOF)) return false;
    uint8_t d[32];
    h.final(d);
    char hex[65];
    toHexLower(d, hex);
    outHex = hex;
    return true;
}


int64_t nowFt() {
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    ULARGE_INTEGER u;
    u.LowPart = ft.dwLowDateTime;
    u.HighPart = ft.dwHighDateTime;
    return (int64_t)u.QuadPart;
}

// ============================================================================
// 注册表 pay_upd（docs/pay.md §5.1：最新版本/最近一次安装结果，明文无敏感）
// ============================================================================
bool writePayUpdSz(const wchar_t* name, const std::string& utf8) {
    HKEY k = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kPayUpdRegKey, 0, nullptr, 0,
                        KEY_WRITE, nullptr, &k, nullptr) != ERROR_SUCCESS)
        return false;
    std::wstring w = fcc::utf8ToWide(utf8);
    LONG rc = RegSetValueExW(k, name, 0, REG_SZ, (const BYTE*)w.c_str(),
                             (DWORD)((w.size() + 1) * 2));
    RegCloseKey(k);
    return rc == ERROR_SUCCESS;
}

std::string readPayUpdSz(const wchar_t* name) {
    HKEY k = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kPayUpdRegKey, 0, KEY_READ, &k) != ERROR_SUCCESS)
        return std::string();
    wchar_t buf[512] = {};
    DWORD cb = sizeof(buf);
    std::string out;
    if (RegQueryValueExW(k, name, nullptr, nullptr, (BYTE*)buf, &cb) == ERROR_SUCCESS &&
        cb >= 2)
        out = fcc::wideToUtf8(std::wstring(buf, (cb / 2) - 1));
    RegCloseKey(k);
    return out;
}

void deletePayUpdValue(const wchar_t* name) {
    HKEY k = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kPayUpdRegKey, 0, KEY_SET_VALUE, &k) ==
        ERROR_SUCCESS) {
        RegDeleteValueW(k, name);
        RegCloseKey(k);
    }
}

// ============================================================================
// 备份 / 回滚（fcc.json → %LOCALAPPDATA%\fcc\backup\<旧ver>\）
// (#2624: language.json 已废除, 不再备份; 老用户盘上遗留文件原地不动)
// ============================================================================
bool backupConfigs(const std::filesystem::path& installDir,
                   const std::filesystem::path& backupDir) {
    std::error_code ec;
    std::filesystem::create_directories(backupDir, ec);
    if (ec) return false;
    static const wchar_t* kFiles[] = {L"fcc.json"};
    bool any = false;
    for (const wchar_t* name : kFiles) {
        std::filesystem::path src = installDir / name;
        if (!std::filesystem::exists(src, ec)) continue;  // 无该文件=无需备份
        if (!CopyFileW(src.c_str(), (backupDir / name).c_str(), FALSE)) return false;
        any = true;
    }
    return true;  // 文件不存在也视为成功（全新环境）
}

int rollbackConfigs(const std::filesystem::path& backupDir,
                    const std::filesystem::path& installDir) {
    std::error_code ec;
    static const wchar_t* kFiles[] = {L"fcc.json"};
    int restored = 0;
    for (const wchar_t* name : kFiles) {
        std::filesystem::path src = backupDir / name;
        if (!std::filesystem::exists(src, ec)) continue;
        if (CopyFileW(src.c_str(), (installDir / name).c_str(), FALSE)) restored++;
    }
    return restored;
}

// 递归复制目录树（显式遍历：失败定位到具体路径+ec —— std::filesystem::copy
// 只回粗粒度 ec 无法定位失败条目 #3476；installDir 树含历史嵌套备份/深路径，
// 共享冲突/超长路径都可能在任意条目爆发）
bool copyTreeRecursive(const std::filesystem::path& src,
                       const std::filesystem::path& dst) {
    std::error_code ec;
    for (std::filesystem::directory_iterator it(src, ec), end;
         !ec && it != end; it.increment(ec)) {
        const std::filesystem::path target = dst / it->path().filename();
        std::error_code e2;
        if (it->is_directory(e2)) {
            std::filesystem::create_directories(target, e2);
            if (e2) {
                LOGW("[updater] backupPrograms mkdir %ls: %s\n",
                     target.c_str(), e2.message().c_str());
                return false;
            }
            if (!copyTreeRecursive(it->path(), target)) return false;
        } else {
            std::filesystem::copy_file(it->path(), target,
                                       std::filesystem::copy_options::overwrite_existing,
                                       e2);
            if (e2) {
                LOGW("[updater] backupPrograms copy %ls: %s\n",
                     it->path().c_str(), e2.message().c_str());
                return false;
            }
        }
    }
    if (ec) {
        LOGW("[updater] backupPrograms 遍历 %ls: %s\n",
             src.c_str(), ec.message().c_str());
        return false;
    }
    return true;
}

// 程序文件全量备份(installDir → backupDir\program\)
// 安装失败旧逻辑只回滚配置——安装器半途被杀/崩溃时 installDir 半新半旧,
// 状态却报「已回滚」(#3296/refine3 项7 静默损坏)
bool backupPrograms(const std::filesystem::path& installDir,
                    const std::filesystem::path& backupDir) {
    std::error_code ec;
    std::filesystem::path dst = backupDir / L"program";
    std::filesystem::remove_all(dst, ec);  // 上次失败残留清掉重备
    if (!std::filesystem::exists(installDir, ec)) return true;  // 无目录=无可备份
    std::filesystem::create_directories(backupDir, ec);
    if (ec) {
        LOGW("[updater] backupPrograms create_directories %ls: %s\n",
             backupDir.c_str(), ec.message().c_str());
        return false;
    }
    if (!copyTreeRecursive(installDir, dst)) return false;
    UPD_LOG("[updater] stage: 程序文件已备份 → %ls\n", dst.c_str());
    return true;
}

// 程序文件回滚: 先删除备份中不存在的新版文件(防半新半旧混合), 再全量覆盖
// 恢复旧版; 仅删文件不动目录结构。返回 false 时保留备份供人工/下次重试。
bool rollbackPrograms(const std::filesystem::path& backupDir,
                      const std::filesystem::path& installDir) {
    std::error_code ec;
    std::filesystem::path src = backupDir / L"program";
    if (!std::filesystem::exists(src, ec)) return false;  // 无备份=无处恢复
    if (!std::filesystem::exists(installDir, ec)) {
        std::filesystem::create_directories(installDir, ec);
        if (ec) return false;
    }
    // 快照 installDir 全部文件相对路径(只读遍历, 避免边删边迭代)
    std::vector<std::filesystem::path> rels;
    for (std::filesystem::recursive_directory_iterator it(installDir,
             std::filesystem::directory_options::skip_permission_denied, ec),
         end;
         !ec && it != end; it.increment(ec)) {
        if (!it->is_directory(ec))
            rels.push_back(std::filesystem::relative(it->path(), installDir, ec));
    }
    ec.clear();
    int removedNew = 0;
    for (const auto& rel : rels) {
        if (rel.empty()) continue;
        if (std::filesystem::exists(src / rel, ec)) continue;  // 旧版也有=覆盖即可
        std::filesystem::remove(installDir / rel, ec);
        if (!ec) removedNew++;
        ec.clear();
    }
    // 全量覆盖恢复旧版
    std::filesystem::copy(src, installDir,
                          std::filesystem::copy_options::recursive |
                              std::filesystem::copy_options::overwrite_existing,
                          ec);
    bool ok = !ec;
    UPD_LOG("[updater] stage: 程序文件回滚 %s (删新版新增 %d 个, 恢复自 %ls)\n",
            ok ? "成功" : "失败", removedNew, src.c_str());
    return ok;
}

// ============================================================================
// exe 版本号读取（VS_VERSION_INFO 资源；version.dll 动态加载，零链接依赖）
// ============================================================================
bool readExeVersionW(const std::wstring& path, std::string& out) {
    typedef DWORD(WINAPI * SizeFn)(LPCWSTR, LPDWORD);
    typedef BOOL(WINAPI * InfoFn)(LPCWSTR, DWORD, DWORD, LPVOID);
    typedef BOOL(WINAPI * QueryFn)(LPCVOID, LPCWSTR, LPVOID*, PUINT);
    static SizeFn pSize = nullptr;
    static InfoFn pInfo = nullptr;
    static QueryFn pQuery = nullptr;
    static bool s_tried = false;
    if (!s_tried) {
        s_tried = true;
        HMODULE m = LoadLibraryW(L"version.dll");
        if (m) {
            pSize = (SizeFn)GetProcAddress(m, "GetFileVersionInfoSizeW");
            pInfo = (InfoFn)GetProcAddress(m, "GetFileVersionInfoW");
            pQuery = (QueryFn)GetProcAddress(m, "VerQueryValueW");
        }
    }
    if (!pSize || !pInfo || !pQuery) return false;
    DWORD handle = 0;
    DWORD sz = pSize(path.c_str(), &handle);
    if (sz == 0) return false;
    std::vector<uint8_t> buf(sz);
    if (!pInfo(path.c_str(), 0, sz, buf.data())) return false;
    VS_FIXEDFILEINFO* fi = nullptr;
    UINT len = 0;
    if (!pQuery(buf.data(), L"\\", (LPVOID*)&fi, &len) || !fi ||
        len < sizeof(VS_FIXEDFILEINFO))
        return false;
    if (fi->dwSignature != 0xFEEF04BD) return false;
    char ver[32];
    snprintf(ver, sizeof(ver), "%u.%u.%u",
             (unsigned)HIWORD(fi->dwFileVersionMS),
             (unsigned)LOWORD(fi->dwFileVersionMS),
             (unsigned)HIWORD(fi->dwFileVersionLS));
    out = ver;
    return true;
}

// 安装目录内是否有其他主程序实例在运行（映像名 FanSeeSee.exe / 旧名 fcc.exe，
// 目录不分大小写匹配，排除本进程）—— 与安装器 killOldInDir 判据一致，供
// 安装 stage 决定推迟（安装器会杀掉它们，静默更新不得打断其他实例会话）。
bool otherMainInstancesRunning(const std::wstring& installDir) {
    std::wstring want = installDir;
    while (!want.empty() && want.back() == L'\\') want.pop_back();
    for (auto& c : want)
        if (c >= L'A' && c <= L'Z') c = (wchar_t)(c - L'A' + L'a');
    if (want.empty()) return false;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return false;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    bool found = false;
    for (BOOL ok = Process32FirstW(snap, &pe); ok && !found;
         ok = Process32NextW(snap, &pe)) {
        if ((_wcsicmp(pe.szExeFile, appname::kMainExeW) != 0 &&
             _wcsicmp(pe.szExeFile, appname::kLegacyMainExeW) != 0) ||
            pe.th32ProcessID == GetCurrentProcessId())
            continue;
        HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE,
                               pe.th32ProcessID);
        if (!h) continue;
        wchar_t path[MAX_PATH] = {};
        DWORD sz = MAX_PATH;
        std::wstring dir;
        if (QueryFullProcessImageNameW(h, 0, path, &sz)) {
            dir = path;
            size_t p = dir.find_last_of(L'\\');
            if (p != std::wstring::npos) dir.resize(p);
            for (auto& c : dir)
                if (c >= L'A' && c <= L'Z') c = (wchar_t)(c - L'A' + L'a');
        }
        CloseHandle(h);
        if (dir == want) found = true;
    }
    CloseHandle(snap);
    return found;
}


// ============================================================================
// mock（FCC_UPD_MOCK=1）：假 release v99.0.0 + 确定性 payload，不联网
// ============================================================================
const char* kMockPayload = "fcc-update-mock-payload-v99.0.0\n";

std::string mockSha256Hex() {
    Sha256 h;
    h.update(kMockPayload, strlen(kMockPayload));
    uint8_t d[32];
    h.final(d);
    char hex[65];
    toHexLower(d, hex);
    return std::string(hex);
}

std::string mockReleaseJson() {
    // JSON 无注释语言，body 字符串含换行转义即可
    std::string sha = mockSha256Hex();
    std::string body = std::string("mock release v99.0.0\nsha256: ") + sha +
                       "\nasset: fcc-setup-99.0.0-x64.exe\n";
    nlohmann::json j;
    j["tag_name"] = "v99.0.0";
    j["body"] = body;
    j["assets"] = nlohmann::json::array({nlohmann::json{
        {"name", "fcc-setup-99.0.0-x64.exe"},
        {"browser_download_url",
         "https://mock.local/fcc-setup-99.0.0-x64.exe"}}});
    return j.dump();
}

bool writeMockPayload(const std::wstring& dest) {
    HANDLE f = CreateFileW(dest.c_str(), GENERIC_WRITE, 0, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    DWORD wrote = 0;
    BOOL ok = WriteFile(f, kMockPayload, (DWORD)strlen(kMockPayload), &wrote,
                        nullptr);
    CloseHandle(f);
    return ok && wrote == strlen(kMockPayload);
}

// ============================================================================
// 重启命令行过滤（去 --exit-sec/--debug-server 类调试参数）与重构
// ============================================================================
bool argNeedsValue(const std::wstring& a) {
    return a == L"--exit-sec" || a == L"--debug-server" || a == L"--installer" ||
           a == L"--i18n-dump" || a == L"--gen-shader-cache" ||
           a == L"--gen-gl-shader-cache" || a == L"--update-download" ||
           a == L"--update-install";
}

bool argDrop(const std::wstring& a) {
    return a == L"--exit-sec" || a == L"--debug-server" || a == L"--installer" ||
           a == L"--i18n-dump" || a == L"--gen-shader-cache" ||
           a == L"--gen-gl-shader-cache" || a == L"--shader_cache" ||
           a == L"--debug" || a == L"--log" || a == L"--lua" || a == L"--host" ||
           a == L"--res-check-now" || a == L"--update-download" ||
           a == L"--update-install" ||
           a == L"--update-orchestrate" ||  // 旧版 stage 参数（历史会话兼容）
           a == L"/S" || a == L"-S" || a == L"-h" || a == L"--help";
}

std::vector<std::wstring> filteredRestartArgs() {
    std::vector<std::wstring> out;
    int n = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &n);
    if (!argv) return out;
    for (int i = 1; i < n; i++) {  // 跳过 argv[0]
        std::wstring a = argv[i];
        if (argDrop(a)) {
            if (argNeedsValue(a) && i + 1 < n && argv[i + 1][0] != L'-') i++;
            continue;
        }
        out.push_back(a);
    }
    LocalFree(argv);
    return out;
}

std::wstring quoteArg(const std::wstring& a) {
    if (!a.empty() && a.find_first_of(L" \t\"") == std::wstring::npos) return a;
    std::wstring r = L"\"";
    for (wchar_t c : a) {
        if (c == L'"') r += L'"';
        r += c;
    }
    r += L'"';
    return r;
}

// ============================================================================
// stage 计划文件（%TEMP%\fcc_upd_plan.json）与阶段状态文件
// （%TEMP%\fcc_upd_state.json — stage 写/父进程读）
// ============================================================================
struct Plan {
    std::string ver, sha256;     // 目标版本 + 安装包 sha256
    std::string url;             // 主下载 URL（GitHub asset 直链或站点 /dl/）
    std::string fallbackUrl;     // 下载回退（fcc.zyfun.com/dl/ 缓存直供）
    std::wstring installDir, backupDir;
    std::wstring installer;      // 驻留安装包全路径（%TEMP%\fcc_update_<ver>.exe）
    DWORD pid = 0;               // stage 进程 pid（stage 自写；重启收养用）
    DWORD parentPid = 0;         // 发起 stage 的父进程 pid（#3476：备份前等其退出）
    bool restart = false;        // 安装 stage：成功后按原命令行重启新版本（手动路径）
    std::vector<std::wstring> args;  // 重启参数（原命令行去调试参数）
};

std::wstring planPathW() {
    return tempDirW() + L"\\fcc_upd_plan.json";
}

std::wstring statePathW() {
    return tempDirW() + L"\\fcc_upd_state.json";
}

// 驻留安装包路径（下载 stage 写入 / 安装 stage 读取）
std::wstring stagedInstallerW(const std::string& ver) {
    return tempDirW() + L"\\fcc_update_" + fcc::utf8ToWide(ver) + L".exe";
}

// stage 阶段状态（stage 单写者节流写；父进程 watcher 读）
struct StageState {
    std::string phase;    // download / verify / ready / install / ok / fail
    uint64_t got = 0;     // 已收字节（phase=download 进度监视，#13831）
    uint64_t total = 0;   // 总字节（Content-Length；0=未知）
};

bool writePlanFile(const std::wstring& path, const Plan& p) {
    try {
        nlohmann::json j;
        j["ver"] = p.ver;
        j["sha256"] = p.sha256;
        j["url"] = p.url;
        j["fallback_url"] = p.fallbackUrl;
        j["install_dir"] = fcc::pathToUtf8(p.installDir);
        j["backup_dir"] = fcc::pathToUtf8(p.backupDir);
        j["installer"] = fcc::pathToUtf8(p.installer);
        if (p.pid) j["pid"] = (uint64_t)p.pid;
        if (p.parentPid) j["parent_pid"] = (uint64_t)p.parentPid;
        j["restart"] = p.restart ? 1 : 0;
        nlohmann::json arr = nlohmann::json::array();
        for (const auto& a : p.args) arr.push_back(fcc::wideToUtf8(a));
        j["args"] = arr;
        std::error_code ec;
        std::filesystem::create_directories(
            std::filesystem::path(path).parent_path(), ec);
        std::ofstream f(path, std::ios::binary | std::ios::trunc);
        if (!f) return false;
        f << j.dump();
        return f.good();
    } catch (...) {
        return false;
    }
}

bool readPlanFile(const std::wstring& path, Plan& p) {
    try {
        std::ifstream f(path, std::ios::binary);
        if (!f) return false;
        nlohmann::json j = nlohmann::json::parse(f);
        p.ver = j.at("ver").get<std::string>();
        p.sha256 = j.at("sha256").get<std::string>();
        p.url = j.at("url").get<std::string>();
        p.fallbackUrl = j.value("fallback_url", std::string());
        p.installDir = fcc::utf8ToPath(j.at("install_dir").get<std::string>()).wstring();
        p.backupDir = fcc::utf8ToPath(j.at("backup_dir").get<std::string>()).wstring();
        if (j.contains("installer"))
            p.installer = fcc::utf8ToWide(j["installer"].get<std::string>());
        else
            p.installer = stagedInstallerW(p.ver);  // 旧计划文件：按版本推导
        p.pid = j.value("pid", 0);
        p.parentPid = j.value("parent_pid", 0);
        p.restart = j.value("restart", 0) != 0;
        p.args.clear();
        for (const auto& a : j.at("args"))
            p.args.push_back(fcc::utf8ToWide(a.get<std::string>()));
        return !p.ver.empty() && !p.sha256.empty() && !p.url.empty();
    } catch (...) {
        return false;
    }
}

// stage 写阶段状态（进度节流由调用方控制：≥1s 或 ≥512KB 才落盘一次）
void writeStageState(const std::wstring& path, const StageState& s) {
    try {
        nlohmann::json j;
        j["phase"] = s.phase;
        j["got"] = s.got;
        j["total"] = s.total;
        std::ofstream f(path, std::ios::binary | std::ios::trunc);
        if (!f) return;
        f << j.dump();
    } catch (const std::exception& e) {
        LOGW("[updater] writeStageState 写盘异常: %s\n", e.what());
    } catch (...) {
        LOGW("[updater] writeStageState 写盘未知异常\n");
    }
}

// 父进程读阶段状态（半截文件=解析失败 → 视作无更新，沿用上次观察值）
bool readStageState(const std::wstring& path, StageState& s) {
    try {
        std::ifstream f(path, std::ios::binary);
        if (!f) return false;
        nlohmann::json j = nlohmann::json::parse(f);
        s.phase = j.at("phase").get<std::string>();
        s.got = j.value("got", 0);
        s.total = j.value("total", 0);
        return !s.phase.empty();
    } catch (...) {
        return false;
    }
}

// ============================================================================
// worker 侧控制
// ============================================================================
std::atomic<bool> g_cancel{false};
std::atomic<bool> g_wake{false};          // 手动检查请求（关于页按钮）
std::atomic<bool> g_fileOpen{false};      // 用户打开文件事件（异步自动检查触发）
std::atomic<bool> g_inited{false};
std::atomic<bool> g_exitRequested{false}; // INSTALLING 完成 → tick 退出进程
std::atomic<int64_t> g_lastCheckFt{0};
std::mutex g_cvMx;
std::condition_variable g_cv;

std::mutex g_toastMx;
std::string g_toastKey, g_toastArg;
bool g_toastPending = false;

std::atomic<bool> g_dlCancel{false};  // UI 取消按钮 → watcher 杀 stage（#13830）
std::atomic<bool> g_watching{false};  // 下载 watcher 线程在管 stage（清理跳过依据）
// stage 下载进度外发（watcher 每700ms轮询写入，UI 关于页读取；#3476）
std::atomic<uint64_t> g_dlGot{0};
std::atomic<uint64_t> g_dlTotal{0};   // 0=总量未知（chunked/未收到头）

std::atomic<bool> g_uiProcess{true};        // UI 主进程（壁纸等后台形态 false：不消费结果标记、退出不安装）
std::atomic<bool> g_applyWhenReady{false};  // 手动「下载并安装」：就绪后立即安装并重启
std::atomic<bool> g_installing{false};      // 安装 stage 已拉起（退出钩子/清理不重复）
std::atomic<int64_t> g_retryAtFt{0};        // 下次自动重试时刻（FILETIME；0=无计划）
std::atomic<bool> g_retryChanged{false};    // 重试计划变更 → 唤醒 worker 重算等待
std::mutex g_retryMx;
RetryRec g_retry;                           // 注册表 pay_upd\retry 的内存镜像（UI 显示重试次数）

void queueToast(const char* i18nKey, const std::string& arg) {
    std::lock_guard<std::mutex> lk(g_toastMx);
    g_toastKey = i18nKey;
    g_toastArg = arg;
    g_toastPending = true;
}

// 唤醒 worker 重算重试等待（recordUpdateFailure/clearRetry 调用）
void wakeWorkerForRetry() {
    g_retryChanged.store(true);
    std::lock_guard<std::mutex> lk(g_cvMx);
    g_cv.notify_all();
}

// 自动重试记账（#3550）：按目标版本计数（版本变更即清零），失败后按
// retryDelayMsFor 安排下次重试；超过 kMaxAutoRetries 次重试 → 不再安排
// （该版本 autoBlockedFor）。跨会话经注册表 pay_upd\retry 续期。
// 返回 true=已安排重试（worker 定时唤醒）。
bool recordUpdateFailure(const std::string& ver) {
    RetryRec r;
    {
        std::lock_guard<std::mutex> lk(g_retryMx);
        if (g_retry.ver != ver) {
            g_retry = RetryRec{};
            g_retry.ver = ver;
        }
        g_retry.count++;
        r = g_retry;
    }
    uint32_t delayMs = retriesExhausted(r.count) ? 0 : retryDelayMsFor(r.count);
    r.nextFt = delayMs ? nowFt() + (int64_t)delayMs * 10000LL : 0;
    writePayUpdSz(L"retry", formatRetryRec(r));
    {
        std::lock_guard<std::mutex> lk(g_retryMx);
        g_retry = r;
    }
    g_retryAtFt.store(r.nextFt);
    wakeWorkerForRetry();
    LOGW("[updater] 更新失败 v%s 第 %d 次 — %s\n", ver.c_str(), r.count,
         delayMs ? "已安排自动重试" : "自动重试已耗尽，该版本不再自动下载");
    return delayMs != 0;
}

void clearRetry(const char* why) {
    bool had = false;
    {
        std::lock_guard<std::mutex> lk(g_retryMx);
        had = !g_retry.ver.empty();
        g_retry = RetryRec{};
    }
    g_retryAtFt.store(0);
    if (!had) return;
    deletePayUpdValue(L"retry");
    wakeWorkerForRetry();
    LOGI("[updater] 重试计数已清零（%s）\n", why);
}

// 该版本自动重试是否已耗尽（runCheck/runRetry 据此跳过自动下载）
bool autoBlockedFor(const std::string& ver) {
    std::lock_guard<std::mutex> lk(g_retryMx);
    return g_retry.ver == ver && retriesExhausted(g_retry.count);
}

void persistLastCheck(int64_t ft) {
    g_lastCheckFt.store(ft);
#ifdef UPDATER_TESTS
    if (!g_testCurVer.empty()) { g_testLastCheckFt = ft; return; }
#endif
#ifndef UPDATER_CORE_ONLY
    g_config.updateLastCheckFt = ft;
    settingsSave();  // 轻量置脏，settingsTick 500ms 内落盘；退出路径另有 flush
#else
    (void)ft;
#endif
}

bool failCheck(const char* why) {
    setState(St::Failed, why);
    return false;  // 检查失败静默（无弹窗；关于页仅状态行）；last_check 已于
                   // 发起时记录 → 24h 内不重试（#12500）
}

// ============================================================================
// 独立下载进程编排（#13830）：spawn / adopt / watcher / cancel
// ============================================================================
#ifndef UPDATER_CORE_ONLY

std::filesystem::path stageExeW() {
    return std::filesystem::path(tempDirW()) / L"fcc_upd_stage.exe";
}

// 安装 stage 副本（与下载 stage 分名：多实例下一方在途下载时另一方仍可退出安装）
std::filesystem::path stageInstallExeW() {
    return std::filesystem::path(tempDirW()) / L"fcc_upd_install.exe";
}

bool spawnInstallStage(bool restart);  // 前置声明（watcher 手动路径就绪即装）
bool autoFlowMock(const ReleaseInfo& ri);
bool runCheck(bool manual);
// 删除 %TEMP% 下匹配通配的更新产物
void deleteTempPattern(const std::filesystem::path& tmp, const wchar_t* pattern) {
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW((tmp / pattern).c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        DeleteFileW((tmp / fd.cFileName).c_str());
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

// 清理下载产物（取消/失败收尾）：计划+状态+.part；keepInstaller=false 时连
// 驻留安装包一起删（就绪安装包只在 READY 态驻留，退出时安装 stage 消费）
void cleanupDownloadArtifacts(bool keepInstaller) {
    std::filesystem::path tmp(tempDirW());
    DeleteFileW(planPathW().c_str());
    DeleteFileW(statePathW().c_str());
    deleteTempPattern(tmp, L"fcc_update_*.part");
    if (!keepInstaller) deleteTempPattern(tmp, L"fcc_update_*.exe");
}

// watcher 线程：轮询下载 stage 存活与阶段状态文件；镜像阶段到 UI；取消按钮
// 杀进程；下载进度停滞 10 分钟自动取消（#13831）。stage 退出终态：
//   ready → READY（退出时静默安装；手动「下载并安装」路径立即安装并重启）
//   其余   → FAILED + 记失败一次（最多自动重试 5 次，#3550）
//   用户取消 → AVAILABLE（不计失败、不重试）
void downloadWatcher(HANDLE hProc) {
    uint64_t lastGot = 0;
    ULONGLONG lastProgressTick = GetTickCount64();
    bool cancelled = false;
    std::string failErr = "download_failed";
    for (;;) {
        if (WaitForSingleObject(hProc, 700) == WAIT_OBJECT_0) break;
        StageState s;
        bool have = readStageState(statePathW(), s);
        const std::string& ph = have ? s.phase : std::string();
        if (ph == "verify") {
            if (snap().state != St::Verifying) setState(St::Verifying);
        } else if (ph == "download" || ph.empty()) {
            if (have) {  // 进度外发 UI（#3476 真实进度条）
                g_dlGot.store(s.got);
                g_dlTotal.store(s.total);
            }
            // 进度停滞检测（#13831）：got 字节 10 分钟无增长 → 杀 stage 取消
            if (have && s.got != lastGot) {
                lastGot = s.got;
                lastProgressTick = GetTickCount64();
            } else if (GetTickCount64() - lastProgressTick > kStallCancelMs) {
                LOGW("[updater] 下载 10 分钟无进展 — 自动取消（杀 stage pid）\n");
                TerminateProcess(hProc, 1);
                WaitForSingleObject(hProc, 5000);
                failErr = "download_stalled";
                break;
            }
        } else if (ph == "ready") {
            // stage 写 ready 后即退出；下一轮 WaitForSingleObject 收尾
        }
        // 取消按钮（用户显式行为：不计失败、不安排重试）
        if (g_dlCancel.exchange(false)) {
            LOGI("[updater] 用户取消下载 — 杀 stage 进程\n");
            TerminateProcess(hProc, 1);
            WaitForSingleObject(hProc, 5000);
            cancelled = true;
            break;
        }
    }
    // stage 已退出：先收尾 watcher 态（手动路径随后 spawnInstallStage 需 g_watching=false）
    CloseHandle(hProc);
    g_dlGot.store(0);  // 进度清零（下次下载重新累积；#3476）
    g_dlTotal.store(0);
    g_watching.store(false);
    // stage 退出终态
    Plan p;
    std::string ver;
    if (readPlanFile(planPathW(), p)) ver = p.ver;
    StageState s;
    std::string ph;
    if (readStageState(statePathW(), s)) ph = s.phase;
    if (cancelled) {
        setState(St::Available);  // 回到「新版本可用」可再试
        cleanupDownloadArtifacts(false);
    } else if (ph == "ready") {
        setState(St::Ready);
        LOGI("[updater] 安装包已就绪 v%s（退出程序时静默安装）\n", ver.c_str());
        if (g_applyWhenReady.exchange(false))
            spawnInstallStage(true);  // 手动「下载并安装」：立即安装并重启
    } else {
        // fail=下载/校验失败；无状态=stage 异常死亡 → 均记失败并安排重试
        setState(St::Failed, failErr.c_str());
        cleanupDownloadArtifacts(false);
        if (!ver.empty()) recordUpdateFailure(ver);
    }
    LOGI("[updater] 下载 stage 退出: phase=%s ver=%s%s\n",
         ph.empty() ? "(无状态)" : ph.c_str(), ver.c_str(),
         cancelled ? " (用户取消)" : "");
}

// 启动 watcher 线程（接管已有句柄）
void startWatcher(HANDLE hProc) {
    g_watching.store(true);
    // #3115: 命名注册（watcher 在步骤间隙响应 g_cancel；退出屏障有界回收）
    fcc::threads::spawn("updater/watcher", [hProc] { downloadWatcher(hProc); },
                        [] { g_cancel = true; });
}

// 收养在途下载进程（父进程重启/多实例场景）：计划文件 pid 存活且映像
// 路径 = stage 副本 → 状态置 DOWNLOADING + watcher 接管。true=已收养。
bool adoptDownloadIfRunning() {
    Plan p;
    if (!readPlanFile(planPathW(), p) || p.pid == 0) return false;
    HANDLE h = OpenProcess(SYNCHRONIZE | PROCESS_TERMINATE, FALSE, p.pid);
    if (!h) return false;
    // pid 复用防线：校验映像路径确为 stage 副本
    wchar_t img[MAX_PATH * 2] = {};
    DWORD sz = MAX_PATH * 2;
    std::wstring want = stageExeW().wstring();
    if (!QueryFullProcessImageNameW(h, 0, img, &sz) ||
        _wcsicmp(img, want.c_str()) != 0) {
        CloseHandle(h);
        return false;
    }
    DWORD code = 0;
    if (GetExitCodeProcess(h, &code) && code != STILL_ACTIVE) {
        CloseHandle(h);
        return false;
    }
    LOGI("[updater] 收养在途下载进程 pid=%lu ver=%s\n", p.pid, p.ver.c_str());
    {
        std::lock_guard<std::mutex> lk(g_mx);
        g_latest = p.ver;  // 恢复最新版本号显示
        g_lastRi = ReleaseInfo{p.ver, p.sha256, p.url};  // 就绪后安装/重试复用
    }
    setState(St::Downloading);
    startWatcher(h);
    return true;
}

// 恢复就绪状态（重启/多实例/内存态陈旧）：计划文件 + 阶段状态 ready +
// 驻留安装包存在 + 目标版本高于当前 → READY（退出时静默安装）。true=已恢复。
bool restoreReadyIfStaged() {
    Plan p;
    if (!readPlanFile(planPathW(), p)) return false;
    StageState s;
    if (!readStageState(statePathW(), s) || s.phase != "ready") return false;
    if (p.installer.empty()) p.installer = stagedInstallerW(p.ver);
    std::error_code ec;
    if (p.sha256.empty() || !std::filesystem::exists(p.installer, ec)) return false;
    if (compareVersion(p.ver, currentVersion()) <= 0) return false;  // 已装新版=标记丢失的陈旧产物
    {
        std::lock_guard<std::mutex> lk(g_mx);
        g_latest = p.ver;
        g_lastRi = ReleaseInfo{p.ver, p.sha256, p.url};
    }
    setState(St::Ready);
    LOGI("[updater] 恢复就绪状态 v%s（退出程序时静默安装）\n", p.ver.c_str());
    return true;
}


// 拉起独立下载进程（auto 链 / 关于页「下载并安装」共用；#13830）。
// applyWhenReady：true=手动路径，就绪后立即安装并重启；false=auto 链，就绪后
// 等待退出时静默安装。本地失败（复制/写计划/启动）同样计入自动重试。
bool spawnDownload(const ReleaseInfo& ri, bool applyWhenReady) {
    if (busyState()) return false;
    if (adoptDownloadIfRunning()) {  // 已在途（多实例）
        if (applyWhenReady) g_applyWhenReady.store(true);
        return true;
    }
    auto localFail = [&](const char* why) {
        failCheck(why);
        recordUpdateFailure(ri.version);
        return false;
    };

    setState(St::Downloading);
    g_dlGot.store(0);  // 新下载进度清零（#3476）
    g_dlTotal.store(0);
    g_applyWhenReady.store(applyWhenReady);
    settingsSaveNow();  // 配置先落盘（后续任何退出路径均不丢）

    std::error_code ec;
    std::filesystem::path stage = stageExeW();
    std::filesystem::path self = exeDirW() / appname::kMainExeW;   // (#3494) 主程序产物名
    if (!CopyFileW(self.c_str(), stage.c_str(), FALSE))
        return localFail("stage_copy_failed");

    Plan p;
    p.ver = ri.version;
    p.sha256 = ri.sha256;
    p.url = ri.assetUrl;
    // 下载回退：主 URL（GitHub）不可达时走站点缓存直供（CN 友好）
    p.fallbackUrl = std::string(kSiteDlBase) + "fcc-setup-" + ri.version +
                    "-x64.exe";
    p.installDir = installDirW().wstring();
    p.backupDir = (backupRootW() / fcc::utf8ToWide(currentVersion())).wstring();
    p.installer = stagedInstallerW(ri.version);  // 驻留安装包（就绪后退出时安装）
    p.parentPid = GetCurrentProcessId();  // (#3476) 安装 stage 备份前等父进程退出
    p.args = filteredRestartArgs();
    DeleteFileW(statePathW().c_str());  // 清陈旧阶段状态（stage 会重写）
    if (!writePlanFile(planPathW(), p))
        return localFail("plan_write_failed");

    // 分离进程（父进程退出不影响下载，#13830）：
    // CREATE_BREAKAWAY_FROM_JOB 挣脱 Job 对象（杀父连锁）；若 Job 不允许
    // 挣脱则退回普通启动（绝大多数场景无 Job）
    std::wstring cmd = L"\"" + stage.wstring() + L"\" --update-download \"" +
                       planPathW() + L"\"";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    DWORD flags = CREATE_NO_WINDOW | CREATE_BREAKAWAY_FROM_JOB;
    if (!CreateProcessW(nullptr, &cmd[0], nullptr, nullptr, FALSE, flags,
                        nullptr, nullptr, &si, &pi)) {
        flags = CREATE_NO_WINDOW;
        if (!CreateProcessW(nullptr, &cmd[0], nullptr, nullptr, FALSE, flags,
                            nullptr, nullptr, &si, &pi)) {
            DeleteFileW(planPathW().c_str());
            return localFail("stage_start_failed");
        }
    }
    LOGI("[updater] 下载 stage 已启动 pid=%lu ver=%s url=%s\n",
         pi.dwProcessId, ri.version.c_str(), ri.assetUrl.c_str());
    startWatcher(pi.hProcess);
    CloseHandle(pi.hThread);
    return true;
}

// 拉起独立安装进程（分离；本进程退出后静默安装，#3550）。restart=true 为
// 手动「下载并安装 / 重启以更新」路径：安装成功后按原命令行重启新版本，并
// 请求本进程立即优雅退出（tick → fccForceExitNow）。
bool spawnInstallStage(bool restart) {
    if (g_installing.load() || g_watching.load()) return false;
    Plan p;
    if (!readPlanFile(planPathW(), p)) {
        setState(St::Failed, "plan_missing");
        return false;
    }
    if (p.installer.empty()) p.installer = stagedInstallerW(p.ver);
    std::error_code ec;
    if (!std::filesystem::exists(p.installer, ec)) {
        LOGW("[updater] 驻留安装包缺失 %ls — 清理陈旧计划\n", p.installer.c_str());
        setState(St::Failed, "installer_missing");
        cleanupDownloadArtifacts(false);
        return false;
    }
    std::filesystem::path stage = stageInstallExeW();
    std::filesystem::path self = exeDirW() / appname::kMainExeW;
    if (!CopyFileW(self.c_str(), stage.c_str(), FALSE)) {
        setState(St::Failed, "stage_copy_failed");
        return false;
    }
    p.parentPid = GetCurrentProcessId();  // stage 等本进程退出后再备份/安装
    p.pid = 0;
    p.restart = restart;
    p.args = filteredRestartArgs();
    if (!writePlanFile(planPathW(), p)) {
        setState(St::Failed, "plan_write_failed");
        return false;
    }
    DeleteFileW(statePathW().c_str());
    std::wstring cmd = L"\"" + stage.wstring() + L"\" --update-install \"" +
                       planPathW() + L"\"";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    DWORD flags = CREATE_NO_WINDOW | CREATE_BREAKAWAY_FROM_JOB;
    if (!CreateProcessW(nullptr, &cmd[0], nullptr, nullptr, FALSE, flags,
                        nullptr, nullptr, &si, &pi)) {
        flags = CREATE_NO_WINDOW;
        if (!CreateProcessW(nullptr, &cmd[0], nullptr, nullptr, FALSE, flags,
                            nullptr, nullptr, &si, &pi)) {
            setState(St::Failed, "stage_start_failed");
            return false;
        }
    }
    LOGI("[updater] 安装 stage 已启动 pid=%lu ver=%s restart=%d\n",
         pi.dwProcessId, p.ver.c_str(), restart ? 1 : 0);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    g_installing.store(true);
    setState(St::Installing);
    if (restart) g_exitRequested = true;  // tick()（主线程）→ 优雅退出（配置落盘）
    return true;
}

// 到期的自动重试（#3550）：同会话已知 release → 直接重下；跨会话（无 release
// 信息）→ 重新检查（绕过 24h 节流：这是更新链重试，不是常规检查）。
void runRetry() {
    if (!autoEnabled()) return;
    ReleaseInfo ri;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        ri = g_lastRi;
    }
    if (ri.version.empty() || ri.sha256.empty() || ri.assetUrl.empty() ||
        compareVersion(ri.version, currentVersion()) <= 0) {
        runCheck(false);
        return;
    }
    if (autoBlockedFor(ri.version)) return;
    LOGI("[updater] 自动重试更新 v%s\n", ri.version.c_str());
    if (mockEnabled()) {
        autoFlowMock(ri);
        return;
    }
    spawnDownload(ri, false);
}

#endif // UPDATER_CORE_ONLY

// auto/mock 链（测试注入与 FCC_UPD_MOCK=1：同步落盘到 READY，无进程副作用）
bool autoFlowMock(const ReleaseInfo& ri) {
    setState(St::Downloading);
    std::wstring dest = tempDirW() + L"\\fcc_update_" + fcc::utf8ToWide(ri.version) +
                         L".exe";
    if (!writeMockPayload(dest)) return failCheck("download_failed");

    setState(St::Verifying);
    std::string hex;
    if (!sha256FileW(dest, hex) || hex != ri.sha256) {
        DeleteFileW(dest.c_str());  // 校验失败/缺失 → 删除 → FAILED 不安装
        return failCheck("sha_mismatch");
    }
    setState(St::Ready);
    LOGI("[updater] 测试/mock 形态：停在 READY（无安装副作用）\n");
    return true;
}

// 检查链（#13830 风主令）：GitHub IP 直连×N → GitHub 域名 → fcc.zyfun.com。
// 任一候选拿到可解析的 release 即成功（403 限速/网络失败自动试下一家）。
bool fetchReleaseInfo(ReleaseInfo& ri) {
    // ① GitHub API IP 直连：绕 DNS 污染；Host 头保持域名（GitHub 按其路由），
    //    证书仅忽略 CN 不匹配（链校验保持完整）
    const net::HttpHeaders ghAccept{{"Accept", "application/vnd.github+json"}};
    for (const char* ip : kApiIps) {
        net::HttpHeaders h = ghAccept;
        h.emplace_back("Host", kApiHost);
        net::HttpResult r = net::get(kApiUrl, h, kCheckIpTimeoutMs, nullptr,
                                     false, {}, ip);
        if (r.ok() && parseReleaseJson(r.body, ri)) return true;
    }
    // ② GitHub 域名常规（DNS 正常时最稳）
    {
        net::HttpResult r = net::get(kApiUrl, ghAccept, kCheckTimeoutMs);
        if (r.ok() && parseReleaseJson(r.body, ri)) return true;
    }
    // ③ fcc.zyfun.com 回退（GitHub 确认不可达：污染/阻断/API 限速）
    {
        net::HttpResult r = net::get(kSiteUpdateUrl, {}, kCheckTimeoutMs);
        if (r.ok() && parseSiteUpdateJson(r.body, ri)) return true;
    }
    return false;
}

// 一次完整检查（worker / 手动 / 测试共用）。返回 false=FAILED。
// 发起即记录 last_check（无论成败）：一天最多自动检查一次，链接等失败不
// 重试（#12500）——worker 24h 节流据此判定，失败后当天不再自动发起。
bool runCheck(bool manual) {
    if (busyState()) return false;
#ifndef UPDATER_CORE_ONLY
    const St prevState = snap().state;  // READY 态下再检查：同版本驻留包不重下
#endif
    setState(St::Checking);
    persistLastCheck(nowFt());

    ReleaseInfo ri;
    bool ok = false;
#ifdef UPDATER_TESTS
    if (g_testHttp) {
        const char* b = g_testHttp(kApiUrl);
        if (b) ok = parseReleaseJson(b, ri);
    } else
#endif
        if (mockEnabled()) ok = parseReleaseJson(mockReleaseJson(), ri);
        else ok = fetchReleaseInfo(ri);
    if (!ok) return failCheck("network");

    {
        std::lock_guard<std::mutex> lk(g_mx);
        g_latest = ri.version;
        g_lastRi = ri;  // startDownload()（关于页按钮）复用
    }
#ifndef UPDATER_CORE_ONLY
    if (!mockEnabled()) writePayUpdSz(L"latest", ri.version);  // §5.1 提醒数据
#endif

    if (compareVersion(ri.version, currentVersion()) <= 0) {
        setState(St::UpToDate);
        return true;
    }
#ifndef UPDATER_CORE_ONLY
    // 同版本安装包已驻留（等待退出时静默安装）→ 不重复下载，保持 READY
    if (prevState == St::Ready && restoreReadyIfStaged() &&
        snap().latest == ri.version) {
        LOGI("[updater] v%s 安装包已就绪 — 跳过重复下载\n", ri.version.c_str());
        return true;
    }
#endif

    setState(St::Available);
    // remind：Toast（每版本每会话一次；worker 只置邮箱，主线程 tick 发出）
    if (remindEnabled()) {
        std::lock_guard<std::mutex> lk(g_mx);
        if (g_notifiedVer != ri.version) {
            g_notifiedVer = ri.version;
#ifndef UPDATER_CORE_ONLY
            queueToast("update.new_version_toast", ri.version);
#endif
        }
    }
    if (autoEnabled()) {
#ifndef UPDATER_CORE_ONLY
        if (autoBlockedFor(ri.version)) {  // 重试耗尽：该版本不再自动下载（关于页可手动）
            LOGW("[updater] v%s 自动重试已耗尽 — 跳过自动下载\n", ri.version.c_str());
            return true;
        }
#endif
#ifdef UPDATER_TESTS
        if (g_testHttp) return autoFlowMock(ri);  // 注入形态：同步链到 READY
        else
#endif
            if (mockEnabled()) return autoFlowMock(ri);  // mock 形态：同上
#ifndef UPDATER_CORE_ONLY
        return spawnDownload(ri, false);  // 真实形态：独立进程下载，就绪后退出时静默安装（#3550）
#else
        return true;
#endif
    }
    return true;
}

#ifndef UPDATER_CORE_ONLY

// ============================================================================
// 更新功能开关 + Env 注册（debug-server 可观测；只读）
// ============================================================================

// 仅安装版检查更新（风主令#10362）：安装程序版（exe 尾部 payload）或已安装
// 布局（exe 目录有 uninstall.exe / uninstall_manifest.txt，判定同
// self_installer makeInstaller）。非安装版（开发树等）不联网、不提醒。
bool updateEnabled() {
    if (selfinst::isInstallerMode()) return true;
    std::error_code ec;
    const auto exeDir = exeDirW();
    if (exeDir.empty()) return false;
    return std::filesystem::exists(exeDir / L"uninstall.exe", ec) ||
           std::filesystem::exists(exeDir / L"uninstall_manifest.txt", ec);
}

void registerUpdaterEnv() {
    Env::instance().registerString(
        "update.latest", [] { return snap().latest; }, nullptr,
        "最新版本号(空=未检查)");
    Env::instance().registerString(
        "update.state", [] { return std::string(stName(snap().state)); }, nullptr,
        "更新状态机 IDLE/CHECKING/AVAILABLE/UP_TO_DATE/DOWNLOADING/VERIFYING/READY/INSTALLING/FAILED");
    // (#3476) 下载进度外发（watcher→UI 同源原子；debug-server 可观测）
    Env::instance().registerString(
        "update.dlProgress", [] {
            uint64_t t = g_dlTotal.load(), g = g_dlGot.load();
            char buf[64];
            snprintf(buf, sizeof(buf), "%llu/%llu",
                     (unsigned long long)g, (unsigned long long)t);
            return std::string(buf);
        }, nullptr, "下载进度 got/total 字节（UI 进度条同源）");
    Env::instance().registerBool(
        "update.enabled", [] { return updateEnabled(); }, nullptr,
        "仅安装版(安装程序版/已安装布局)检查更新");
    Env::instance().registerBool(
        "update.remindEnabled", [] { return g_config.updateRemindEnabled; },
        nullptr, "有新版本时提醒(remind)");
    Env::instance().registerBool(
        "update.autoEnabled", [] { return g_config.updateAutoEnabled; }, nullptr,
        "自动更新(后台静默下载, 退出时安装; auto)");
    // (#3550) 自动重试记账镜像："<ver> <count> <nextFt>"（空=无重试链）
    Env::instance().registerString(
        "update.autoRetries", [] {
            std::lock_guard<std::mutex> lk(g_retryMx);
            return formatRetryRec(g_retry);
        }, nullptr, "自动重试记录: 目标版本/已失败次数/下次重试FILETIME(空=无)");
}

void workerLoop() {
    LOGI("[updater] worker 启动(事件驱动: 用户打开文件/手动按钮触发 + 更新失败定时重试, "
         "无定时首检) lastCheckFt=%lld\n",
         (long long)g_config.updateLastCheckFt);
    for (;;) {
        {
            std::unique_lock<std::mutex> lk(g_cvMx);
            auto pred = [] {
                return g_cancel.load() || g_wake.load() || g_fileOpen.load() ||
                       g_retryChanged.load();
            };
            int64_t retryFt = g_retryAtFt.load();
            int64_t now = nowFt();
            if (retryFt > 0 && now < retryFt) {
                // 有重试计划：睡到到期时刻（FILETIME 100ns → ms）
                auto deadline = std::chrono::system_clock::now() +
                                std::chrono::milliseconds((retryFt - now) / 10000);
                g_cv.wait_until(lk, deadline, pred);
            } else {
                g_cv.wait(lk, pred);
            }
        }
        if (g_cancel.load()) return;
        g_retryChanged.store(false);
        if (g_wake.exchange(false)) {
            runCheck(true);   // 手动(关于页按钮): 用户显式行为, 绕过 24h 节流
            // (#13745 风主令) 站点汇总/愿望数据为独立流程（启动拉取+愿望区块显示拉取），
            // 不再挂在版本检查事件上——两个流程互不依赖、各自跑通。
            continue;
        }
        // 用户打开文件 → 异步检查；距上次检查(含失败)<24h 跳过：
        // 一天最多自动检查一次, 检查失败不重试(#12500)
        if (g_fileOpen.exchange(false)) {
            if (!shouldSkipCheck(g_lastCheckFt.load(), nowFt())) {
                runCheck(false);
            }
            continue;
        }
        // 到期的自动重试（#3550）：更新链失败的重试，绕过 24h 检查节流；
        // 忙碌（检查/下载/安装进行中）则顺延 1 分钟
        int64_t retryFt = g_retryAtFt.load();
        if (retryFt > 0 && nowFt() >= retryFt) {
            if (busyState()) {
                g_retryAtFt.store(nowFt() + 60LL * 10000000LL);
                continue;
            }
            g_retryAtFt.store(0);
            runRetry();
        }
    }
}

// 一次性清理 %TEMP% 残留更新产物（stage 自删不了自己；由下次启动的新实例收尾；
// 有在途下载（已收养 watcher）/安装 stage 已拉起时跳过 —— 不误删进行中的计划/
// 状态/产物；READY 态驻留安装包与计划/状态文件保留，供退出时安装 stage 消费）
void cleanupTempArtifacts() {
    if (g_watching.load() || g_installing.load()) return;
    std::filesystem::path tmp(tempDirW());
    DeleteFileW((tmp / L"fcc_upd_stage.exe").c_str());
    DeleteFileW((tmp / L"fcc_upd_install.exe").c_str());
    deleteTempPattern(tmp, L"fcc_update_*.part");
    if (snap().state == St::Ready) return;  // 驻留安装包/计划/状态保留
    DeleteFileW(planPathW().c_str());
    DeleteFileW(statePathW().c_str());
    deleteTempPattern(tmp, L"fcc_update_*.exe");
}

#endif // UPDATER_CORE_ONLY

} // anonymous namespace

// ============================================================================
// 纯解析函数（namespace upd 作用域：updater.h 测试钩子可直连；语义与
// 内部使用完全同源，无第二实现）
// ============================================================================

// semver（major.minor.build 逐段数值比较；容忍 v 前缀；解析失败=不更新）
bool parseVersion(const std::string& s, int out[3]) {
    out[0] = out[1] = out[2] = 0;
    size_t i = 0;
    if (i < s.size() && (s[i] == 'v' || s[i] == 'V')) i++;
    int seg = 0;
    while (seg < 3 && i < s.size()) {
        if (!isdigit((unsigned char)s[i])) return false;
        long v = 0;
        while (i < s.size() && isdigit((unsigned char)s[i])) {
            v = v * 10 + (s[i] - '0');
            if (v > 1000000) return false;   // 防溢出/垃圾
            i++;
        }
        out[seg++] = (int)v;
        if (seg < 3) {
            if (i >= s.size()) break;         // 短版本（"1.2"）补 0
            if (s[i] != '.') return false;    // 非法字符
            i++;
            if (i >= s.size()) return false;  // 尾随点
        }
    }
    if (i < s.size()) return false;  // 多余第四段 = 格式异常
    return seg > 0;
}

int compareVersion(const std::string& a, const std::string& b) {
    int va[3], vb[3];
    if (!parseVersion(a, va) || !parseVersion(b, vb)) return 0;  // 解析失败=视为相等（不更新）
    for (int i = 0; i < 3; i++) {
        if (va[i] < vb[i]) return -1;
        if (va[i] > vb[i]) return 1;
    }
    return 0;
}

// release body 的 `sha256: <64hex>` 解析（大小写不敏感；首处命中；容忍杂文本；
// 分隔符容忍空白与 '-'，冒号可省（手写 release notes 的 sha256 - <hex> 形式））
bool extractSha256(const std::string& body, std::string& outHex) {
    size_t pos = 0;
    while ((pos = body.find("sha256", pos)) != std::string::npos) {
        size_t p = pos + 6;
        while (p < body.size() && (body[p] == '-' || body[p] == ' ' || body[p] == '\t')) p++;
        if (p < body.size() && body[p] == ':') p++;   // 冒号可省
        while (p < body.size() && (body[p] == ' ' || body[p] == '\t')) p++;
        if (p + 64 <= body.size()) {
            bool allHex = true;
            char hex[65];
            for (int i = 0; i < 64; i++) {
                char c = body[p + i];
                if (!isxdigit((unsigned char)c)) { allHex = false; break; }
                hex[i] = (char)tolower((unsigned char)c);
            }
            if (allHex) {
                hex[64] = 0;
                outHex = hex;
                return true;
            }
        }
        pos += 6;
    }
    return false;
}

// releases/latest JSON 解析（tag_name + asset 匹配 fcc-setup-<ver>-x64.exe；
// sha256 优先取 asset.digest「sha256:<hex>」(GitHub 官方提供)，无 digest 的
// 老 release 回退 body 文本「sha256: <hex>」——body 无 sha256 时 GitHub 链
// 曾整体解析失败落站点回退，致 assetUrl==fallbackUrl 下载仅单次尝试 #3476）
bool parseReleaseJson(const std::string& json, ReleaseInfo& out) {
    try {
        nlohmann::json j = nlohmann::json::parse(json);
        if (!j.is_object() || !j.contains("tag_name") || !j["tag_name"].is_string())
            return false;
        std::string tag = j["tag_name"].get<std::string>();
        if (!tag.empty() && (tag[0] == 'v' || tag[0] == 'V')) tag = tag.substr(1);
        int v[3];
        if (!parseVersion(tag, v)) return false;
        out.version = tag;
        std::string want = std::string("fcc-setup-") + tag + "-x64.exe";
        if (!j.contains("assets") || !j["assets"].is_array()) return false;
        for (const auto& a : j["assets"]) {
            if (!a.contains("name") || !a["name"].is_string()) continue;
            if (a["name"].get<std::string>() != want) continue;
            if (!a.contains("browser_download_url") ||
                !a["browser_download_url"].is_string())
                continue;
            out.assetUrl = a["browser_download_url"].get<std::string>();
            // ① asset.digest（GitHub 计算，格式 sha256:<64hex>）
            if (a.contains("digest") && a["digest"].is_string()) {
                std::string d = a["digest"].get<std::string>();
                if (d.size() == 71 && d.rfind("sha256:", 0) == 0) {
                    bool allHex = true;
                    for (size_t i = 7; i < d.size(); i++)
                        if (!isxdigit((unsigned char)d[i])) { allHex = false; break; }
                    if (allHex) {
                        out.sha256 = d.substr(7);
                        for (auto& c : out.sha256)
                            c = (char)tolower((unsigned char)c);
                        return true;
                    }
                }
            }
            // ② body 文本回退（老 release 无 digest）
            if (j.contains("body") && j["body"].is_string() &&
                extractSha256(j["body"].get<std::string>(), out.sha256))
                return true;
            return false;  // 匹配 asset 但无任何 sha256 来源 → 解析失败
        }
        return false;
    } catch (...) {
        return false;
    }
}

// fcc.zyfun.com /api/v1/update JSON 解析（GitHub 不可达回退源，#13830）：
// {"tag":"1.2.14","asset":"fcc-setup-1.2.14-x64.exe",
//  "url":"https://fcc.zyfun.com/dl/fcc-setup-1.2.14-x64.exe","sha256":"<hex>"}
// tag/url/sha256 三字段齐备且合法才算成功（服务端就绪时 url=站点 /dl/ 且
// sha256=缓存文件实测值；未就绪时 GitHub 直链 + body sha —— 客户端不区分）。
bool parseSiteUpdateJson(const std::string& json, ReleaseInfo& out) {
    try {
        nlohmann::json j = nlohmann::json::parse(json);
        if (!j.is_object() || !j.contains("tag") || !j["tag"].is_string())
            return false;
        std::string tag = j["tag"].get<std::string>();
        if (!tag.empty() && (tag[0] == 'v' || tag[0] == 'V')) tag = tag.substr(1);
        int v[3];
        if (!parseVersion(tag, v)) return false;
        if (!j.contains("url") || !j["url"].is_string()) return false;
        std::string url = j["url"].get<std::string>();
        if (url.rfind("https://", 0) != 0) return false;  // 仅 https
        if (!j.contains("sha256") || !j["sha256"].is_string()) return false;
        std::string sha = j["sha256"].get<std::string>();
        if (sha.size() != 64) return false;
        for (auto& c : sha) {
            if (!isxdigit((unsigned char)c)) return false;
            c = (char)tolower((unsigned char)c);
        }
        out.version = tag;
        out.assetUrl = url;
        out.sha256 = sha;
        return true;
    } catch (...) {
        return false;
    }
}

// 距上次检查（含失败）<24h → 跳过（last_check 持久化节流；重启续期场景）。
// 一天最多自动检查一次；链接等失败同样记录时刻 → 当天不重试（#12500）
bool shouldSkipCheck(long long lastCheckFt, long long nowFt) {
    constexpr int64_t k24hFt = 86400LL * 10000000LL;
    if (lastCheckFt <= 0) return false;
    return (nowFt - lastCheckFt) < k24hFt;
}

// ---- 自动重试纯逻辑（#3550）----

// 第 n 次失败后的重试延迟：1/5/15/30/60 分钟；超出重试上限 → 0（不再重试）
uint32_t retryDelayMsFor(int failureCount) {
    static const uint32_t kMin[5] = {1, 5, 15, 30, 60};
    if (failureCount < 1 || failureCount > kMaxAutoRetries) return 0;
    return kMin[failureCount - 1] * 60u * 1000u;
}

bool retriesExhausted(int failureCount) {
    return failureCount > kMaxAutoRetries;
}

bool parseRetryRec(const std::string& s, RetryRec& out) {
    out = RetryRec{};
    int count = 0;
    long long nextFt = 0;
    char ver[128] = {};
    if (sscanf(s.c_str(), "%127s %d %lld", ver, &count, &nextFt) != 3) return false;
    if (count < 1 || nextFt < 0) return false;
    int v[3];
    if (!parseVersion(ver, v)) return false;
    out.ver = ver;
    out.count = count;
    out.nextFt = nextFt;
    return true;
}

std::string formatRetryRec(const RetryRec& r) {
    if (r.ver.empty() || r.count < 1) return std::string();
    char buf[192];
    snprintf(buf, sizeof(buf), "%s %d %lld", r.ver.c_str(), r.count,
             (long long)r.nextFt);
    return buf;
}

// 安装结果标记 "ok <ver>"（安装 stage 成功写入；下次启动 Toast 用）
bool parseOkResult(const std::string& result, std::string& ver) {
    if (result.rfind("ok ", 0) != 0) return false;
    ver = result.substr(3);
    int v[3];
    if (!parseVersion(ver, v)) {
        ver.clear();
        return false;
    }
    return true;
}

// 安装结果标记 "rollback <reason...> [<ver>]"：尾注为合法版本号时提取 ver，
// 否则 ver 为空（旧格式 "rollback installer_exit_1" 亦视为回滚）
bool parseRollbackVer(const std::string& result, std::string& ver) {
    ver.clear();
    if (result.rfind("rollback", 0) != 0) return false;
    size_t sp = result.find_last_of(' ');
    if (sp == std::string::npos) return true;
    std::string tail = result.substr(sp + 1);
    int v[3];
    if (parseVersion(tail, v)) ver = tail;
    return true;
}


// ============================================================================
// 公共 API
// ============================================================================
void init(bool uiProcess) {
#ifndef UPDATER_CORE_ONLY
    static bool s_done = false;
    if (s_done) return;
    s_done = true;
    g_uiProcess.store(uiProcess);

    // 自动重试记账镜像（注册表 pay_upd\retry，跨会话续期）
    {
        RetryRec r;
        if (parseRetryRec(readPayUpdSz(L"retry"), r)) {
            std::lock_guard<std::mutex> lk(g_retryMx);
            g_retry = r;
        }
    }

    // 上次安装结果标记（安装 stage 写入）— 仅 UI 主进程消费（Toast 在主进程
    // 发出；壁纸等后台进程不吞标记）：
    //   "ok <ver>"      → Toast 一次「已更新到风吹吹 xx。」+ 重试计数清零
    //   "rollback ..."  → Toast 一次回滚提示 + 计入重试（下次到期重试）
    if (uiProcess) {
        std::string result = readPayUpdSz(L"result");
        if (!result.empty()) {
            std::string ver;
            if (parseOkResult(result, ver)) {
                queueToast("update.updated_toast", ver);
                LOGI("[updater] 上次自动更新成功: %s\n", ver.c_str());
                clearRetry("update ok");
            } else if (parseRollbackVer(result, ver)) {
                queueToast("update.rollback_done", std::string());
                LOGW("[updater] 上次自动更新失败已回滚: %s\n", result.c_str());
                if (!ver.empty()) recordUpdateFailure(ver);
            } else {
                LOGW("[updater] 未知安装结果标记（忽略）: %s\n", result.c_str());
            }
            deletePayUpdValue(L"result");
        }
    }

    registerUpdaterEnv();
    g_lastCheckFt.store(g_config.updateLastCheckFt);
    g_inited = true;
    if (!updateEnabled()) {
        // 非安装版：不启动 worker（不联网检查、不提醒、不自动安装）
        LOGI("[updater] 非安装版 — 不检查更新(worker 未启动)\n");
        return;
    }
    // 异步收养在途下载进程（父进程退出后下载仍在跑的场景，#13830）：
    // 计划文件 pid 存活 → DOWNLOADING 状态 + watcher 监视；否则若上次会话
    // 已下载就绪 → 恢复 READY（本次退出时静默安装）
    if (adoptDownloadIfRunning())
        LOGI("[updater] 检测到在途下载进程 — 已接管监视\n");
    else
        restoreReadyIfStaged();
    // 跨会话重试计划续期：未到期按原时刻；已到期 → 启动宽限后再发
    {
        std::lock_guard<std::mutex> lk(g_retryMx);
        if (g_retry.count > 0 && !retriesExhausted(g_retry.count)) {
            int64_t now = nowFt();
            g_retryAtFt.store(g_retry.nextFt > now ? g_retry.nextFt
                                                   : now + kRetryStartupGraceFt);
        }
    }
    // #3115: 命名注册（wake=requestCancel+notify → worker 的 g_cv 等待立即返回并退出）
    fcc::threads::spawn("updater/worker", workerLoop,
                        [] { g_cancel = true; g_cv.notify_all(); });
#endif
}

void tick() {
#ifndef UPDATER_CORE_ONLY
    // 1) 待发 Toast（worker 只投递，主线程发）
    {
        std::string key, arg;
        {
            std::lock_guard<std::mutex> lk(g_toastMx);
            if (!g_toastPending) key.clear();
            else { key = g_toastKey; arg = g_toastArg; g_toastPending = false; }
        }
        if (!key.empty()) {
            char buf[160];
            snprintf(buf, sizeof(buf), _(key.c_str()), arg.c_str());
            // (#2893) arg动态(版本号等) → 稳定身份键=i18n key(英文语义键
            // 跨语言稳定; known面板显示词条翻译文本)
            g_viewer.showToast(buf, g_config.toastDuration, kToastColDefault,
                               key.c_str());
        }
    }
    // 2) 一次性 %TEMP% 清理（启动 15s 后，等 stage 完全退出）
    static ULONGLONG s_boot = GetTickCount64();
    static double s_cleanAt = (double)(s_boot + 15000);
    double nowMs = (double)GetTickCount64();
    if (s_cleanAt > 0.0 && nowMs >= s_cleanAt) {
        s_cleanAt = -1.0;  // 只执行一次
        cleanupTempArtifacts();
    }
    // 3) INSTALLING 完成（stage 已拉起）→ 优雅退出本进程
    if (g_exitRequested.load())
        fccForceExitNow(0);
#endif
}

// 用户打开文件（#12500：主进程 main 启动文件加载后调用；后台进程
// --gen-thumb/--desktop-wallpaper 等永不调用）→ worker 线程异步检查，
// 距上次检查（含失败）<24h 静默跳过：一天最多自动检查一次，失败不重试。
void notifyUserFileOpen() {
#ifndef UPDATER_CORE_ONLY
    if (!updateEnabled()) return;
    if (!g_inited.load()) return;  // init 之前不会发生(调用点在其后), 防御
    {
        std::lock_guard<std::mutex> lk(g_cvMx);  // 锁内置位防丢失唤醒
        g_fileOpen = true;
    }
    g_cv.notify_all();
#endif
}

void checkNow() {
#ifndef UPDATER_CORE_ONLY
    if (!updateEnabled()) return;  // 非安装版不检查更新（风主令#10362）
    if (busyState()) return;
    if (!g_inited.load()) {
        // init 之前的手动检查（理论上 UI 未开不会发生，兜底一次性执行）
        fcc::threads::spawn("updater/check", [] { runCheck(true); },
                            [] { g_cancel = true; });   // #3115: 命名注册，退出屏障有界回收
        return;
    }
    {
        std::lock_guard<std::mutex> lk(g_cvMx);  // 锁内置位防丢失唤醒
        g_wake = true;
    }
    g_cv.notify_all();
#endif
}

void startDownload(bool applyWhenReady) {
#ifndef UPDATER_CORE_ONLY
    if (!updateEnabled()) return;
    if (g_watching.load()) return;               // 已在途
    ReleaseInfo ri;
    {
        std::lock_guard<std::mutex> lk(g_mx);    // 复用最近一次检查结果
        if (g_state != St::Available || g_latest.empty()) return;
        ri = g_lastRi;
    }
    if (ri.version.empty() || ri.sha256.empty() || ri.assetUrl.empty()) return;
    spawnDownload(ri, applyWhenReady);
#endif
}

void cancelDownload() {
#ifndef UPDATER_CORE_ONLY
    // 仅置位；watcher 线程执行杀进程+清理（安装阶段自动忽略）
    if (g_watching.load()) g_dlCancel.store(true);
#endif
}

void installNow() {
#ifndef UPDATER_CORE_ONLY
    if (!updateEnabled() || g_watching.load() || g_installing.load()) return;
    if (mockEnabled()) return;  // mock 形态无真实安装包
    if (snap().state != St::Ready && !restoreReadyIfStaged()) return;
    spawnInstallStage(true);  // 立即安装并重启（用户显式行为）
#endif
}

void onAppExit() {
#ifndef UPDATER_CORE_ONLY
    // 仅 UI 主进程在退出时触发安装：安装 stage 等本进程退出后静默安装，
    // 不重启（下次启动 Toast「已更新到风吹吹 xx。」）。多实例/内存态陈旧时
    // 以计划文件为准恢复就绪态。
    if (!g_uiProcess.load() || !g_inited.load()) return;
    if (!updateEnabled()) return;  // 非安装版（开发树等）绝不安装；计划文件在共享 %TEMP%
    if (mockEnabled()) return;  // mock 形态驻留包非真实安装器
    if (g_watching.load() || g_installing.load()) return;
    if (snap().state != St::Ready && !restoreReadyIfStaged()) return;
    spawnInstallStage(false);
#endif
}

// 阻塞 wait 下必须显式唤醒退出（worker 无 1s 超时兜底了）。
// 注意：只停 worker 线程 —— 绝不杀独立下载 stage 进程（父进程退出不
// 影响下载，#13830）；stage 由自己的流程或用户取消按钮终止。
void requestCancel() {
    g_cancel = true;
    {
        std::lock_guard<std::mutex> lk(g_cvMx);
        g_cv.notify_all();
    }
}

// ---- 独立 stage 入口（main() 极早期拦截；#3550 双模式）----
// --update-download <plan>：下载（主 URL 失败→站点回退）→ SHA-256 校验 →
// 阶段状态 ready 后退出（安装包驻留 %TEMP%）；进度经状态文件外发（父进程
// watcher 监视停滞 10 分钟自动取消，#13831）。
// --update-install <plan>：进程退出时拉起 —— 等父进程退出/其他实例退出 →
// 复核 SHA → 备份 → /S 静默安装（安装器 killOldInDir 处理进程占用锁定）→
// 版本校验 → 写结果标记（成功不重启；手动路径 restart=1 时重启新版本）。
void stageWriteProgress(const std::wstring& statePath, uint64_t got,
                        uint64_t total) {
    static std::atomic<uint64_t> s_lastMs{0};
    static std::atomic<uint64_t> s_lastGot{0};
    uint64_t now = GetTickCount64();
    uint64_t lastGot = s_lastGot.load();
    // 节流：≥1s 或 ≥512KB 才落盘一次（安装包百 MB 级，避免每块都写盘）
    if (now - s_lastMs.load() < 1000 && got - lastGot < 512 * 1024) return;
    s_lastMs.store(now);
    s_lastGot.store(got);
    writeStageState(statePath, StageState{"download", got, total});
}

// 安装已就绪的驻留安装包（--update-install；本进程退出时拉起的分离 stage）。
// 返回：0=成功（计划 restart=1 时已拉起新版本）；1=失败（已回滚+写标记）；
// 2=安装目录内其他主程序实例仍在运行 → 推迟到下次退出（产物原样保留）。
static int installStagedUpdate(const std::filesystem::path& planPath,
                               const std::wstring& statePath, const Plan& p,
                               const std::filesystem::path& dest);

int runUpdateStage(const std::string& planPathUtf8, bool installOnly) {
    std::filesystem::path planPath = fcc::utf8ToPath(planPathUtf8);
    const std::wstring statePath = statePathW();
    Plan p;
    if (!readPlanFile(planPath.wstring(), p)) {
        UPD_LOG("[updater] stage: 计划文件读取失败\n");
        return 1;
    }
    if (p.installer.empty()) p.installer = stagedInstallerW(p.ver);
    // ① 驻留安装包路径（计划文件给定；下载 stage 写入 / 安装 stage 读取）
    std::filesystem::path dest(p.installer);
    if (installOnly) return installStagedUpdate(planPath, statePath, p, dest);

    // 自写 pid（父进程重启后凭计划文件收养本进程）
    p.pid = GetCurrentProcessId();
    writePlanFile(planPath.wstring(), p);
    UPD_LOG("[updater] stage: 开始下载 %s\n  url=%s\n  fallback=%s\n",
            p.ver.c_str(), p.url.c_str(), p.fallbackUrl.c_str());
    writeStageState(statePath, StageState{"download", 0, 0});

    // (#3476) 主URL停滞看门狗：代理出口慢/不稳时主URL爬行或停滞，60s接收
    // 超时太迟 → 25s无进展即取消主URL转回退（站点缓存直供快）。仅有回退时启用。
    const bool hasFallback = !p.fallbackUrl.empty() && p.fallbackUrl != p.url;
    std::atomic<bool> mainCancel{false}, mainDone{false};
    std::atomic<uint64_t> lastGot{0};
    std::atomic<ULONGLONG> lastTick{GetTickCount64()};
    auto prog = [&](uint64_t gotBytes, uint64_t total) {
        stageWriteProgress(statePath, gotBytes, total);
        lastGot.store(gotBytes);
        lastTick.store(GetTickCount64());
    };
    std::thread wd;
    if (hasFallback)
        wd = std::thread([&] {
            while (!mainDone.load(std::memory_order_relaxed)) {
                Sleep(1000);
                if (GetTickCount64() - lastTick.load() > 25000) {
                    LOGW("[updater] stage: 主URL停滞25s(got=%llu) — 取消转回退\n",
                         (unsigned long long)lastGot.load());
                    mainCancel.store(true);
                    break;
                }
            }
        });
    bool got = net::downloadToFile(p.url, dest.wstring(), kDownloadTimeoutMs,
                                   prog, hasFallback ? &mainCancel : nullptr);
    mainDone.store(true);
    if (wd.joinable()) wd.join();
    if (!got && hasFallback) {
        UPD_LOG("[updater] stage: 主 URL 失败 — 转站点回退下载\n");
        LOGW("[updater] stage: 主 URL 下载失败 — 转回退 %s\n",
             p.fallbackUrl.c_str());
        got = net::downloadToFile(p.fallbackUrl, dest.wstring(),
                                  kDownloadTimeoutMs, prog);
    }
    if (!got) {
        UPD_LOG("[updater] stage: 下载失败\n");
        LOGW("[updater] stage: 下载失败 main=%s fallback=%s\n",
             p.url.c_str(), p.fallbackUrl.c_str());
        writeStageState(statePath, StageState{"fail", 0, 0});
        DeleteFileW(dest.c_str());
        DeleteFileW((dest.wstring() + L".part").c_str());
        return 1;
    }

    // ② SHA-256 校验（失败 → 删产物 → 状态 fail；父进程显示「下载失败」）
    writeStageState(statePath, StageState{"verify", 0, 0});
    std::string hex;
    if (!sha256FileW(dest.wstring(), hex) || hex != p.sha256) {
        UPD_LOG("[updater] stage: SHA-256 校验失败\n");
        LOGW("[updater] stage: SHA-256 校验失败 want=%s got=%s\n",
             p.sha256.c_str(), hex.c_str());
        writeStageState(statePath, StageState{"fail", 0, 0});
        DeleteFileW(dest.c_str());
        return 1;
    }

    // ③ 就绪：安装包驻留 %TEMP%，由本进程退出时拉起的安装 stage 静默安装（#3550）
    writeStageState(statePath, StageState{"ready", 0, 0});
    UPD_LOG("[updater] stage: 安装包已就绪 %s（退出程序时静默安装）\n", p.ver.c_str());
    return 0;
}

static int installStagedUpdate(const std::filesystem::path& planPath,
                               const std::wstring& statePath, const Plan& p,
                               const std::filesystem::path& dest) {
    writeStageState(statePath, StageState{"install", 0, 0});
    UPD_LOG("[updater] stage: 开始静默安装 %s\n", p.ver.c_str());

    // ① 等父进程退出再备份：备份=installDir 全量复制，父进程存活时持有
    // exe映像/fpk/配置句柄，等待退出消除共享冲突；有界15s（本进程在退出
    // 路径拉起 stage，通常<2s）；OpenProcess失败=父已亡直接进行。
    if (p.parentPid) {
        HANDLE hp = OpenProcess(SYNCHRONIZE, FALSE, p.parentPid);
        if (hp) {
            DWORD wr = WaitForSingleObject(hp, kParentExitWaitMs);
            CloseHandle(hp);
            LOGI("[updater] stage: 等待父进程退出 %s\n",
                 wr == WAIT_OBJECT_0 ? "完成" : "超时15s(继续)");
        }
    }

    // ② 安装目录内其他主程序实例（--allow-multi 多开/代理实例）仍在运行 →
    // 不安装（安装器 killOldInDir 会杀掉它们，静默更新不得打断其他会话），
    // 驻留产物原样保留，推迟到最后一个实例退出。有界等待 30s。
    {
        ULONGLONG t0 = GetTickCount64();
        while (otherMainInstancesRunning(p.installDir)) {
            if (GetTickCount64() - t0 > kOtherInstanceWaitMs) {
                LOGW("[updater] stage: 安装目录内仍有主程序实例运行 — 推迟到下次退出\n");
                writeStageState(statePath, StageState{"ready", 0, 0});
                return 2;
            }
            Sleep(1000);
        }
    }

    // ③ 复核驻留安装包 SHA-256（%TEMP% 可能被系统清理/损坏 → 放弃并清理；
    // 不写结果标记：下次常规检查重新下载）
    {
        std::string hex;
        if (!sha256FileW(dest.wstring(), hex) || hex != p.sha256) {
            LOGW("[updater] stage: 驻留安装包缺失/校验失败 — 放弃安装\n");
            writeStageState(statePath, StageState{"fail", 0, 0});
            DeleteFileW(dest.c_str());
            DeleteFileW(planPath.wstring().c_str());
            DeleteFileW(statePath.c_str());
            return 1;
        }
    }
#ifndef UPDATER_TESTS
    // (#3476) 旧备份根迁移清理：backupRoot 由 FanSeeSee\backup 迁至
    // %LOCALAPPDATA%\fcc\backup（原根在 installDir 内部致自我嵌套）。旧根为
    // 孤儿垃圾（被取代版本快照），若随 installDir 复制进每个新备份会递归膨胀。
    {
        std::filesystem::path legacy = defaultInstallDirW() / L"backup";
        if (legacy != backupRootW()) {
            std::error_code ec2;
            if (std::filesystem::exists(legacy, ec2)) {
                uint64_t n = std::filesystem::remove_all(legacy, ec2);
                LOGI("[updater] stage: 旧备份根清理 %ls (%llu项) %s\n",
                     legacy.c_str(), (unsigned long long)n,
                     ec2 ? ec2.message().c_str() : "ok");
            }
        }
    }
#endif
    // ④ 备份配置 + 程序文件（失败=无法安全回滚 → 放弃安装，保持旧版原样；
    // 驻留包保留不删，下次退出可再试，由主进程重试计数约束次数）
    if (!backupConfigs(std::filesystem::path(p.installDir),
                       std::filesystem::path(p.backupDir)) ||
        !backupPrograms(std::filesystem::path(p.installDir),
                        std::filesystem::path(p.backupDir))) {
        LOGW("[updater] stage: 备份失败 install=%ls backup=%ls\n",
             p.installDir.c_str(), p.backupDir.c_str());
        writePayUpdSz(L"result", std::string("rollback backup_failed ") + p.ver);
        writeStageState(statePath, StageState{"fail", 0, 0});
        return 1;
    }

    // ⑤ /S 静默安装（CREATE_NO_WINDOW）+ 等待退出（≤10 分钟）
    //    （安装器 killOldInDir 终止安装目录内全部主程序 — 进程占用锁定的自动
    //     处理；本 stage 在 %TEMP% 且已改名，不受影响）
    std::wstring cmd = L"\"" + dest.wstring() + L"\" /S";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, &cmd[0], nullptr, nullptr, FALSE,
                        CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        rollbackConfigs(std::filesystem::path(p.backupDir),
                        std::filesystem::path(p.installDir));
        rollbackPrograms(std::filesystem::path(p.backupDir),
                         std::filesystem::path(p.installDir));
        writePayUpdSz(L"result", "rollback installer_start_failed " + p.ver);
        writeStageState(statePath, StageState{"fail", 0, 0});
        UPD_LOG("[updater] stage: 安装器启动失败（已回滚）\n");
        return 1;
    }
    DWORD wait = WaitForSingleObject(pi.hProcess, kInstallerWaitMs);
    DWORD code = 0;
    if (wait == WAIT_TIMEOUT) {
        TerminateProcess(pi.hProcess, 1);
        code = (DWORD)-1;
    } else {
        GetExitCodeProcess(pi.hProcess, &code);
    }
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);

    if (wait == WAIT_TIMEOUT || code != 0) {
        rollbackConfigs(std::filesystem::path(p.backupDir),
                        std::filesystem::path(p.installDir));
        rollbackPrograms(std::filesystem::path(p.backupDir),
                         std::filesystem::path(p.installDir));
        std::string reason = wait == WAIT_TIMEOUT
                                 ? std::string("rollback installer_timeout ")
                                 : "rollback installer_exit_" +
                                       std::to_string((unsigned long)code) + " ";
        reason += p.ver;
        writePayUpdSz(L"result", reason);
        writeStageState(statePath, StageState{"fail", 0, 0});
        UPD_LOG("[updater] stage: 安装器失败 %s（已回滚）\n", reason);
        return 1;
    }

    // ⑥ 校验安装目录主程序 FanSeeSee.exe 新版本号（读失败即回滚）
    std::string gotVer;
    std::filesystem::path newExe =
        std::filesystem::path(p.installDir) / appname::kMainExeW;   // (#3494)
    if (!readExeVersionW(newExe.wstring(), gotVer) || gotVer != p.ver) {
        rollbackConfigs(std::filesystem::path(p.backupDir),
                        std::filesystem::path(p.installDir));
        rollbackPrograms(std::filesystem::path(p.backupDir),
                         std::filesystem::path(p.installDir));
        writePayUpdSz(L"result", "rollback version_mismatch " + p.ver);
        writeStageState(statePath, StageState{"fail", 0, 0});
        UPD_LOG("[updater] stage: 版本校验失败 got=%s want=%s（已回滚）\n",
                gotVer.c_str(), p.ver.c_str());
        return 1;
    }

    // ⑦ 成功：结果标记（下次启动 Toast「已更新到风吹吹 xx。」）；手动路径
    // （计划 restart=1）按原命令行重启新版本；静默路径不重启（用户已退出）
    writePayUpdSz(L"result", std::string("ok ") + p.ver);
    writeStageState(statePath, StageState{"ok", 0, 0});
    {  // 成功后程序备份完成使命, 释放磁盘
        std::error_code ec;
        std::filesystem::remove_all(std::filesystem::path(p.backupDir) / L"program",
                                    ec);
    }
    if (p.restart) {
        // (#2925) 更新完成重启=用户主动语义(点了下载并安装/重启以更新) →
        // --foreground 前台激活(裸CreateProcess重启不抢焦点违背用户预期)
        std::wstring restart = L"\"" + newExe.wstring() + L"\" --foreground";
        for (const auto& a : p.args) restart += L" " + quoteArg(a);
        STARTUPINFOW si2{};
        si2.cb = sizeof(si2);
        PROCESS_INFORMATION pi2{};
        if (CreateProcessW(nullptr, &restart[0], nullptr, nullptr, FALSE, 0,
                           nullptr, nullptr, &si2, &pi2)) {
            CloseHandle(pi2.hProcess);
            CloseHandle(pi2.hThread);
        } else {
            UPD_LOG("[updater] stage: 重启新版本失败 err=%lu（安装已完成）\n",
                    GetLastError());
        }
    }
    // 收尾：删除驻留安装包与计划/状态文件（stage 自身由新实例启动后清理）
    DeleteFileW(dest.c_str());
    DeleteFileW(planPath.wstring().c_str());
    DeleteFileW(statePath.c_str());
    UPD_LOG("[updater] stage: 静默安装完成 %s%s\n", p.ver.c_str(),
            p.restart ? "，已重启" : "（下次启动生效）");
    return 0;
}

// ============================================================================
// UI（关于页「更新」区块 — 明文通用语义；仅安装版渲染，非安装版不检查更新）
// ============================================================================
#ifndef UPDATER_CORE_ONLY

static const wchar_t* kReleasesPage = L"https://github.com/feng5313/fcc/releases/latest";

void renderAboutUpdateSection() {
    if (!updateEnabled()) return;  // 非安装版整块不显示（风主令#10362）
    Snapshot s = snap();
    ImGui::Dummy(ImVec2(0, 6));
    ImGui::Separator();
    ImGui::Dummy(ImVec2(0, 4));
    ImGui::TextColored(getAccentColor(), "%s", _("update.title"));
    ImGui::Text(_("update.current_version"), FCC_VERSION_STR);
    ImGui::Text(_("update.latest_version"),
                s.latest.empty() ? "-" : s.latest.c_str());

    // (#2800) 站点汇总行：更新检查合并拉取的成功分享数+已支付订单数
    // （fetchSummaryAsync 结果快照；未拉取过不显示）
    pay::site::SiteSummary sum = pay::site::lastSummary();
    if (sum.ok)
        ImGui::TextDisabled(_("update.site_summary"), (int)sum.shares,
                            (int)sum.orders);

    bool busy = (s.state == St::Checking || s.state == St::Downloading ||
                 s.state == St::Verifying || s.state == St::Installing);
    ImGui::BeginDisabled(busy);
    if (ImGui::Button(_("update.check_now"), ImVec2(0, 0))) {
        checkNow();
        // #14031 风主令：检查更新同时同步愿望星数量（与启动时合并拉取同通道，
        // summary 独立日限 WISH_DAILY=100，正常使用不会触限）
        pay::site::fetchSummaryAsync();
    }
    ImGui::EndDisabled();

    // remind / auto 开关（改动即持久化 + 即时生效；worker 每次决策实时读取）
    bool remind = g_config.updateRemindEnabled;
    if (ImGui::Checkbox(_("update.remind_checkbox"), &remind)) {
        g_config.updateRemindEnabled = remind;
        settingsSave();
    }
    bool autoE = g_config.updateAutoEnabled;
    if (ImGui::Checkbox(_("update.auto_checkbox"), &autoE)) {
        g_config.updateAutoEnabled = autoE;
        settingsSave();
    }

    // 状态行（明文通用语义；失败静默仅文本呈现，无弹窗）
    switch (s.state) {
    case St::Checking:
        ImGui::TextDisabled("%s", _("update.checking"));
        break;
    case St::UpToDate:
        ImGui::TextDisabled("%s", _("update.up_to_date"));
        break;
    case St::Available:
    case St::Ready: {  // READY：安装包已就绪（mock/测试形态 auto 链亦停于此）
        const char* ver = s.latest.c_str();
        ImGui::TextColored(ImVec4(0.31f, 0.86f, 0.31f, 1.0f),
                           _(s.state == St::Available ? "update.new_available"
                                                      : "update.ready"),
                           ver);
        if (s.state == St::Available) {
            // 手动「下载并安装」：下载就绪后立即安装并重启（用户显式行为）
            ImGui::SameLine();
            if (ImGui::Button(_("update.download_install"), ImVec2(0, 0)))
                startDownload(true);
        } else {
            // 静默更新：退出程序时自动安装；亦可立即重启安装（#3550）
            ImGui::TextDisabled("%s", _("update.ready_hint"));
            if (mockEnabled()) break;  // mock 驻留包非真实安装器
            ImGui::SameLine();
            if (ImGui::Button(_("update.restart_install"), ImVec2(0, 0)))
                installNow();
        }
        ImGui::SameLine();
        if (ImGui::Button(_("update.get_update"), ImVec2(0, 0)))
            ShellExecuteW(nullptr, L"open", kReleasesPage, nullptr, nullptr,
                          SW_SHOWNORMAL);
        if (ImGui::IsItemHovered())
            uiTip("%s", _("update.get_update_tooltip"));
        break;
    }
    case St::Downloading:
    case St::Verifying: {
        // 真实进度（#3476）：DOWNLOADING 恒为确定量——total 已知显示
        // got/total+百分比；数据未达(total=0)显示空条+「下载中...」，不再
        // 动画循环（风主令#16949：循环条在真实下载前愚蠢往复）。校验阶段
        // 无进度数据，保留动画循环条。
        uint64_t total = g_dlTotal.load();
        uint64_t got = g_dlGot.load();
        if (s.state == St::Downloading) {
            float frac = total > 0 ? (float)got / (float)total : 0.0f;
            if (frac > 1.0f) frac = 1.0f;
            ImGui::ProgressBar(frac, ImVec2(-1, 0));
            if (total > 0)
                ImGui::TextDisabled(_("update.downloading_progress"), frac * 100.0f,
                                    got / 1048576.0, total / 1048576.0);
            else
                ImGui::TextDisabled("%s", _("update.downloading"));
        } else {
            float ph = fmodf((float)ImGui::GetTime() * 0.5f, 1.0f);
            ImGui::ProgressBar(ph, ImVec2(-1, 0));
            ImGui::TextDisabled("%s", _("update.verifying"));
        }
        // 取消按钮：杀独立下载进程（#13830）
        ImGui::SameLine();
        if (ImGui::Button(_("update.cancel_download"), ImVec2(0, 0)))
            cancelDownload();
        break;
    }
    case St::Installing: {
        float ph = fmodf((float)ImGui::GetTime() * 0.5f, 1.0f);
        ImGui::ProgressBar(ph, ImVec2(-1, 0));
        ImGui::TextDisabled("%s", _("update.installing"));
        break;
    }
    case St::Failed: {
        // 检查失败（网络不通/限速/解析失败）→「未检查到新版本。」；
        // 下载链失败（下载/校验/停滞自动取消，#13831）→「下载失败」；
        // 已安排自动重试 → 附带次数「将自动重试（n/5）」（#3550）
        char buf[160];
        if (isDownloadError(s.error) && g_retryAtFt.load() > 0) {
            int count = 0;
            std::string ver;
            {
                std::lock_guard<std::mutex> lk(g_retryMx);
                count = g_retry.count;
                ver = g_retry.ver;
            }
            if (ver == s.latest && count > 0 && !retriesExhausted(count)) {
                snprintf(buf, sizeof(buf), _("update.download_failed_retry"),
                         count, kMaxAutoRetries);
                ImGui::TextColored(ImVec4(0.90f, 0.30f, 0.30f, 1.0f), "%s", buf);
                break;
            }
        }
        snprintf(buf, sizeof(buf), "%s",
                 _(isDownloadError(s.error) ? "update.download_failed"
                                            : "update.failed"));
        ImGui::TextColored(ImVec4(0.90f, 0.30f, 0.30f, 1.0f), "%s", buf);
        break;
    }
    default:
        break;
    }
}

#endif // UPDATER_CORE_ONLY

// ============================================================================
// 测试钩子（-DUPDATER_TESTS；交付版不含）
// ============================================================================
#ifdef UPDATER_TESTS
void setHttpForTest(const char* (*fn)(const char* url)) { g_testHttp = fn; }

void setDirsForTest(const char* installDir, const char* backupRoot,
                    const char* tempDir, const char* currentVersion) {
    g_testInstallDir = fcc::utf8ToWide(installDir ? installDir : "");
    g_testBackupRoot = fcc::utf8ToWide(backupRoot ? backupRoot : "");
    g_testTempDir = fcc::utf8ToWide(tempDir ? tempDir : "");
    g_testCurVer = currentVersion ? currentVersion : "";
}

void setAutoForTest(bool autoEnabled, bool remindEnabled) {
    g_testAuto = autoEnabled;
    g_testRemind = remindEnabled;
}

void resetForTest() {
    g_testHttp = nullptr;
    g_testInstallDir.clear();
    g_testBackupRoot.clear();
    g_testTempDir.clear();
    g_testCurVer.clear();
    g_testAuto = false;
    g_testRemind = false;
    g_testLastCheckFt = 0;
    g_lastCheckFt.store(0);
    g_retryAtFt.store(0);
    g_retryChanged.store(false);
    g_applyWhenReady.store(false);
    g_installing.store(false);
    {
        std::lock_guard<std::mutex> lk(g_retryMx);
        g_retry = RetryRec{};
    }
    std::lock_guard<std::mutex> lk(g_mx);
    g_state = St::Idle;
    g_latest.clear();
    g_lastError.clear();
    g_notifiedVer.clear();
    g_lastRi = ReleaseInfo{};
}

void runCheckOnceForTest() { runCheck(false); }

const char* stateStrForTest() {
    static thread_local std::string s;
    s = stName(snap().state);
    return s.c_str();
}

const char* latestForTest() {
    static thread_local std::string s;
    s = snap().latest;
    return s.c_str();
}

long long lastCheckFtForTest() { return g_testLastCheckFt; }

bool sha256HexForTest(const void* data, size_t n, std::string& outHex) {
    Sha256 h;
    h.update(data, n);
    uint8_t d[32];
    h.final(d);
    char hex[65];
    toHexLower(d, hex);
    outHex = hex;
    return true;
}

const char* mockPayloadShaForTest() {
    static thread_local std::string s = mockSha256Hex();
    return s.c_str();
}

bool backupConfigsForTest(const char* installDir, const char* backupDir) {
    return backupConfigs(std::filesystem::path(fcc::utf8ToWide(installDir)),
                         std::filesystem::path(fcc::utf8ToWide(backupDir)));
}

int rollbackConfigsForTest(const char* backupDir, const char* installDir) {
    return rollbackConfigs(std::filesystem::path(fcc::utf8ToWide(backupDir)),
                           std::filesystem::path(fcc::utf8ToWide(installDir)));
}

bool backupProgramsForTest(const char* installDir, const char* backupDir) {
    return backupPrograms(std::filesystem::path(fcc::utf8ToWide(installDir)),
                          std::filesystem::path(fcc::utf8ToWide(backupDir)));
}

bool rollbackProgramsForTest(const char* backupDir, const char* installDir) {
    return rollbackPrograms(std::filesystem::path(fcc::utf8ToWide(backupDir)),
                            std::filesystem::path(fcc::utf8ToWide(installDir)));
}
#endif

} // namespace upd
