// ============================================================================
// share_program.cpp — 制作/运行分享程序 (#2410)
// 数据布局见 share_program.h 头注释。
// 约束(#11317风主令): 分享程序(安装程序版)运行期仅在 %TEMP% 下写文件
// (提取/侧车/libmpv 下载), 不写注册表, 无任何计费逻辑。
// ============================================================================
#include "share_program.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <commdlg.h>   // GetSaveFileNameW (另存为对话框)
#include <shlobj.h>    // SHGetFolderPathW (默认桌面目录)
#pragma comment(lib, "comdlg32.lib")

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <thread>

#include <nlohmann/json.hpp>

#include "self_installer.h"       // 尾部文件表/makeInstaller/g_shareMode
#include "pay/pay_site.h"         // shareEmbedToken (分享者令牌嵌入 #2800)
#include "fcc_version.h"          // FCC_VERSION_STR (分享程序默认名含版本号)
#include "str_convert.h"          // utf8ToWide/wideToUtf8/utf8ToPath
#include "i18n.h"
#include "log.h"
#include "viewer.h"               // g_viewer (媒体快照/toast)
#include "fcp_format.h"           // fcp::readSidecarFccJson (原 sidecar)
#include "media_api.h"            // media::musicCoverSourcePath (目录封面)
#include "cache_paths.h"          // fccEnsureHiddenDir (.fcc_cache 隐藏)
#include "settings_ui.h"          // fccForceExitNow (libmpv 就绪后重启)
#include "plugins/mpv_fetch.h"    // libmpv-2.dll 就绪检测/按需下载
#include "photo_editor/editor.h"  // editor::isEditorActive

namespace fs = std::filesystem;
using nlohmann::json;

// (#2925) 主窗口句柄(platform_win32.cpp 定义): relaunchSelf 前台语义透传用。
// 须在全局作用域声明(namespace 内 extern 会引入 shareprog::g_hwnd 新符号)
extern HWND g_hwnd;

extern HWND g_hwnd;  // platform_win32.cpp 定义(主窗口; 对话框 owner)

