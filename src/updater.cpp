// ============================================================================
// updater.cpp — fcc 自动更新实现（docs/pay.md §4.5 / §8 P5）
// ============================================================================
// 明文白名单模块：纯下载与静默安装，无金额/资格语义；自含 SHA-256（不引
// pay_crypto）。全部网络在 worker 线程（net_http 同步 API）；失败静默。
//
// 安装编排（stage 模式）见 updater.h 文件头 —— /S 安装器的 killOldInDir 会
// 终止安装目录内全部 fcc.exe（含本进程），故等待/校验/重启/回滚由
// %TEMP%\fcc_upd_stage.exe --update-orchestrate <plan> 承担。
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

#include <atomic>
#include <cctype>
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
#include "fcc_version.h"
#include "log.h"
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
const wchar_t* kReleasesPage =
    L"https://github.com/feng5313/fcc/releases/latest";
const uint32_t kCheckTimeoutMs = 15000;    // GitHub API 检查（docs §4.5）
const uint32_t kDownloadTimeoutMs = 60000; // 大文件下载每步接收超时
const DWORD kInstallerWaitMs = 10 * 60 * 1000;    // 安装器等待上限 10 分钟
const wchar_t* kPayUpdRegKey = L"Software\\FlowSeeSee\\pay_upd";  // docs/pay.md §5.1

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
std::string g_lastError;   // FAILED 原因（Env/日志用）
std::string g_notifiedVer; // 本会话已 Toast 提醒过的版本（每版本至多一次）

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
        return std::filesystem::path(p) / L"fcc";
    return std::filesystem::path(tempDirW()) / L"fcc";
}

// 安装目标目录：exe 旁有 uninstall.exe（已安装布局）→ exe 目录；
// 否则（开发树运行）→ 默认 %LOCALAPPDATA%\fcc（与 /S 安装器一致）。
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
           a == L"--gen-gl-shader-cache" || a == L"--update-orchestrate";
}