namespace shareprog {

// ============================================================================
// (#11330) 左下角状态行 — busy_indicator 第1类消费(替代 toast)
// ============================================================================
static std::mutex s_statusMtx;
static std::string s_statusText;
static double s_statusExpire = 0;   // steady 秒; 0=持续(进度类)
static double steadyNowSec() {
    return std::chrono::duration<double>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}
static void setStatusLine(const std::string& s, double durSec) {
    std::lock_guard<std::mutex> lk(s_statusMtx);
    s_statusText = s;
    s_statusExpire = durSec > 0 ? steadyNowSec() + durSec : 0;
}
std::string statusText() {
    std::lock_guard<std::mutex> lk(s_statusMtx);
    if (s_statusText.empty()) return {};
    if (s_statusExpire > 0 && steadyNowSec() >= s_statusExpire)
        s_statusText.clear();
    return s_statusText;
}

// ============================================================================
// 基础设施
// ============================================================================

// FNV-1a 64(数据指纹 → 提取目录名; 同数据幂等复用, 不同数据隔离)
static uint64_t fnv1a(const void* data, size_t n,
                      uint64_t h = 1469598103934665603ull) {
    const uint8_t* p = (const uint8_t*)data;
    for (size_t i = 0; i < n; i++) {
        h ^= p[i];
        h *= 1099511628211ull;
    }
    return h;
}
static uint64_t fnv1aStr(const std::string& s, uint64_t h = 1469598103934665603ull) {
    return fnv1a(s.data(), s.size(), h);
}

static std::string fileNameOf(const std::string& utf8Path) {
    size_t pos = utf8Path.find_last_of("\\/");
    return pos == std::string::npos ? utf8Path : utf8Path.substr(pos + 1);
}

static bool readAllBytes(const std::string& utf8Path, std::vector<uint8_t>& out) {
    std::error_code ec;
    fs::path p = fcc::utf8ToPath(utf8Path);
    uint64_t sz = fs::file_size(p, ec);
    if (ec || sz == 0 || sz > (2ull << 30)) return false;  // 上限 2GB
    std::ifstream f(p, std::ios::binary);
    if (!f) return false;
    out.resize((size_t)sz);
    f.read((char*)out.data(), (std::streamsize)sz);
    return (uint64_t)f.gcount() == sz;
}

static bool writeBytesFile(const fs::path& p, const void* data, size_t n) {
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    if (!f) return false;
    f.write((const char*)data, (std::streamsize)n);
    return f.good();
}

// 提取尾部单条目到 dst(幂等: 已存在且大小一致跳过)
static bool extractShareFile(const std::string& entry, const fs::path& dst) {
    const uint8_t* p = nullptr;
    uint64_t n = 0;
    if (!selfinst::fileBlob(entry, &p, &n)) return false;
    std::error_code ec;
    if (fs::exists(dst, ec) && !fs::is_directory(dst, ec)) {
        uint64_t sz = fs::file_size(dst, ec);
        if (!ec && sz == n) return true;  // 已提取(保留本机会话数据)
    }
    fs::create_directories(dst.parent_path(), ec);
    return writeBytesFile(dst, p, (size_t)n);
}

// ============================================================================
// 共享状态(制作流程 / libmpv 下载流程; 主线程 tick 消费)
// ============================================================================
struct MakeState {
    std::mutex mtx;
    int phase = 0;          // 0空闲 1另存为对话框 2打包中 3成功 4失败
    float progress = 0;     // 0..1 (phase==2)
    std::string target;     // 输出 exe 路径(UTF-8)
    std::string error;      // 失败消息(已翻译)
    bool fresh = false;     // 主线程未消费的新结果
    double lastToast = 0;   // 进度 toast 节流(viewer 时钟)
};
static MakeState g_make;

struct FetchState {
    std::mutex mtx;
    int phase = 0;          // 0空闲 1下载中 2就绪 3失败
    float progress = 0;
    bool relaunching = false;
    double lastToast = 0;
};
static FetchState g_fetch;

// 制作输入快照(主线程一次性采集; 工作线程禁止再碰 g_viewer/插件)
struct ShareInputs {
    std::string type;       // "image"|"music"
    std::string mediaPath;  // 图片/音乐文件(绝对, UTF-8)
    std::string bgmPath;    // 图片模式: sidecar settings.bgmPath(可空)
    std::string coverPath;  // 音乐模式: 目录封面文件(可空)
    std::string mediaJson;  // sidecar 原文(可空)
};

// ============================================================================
// 运行侧: 检测/提取/音乐组件
// ============================================================================

// %TEMP%\fcc_self\plugins(安装版插件提取目录, hookPluginsDir 同源)内
// libmpv-2.dll 是否就绪。不调用 hookPluginsDir(避免主线程全量提取)。
// (#风主令) 尾部自带 libmpv(音乐分享者打包) → 提取该单文件即就绪。
static bool libmpvReady() {
    wchar_t wt[MAX_PATH];
    DWORD n = GetTempPathW(MAX_PATH, wt);
    if (n == 0 || n >= MAX_PATH) return false;
    fs::path pluginsDir = fs::path(wt) / L"fcc_self" / L"plugins";
    if (selfinst::hasTailFile("plugins/libmpv-2.dll")) {
        if (extractShareFile("plugins/libmpv-2.dll",
                             pluginsDir / L"libmpv-2.dll"))
            return true;   // 已提取(幂等) → 插件加载时 SetDllDirectory 可解析
        dbgPrint("[share] 尾部 libmpv 提取失败\n");
    }
    return mpvfetch::dllPresentIn(fcc::pathToUtf8(pluginsDir));
}

// 后台下载 libmpv-2.dll 到 %TEMP%\fcc_self\plugins(完成状态由 tick 消费)
static void startLibmpvFetch() {
    {
        std::lock_guard<std::mutex> lk(g_fetch.mtx);
        if (g_fetch.phase == 1) return;  // 已在进行
        g_fetch.phase = 1;
        g_fetch.progress = 0;
    }
    std::thread([]() {
        wchar_t wt[MAX_PATH];
        DWORD n = GetTempPathW(MAX_PATH, wt);
        if (n == 0 || n >= MAX_PATH) {
            std::lock_guard<std::mutex> lk(g_fetch.mtx);
            g_fetch.phase = 3;
            return;
        }
        fs::path dir = fs::path(wt) / L"fcc_self" / L"plugins";
        std::string err;
        auto rv = mpvfetch::fetchTo(
            fcc::pathToUtf8(dir), &err,
            [](uint64_t got, uint64_t total) {
                std::lock_guard<std::mutex> lk(g_fetch.mtx);
                g_fetch.progress =
                    total > 0 ? (float)((double)got / (double)total) : 0.0f;
            });
        std::lock_guard<std::mutex> lk(g_fetch.mtx);
        // Ok/PendingRestart 均视为就绪(重启后换名生效)
        g_fetch.phase = (rv == mpvfetch::FetchResult::Ok ||
                         rv == mpvfetch::FetchResult::PendingRestart)
                            ? 2
                            : 3;
        dbgPrint("[share] libmpv 下载结果 phase=%d err=%s\n",
                 g_fetch.phase, err.c_str());
    }).detach();
}

// 提取 share 数据到 %TEMP%\fcc_share\<指纹>\ 并返回媒体绝对路径。
// - 媒体/bgm/封面: 幂等提取(存在且大小同跳过 — 保留本机会话编辑)
// - sidecar: 写 {dir}/.fcc_cache/<media>.fcc.json(存在跳过);
//   图片模式 bgm 非空时 settings.bgmPath 重写为提取目录本地路径
static std::string extractShareData(const json& man, const std::string& manRaw,
                                    const std::string& metaRaw) {
    std::string type = man.value("type", std::string());
    std::string media = man.value("media", std::string());
    std::string bgm = man.value("bgm", std::string());
    std::string cover = man.value("cover", std::string());

    // 数据指纹: manifest+sidecar 原文+各条目名 (同数据幂等, 异数据隔离)
    uint64_t h = fnv1aStr(manRaw);
    h = fnv1aStr(metaRaw, h);
    h = fnv1aStr(media, h);
    h = fnv1aStr(bgm, h);
    h = fnv1aStr(cover, h);
    char hex[32];
    snprintf(hex, sizeof(hex), "%016llx", (unsigned long long)h);

    wchar_t wt[MAX_PATH];
    DWORD n = GetTempPathW(MAX_PATH, wt);
    if (n == 0 || n >= MAX_PATH) return {};
    fs::path dir = fs::path(wt) / L"fcc_share" / fcc::utf8ToPath(hex);

    auto tryExtract = [&](const std::string& name) -> bool {
        if (name.empty()) return true;
        return extractShareFile("share/" + name, dir / fcc::utf8ToPath(name));
    };
    if (!tryExtract(media)) {
        dbgPrint("[share] 媒体提取失败: %s\n", media.c_str());
        return {};
    }
    if (!tryExtract(bgm) || !tryExtract(cover)) {
        dbgPrint("[share] bgm/封面提取失败\n");
        return {};
    }

    // (#11331) 封面特效 sidecar: share/cover/{fname} → .fcc_cache/{fname}
    // (fname 含 '#' 如 "song.mp3#Cover 1.fcc.json" — overlay key 同名落盘;
    //  幂等: 已存在跳过, 用户在分享程序里的本机编辑跨次运行保留;
    //  防路径穿越: 仅接受纯文件名)
    if (man.contains("covers") && man["covers"].is_array()) {
        for (const auto& c : man["covers"]) {
            if (!c.is_string()) continue;
            std::string fn = c.get<std::string>();
            if (fn.empty() || fn.find('/') != std::string::npos ||
                fn.find('\\') != std::string::npos)
                continue;
            fs::path dst = dir / L".fcc_cache" / fcc::utf8ToPath(fn);
            std::error_code dec;
            if (fs::exists(dst, dec)) continue;
            const uint8_t* p = nullptr;
            uint64_t n = 0;
            if (selfinst::fileBlob("share/cover/" + fn, &p, &n)) {
                fccEnsureHiddenDir(dir / L".fcc_cache");
                writeBytesFile(dst, p, (size_t)n);
            }
        }
    }

    // sidecar 落盘(存在跳过 — 用户在分享程序里的本机编辑跨次运行保留)
    if (!metaRaw.empty()) {
        std::string out = metaRaw;
        json meta;
        bool parsed = false;
        try {
            meta = json::parse(metaRaw);
            parsed = meta.is_object();
        } catch (...) {
        }
        if (parsed) {
            // 图片模式 bgm: 原机绝对路径已失效 → 重写为提取目录本地路径
            if (type == "image" && !bgm.empty() && meta.contains("settings") &&
                meta["settings"].is_object()) {
                meta["settings"]["bgmPath"] =
                    fcc::pathToUtf8(dir) + "/" + bgm;
            }
            out = meta.dump();
        }
        fs::path sidecar = dir / L".fcc_cache" /
                           fcc::utf8ToPath(media + ".fcc.json");
        std::error_code ec;
        if (!fs::exists(sidecar, ec)) {
            fccEnsureHiddenDir(dir / L".fcc_cache");
            writeBytesFile(sidecar, out.data(), out.size());
        }
    }
    dbgPrint("[share] 提取完成: %s media=%s\n",
             fcc::pathToUtf8(dir).c_str(), media.c_str());
    return fcc::pathToUtf8(dir) + "/" + media;
}

std::string startupDetect() {
    if (!selfinst::isInstallerMode()) return {};
    std::vector<uint8_t> mf;
    if (!selfinst::readFile("share/manifest.json", mf)) return {};
    json man;
    try {
        man = json::parse(mf.begin(), mf.end());
    } catch (...) {
        return {};
    }
    if (!man.is_object()) return {};
    std::string type = man.value("type", std::string());
    std::string media = man.value("media", std::string());
    if ((type != "image" && type != "music") || media.empty()) return {};

    selfinst::g_shareMode = true;
    selfinst::g_shareMusic = (type == "music");
    if (selfinst::g_shareMusic && !libmpvReady()) {
        // libmpv 缺失: 本次按出厂演示图启动(不加载媒体插件), 后台下载
        // 完成后由 tick 自动重启自身恢复分享内容播放
        startLibmpvFetch();
        selfinst::g_shareMusic = false;
        dbgPrint("[share] libmpv 缺失, 先下载再重启\n");
        return {};
    }
    std::vector<uint8_t> metaRaw;
    selfinst::readFile("share/media.fcc.json", metaRaw);  // 可选
    std::string metaStr(metaRaw.begin(), metaRaw.end());
    return extractShareData(man,
                            std::string((const char*)mf.data(), mf.size()),
                            metaStr);
}

// ============================================================================
// 制作侧: 菜单可见性 / 异步打包
// ============================================================================

bool menuAvailable() {
    // (#风主令) 安装/分享程序本身(分发物)不再制作分享程序 — 菜单隐藏,
    // 快捷键同判定不响应(嵌套分发无意义; 已安装版/开发版正常可用)
    if (selfinst::g_installerMode) return false;
    auto& v = g_viewer;
    if (editor::isEditorActive()) return false;               // 编辑器内
    if (v.isVideo && !v.isMusic) return false;                // 视频模式
    if (v.fbxPlayer.isLoaded() || v.pendingFbxLoad) return false;  // 3D模型
    if (v.embeddedDisplay) return false;                      // 出厂演示图
    std::string src = v.isMusic ? v.currentSource
                                : v.images.source(v.images.currentIndex());
    if (src.empty() || src.find("embedded://") == 0 ||
        src.find('#') != std::string::npos)
        return false;   // 内嵌图/插件虚拟路径
    return true;
}

// sidecar 移除失效 bgm 引用(bgm 文件读取失败时 — 分享端不指向原机路径)
static void stripBgmFromMeta(std::string& metaJson) {
    try {
        json meta = json::parse(metaJson);
        if (meta.is_object() && meta.contains("settings") &&
            meta["settings"].is_object()) {
            meta["settings"]["bgmPath"] = "";
            metaJson = meta.dump();
        }
    } catch (...) {
    }
}

// 工作线程: 对话框 → 收集(读磁盘) → makeInstaller(extra share 条目)
static void makeWorker(ShareInputs in) {
    auto setFail = [&](const std::string& msg) {
        std::lock_guard<std::mutex> lk(g_make.mtx);
        g_make.phase = 4;
        g_make.error = msg;
        g_make.fresh = true;
    };
    // ---- 另存为对话框(系统窗口指定输出 exe; 默认名=媒体主名.exe) ----
    // FCC_SHARE_OUT 环境变量指定输出路径时跳过对话框(自动化测试钩子)。
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    std::string targetUtf8;
    const char* envOut = getenv("FCC_SHARE_OUT");
    if (envOut && *envOut) {
        targetUtf8 = envOut;
        CoUninitialize();
    } else {
    std::string fname = fileNameOf(in.mediaPath);
    size_t dot = fname.find_last_of('.');
    std::string stem =
        (dot == std::string::npos || dot == 0) ? fname : fname.substr(0, dot);
    // (#风主令) 分享程序默认名 = FCC_ + 版本号 + _ + 媒体主名 + .exe
    // (接收方一眼识别分享程序基于的 fcc 版本)
    wchar_t szFile[MAX_PATH * 4] = L"";
    std::wstring defName = fcc::utf8ToWide(
        std::string("FCC_") + FCC_VERSION_STR + "_" + stem + ".exe");
    wcscpy_s(szFile, defName.c_str());
    wchar_t deskW[MAX_PATH];
    std::wstring initDir;
    if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_DESKTOPDIRECTORY,
                                   nullptr, 0, deskW)))
        initDir = deskW;
    std::wstring filt;
    filt += fcc::utf8ToWide(_("分享程序"));
    filt.push_back(L'\0');
    filt += L"*.exe";
    filt.push_back(L'\0');
    filt += fcc::utf8ToWide(_("所有文件"));
    filt.push_back(L'\0');
    filt += L"*.*";
    filt.push_back(L'\0');
    OPENFILENAMEW ofn = {};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = g_hwnd;
    ofn.lpstrFile = szFile;
    ofn.nMaxFile = MAX_PATH * 4;
    ofn.lpstrFilter = filt.c_str();
    ofn.nFilterIndex = 1;
    ofn.lpstrInitialDir = initDir.empty() ? nullptr : initDir.c_str();
    ofn.lpstrDefExt = L"exe";
    ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_HIDEREADONLY |
                OFN_NOCHANGEDIR;
    bool picked = GetSaveFileNameW(&ofn) != 0;
    if (picked) targetUtf8 = fcc::wideToUtf8(szFile);
    CoUninitialize();
    if (!picked) {
        std::lock_guard<std::mutex> lk(g_make.mtx);
        g_make.phase = 0;  // 用户取消 → 空闲
        setStatusLine({}, 0);   // (#11330) 清进度状态行
        return;
    }
    }  // else(对话框) 结束
    {
        std::lock_guard<std::mutex> lk(g_make.mtx);
        g_make.phase = 2;
        g_make.target = targetUtf8;
    }

    // ---- 收集挂载数据(纯磁盘读, 线程安全) ----
    std::vector<std::pair<std::string, std::vector<uint8_t>>> extra;
    auto addEntry = [&extra](const std::string& name,
                             std::vector<uint8_t>&& bytes) {
        extra.emplace_back("share/" + name, std::move(bytes));
    };
    {
        std::vector<uint8_t> media;
        if (!readAllBytes(in.mediaPath, media)) {
            setFail(std::string(_("无法读取媒体文件: ")) + in.mediaPath);
            return;
        }
        addEntry(fileNameOf(in.mediaPath), std::move(media));
    }
    bool haveBgm = false;
    if (!in.bgmPath.empty()) {
        std::vector<uint8_t> bgm;
        if (readAllBytes(in.bgmPath, bgm)) {
            addEntry(fileNameOf(in.bgmPath), std::move(bgm));
            haveBgm = true;
        } else {
            // bgm 丢失不致命: sidecar 清除失效引用(分享端不播不存在的文件)
            dbgPrint("[share] 背景音乐读取失败, 分享不带bgm: %s\n",
                     in.bgmPath.c_str());
            stripBgmFromMeta(in.mediaJson);
        }
    }
    bool haveCover = false;
    if (!in.coverPath.empty()) {
        std::vector<uint8_t> cover;
        if (readAllBytes(in.coverPath, cover)) {
            addEntry(fileNameOf(in.coverPath), std::move(cover));
            haveCover = true;
        } else {
            dbgPrint("[share] 目录封面读取失败, 回退内嵌封面: %s\n",
                     in.coverPath.c_str());
        }
    }
    // (#风主令) 音乐分享: 本机必已有 libmpv-2.dll(能播放音乐) — 打进
    // 分享程序尾部(条目名 plugins/libmpv-2.dll: 运行期 hookPluginsDir
    // 提取即用, 点"安装"亦直接装好, 接收方零下载)。
    if (in.type == "music") {
        std::string libmpvPath;
        auto probeDir = [&libmpvPath](const fs::path& dir) {
            if (!libmpvPath.empty()) return;
            std::string u = fcc::pathToUtf8(dir);
            if (mpvfetch::dllPresentIn(u)) libmpvPath = u + "/libmpv-2.dll";
        };
        {
            wchar_t wt[MAX_PATH];
            DWORD tn = GetTempPathW(MAX_PATH, wt);
            if (tn > 0 && tn < MAX_PATH)
                probeDir(fs::path(wt) / L"fcc_self" / L"plugins");
        }
        {
            wchar_t wexe[MAX_PATH * 4] = {};
            DWORD en = GetModuleFileNameW(nullptr, wexe, MAX_PATH * 4);
            if (en > 0 && en < MAX_PATH * 4)
                probeDir(fs::path(wexe).parent_path() / L"plugins");
        }
        if (!libmpvPath.empty()) {
            std::vector<uint8_t> libmpv;
            if (readAllBytes(libmpvPath, libmpv)) {
                dbgPrint("[share] 打包本机 libmpv: %s (%.1fMB)\n",
                         libmpvPath.c_str(), libmpv.size() / 1048576.0);
                extra.emplace_back("plugins/libmpv-2.dll", std::move(libmpv));
            } else {
                dbgPrint("[share] libmpv 读取失败, 接收方将按需下载\n");
            }
        } else {
            // 异常态(非播放中制作等): 接收方运行时按需下载(自动重启恢复)
            dbgPrint("[share] 本机 libmpv 未找到, 接收方将按需下载\n");
        }
    }
    // (#11331风主令) 音乐封面特效 sidecar 全打包: 音乐模式特效按 overlay
    // key 独立落盘 {dir}/.fcc_cache/{fname}.fcc.json — 内嵌封面(音乐名#标签,
    // 多封面逐个)、目录封面(封面文件名)、默认图(#fcc.jpg)。条目名
    // share/cover/{fname}, manifest["covers"] 记录清单(运行端按单提取)。
    std::vector<std::string> coverFns;
    if (in.type == "music") {
        size_t pos = in.mediaPath.find_last_of("\\/");
        std::string mdir = (pos == std::string::npos)
                               ? std::string() : in.mediaPath.substr(0, pos);
        std::string mname = fileNameOf(in.mediaPath);
        std::string coverName = in.coverPath.empty()
                                    ? std::string()
                                    : fileNameOf(in.coverPath);
        fs::path cacheDir = fcc::utf8ToPath(mdir) / L".fcc_cache";
        std::error_code ec;
        if (fs::exists(cacheDir, ec)) {
            for (fs::directory_iterator it(cacheDir, ec), end;
                 it != end && !ec; it.increment(ec)) {
                if (!it->is_regular_file(ec)) continue;
                std::string fn = fcc::pathToUtf8(it->path().filename());
                const std::string suffix = ".fcc.json";
                if (fn.size() <= suffix.size() ||
                    fn.compare(fn.size() - suffix.size(), suffix.size(),
                               suffix) != 0)
                    continue;
                std::string stem = fn.substr(0, fn.size() - suffix.size());
                bool want = stem.rfind(mname + "#", 0) == 0 ||   // 内嵌封面标签
                            stem == "#fcc.jpg" ||                // 默认图
                            (!coverName.empty() && stem == coverName);
                if (!want) continue;
                std::vector<uint8_t> bytes;
                if (!readAllBytes(fcc::pathToUtf8(it->path()), bytes)) continue;
                dbgPrint("[share] 打包封面特效: %s (%zuB)\n",
                         fn.c_str(), bytes.size());
                extra.emplace_back("share/cover/" + fn, std::move(bytes));
                coverFns.push_back(fn);
            }
        }
        if (coverFns.empty())
            dbgPrint("[share] 无封面特效 sidecar(封面特效未配置或空)\n");
    }
    if (!in.mediaJson.empty()) {
        addEntry("media.fcc.json",
                 std::vector<uint8_t>(in.mediaJson.begin(), in.mediaJson.end()));
    }
    {
        json man;
        man["format"] = 1;
        man["type"] = in.type;
        man["media"] = fileNameOf(in.mediaPath);
        if (haveBgm) man["bgm"] = fileNameOf(in.bgmPath);
        if (haveCover) man["cover"] = fileNameOf(in.coverPath);
        if (!coverFns.empty()) man["covers"] = coverFns;   // (#11331)
        // (#2800 风主令) 分享者令牌嵌入: AES-256-GCM 可逆加密（禁 ident 明文），
        // 接收方安装成功后据此上报一次成功分享（服务端按安装者全局去重）
        std::string sharerTok = pay::site::shareEmbedToken();
        if (!sharerTok.empty()) man["sharer"] = sharerTok;
        std::string s = man.dump();
        addEntry("manifest.json", std::vector<uint8_t>(s.begin(), s.end()));
    }

    // ---- 打包(尾部旧 share/ 自动剔除, extra 注入本次分享数据) ----
    std::string err = selfinst::makeInstaller(
        targetUtf8,
        [](float p) {
            std::lock_guard<std::mutex> lk(g_make.mtx);
            g_make.progress = p;
        },
        false, &extra);
    std::lock_guard<std::mutex> lk(g_make.mtx);
    if (err.empty()) {
        g_make.phase = 3;
        g_make.progress = 1.0f;
    } else {
        g_make.phase = 4;
        g_make.error = err;
    }
    g_make.fresh = true;
}

void makeAsync() {
    {
        std::lock_guard<std::mutex> lk(g_make.mtx);
        if (g_make.phase == 1 || g_make.phase == 2) return;  // 进行中
        g_make.phase = 1;
        g_make.progress = 0;
        g_make.target.clear();
        g_make.error.clear();
        g_make.fresh = false;
    }
    // ---- 主线程快照(工作线程禁止读 g_viewer/插件状态) ----
    auto& v = g_viewer;
    ShareInputs in;
    in.type = v.isMusic ? "music" : "image";
    in.mediaPath = v.isMusic ? v.currentSource
                             : v.images.source(v.images.currentIndex());
    if (in.mediaPath.empty() ||
        in.mediaPath.find("embedded://") == 0 ||
        in.mediaPath.find('#') != std::string::npos) {
        std::lock_guard<std::mutex> lk(g_make.mtx);
        g_make.phase = 4;
        g_make.error = _("当前媒体不支持分享");
        g_make.fresh = true;
        return;  // 防御(菜单判定本应拦截)
    }
    in.mediaJson = fcp::readSidecarFccJson(in.mediaPath);
    if (in.type == "image") {
        if (!in.mediaJson.empty()) {
            try {
                json meta = json::parse(in.mediaJson);
                if (meta.is_object() && meta.contains("settings") &&
                    meta["settings"].is_object())
                    in.bgmPath =
                        meta["settings"].value("bgmPath", std::string());
            } catch (...) {
            }
        }
    } else {
        in.coverPath = media::musicCoverSourcePath();  // 空串=非目录封面
    }
    setStatusLine(_("正在制作分享程序..."), 0);   // (#11330) 状态行替代toast
    std::thread([in]() mutable { makeWorker(std::move(in)); }).detach();
}