bool argDrop(const std::wstring& a) {
    return a == L"--exit-sec" || a == L"--debug-server" || a == L"--installer" ||
           a == L"--i18n-dump" || a == L"--gen-shader-cache" ||
           a == L"--gen-gl-shader-cache" || a == L"--shader_cache" ||
           a == L"--debug" || a == L"--log" || a == L"--lua" || a == L"--host" ||
           a == L"--res-check-now" || a == L"--update-orchestrate" ||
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
// stage 计划文件（%TEMP%\fcc_upd_plan.json）
// ============================================================================
struct Plan {
    std::wstring installer, installDir, backupDir;
    std::string expectedVer;
    std::vector<std::wstring> args;
};

std::wstring planPathW() {
    return tempDirW() + L"\\fcc_upd_plan.json";
}

bool writePlanFile(const std::wstring& path, const Plan& p) {
    try {
        nlohmann::json j;
        j["installer"] = fcc::pathToUtf8(p.installer);
        j["install_dir"] = fcc::pathToUtf8(p.installDir);
        j["backup_dir"] = fcc::pathToUtf8(p.backupDir);
        j["ver"] = p.expectedVer;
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
        p.installer = fcc::utf8ToPath(j.at("installer").get<std::string>()).wstring();
        p.installDir = fcc::utf8ToPath(j.at("install_dir").get<std::string>()).wstring();
        p.backupDir = fcc::utf8ToPath(j.at("backup_dir").get<std::string>()).wstring();
        p.expectedVer = j.at("ver").get<std::string>();
        p.args.clear();
        for (const auto& a : j.at("args"))
            p.args.push_back(fcc::utf8ToWide(a.get<std::string>()));
        return true;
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

void queueToast(const char* i18nKey, const std::string& arg) {
    std::lock_guard<std::mutex> lk(g_toastMx);
    g_toastKey = i18nKey;
    g_toastArg = arg;
    g_toastPending = true;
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

// 安装启动（真实形态）：备份→复制 stage→写计划→拉起 stage→请求退出。
// 返回 false = 已转 FAILED（原因见 state）。
bool beginInstall(const std::string& ver, const std::wstring& downloadedExe) {
    setState(St::Installing);
#ifndef UPDATER_CORE_ONLY
    settingsSaveNow();  // 安装前最新落盘（备份取到的是最终配置）
#endif
    std::error_code ec;
    std::filesystem::path installDir = installDirW();
    std::filesystem::path backupDir =
        backupRootW() / fcc::utf8ToWide(currentVersion());
    if (!backupConfigs(installDir, backupDir))
        return failCheck("backup_failed");

    // 复制自身 → stage（installer 的 killOldInDir 按映像名 fcc.exe 匹配，
    // stage 改名后不会被误杀；%TEMP% 也不在安装目录内）
    std::filesystem::path stage = std::filesystem::path(tempDirW()) / L"fcc_upd_stage.exe";
    std::filesystem::path self = exeDirW() / L"fcc.exe";
    if (!CopyFileW(self.c_str(), stage.c_str(), FALSE))
        return failCheck("stage_copy_failed");

    Plan p;
    p.installer = downloadedExe;
    p.installDir = installDir.wstring();
    p.backupDir = backupDir.wstring();
    p.expectedVer = ver;
    p.args = filteredRestartArgs();
    if (!writePlanFile(planPathW(), p))
        return failCheck("plan_write_failed");

    std::wstring cmd = L"\"" + stage.wstring() + L"\" --update-orchestrate \"" +
                       planPathW() + L"\"";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, &cmd[0], nullptr, nullptr, FALSE,
                        CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        DeleteFileW(planPathW().c_str());
        return failCheck("stage_start_failed");
    }
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    LOGI("[updater] stage 已启动，本进程即将退出以完成更新 %s\n", ver.c_str());
    g_exitRequested = true;  // tick()（主线程）→ fccForceExitNow(0)
    return true;
}

// auto 链：DOWNLOADING → VERIFYING → READY → INSTALLING（mock 停在 READY）
bool autoFlow(const ReleaseInfo& ri) {
    setState(St::Downloading);
    std::wstring dest = tempDirW() + L"\\fcc_update_" + fcc::utf8ToWide(ri.version) +
                        L".exe";
    bool got = false;
#ifdef UPDATER_TESTS
    if (g_testHttp) got = writeMockPayload(dest);  // 注入形态：确定性 payload
    else
#endif
        if (mockEnabled()) got = writeMockPayload(dest);
        else got = net::downloadToFile(ri.assetUrl, dest, kDownloadTimeoutMs);
    if (!got) return failCheck("download_failed");

    setState(St::Verifying);
    std::string hex;
    if (!sha256FileW(dest, hex) || hex != ri.sha256) {
        DeleteFileW(dest.c_str());  // 校验失败/缺失 → 删除 → FAILED 不安装
        return failCheck("sha_mismatch");
    }

    setState(St::Ready);
#ifdef UPDATER_TESTS
    if (g_testHttp) {
        LOGI("[updater] 测试形态：停在 READY（无安装副作用）\n");
        return true;  // 状态机验证到 READY 为止
    }
#endif
    if (mockEnabled()) {
        LOGI("[updater] mock 形态：停在 READY（无安装副作用）\n");
        return true;
    }
    return beginInstall(ri.version, dest);
}

// 一次完整检查（worker / 手动 / 测试共用）。返回 false=FAILED。
// 发起即记录 last_check（无论成败）：一天最多自动检查一次，链接等失败不
// 重试（#12500）——worker 24h 节流据此判定，失败后当天不再自动发起。
bool runCheck(bool manual) {
    if (busyState()) return false;
    setState(St::Checking);
    persistLastCheck(nowFt());

    std::string body;
    bool ok = false;
#ifdef UPDATER_TESTS
    if (g_testHttp) {
        const char* b = g_testHttp(kApiUrl);
        if (b) { body = b; ok = true; }
    } else
#endif
        if (mockEnabled()) {
            body = mockReleaseJson();
            ok = true;
        } else {
            net::HttpResult r =
                net::get(kApiUrl,
                         {{"Accept", "application/vnd.github+json"}},
                         kCheckTimeoutMs);
            if (r.ok()) { body = std::move(r.body); ok = true; }
        }
    if (!ok) return failCheck("network");

    ReleaseInfo ri;
    if (!parseReleaseJson(body, ri)) return failCheck("parse");

    {
        std::lock_guard<std::mutex> lk(g_mx);
        g_latest = ri.version;
    }
#ifndef UPDATER_CORE_ONLY
    if (!mockEnabled()) writePayUpdSz(L"latest", ri.version);  // §5.1 提醒数据
#endif

    if (compareVersion(ri.version, currentVersion()) <= 0) {
        setState(St::UpToDate);
        return true;
    }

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
    if (autoEnabled()) return autoFlow(ri);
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
    Env::instance().registerBool(
        "update.enabled", [] { return updateEnabled(); }, nullptr,
        "仅安装版(安装程序版/已安装布局)检查更新");
    Env::instance().registerBool(
        "update.remindEnabled", [] { return g_config.updateRemindEnabled; },
        nullptr, "有新版本时提醒(remind)");
    Env::instance().registerBool(
        "update.autoEnabled", [] { return g_config.updateAutoEnabled; }, nullptr,
        "自动下载并安装更新(auto)");
}

void workerLoop() {
    LOGI("[updater] worker 启动(事件驱动: 用户打开文件/手动按钮触发, 无定时首检) "
         "lastCheckFt=%lld\n",
         (long long)g_config.updateLastCheckFt);
    for (;;) {
        {
            std::unique_lock<std::mutex> lk(g_cvMx);
            g_cv.wait(lk, [] { return g_cancel.load() || g_wake.load() ||
                                      g_fileOpen.load(); });
        }
        if (g_cancel.load()) return;
        if (g_wake.exchange(false)) {
            runCheck(true);   // 手动(关于页按钮): 用户显式行为, 绕过 24h 节流
            // (#2800) 更新检查合并拉取: 同时取站点汇总（成功分享数+已支付订单数，
            // 一次请求; detach 并行不拖慢 GitHub 检查）
            pay::site::fetchSummaryAsync();
            continue;
        }
        // 用户打开文件 → 异步检查；距上次检查(含失败)<24h 跳过：
        // 一天最多自动检查一次, 链接等失败不重试(#12500)
        if (g_fileOpen.exchange(false)) {
            if (!shouldSkipCheck(g_lastCheckFt.load(), nowFt())) {
                runCheck(false);
                pay::site::fetchSummaryAsync();   // (#2800) 同上
            }
        }
    }
}

// 一次性清理 %TEMP% 残留更新产物（stage 自删不了自己；由下次启动的新实例收尾）
void cleanupTempArtifacts() {
    std::filesystem::path tmp(tempDirW());
    DeleteFileW((tmp / L"fcc_upd_stage.exe").c_str());
    DeleteFileW((tmp / L"fcc_upd_plan.json").c_str());
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW((tmp / L"fcc_update_*.exe").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        DeleteFileW((tmp / fd.cFileName).c_str());
    } while (FindNextFileW(h, &fd));
    FindClose(h);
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

// releases/latest JSON 解析（tag_name + body sha256 + asset 匹配 fcc-setup-<ver>-x64.exe）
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
        if (!j.contains("body") || !j["body"].is_string()) return false;
        if (!extractSha256(j["body"].get<std::string>(), out.sha256)) return false;
        std::string want = std::string("fcc-setup-") + tag + "-x64.exe";
        if (j.contains("assets") && j["assets"].is_array()) {
            for (const auto& a : j["assets"]) {
                if (!a.contains("name") || !a["name"].is_string()) continue;
                if (a["name"].get<std::string>() != want) continue;
                if (!a.contains("browser_download_url") ||
                    !a["browser_download_url"].is_string())
                    continue;
                out.assetUrl = a["browser_download_url"].get<std::string>();
                return true;
            }
        }
        return false;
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


// ============================================================================
// 公共 API
// ============================================================================
void init() {
#ifndef UPDATER_CORE_ONLY
    static bool s_done = false;
    if (s_done) return;
    s_done = true;

    // 上次安装结果标记（stage 写入）：rollback → 本次启动 Toast 提示
    std::string result = readPayUpdSz(L"result");
    if (result.rfind("rollback", 0) == 0) {
        queueToast("update.rollback_done", std::string());
        LOGW("[updater] 上次自动更新失败已回滚: %s\n", result.c_str());
    }
    deletePayUpdValue(L"result");

    registerUpdaterEnv();
    g_lastCheckFt.store(g_config.updateLastCheckFt);
    g_inited = true;
    if (!updateEnabled()) {
        // 非安装版：不启动 worker（不联网检查、不提醒、不自动安装）
        LOGI("[updater] 非安装版 — 不检查更新(worker 未启动)\n");
        return;
    }
    std::thread(workerLoop).detach();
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
            g_viewer.showToast(buf);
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
        std::thread([] { runCheck(true); }).detach();
        return;
    }
    {
        std::lock_guard<std::mutex> lk(g_cvMx);  // 锁内置位防丢失唤醒
        g_wake = true;
    }
    g_cv.notify_all();
#endif
}

// 阻塞 wait 下必须显式唤醒退出（worker 无 1s 超时兜底了）
void requestCancel() {
    g_cancel = true;
    {
        std::lock_guard<std::mutex> lk(g_cvMx);
        g_cv.notify_all();
    }
}

int runOrchestrator(const std::string& planPathUtf8) {
    Plan p;
    std::filesystem::path planPath = fcc::utf8ToPath(planPathUtf8);
    if (!readPlanFile(planPath.wstring(), p)) {
        UPD_LOG("[updater] stage: 计划文件读取失败\n");
        return 1;
    }
    UPD_LOG("[updater] stage: 开始编排安装 %s → %s\n",
             fcc::pathToUtf8(p.installer).c_str(),
             fcc::pathToUtf8(p.installDir).c_str());

    // ② 启动安装器 "<exe>" /S（CREATE_NO_WINDOW）③ 等待退出（≤10 分钟）
    std::wstring cmd = L"\"" + p.installer + L"\" /S";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, &cmd[0], nullptr, nullptr, FALSE,
                        CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        rollbackConfigs(p.backupDir, p.installDir);
        writePayUpdSz(L"result", "rollback installer_start_failed");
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
        rollbackConfigs(p.backupDir, p.installDir);
        char reason[64];
        snprintf(reason, sizeof(reason),
                 wait == WAIT_TIMEOUT ? "rollback installer_timeout" : "rollback installer_exit_%lu",
                 (unsigned long)code);
        writePayUpdSz(L"result", reason);
        UPD_LOG("[updater] stage: 安装器失败 %s（已回滚）\n", reason);
        return 1;
    }

    // ④ 校验安装目录 fcc.exe 新版本号（读失败即回滚）
    std::string gotVer;
    std::filesystem::path newExe = std::filesystem::path(p.installDir) / L"fcc.exe";
    if (!readExeVersionW(newExe.wstring(), gotVer) || gotVer != p.expectedVer) {
        rollbackConfigs(p.backupDir, p.installDir);
        writePayUpdSz(L"result", "rollback version_mismatch");
        UPD_LOG("[updater] stage: 版本校验失败 got=%s want=%s（已回滚）\n",
                 gotVer.c_str(), p.expectedVer.c_str());
        return 1;
    }

    // ⑤ 成功 → 重启自身（新 fcc.exe + 原命令行去调试参数）
    writePayUpdSz(L"result", std::string("ok ") + p.expectedVer);
    std::wstring restart = L"\"" + newExe.wstring() + L"\"";
    for (const auto& a : p.args) restart += L" " + quoteArg(a);
    STARTUPINFOW si2{};
    si2.cb = sizeof(si2);
    PROCESS_INFORMATION pi2{};
    if (CreateProcessW(nullptr, &restart[0], nullptr, nullptr, FALSE, 0, nullptr,
                       nullptr, &si2, &pi2)) {
        CloseHandle(pi2.hProcess);
        CloseHandle(pi2.hThread);
    } else {
        UPD_LOG("[updater] stage: 重启新版本失败 err=%lu（安装已完成）\n",
                 GetLastError());
    }
    // 收尾：删除下载的安装器与计划文件（stage 自身由新实例启动后清理）
    DeleteFileW(p.installer.c_str());
    DeleteFileW(planPath.wstring().c_str());
    UPD_LOG("[updater] stage: 更新完成 %s，已重启\n", p.expectedVer.c_str());
    return 0;
}

// ============================================================================
// UI（关于页「更新」区块 — 明文通用语义；仅安装版渲染，非安装版不检查更新）
// ============================================================================
#ifndef UPDATER_CORE_ONLY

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
    if (ImGui::Button(_("update.check_now"), ImVec2(0, 0)))
        checkNow();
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
    case St::Ready: {  // mock 形态 auto 链停于 READY
        const char* ver = s.latest.c_str();
        ImGui::TextColored(ImVec4(0.31f, 0.86f, 0.31f, 1.0f),
                           _(s.state == St::Available ? "update.new_available"
                                                      : "update.ready"),
                           ver);
        ImGui::SameLine();
        if (ImGui::Button(_("update.get_update"), ImVec2(0, 0)))
            ShellExecuteW(nullptr, L"open", kReleasesPage, nullptr, nullptr,
                          SW_SHOWNORMAL);
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("%s", _("update.get_update_tooltip"));
        break;
    }
    case St::Downloading:
    case St::Verifying:
    case St::Installing: {
        float ph = fmodf((float)ImGui::GetTime() * 0.5f, 1.0f);
        ImGui::ProgressBar(ph, ImVec2(-1, 0));
        ImGui::TextDisabled(
            "%s", _(s.state == St::Downloading  ? "update.downloading"
                    : s.state == St::Verifying ? "update.verifying"
                                               : "update.installing"));
        break;
    }
    case St::Failed:
        ImGui::TextColored(ImVec4(0.90f, 0.30f, 0.30f, 1.0f), "%s",
                           _("update.failed"));
        break;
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
    std::lock_guard<std::mutex> lk(g_mx);
    g_state = St::Idle;
    g_latest.clear();
    g_lastError.clear();
    g_notifiedVer.clear();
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
#endif

} // namespace upd