// ============================================================================
// 每帧消费(主线程, settingsTick 内调用)
// ============================================================================

// (#11319) 分享特效生成在飞计数(安装版冷缓存: 粒子init/布料warmup 编译)
static std::atomic<int> s_fxGen{0};
void fxGenBegin() { s_fxGen.fetch_add(1, std::memory_order_relaxed); }
void fxGenEnd() { s_fxGen.fetch_sub(1, std::memory_order_relaxed); }
bool fxGenerating() { return s_fxGen.load(std::memory_order_relaxed) > 0; }

// libmpv 就绪 → 重启自身(新进程检测到 dll 后按分享媒体启动)
static void relaunchSelf() {
    wchar_t self[MAX_PATH * 4];
    DWORD n = GetModuleFileNameW(nullptr, self, MAX_PATH * 4);
    if (n == 0 || n >= MAX_PATH * 4) return;
    std::wstring cmd = GetCommandLineW();  // 保留原命令行(含测试参数)
    // (#2925) 前台语义透传: 本实例当前持有键盘焦点(用户正在前台看) →
    // 重启实例继续前台(--foreground); 后台实例(自动化/无焦点)不传 →
    // 保持后台不抢焦点。GetFocus 须窗口线程调用(tick 主线程 ✓)。
    // 原命令行已含 --foreground(上级传递)不重复。
    if (g_hwnd && GetFocus() == g_hwnd &&
        cmd.find(L"--foreground") == std::wstring::npos)
        cmd += L" --foreground";
    STARTUPINFOW si = {};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi = {};
    if (!CreateProcessW(self, cmd.data(), nullptr, nullptr, FALSE, 0,
                        nullptr, nullptr, &si, &pi))
        return;
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    fccForceExitNow(0);  // 旧实例退出, 新实例接管(非noreturn不可达)
}

void tick() {
    auto& v = g_viewer;
    double now = v.currentTime;
    // ---- 制作分享程序: 进度/结果 (#11330 状态行替代 toast) ----
    {
        std::lock_guard<std::mutex> lk(g_make.mtx);
        if (g_make.phase == 2 && now - g_make.lastToast > 0.8) {
            char buf[96];
            snprintf(buf, sizeof(buf), _("正在制作分享程序... %d%%"),
                     (int)(g_make.progress * 100.0f));
            setStatusLine(buf, 0);   // 持续显示直至结果/取消
            g_make.lastToast = now;
        }
        if (g_make.fresh) {
            g_make.fresh = false;
            if (g_make.phase == 3)
                setStatusLine(std::string(_("分享程序已生成")) + ": " +
                                  g_make.target, 6.0);
            else if (g_make.phase == 4)
                setStatusLine(std::string(_("制作分享程序失败")) + ": " +
                                  g_make.error, 6.0);
        }
    }
    // ---- 分享程序运行: libmpv 下载进度/完成重启 ----
    {
        std::lock_guard<std::mutex> lk(g_fetch.mtx);
        if (g_fetch.phase == 1 && now - g_fetch.lastToast > 0.9) {
            char buf[96];
            snprintf(buf, sizeof(buf), _("音乐组件准备中... %d%%"),
                     (int)(g_fetch.progress * 100.0f));
            setStatusLine(buf, 0);
            g_fetch.lastToast = now;
        } else if (g_fetch.phase == 2 && !g_fetch.relaunching) {
            g_fetch.relaunching = true;
            setStatusLine(_("音乐组件已就绪，正在打开分享内容..."), 3.0);
            relaunchSelf();
        } else if (g_fetch.phase == 3 && g_fetch.lastToast == 0) {
            g_fetch.lastToast = now;  // 只提示一次
            setStatusLine(_("音乐组件下载失败，无法播放音乐"), 6.0);
        }
    }
}

}  // namespace shareprog

#else   // !_WIN32: 非 Windows 桩(fcc 目标为 DX11/Windows 主平台, 接口兜底)

namespace shareprog {
std::string startupDetect() { return ""; }
bool menuAvailable() { return false; }
void makeAsync() {}
void tick() {}
std::string statusText() { return ""; }
void fxGenBegin() {}
void fxGenEnd() {}
bool fxGenerating() { return false; }
}  // namespace shareprog

#endif
