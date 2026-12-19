// ============================================================================
// fcc — Windows 平台层实现
// ============================================================================
#include "crt_safe.h"
#include "app_names.h"  // #3494: 主程序映像名(单实例匹配)
#include "platform_win32.h"
#include "input_core.h"  // (#3049) 统一事件系统: 鼠标键电平单一真值(忙碌判定同源)

#ifdef _WIN32

#include "log.h"
#include "worker_pool.h"   // #3115 命名线程生命周期（区域应用线程入注册表，退出屏障有界回收）
#include "viewer.h"
#include "photo_editor/editor.h"   // (#2952 R5) editorTextEditingActive/CaretScreenPos(IME 门卫)
#include "renderer.h" // g_toastRect 实测Toast矩形(命中区域并入,防长文本截断)
#include "config.h"
#include "adaptive_quality.h" // 阴影降级查询(命中区域同步)
#include "crash_report.h" // 崩溃报告窗口命中区域
#include "curve.h" // imageShadowEnabled(本图"设置"阴影覆盖, 命中区域同步)
// 照片编辑器激活态 (photo_editor/editor.h; 前置声明避免头依赖)
namespace editor { bool isEditorActive(); }
#include "settings_ui.h"
#include "font_registry.h"
#include "particle/particle_ui.h"
#include "desktop_wallpaper.h"
#include "music_control_panel.h"
#include "video_control_panel.h"
#include "media_api.h"   // (#3423) media::widEmbed — wid视频显示判定(穿透开关)
#include "warp_boot.h"   // (#2345) WARP先行期Rgn保持(大图挂pending防裁条闪烁)
#include "fcp_password_ui.h"  // (#3036) pwdDialogActive: 锁定态密码框期窗口区域提交
#include "tray_icon.h"   // (#3415) 托盘模式: 退出清理NIM_DELETE

#include <imgui.h>
#include <imgui_internal.h>

#include <cstdio>
#include <cstring>
#include <cmath>
#include <atomic>
#include "platform_time.h" // platformGetTime — 区域轨迹/应用耗时计时
#include <mutex>
#include <thread>
#include <shellapi.h>
#include <tlhelp32.h>
#include <windowsx.h>
#include <imm.h>
#pragma comment(lib, "imm32")

// 安装程序版"安装"入口/向导覆盖层命中矩形(self_installer.cpp 提供)
extern "C" bool selfInstHitRect(float* px, float* py, float* pw, float* ph);


// VM 检测（dx11_context.cpp）— 决定窗口是否带 WS_EX_NOREDIRECTIONBITMAP
#include "dx11_context.h"



#ifndef LWA_ALPHA
#define LWA_ALPHA 0x00000002
#endif

#ifndef WS_EX_NOREDIRECTIONBITMAP
#define WS_EX_NOREDIRECTIONBITMAP 0x00200000L
#endif

// ============================================================================
// 全局变量
// ============================================================================
HWND g_hwnd = nullptr;

bool platformWindowIsForeground() {
    return g_hwnd && GetForegroundWindow() == g_hwnd;
}

static float g_dpiScale = 1.0f;
// 快速渲染模式 UPLW 呈现资源 (presentFastUplw 内部管理)
HDC g_uplwDC = nullptr;
void* g_uplwBits = nullptr;
void presentFastUplw(uint8_t* bgra);

// ============================================================================
// DPI 感知 + 缩放
// ============================================================================
#ifndef DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2
#define DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2 ((HANDLE)-4)
#endif
#ifndef MDT_EFFECTIVE_DPI
#define MDT_EFFECTIVE_DPI 0
#endif

void enableDpiAwareness() {
    // Win10 1703+: Per-Monitor V2（推荐）
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    if (user32) {
        using PFN = BOOL(WINAPI*)(HANDLE);
        if (auto fn = (PFN)GetProcAddress(user32, "SetProcessDpiAwarenessContext")) {
            if (fn(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2)) {
                refreshDpiScale(nullptr);
                dbgPrint("[dpi] Per-Monitor V2, scale=%.2f\n", g_dpiScale);
                return;
            }
        }
    }
    // Win8.1+: Per-Monitor
    HMODULE shcore = LoadLibraryW(L"shcore.dll");
    if (shcore) {
        using PFN = HRESULT(WINAPI*)(int);
        if (auto fn = (PFN)GetProcAddress(shcore, "SetProcessDpiAwareness")) {
            if (SUCCEEDED(fn(2 /* PROCESS_PER_MONITOR_DPI_AWARE */))) {
                refreshDpiScale(nullptr);
                dbgPrint("[dpi] Per-Monitor, scale=%.2f\n", g_dpiScale);
                FreeLibrary(shcore);
                return;
            }
        }
        FreeLibrary(shcore);
    }
    // 旧系统回退
    SetProcessDPIAware();
    refreshDpiScale(nullptr);
    dbgPrint("[dpi] System DPI Aware, scale=%.2f\n", g_dpiScale);
}

float refreshDpiScale(HWND hwnd) {
    UINT dpiX = 96;
    HMONITOR mon = hwnd
        ? MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST)
        : MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    HMODULE shcore = LoadLibraryW(L"shcore.dll");
    if (shcore) {
        using PFN = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
        if (auto fn = (PFN)GetProcAddress(shcore, "GetDpiForMonitor")) {
            UINT x = 96, y = 96;
            if (SUCCEEDED(fn(mon, MDT_EFFECTIVE_DPI, &x, &y)) && x > 0)
                dpiX = x;
        }
        FreeLibrary(shcore);
    } else {
        HDC hdc = GetDC(nullptr);
        if (hdc) {
            dpiX = (UINT)GetDeviceCaps(hdc, LOGPIXELSY);
            ReleaseDC(nullptr, hdc);
        }
    }
    g_dpiScale = (float)dpiX / 96.0f;
    if (g_dpiScale < 0.5f) g_dpiScale = 1.0f;
    return g_dpiScale;
}

float dpiScale() { return g_dpiScale; }
float dpi(float logicalPx) { return logicalPx * g_dpiScale; }
int dpii(int logicalPx) {
    return (int)(logicalPx * g_dpiScale + (logicalPx >= 0 ? 0.5f : -0.5f));
}

// 用于 UpdateLayeredWindow 的离屏 DC — 双缓冲防止撕裂
static HDC g_offscreenDC[2] = {nullptr, nullptr};
static HBITMAP g_offscreenBmp[2] = {nullptr, nullptr};
static void* g_offscreenBits[2] = {nullptr, nullptr};
static int g_dcIdx = 0;

// ============================================================================
// Unicode argv
// ============================================================================
std::vector<std::string> getUtf8Argv() {
    std::vector<std::string> result;
    int argc = 0;
    LPWSTR* wargv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (wargv) {
        for (int i = 0; i < argc; i++) {
            int len = WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, nullptr, 0, nullptr, nullptr);
            if (len > 0) {
                std::string s(len - 1, 0);
                WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, s.data(), len, nullptr, nullptr);
                result.push_back(s);
            }
        }
        LocalFree(wargv);
    }
    return result;
}

// ============================================================================
// (#2545) Wine 环境检测 — Linux wine 跑 Windows 版 fcc.exe 的兼容层判定。
// ntdll!wine_get_version 仅 wine 存在（原生 Windows ntdll 无此导出），
// GetProcAddress 探测失败即非 wine，零副作用；版本串为 wine 内部静态缓冲
// （进程内常驻可缓存）。首次调用后缓存，线程安全（幂等同值）。
// ============================================================================
static bool s_wineProbed = false;
static bool s_isWine = false;
static const char* s_wineVersion = nullptr;

bool fccRunningUnderWine() {
    if (!s_wineProbed) {
        s_wineProbed = true;
        HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        if (ntdll) {
            typedef const char* (WINAPI *PFN_wine_get_version)(void);
            PFN_wine_get_version pfn =
                (PFN_wine_get_version)GetProcAddress(ntdll, "wine_get_version");
            if (pfn) {
                s_isWine = true;
                s_wineVersion = pfn();
            }
        }
    }
    return s_isWine;
}

const char* fccWineVersion() {
    fccRunningUnderWine();
    return s_wineVersion;
}

// ============================================================================
// 单实例强制（速退开启实例总是被终止；驻留实例仅在 killResident=false 时受保护）
// killResident=true = 严格单实例（未勾选"允许多开"）— 驻留实例一并终止,
//        保留新的关闭老的; 壁纸模式/截屏/插件忙碌实例仍受保护不受影响。
// (#3509) 音乐模式实例(fcc_music_mode)不共享判定：非音乐启动不杀之
//        （音乐互杀由 killMusicInstances 承担）。调用方均为非音乐启动。
// 注意：仅当目标进程与本进程的 exe 完整路径相同时才视为"同一实例"。
//       不同路径（例如 D:\work\fcc\build\debug\FanSeeSee.exe 与发布版安装路径）互不影响。
// ============================================================================
static bool getProcessFullPath(HANDLE hProc, wchar_t* buf, DWORD bufCnt) {
    // QueryFullProcessImageNameW: Vista+, kernel32 (PROCESS_QUERY_LIMITED_INFORMATION)
    return QueryFullProcessImageNameW(hProc, 0, buf, &bufCnt) != FALSE;
}

void killExistingInstance(bool killResident) {
    DWORD myPid = GetCurrentProcessId();
    // 本进程 exe 完整路径（用于路径比较；不同构建/安装路径互不杀）
    wchar_t myPath[MAX_PATH] = {};
    {
        HANDLE hSelf = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, myPid);
        if (hSelf) {
            getProcessFullPath(hSelf, myPath, MAX_PATH);
            CloseHandle(hSelf);
        }
        if (myPath[0] == 0) GetModuleFileNameW(nullptr, myPath, MAX_PATH);
    }
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap != INVALID_HANDLE_VALUE) {
        PROCESSENTRY32W pe = {};
        pe.dwSize = sizeof(pe);
        if (Process32FirstW(snap, &pe)) {
            do {
                // (#3494) 主程序映像名 FanSeeSee.exe(改名见 app_names.h); 同目录的命令行代理
                // fcc.exe 不参与单实例(它是本进程的父进程)。
                if (_wcsicmp(pe.szExeFile, appname::kMainExeW) == 0 && pe.th32ProcessID != myPid) {
                    // 仅当目标进程 exe 完整路径与本进程相同才视为"同一实例"
                    // 不同路径（开发版 vs 发布版，不同构建目录）互不干扰
                    wchar_t theirPath[MAX_PATH] = {};
                    HANDLE hQ = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pe.th32ProcessID);
                    if (hQ) {
                        getProcessFullPath(hQ, theirPath, MAX_PATH);
                        CloseHandle(hQ);
                    }
                    if (myPath[0] && theirPath[0] &&
                        _wcsicmp(myPath, theirPath) != 0) {
                        dbgPrint("[fcc] 跳过不同路径实例 PID=%lu (%ls)\n",
                                 pe.th32ProcessID, theirPath);
                        continue;
                    }
                    // (#3355) gen-thumb 缩略图生成进程保护：无头进程无窗口属性,
                    // 命名事件探测(进程退出自动销毁) → 跳过, 避免误杀后台生成
                    if (fccGenThumbProtectedPid(pe.th32ProcessID)) {
                        dbgPrint("[fcc] 跳过 gen-thumb 进程 PID=%lu\n", pe.th32ProcessID);
                        continue;
                    }
                    // 桌面背景进程：PID 文件保护（WorkerW 子窗口时 FindWindow 找不到）
                    if (desktopWallpaperIsProtectedPid(pe.th32ProcessID)) {
                        dbgPrint("[fcc] 跳过桌面背景实例 PID=%lu\n", pe.th32ProcessID);
                        continue;
                    }
                    // 截屏进程保护：fccScreenshotClass 窗口存在时跳过
                    if (FindWindowW(L"fccScreenshotClass", nullptr) != nullptr &&
                        GetWindowThreadProcessId(FindWindowW(L"fccScreenshotClass", nullptr), nullptr) == pe.th32ProcessID) {
                        dbgPrint("[fcc] 跳过截屏进程 PID=%lu\n", pe.th32ProcessID);
                        continue;
                    }
                    // 检查目标进程是否受保护（插件忙碌/壁纸始终保护；驻留仅非严格模式保护）
                    bool isProtected = false;
                    HWND hw = nullptr;
                    while ((hw = FindWindowExW(nullptr, hw, L"fccWindow", nullptr)) != nullptr) {
                        DWORD wndPid = 0;
                        GetWindowThreadProcessId(hw, &wndPid);
                        if (wndPid != pe.th32ProcessID) continue;
                        // 速退关闭(驻留): killResident=true(严格单实例)时不再受保护
                        if (!killResident && GetPropW(hw, L"fcc_resident")) { isProtected = true; break; }
                        // (#3509) 音乐模式实例不共享单实例判定：非音乐启动不杀音乐实例
                        if (GetPropW(hw, L"fcc_music_mode")) { isProtected = true; break; }
                        // 插件忙碌（任意 fcc_plugin_* 属性）
                        if (GetPropW(hw, L"fcc_plugin_busy")) { isProtected = true; break; }
                        // 桌面背景模式：不被其他 fcc 进程替代/杀死（任何模式下保护）
                        if (GetPropW(hw, L"fcc_desktop_mode")) { isProtected = true; break; }
                        // (#3415) 托盘模式：缩小为托盘图标的实例任何模式下保护
                        if (GetPropW(hw, L"fcc_tray_mode")) { isProtected = true; break; }
                        // (#17066) fcc 代理实例(--allow-multi): 不参与多实例判定, 不杀也不被杀
                        if (GetPropW(hw, L"fcc_cli_proxy")) { isProtected = true; break; }
                    }
                    if (isProtected) {
                        dbgPrint("[fcc] 跳过受保护实例 PID=%lu\n", pe.th32ProcessID);
                        continue;
                    }
                    HANDLE hProc = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pe.th32ProcessID);
                    if (hProc) {
                        TerminateProcess(hProc, 0);
                        WaitForSingleObject(hProc, 2000);
                        CloseHandle(hProc);
                        dbgPrint("[fcc] 已终止旧实例 PID=%lu%s\n", pe.th32ProcessID,
                                 killResident ? " (严格单实例)" : "");
                    }
                }
            } while (Process32NextW(snap, &pe));
        }
        CloseHandle(snap);
    }
}

// ============================================================================
// (#3355) gen-thumb 缩略图生成进程单实例保护
// 生成进程无头(无 fccWindow 窗口), 现有窗口属性/PID文件保护覆盖不到 → 新启动
// fcc.exe 实例的 killExistingInstance 会误杀它(缓存未写回, 缩略图永不出图)。
// 自保: 启动时创建命名事件 Local\FccGenThumb_<pid> 并持有句柄; 内核对象随进程
// 退出自动销毁 → 无陈旧标记、无 PID 复用误判、天然支持并发生成。
// ============================================================================
static std::wstring genThumbEventNameW(DWORD pid) {
    return L"Local\\FccGenThumb_" + std::to_wstring((unsigned long)pid);
}

void fccGenThumbMarkSelf() {
    std::wstring name = genThumbEventNameW(GetCurrentProcessId());
    HANDLE h = CreateEventW(nullptr, FALSE, FALSE, name.c_str());
    // 故意泄漏句柄: 进程生命周期内保持打开(无句柄时命名对象立即销毁);
    // 进程退出 OS 回收 → 事件自动消失, 保护自动解除
    (void)h;
}

bool fccGenThumbProtectedPid(DWORD pid) {
    if (pid == 0) return false;
    std::wstring name = genThumbEventNameW(pid);
    HANDLE h = OpenEventW(SYNCHRONIZE, FALSE, name.c_str());
    if (!h) return false;  // 事件不存在 → 非 gen-thumb 进程(或已退出)
    CloseHandle(h);
    return true;
}

// ============================================================================
// GPU驱动初始化串行锁(#2108) — 命名互斥对象" FCC gpu init serialize"
// 同名内核对象跨进程+同进程多线程均生效。NV驱动对GL ctx创建有全局串行锁:
// 并发GL窗口创建无界排队(实测双开GL CreateWindow 11.6s; 编译风暴下无并行
// fcc也>20s未返回 → "鱼十几秒~2分钟"+双开忙碌光标十几秒根因)。fcc全部GL
// ctx创建(含热重载bg共享窗口)进本锁 → 启动初始化串行化, 有界等待超时照跑
// (临界区=短窗口创建~40-300ms, 永不死锁)。D3D11CreateDevice刻意不入锁
// (设备创建实测仅~200-300ms, 入锁把有特效图出图推后~300ms破650ms目标)。
// ============================================================================
static HANDLE g_hGpuInitLock = nullptr;

bool gpuInitLockAcquire(DWORD timeoutMs) {
    if (!g_hGpuInitLock) {
        g_hGpuInitLock = CreateMutexW(nullptr, FALSE, L"FccGpuInitLock");
        if (!g_hGpuInitLock) return false;  // 创建失败: 不阻塞启动, 无锁直跑
    }
    return WaitForSingleObject(g_hGpuInitLock, timeoutMs) == WAIT_OBJECT_0;
}

void gpuInitLockRelease() {
    if (g_hGpuInitLock) ReleaseMutex(g_hGpuInitLock);  // 仅持锁线程调用(成对)
}

// ============================================================================
// 目录级跨实例互斥(#2217) — 语义见 platform_win32.h 声明处注释。
// ============================================================================
static std::wstring fccDirMutexName(const char* suffix) {
    // exe所在目录(小写化, 文件系统大小写不敏感) FNV-1a → 同目录同名锁
    wchar_t exePath[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    const wchar_t* slash = wcsrchr(exePath, L'\\');
    std::wstring dir = slash ? std::wstring(exePath, (size_t)(slash - exePath)) : L"";
    for (auto& c : dir) c = (wchar_t)towlower(c);
    uint64_t h = 0xcbf29ce484222325ULL;
    for (wchar_t c : dir) {
        h ^= (uint8_t)(c & 0xff); h *= 0x100000001b3ULL;
        h ^= (uint8_t)(c >> 8);   h *= 0x100000001b3ULL;
    }
    char name[96];
    snprintf(name, sizeof(name), "Local\\Fcc%s_%016llx",
             suffix, (unsigned long long)h);
    return std::wstring(name, name + strlen(name));  // 全ASCII安全
}

// #2228 退出中标志(声明见platform_win32.h) — hot_reload::shutdown置位。
std::atomic<bool> g_fccExiting{false};

void* fccDirMutexAcquire(const char* suffix, DWORD timeoutMs) {
    if (!suffix || !suffix[0]) return nullptr;
    HANDLE h = CreateMutexW(nullptr, FALSE, fccDirMutexName(suffix).c_str());
    if (!h) return nullptr;   // 创建失败: 无锁直跑(锁是串行优化非正确性前提)
    DWORD start = GetTickCount();
    for (;;) {
        // #2228 退出中: 立即放弃等锁(退出排空有界化, 调用方降级跑旧版)
        if (g_fccExiting.load()) {
            CloseHandle(h);
            return nullptr;
        }
        // 泵消息(仅当队首不是WM_QUIT): 主线程等锁窗口不失响应; 非GUI线程
        // PeekMessage取不到消息立即返回, 无害。WM_QUIT留在队列不dispatch
        // (主流程消息循环稍后自取, 不吞退出消息)。
        MSG probe;
        if (!PeekMessageW(&probe, nullptr, WM_QUIT, WM_QUIT, PM_NOREMOVE)) {
            MSG msg;
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
        }
        DWORD waited = GetTickCount() - start;
        DWORD remain = (waited >= timeoutMs) ? 0 : (timeoutMs - waited);
        DWORD r = MsgWaitForMultipleObjects(1, &h, FALSE, remain, QS_ALLINPUT);
        if (r == WAIT_OBJECT_0 || r == WAIT_ABANDONED)
            return h;                          // 获得锁(ABANDONED=持锁进程已死)
        if (r == WAIT_TIMEOUT) {               // 超时: 降级, 调用方无锁直跑
            CloseHandle(h);
            return nullptr;
        }
        // r == WAIT_OBJECT_0+1 (有消息) → 循环头部泵消息后继续等
    }
}

void fccDirMutexRelease(void* p) {
    HANDLE h = (HANDLE)p;
    if (!h) return;
    ReleaseMutex(h);   // 仅持锁线程调用(成对)
    CloseHandle(h);
}

// ============================================================================
// #9640 GL窗口创建阶段门 — 语义见 platform_win32.h 声明处注释。
// 惰性创建 manual-reset 事件(首个调用者创建, 全局共享); 未标记时等待方
// 有界阻塞, 标记后恒立即返回。
// ============================================================================
static HANDLE glWinPhaseEvent() {
    static HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    return ev;
}
void glWindowPhaseMarkDone() {
    HANDLE ev = glWinPhaseEvent();
    if (ev) SetEvent(ev);
}
bool glWindowPhaseWait(DWORD maxMs) {
    HANDLE ev = glWinPhaseEvent();
    if (!ev) return false;  // 事件创建失败: 不阻塞调用方
    return WaitForSingleObject(ev, maxMs) == WAIT_OBJECT_0;
}
bool glWindowPhaseDone() {
    HANDLE ev = glWinPhaseEvent();
    return ev && WaitForSingleObject(ev, 0) == WAIT_OBJECT_0;
}

// #9640 GL初始化风暴计数 — 语义见 platform_win32.h 声明处注释。
static std::atomic<int> s_glStorm{0};
void glStormBegin() { s_glStorm.fetch_add(1, std::memory_order_acq_rel); }
void glStormEnd() { s_glStorm.fetch_sub(1, std::memory_order_acq_rel); }
bool glStormActive() {
    return s_glStorm.load(std::memory_order_acquire) > 0 || !glWindowPhaseDone();
}

// ============================================================================
// 音乐模式单实例：终止其他音乐模式的 FanSeeSee.exe 进程（即使速退关闭(驻留)也终止）
// 注意：同样要求 exe 完整路径相同，避免开发版/发布版相互干扰
// ============================================================================
void killMusicInstances() {
    DWORD myPid = GetCurrentProcessId();
    // 本进程 exe 完整路径
    wchar_t myPath[MAX_PATH] = {};
    {
        HANDLE hSelf = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, myPid);
        if (hSelf) {
            getProcessFullPath(hSelf, myPath, MAX_PATH);
            CloseHandle(hSelf);
        }
        if (myPath[0] == 0) GetModuleFileNameW(nullptr, myPath, MAX_PATH);
    }
    HWND hw = nullptr;
    while ((hw = FindWindowExW(nullptr, hw, L"fccWindow", nullptr)) != nullptr) {
        DWORD wndPid = 0;
        GetWindowThreadProcessId(hw, &wndPid);
        if (wndPid == myPid || wndPid == 0) continue;
        // 只终止标记了 fcc_music_mode 的实例
        if (!GetPropW(hw, L"fcc_music_mode")) continue;
        // 桌面背景进程即使是音乐模式也不杀
        if (GetPropW(hw, L"fcc_desktop_mode")) continue;
        if (desktopWallpaperIsProtectedPid(wndPid)) continue;
        // 不同 exe 路径的实例互不干扰（开发版 vs 发布版）
        wchar_t theirPath[MAX_PATH] = {};
        HANDLE hQ = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, wndPid);
        if (hQ) {
            getProcessFullPath(hQ, theirPath, MAX_PATH);
            CloseHandle(hQ);
        }
        if (myPath[0] && theirPath[0] && _wcsicmp(myPath, theirPath) != 0) {
            dbgPrint("[fcc] 跳过不同路径音乐实例 PID=%lu (%ls)\n", wndPid, theirPath);
            continue;
        }
        HANDLE hProc = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, wndPid);
        if (hProc) {
            TerminateProcess(hProc, 0);
            WaitForSingleObject(hProc, 2000);
            CloseHandle(hProc);
            dbgPrint("[fcc] 已终止音乐模式实例 PID=%lu\n", wndPid);
        }
    }
}

// ============================================================================
// 鼠标穿透：SetWindowRgn 精确命中区域 + 阴影带 WS_EX_TRANSPARENT 开关
// updateWindowHitRegion构建两套区域:
//   SetWindowRgn 区域(渲染+命中裁剪, 含阴影) + s_interactiveRgn(真实交互,
//   不含阴影带; 手势期间临时并入阴影带)
// 区域外鼠标穿透到桌面; 阴影带在区域内但通过 WS_EX_TRANSPARENT 命中跳过
// 同样穿透到桌面(窗口已标记 WS_EX_LAYERED+SLWA(255), 见 createLayeredWindow)
//
// EqualRgn优化: SetWindowRgn只在区域真正变化时调用
// 图片静止时区域不变→跳过SetWindowRgn→避免DWM每帧重组合
// 拖拽/动画时区域变化→正常调用SetWindowRgn
// ============================================================================
static HRGN s_interactiveRgn = nullptr;  // 真实交互区域(不含阴影带, 手势期间并入), 供fccIsPointInteractive+穿透开关
static HRGN s_lastSetRgn = nullptr;  // 上次SetWindowRgn的区域，用于EqualRgn对比
HRGN getInteractiveRgn() { return s_interactiveRgn; }

// (#2220) 交互区域矩形快照 — 快速渲染模式 UPLW 呈现前按区域提升 alpha≥1。
// ULW 层窗口的 OS 级命中测试(WindowFromPoint/点击/滚轮投递)按[已呈现位图]的
// 逐像素 alpha: alpha=0 → 穿透到下层窗口。区域(每帧更新, 权威)与内容 alpha
// 脱节 = 交互死角: 信息栏隐藏后顶部 8px 触发条 alpha=0 → 贴顶悬停永远无法
// 唤醒; UI 刚出现的 33ms 呈现窗内点击穿透 — "第一次点击无反应, 第二次点击
// 才执行第一次的操作"根因(点击被路由到下层 Explorer 等窗口)。
// 主线程调用(与 updateWindowHitRegion/dx11Present 同线程, 无需加锁)。
int fccInteractiveRectsSnapshot(RECT* out, int maxRects) {
    if (!out || maxRects <= 0 || !s_interactiveRgn) return 0;
    DWORD need = GetRegionData(s_interactiveRgn, 0, nullptr);
    if (need < sizeof(RGNDATAHEADER)) return 0;
    static RGNDATA* s_buf = nullptr;
    static DWORD s_bufCap = 0;
    if (need > s_bufCap) {
        RGNDATA* nb = (RGNDATA*)realloc(s_buf, need);
        if (!nb) return 0;
        s_buf = nb;
        s_bufCap = need;
    }
    if (GetRegionData(s_interactiveRgn, s_bufCap, s_buf) == 0) return 0;
    int n = (int)s_buf->rdh.nCount;
    if (n > maxRects) n = maxRects;
    memcpy(out, s_buf->Buffer, (size_t)n * sizeof(RECT));
    return n;
}

// SetWindowRgn 的 DWM 同步会等 GPU. 着色器编译/phys 占着驱动时, 在主线程
// 调用会把消息泵卡住(拖图、点其他程序都停). 区域本身始终是当前图片矩形
// (含阴影/面板), 图片外穿透; 不扩成全屏.
// 侧线程只负责这次调用: 主线程把最新区域交过来就返回, 拖动中的新位置覆盖
// 尚未提交的那份, 避免排队一串过期矩形.
static std::mutex s_rgnApplyMtx;
static HRGN s_rgnPending = nullptr;
static bool s_rgnApplying = false;
// (#2557) 在飞应用代次+开始时刻 — SetWindowRgn的DWM同步可能长时间不返回,
// 单发线程模型下s_rgnApplying恒true=区域永久冻结。看门狗1.5s判卡死, 代次
// 递增废弃旧线程并由新线程接管; 旧线程醒来发现代次失效退出。
static uint64_t s_rgnApplyGen = 0;
static double s_rgnApplyStartT = 0;
// (#2354) SetWindowRgn DWM 同步等 GPU 的实际应用延迟 EMA(秒) — 侧线程记录,
// 主线程拖动包络窗口据此自适应(xin 核显+特效尖峰 50-421ms, 固定 0.5s 不够)。
static std::atomic<double> s_rgnApplyEma{0.0};

static void hitRgnApplyLoop(uint64_t gen) {
    for (;;) {
        HRGN rgn = nullptr;
        {
            std::lock_guard<std::mutex> lk(s_rgnApplyMtx);
            if (gen != s_rgnApplyGen) {
                // 代次失效: 看门狗已判定本线程卡死并由新线程接管。
                // 本线程不再持有任何所有权(pending归新线程), 直接退出。
                s_rgnApplying = false;   // 仅当本线程是最后活者时才可能到这里
                return;
            }
            rgn = s_rgnPending;
            s_rgnPending = nullptr;
            if (!rgn) { s_rgnApplying = false; return; }
        }
        // (#10573) 应用耗时观测: SetWindowRgn 的 DWM 同步等 GPU, 驱动积压时
        // 百ms级 → 拖动中应用区域滞后于已呈现图片(轨迹包络补偿的依据)。
        double t0 = platformGetTime();
        BOOL ok = g_hwnd ? SetWindowRgn(g_hwnd, rgn, FALSE) : FALSE;
        double ms = (platformGetTime() - t0) * 1000.0;
        // (#2354) 应用延迟 EMA(秒, α=1/4) — 供主线程包络窗口自适应;
        // 过滤 <1ms 空闲提交噪声(wire-up 无 DWM 等待时微秒级)
        if (ok && ms > 1.0) {
            double e = s_rgnApplyEma.load(std::memory_order_relaxed);
            s_rgnApplyEma.store(e + 0.25 * (ms * 1e-3 - e),
                                std::memory_order_relaxed);
        }
        if (!ok) {
            DeleteObject(rgn);
            dbgPrint("[Rgn] SetWindowRgn 失败 err=%lu\n", GetLastError());
        }
        else {
            static double s_lastSlowLog = -1e9;
            if (ms > 50.0 && platformGetTime() - s_lastSlowLog > 1.0) {
                s_lastSlowLog = platformGetTime();
                dbgPrint("[Rgn] SetWindowRgn %.0fms (DWM同步等GPU, 拖动滞后来源)\n",
                         ms);
            }
        }
    }
}

static void queueWindowRgn(HRGN targetRgn) {
    bool start = false;
    double now = platformGetTime();
    {
        std::lock_guard<std::mutex> lk(s_rgnApplyMtx);
        if (s_rgnPending) DeleteObject(s_rgnPending);
        s_rgnPending = targetRgn;
        // (#2557) 看门狗: 在飞应用超1.5s视为卡死 — 代次递增废弃旧线程起新线程
        if (s_rgnApplying && (now - s_rgnApplyStartT) > 1.5) {
            dbgPrint("[Rgn] 应用线程卡死%.1fs, 新线程接管\n",
                     now - s_rgnApplyStartT);
            s_rgnApplying = false;
        }
        if (!s_rgnApplying) {
            s_rgnApplying = true;
            s_rgnApplyStartT = now;
            ++s_rgnApplyGen;
            start = true;
        }
    }
    if (start)
        fcc::threads::spawn("win/rgn-apply", [gen = s_rgnApplyGen] { hitRgnApplyLoop(gen); });   // #3115: 命名注册（代次弃用逻辑保留）
}

// 旧路径用该标记跳过 SetWindowRgn, 拖图时裁剪停在旧矩形. 区域现已照常提交.
void setHitRgnDeferred(bool) {}

// 使EqualRgn缓存失效 — gate期间跳过的SetWindowRgn在gate解除后
// 若区域恰不再变化将被永久漏设(区域陈旧=鼠标穿透错位), 强制下一帧补设一次
void invalidateHitRegionCache() {
    if (s_lastSetRgn) { DeleteObject(s_lastSetRgn); s_lastSetRgn = nullptr; }
}

// (#17066) fcc 代理实例标记(--allow-multi): main_startup 设置, 窗口创建后置
// fcc_cli_proxy 属性, killExistingInstance 据此跳过(不杀也不被杀)。
bool g_cliProxyInstance = false;

void setResidentMode(bool enabled) {
    if (!g_hwnd) return;
    if (enabled) {
        SetPropW(g_hwnd, L"fcc_resident", (HANDLE)1);
        dbgPrint("[速退关闭] 已启用\n");
    } else {
        RemovePropW(g_hwnd, L"fcc_resident");
        dbgPrint("[速退关闭] 已禁用\n");
    }
}

void updateMousePassthrough(bool mouseOnImage) {
    // 不再使用 — 由 updateWindowHitRegion 替代
}

// 更新窗口交互区域: 图片+信息栏+面板, 区域外鼠标穿透
// 两套区域语义:
//   targetRgn → SetWindowRgn: 渲染+命中的窗口裁剪区域(DComp窗口区域同时
//   裁剪渲染和命中), 图片矩形含阴影边距(软矩形)保住阴影渲染;
//   s_interactiveRgn → fccIsPointInteractive: 真实可交互区域(图片硬矩形,
//   不含阴影带), 同时驱动函数末尾的阴影带鼠标穿透开关(WS_EX_TRANSPARENT)。
static bool hwndInTopmostBand(HWND h);  // 定义见 applyAlwaysOnTop 上方

void updateWindowHitRegion() {
    if (!g_hwnd) return;

    // (#3535) 顶置 band 不变量: 窗口实际 band(WS_EX_TOPMOST 位)必须等于有效
    // 开关 imageAlwaysOnTop()(信息栏显示/切换的同一真值)。置顶只在离散事件点
    // 同步(启动/切换/换图), band 被外部迁移(owned 对话框、系统、启动期本图
    // "设置"覆盖晚于启动同步生效等)后无任何回收 → "开关为开却未顶置"。
    // 每帧核对, 仅失配时经统一入口归位一次(1s 限频: owned TOPMOST overlay
    // 存在时 NOTOPMOST 对 owner 无效, 防逐帧空转); 隐藏/最小化/壁纸模式不动。
    if (IsWindowVisible(g_hwnd) && !IsIconic(g_hwnd) &&
        !desktopWallpaperIsActive()) {
        const bool wantTop = imageAlwaysOnTop();
        const bool isTop = hwndInTopmostBand(g_hwnd);
        if (wantTop != isTop) {
            static DWORD s_lastTopHeal = 0;
            const DWORD now = GetTickCount();
            if (now - s_lastTopHeal >= 1000) {
                s_lastTopHeal = now;
                LOGI("[顶置] band失配自愈: 开关=%d 实际=%d\n", (int)wantTop, (int)isTop);
                applyAlwaysOnTop();
            }
        }
    }

    // (#2573闪烁根修) 媒体几何未就绪(dimsLoaded=false)时禁止提交窗口区域。
    // 根因(DWM级桌面复制帧级实锤): 此期区域=仅顶部条(8px)∪信息栏(40px),
    // 不含图片矩形 — 经侧线程 SetWindowRgn 异步应用(DWM同步等GPU 50-70ms),
    // 完成时刻与首帧上屏交错时窗口被裁成横条 = 画面消失露出桌面, 直到
    // 含图区域应用完成才恢复(实测33ms消失/33ms恢复的启动闪烁)。视频路径
    // 无WARP先行, #2345 的 warpboot 守卫不覆盖 → 曾裸奔。未就绪期窗口尚无
    // 可见内容, 区域裁剪无视觉意义; dimsLoaded=true 后首个含图区域一次性
    // 应用, 无缝。
    // (#3036风主令#15432) 密码框显示中必须继续提交: 锁定态(加密档未解锁,
    // 无图 dimsLoaded=false)早退 → 窗口区域恒为初始全屏 = 整屏截获鼠标,
    // 用户无法点击其他应用("密码框独占被困")。密码框rect经下方"所有可见
    // ImGui窗口并入hitRgn"自动收集, 区域外穿透桌面/下层窗口。图片区域段
    // 自带 dimsLoaded 守卫, 无图时安全跳过。
    if (!g_viewer.dimsLoaded && !fcpui::pwdDialogActive())
        return;

    // 鼠标手势进行中(任一键按住): 阴影带保持交互语义(曲线点拖拽/绘制可跨带),
    // 并冻结穿透开关 — 见函数末尾"阴影带鼠标穿透开关"
    // (#3049) 统一事件系统电平(消息驱动真值+对账兜底), 与宿主拖拽判定同源
    bool btnHeld = inputcore::mouseDown(VK_LBUTTON) ||
                   inputcore::mouseDown(VK_RBUTTON) ||
                   inputcore::mouseDown(VK_MBUTTON) ||
                   inputcore::mouseDown(VK_XBUTTON1) ||
                   inputcore::mouseDown(VK_XBUTTON2);

    HRGN hitRgn = CreateRectRgn(0, 0, 0, 0);

    // 顶部信息栏触发条：始终存在（即使信息栏隐藏），
    // 保证鼠标贴近屏幕顶部边缘(kInfoBarTopEdgeH 贴顶触发)时
    // 能被检测到 → 触发显示信息栏
    {
        HRGN topStrip = CreateRectRgn(0, 0, (int)g_viewer.screenW, (int)kInfoBarTopEdgeH);
        CombineRgn(hitRgn, hitRgn, topStrip, RGN_OR);
        DeleteObject(topStrip);
    }

    // 图片区域 — hitRgn 并入硬矩形(无阴影边距): 阴影带不参与鼠标交互;
    // 软矩形(+shadowPx)只并入 SetWindowRgn 区域保住阴影渲染
    // 图片隐藏模式 — 图片与阴影均不渲染，命中区域同步排除
    // （鼠标穿透到桌面/下层窗口；全屏粒子 overlay 是独立窗口不受影响）
    int softX1 = 0, softY1 = 0, softX2 = 0, softY2 = 0;
    bool softValid = false;
    // (#10573) 拖动区域滞后补偿包络 — 见下方轨迹记录处注释
    int envX1 = 0, envY1 = 0, envX2 = 0, envY2 = 0;
    bool envValid = false;
    if (g_viewer.dimsLoaded && !g_viewer.imageHidden) {
        // (#2957 #15089) 显示区域统一口径 viewerImageAreaScreen — 编辑器态含文档
        // 画布旋转/翻转标记(标记在 ctx.canvasRot, 编辑态 v.rotation 恒0); 原按
        // v.rotation 的重复公式在编辑态给出未旋转矩形 → SetWindowRgn/命中区把
        // 旋转后画布超出该矩形的部分裁掉(显示残缺)
        float al = 0, at = 0, ar = 0, ab = 0;
        bool areaOk = viewerImageAreaScreen(al, at, ar, ab);
        float cx = (al + ar) * 0.5f;
        float cy = (at + ab) * 0.5f;
        float bbHalfW = (ar - al) * 0.5f;   // 显示AABB半宽高(含旋转)
        float bbHalfH = (ab - at) * 0.5f;
        // 未旋转显示半宽高 — 曲线锚点归一化→屏幕映射(normalizedToScreen)自行旋转
        float halfW = g_viewer.baseW * g_viewer.scale * 0.5f;
        float halfH = g_viewer.baseH * g_viewer.scale * 0.5f;
        // imageShadowEnabled()=本图"设置"覆盖优先(与渲染一致)
        float shadowPx = imageShadowEnabled() ? (g_config.shadowBlur + g_config.shadowSpread) : 0.0f;
        // 快速渲染模式禁用阴影 → 命中区域也不含阴影边距(与渲染一致)
        if (g_fastRenderMode) shadowPx = 0.0f;
        // 自适应画质降级第1档阴影关闭 → 命中区域同步(与渲染一致)
        if (aq::shadowOff()) shadowPx = 0.0f;
        // 硬矩形: 图片AABB(交互区域)
        int hx1 = std::max(0, (int)(cx - bbHalfW));
        int hy1 = std::max(0, (int)(cy - bbHalfH));
        int hx2 = std::min((int)g_viewer.screenW, (int)(cx + bbHalfW));
        int hy2 = std::min((int)g_viewer.screenH, (int)(cy + bbHalfH));
        if (areaOk && hx2 > hx1 && hy2 > hy1) {
            HRGN imgRgn = CreateRectRgn(hx1, hy1, hx2, hy2);
            CombineRgn(hitRgn, hitRgn, imgRgn, RGN_OR);
            DeleteObject(imgRgn);
        }
        // 软矩形: 图片AABB+阴影边距(仅渲染保留, 不进交互区域)
        softX1 = std::max(0, (int)(cx - bbHalfW - shadowPx));
        softY1 = std::max(0, (int)(cy - bbHalfH - shadowPx));
        softX2 = std::min((int)g_viewer.screenW, (int)(cx + bbHalfW + shadowPx));
        softY2 = std::min((int)g_viewer.screenH, (int)(cy + bbHalfH + shadowPx));
        softValid = areaOk && (softX2 > softX1 && softY2 > softY1);

        // (#10573) 拖动区域滞后补偿: SetWindowRgn 由侧线程异步提交, 其 DWM
        // 同步等 GPU, 驱动积压时(Intel核显+特效)百ms级 → 应用区域落后本帧
        // 已呈现的图片位置, DComp 窗口区域同时裁剪渲染 → 拖动中图片边缘被
        // 旧区域裁掉(显示不完整)。补偿: 记录软矩形近 kRgnTraceWin 轨迹, 窗口
        // 期内有位移时 SetWindowRgn 目标并入轨迹包络(任意 ≤窗口期的应用延迟
        // 下图片完整), 静止超过窗口期自然回缩(EqualRgn 静止零开销)。
        // (#2354) 窗口期自适应=clamp(应用延迟EMA×1.5+0.2, 0.5, 1.2)s — xin
        // 实测尖峰421ms逼近固定0.5s(余量不足致周期露旧区); 拖动期(btnHeld)按
        // 轨迹速度前伸预测(×1.8=提交往返+预测), 快拖时区域领先而非落后。
        // s_interactiveRgn 保持精确硬矩形; 空包络带由函数末尾
        // WS_EX_TRANSPARENT 穿透开关直达桌面, 交互语义不变。
        {
            struct TraceRect { double t; float x1, y1, x2, y2; };
            static std::vector<TraceRect> s_trace; // 仅主线程访问
            // (#2354) 自适应包络窗口(秒): 延迟EMA实测反馈, 下限保历史行为
            double kRgnTraceWin = 0.5;
            {
                double ema = s_rgnApplyEma.load(std::memory_order_relaxed);
                double w = ema * 1.5 + 0.2;
                if (w > kRgnTraceWin) kRgnTraceWin = (w > 1.2) ? 1.2 : w;
            }
            double nowT = platformGetTime();
            TraceRect cur{nowT, (float)softX1, (float)softY1,
                          (float)softX2, (float)softY2};
            if (!s_trace.empty() &&
                s_trace.back().x1 == cur.x1 && s_trace.back().y1 == cur.y1 &&
                s_trace.back().x2 == cur.x2 && s_trace.back().y2 == cur.y2) {
                s_trace.back().t = nowT;   // 静止: 刷新时间戳不增样本
            } else {
                s_trace.push_back(cur);
                if (s_trace.size() > 512)   // (#2354) 窗口加大后样本上限同步
                    s_trace.erase(s_trace.begin(),
                                  s_trace.begin() + (s_trace.size() - 512));
            }
            while (s_trace.size() > 1 &&
                   nowT - s_trace.front().t > kRgnTraceWin)
                s_trace.erase(s_trace.begin());
            float ex1 = cur.x1, ey1 = cur.y1, ex2 = cur.x2, ey2 = cur.y2;
            bool swept = false;
            for (const TraceRect &r : s_trace) {
                if (nowT - r.t > kRgnTraceWin)
                    continue;
                if (r.x1 != cur.x1 || r.y1 != cur.y1 ||
                    r.x2 != cur.x2 || r.y2 != cur.y2)
                    swept = true;
                ex1 = std::min(ex1, r.x1);
                ey1 = std::min(ey1, r.y1);
                ex2 = std::max(ex2, r.x2);
                ey2 = std::max(ey2, r.y2);
            }
            // (#2354) 拖动期前伸预测: 最近一个不同轨迹样本的矩形中心速度 ×
            // (窗口期×1.8) — 覆盖侧线程提交往返, 运动方向侧包络前伸(封顶半屏)
            bool led = false;
            if (btnHeld && swept) {
                for (auto it = s_trace.rbegin(); it != s_trace.rend(); ++it) {
                    if (it->x1 == cur.x1 && it->y1 == cur.y1 &&
                        it->x2 == cur.x2 && it->y2 == cur.y2)
                        continue;
                    double dt = cur.t - it->t;
                    if (dt <= 0.02) continue;  // 太近无速度意义, 找更早样本
                    float vx = (((cur.x1 + cur.x2) - (it->x1 + it->x2)) * 0.5f) /
                               (float)dt;
                    float vy = (((cur.y1 + cur.y2) - (it->y1 + it->y2)) * 0.5f) /
                               (float)dt;
                    float leadSec = (float)kRgnTraceWin * 1.8f;
                    float maxLead = std::max(g_viewer.screenW, g_viewer.screenH) * 0.5f;
                    float dx = std::min(std::max(vx * leadSec, -maxLead), maxLead);
                    float dy = std::min(std::max(vy * leadSec, -maxLead), maxLead);
                    if (dx > 0) ex2 += dx; else ex1 += dx;
                    if (dy > 0) ey2 += dy; else ey1 += dy;
                    led = (dx != 0.0f || dy != 0.0f);
                    break;
                }
            }
            if (swept || led) {
                envX1 = std::max(0, (int)ex1);
                envY1 = std::max(0, (int)ey1);
                envX2 = std::min((int)g_viewer.screenW, (int)ceilf(ex2));
                envY2 = std::min((int)g_viewer.screenH, (int)ceilf(ey2));
                envValid = (envX2 > envX1 && envY2 > envY1);
            }
        }

        // #2131 线框编辑模式: 图片AABB外的线框控制点并入命中区域 —
        // 控制点可拖出图片外, 区域外点击透穿到桌面将无法hover/拖动这些点。
        // 仅当锚点抓取矩形[sp±ar]完整落在图片AABB内才跳过(已被图片矩形
        // 真实覆盖); 跨边/贴边外锚点(距边<ar, 恰聚集在图片四角)必须建
        // 矩形, 否则其中心不在任何区域 → 事件穿透桌面。
        // 区域不变时 EqualRgn 缓存跳过 SetWindowRgn → 静止时零开销。
        if (g_overlay.visible) {
            const float ar = g_config.bezierHandleRadius + 4.0f;
            const bool flipH = g_viewer.flipHRendered() && !editor::isEditorActive();
            int merged = 0;
            for (const BezierCurve &cv : g_overlay.currentCurves()) {
                for (const ImVec2 &a : cv.anchors) {
                    ImVec2 sp = normalizedToScreen(
                        a, cx, cy, halfW * 2.0f, halfH * 2.0f,
                        (float)g_viewer.rotation, flipH);
                    if (sp.x - ar >= hx1 && sp.x + ar <= hx2 &&
                        sp.y - ar >= hy1 && sp.y + ar <= hy2)
                        continue;   // 抓取矩形完整在图片AABB内已被覆盖
                    int x1 = std::max(0, (int)(sp.x - ar));
                    int y1 = std::max(0, (int)(sp.y - ar));
                    int x2 = std::min((int)g_viewer.screenW, (int)(sp.x + ar) + 1);
                    int y2 = std::min((int)g_viewer.screenH, (int)(sp.y + ar) + 1);
                    if (x2 > x1 && y2 > y1) {
                        HRGN pr = CreateRectRgn(x1, y1, x2, y2);
                        CombineRgn(hitRgn, hitRgn, pr, RGN_OR);
                        DeleteObject(pr);
                        // 256: 覆盖密集轮廓曲线(锚点加密后单曲线百+锚,
                        // 沿边曲线多数跨边)不被截断; 每rect CombineRgn
                        // 微秒级且静止时EqualRgn缓存跳过提交
                        if (++merged >= 256) break;
                    }
                }
                if (merged >= 256) break;
            }
        }
    }

    // 信息栏
    if (g_viewer.infoBarVisible) {
        HRGN bar = CreateRectRgn(0, 0, (int)g_viewer.screenW, 40);
        CombineRgn(hitRgn, hitRgn, bar, RGN_OR);
        DeleteObject(bar);
    }

    // 视频/音乐面板区域（仅面板可见时纳入，不含触发区扩展）
    // 图片隐藏模式面板渲染冻结 → 矩形同步排除(防幽灵命中区挡鼠标)
    if (!g_viewer.imageHidden) {
        bool isVideoMedia = (g_viewer.isVideo || g_viewer.isAnimatedGif || g_viewer.isMusic);
        bool panelVisible = g_viewer.isMusic ? musicControlPanelVisible()
                                              : videoControlPanelVisible();
        if (isVideoMedia && panelVisible && g_viewer.dimsLoaded && g_viewer.baseW > 0) {
            float panelH = dpi((float)g_config.videoPanelHeight);
            float dispW = g_viewer.baseW * g_viewer.scale;
            float dispH = g_viewer.baseH * g_viewer.scale;
            float imgCX = g_viewer.screenW * 0.5f + g_viewer.offsetX;
            float imgCY = g_viewer.screenH * 0.5f + g_viewer.offsetY;
            float panelX = imgCX - dispW * 0.5f;
            float panelW = dispW;
            float panelY = imgCY + dispH * 0.5f;
            if (panelY + panelH > g_viewer.screenH) panelY = g_viewer.screenH - panelH;
            if (panelY < 0) panelY = 0;
            if (panelX < 0) { panelW += panelX; panelX = 0; }
            if (panelX + panelW > g_viewer.screenW) panelW = g_viewer.screenW - panelX;
            HRGN panel = CreateRectRgn((int)panelX, (int)panelY, (int)(panelX + panelW), (int)(panelY + panelH));
            CombineRgn(hitRgn, hitRgn, panel, RGN_OR);
            DeleteObject(panel);
            // 歌词区域：仅当歌词实际显示时，宽度精确匹配歌词文字渲染范围
            if (g_lyricsDisplayHeight > 0.0f) {
                int lyricTop = std::max(0, (int)(panelY - 10.0f - g_lyricsDisplayHeight));
                int lyricBot = std::min((int)g_viewer.screenH, (int)(panelY - 10.0f));
                if (lyricBot > lyricTop) {
                    HRGN lyric = CreateRectRgn((int)g_lyricsDisplayX1, lyricTop,
                                               (int)g_lyricsDisplayX2, lyricBot);
                    CombineRgn(hitRgn, hitRgn, lyric, RGN_OR);
                    DeleteObject(lyric);
                }
            }
        }
    }

    // 设置窗口（图片隐藏模式排除——该状态下设置窗要么没开要么已触发自动恢复）
    if (isSettingsOpen() && !g_viewer.imageHidden) {
        float winLeft, winTop, winRight, winBottom;
        if (getSettingsWindowRect(winLeft, winTop, winRight, winBottom)) {
            HRGN sr = CreateRectRgn((int)winLeft, (int)winTop, (int)winRight, (int)winBottom);
            CombineRgn(hitRgn, hitRgn, sr, RGN_OR); DeleteObject(sr);
        } else {
            HRGN sr = CreateRectRgn((int)(g_viewer.screenW*0.1f), (int)(g_viewer.screenH*0.1f),
                                    (int)(g_viewer.screenW*0.9f), (int)(g_viewer.screenH*0.9f));
            CombineRgn(hitRgn, hitRgn, sr, RGN_OR); DeleteObject(sr);
        }
    }
    if (isPhysicsParamsOpen() && !g_viewer.imageHidden) {
        float winLeft, winTop, winRight, winBottom;
        if (getPhysicsParamsWindowRect(winLeft, winTop, winRight, winBottom)) {
            HRGN sr = CreateRectRgn((int)winLeft, (int)winTop, (int)winRight, (int)winBottom);
            CombineRgn(hitRgn, hitRgn, sr, RGN_OR); DeleteObject(sr);
        }
    }
    if (isCurvePhysicsOpen() && !g_viewer.imageHidden) {
        float winLeft, winTop, winRight, winBottom;
        if (getCurvePhysicsWindowRect(winLeft, winTop, winRight, winBottom)) {
            HRGN sr = CreateRectRgn((int)winLeft, (int)winTop, (int)winRight, (int)winBottom);
            CombineRgn(hitRgn, hitRgn, sr, RGN_OR); DeleteObject(sr);
        }
    }

    // 关联提示窗口
    if (isAssocPromptOpen() && !g_viewer.imageHidden) {
        float apL, apT, apR, apB;
        if (getAssocPromptRect(apL, apT, apR, apB)) {
            HRGN sr = CreateRectRgn((int)apL, (int)apT, (int)apR, (int)apB);
            CombineRgn(hitRgn, hitRgn, sr, RGN_OR); DeleteObject(sr);
        } else {
            HRGN sr = CreateRectRgn(
                (int)(g_viewer.screenW * 0.25f), (int)(g_viewer.screenH * 0.25f),
                (int)(g_viewer.screenW * 0.75f), (int)(g_viewer.screenH * 0.75f));
            CombineRgn(hitRgn, hitRgn, sr, RGN_OR); DeleteObject(sr);
        }
    }

    // 崩溃报告窗口
    if (crashrep::isCrashReportWindowOpen() && !g_viewer.imageHidden) {
        float cl, ct, cr, cb;
        if (crashrep::getCrashReportWindowRect(cl, ct, cr, cb)) {
            HRGN sr = CreateRectRgn((int)cl, (int)ct, (int)cr, (int)cb);
            CombineRgn(hitRgn, hitRgn, sr, RGN_OR); DeleteObject(sr);
        } else {
            HRGN sr = CreateRectRgn(
                (int)(g_viewer.screenW * 0.25f), (int)(g_viewer.screenH * 0.25f),
                (int)(g_viewer.screenW * 0.75f), (int)(g_viewer.screenH * 0.75f));
            CombineRgn(hitRgn, hitRgn, sr, RGN_OR); DeleteObject(sr);
        }
    }

    // 粒子面板（图片隐藏模式面板冻结 → 矩形排除）
    if (particles::g_particleUI && particles::g_particleUI->isPanelOpen() &&
        !g_viewer.imageHidden) {
        float pl, pt, pr, pb;
        particles::g_particleUI->getPanelRect(pl, pt, pr, pb);
        if (particles::g_particleUI->isPanelRectValid() && pr > pl && pb > pt) {
            HRGN pr2 = CreateRectRgn((int)pl, (int)pt, (int)pr, (int)pb);
            CombineRgn(hitRgn, hitRgn, pr2, RGN_OR); DeleteObject(pr2);
        }
    }


    // Toast 提示区域（Toast 可能在信息栏/图片/面板之外，需要纳入窗口可见区域）
    // 优先用 renderFrame 写入的实测矩形(CalcTextSize+屏幕钳制结果)，杜绝
    // 长文本 Toast 超出估算宽度被窗口裁剪截断；首帧兜底(Toast 刚弹出尚未
    // 渲染)退回保守估算，下一帧由实测矩形接管。
    if (!g_viewer.toastText.empty() &&
        (g_viewer.currentTime < g_viewer.toastHideTime ||
         g_viewer.toastHoverHold)) {   // (#2868) 挂起挽留期命中区保留
        if (g_toastRect.valid && g_toastRect.x2 > g_toastRect.x1) {
            HRGN toastRgn = CreateRectRgn((int)g_toastRect.x1, (int)g_toastRect.y1,
                                           (int)(g_toastRect.x2 + 1.0f),
                                           (int)(g_toastRect.y2 + 1.0f));
            CombineRgn(hitRgn, hitRgn, toastRgn, RGN_OR); DeleteObject(toastRgn);
        } else {
            // 首帧兜底估算：与 renderer.cpp 渲染逻辑近似(宽度按300px保守值)
            float padX = 24.0f, padY = 12.0f;
            float cx = g_viewer.toastX;
            float cy = g_viewer.toastY - 20.0f;
            float minY = g_viewer.infoBarVisible ? 36.0f : 4.0f;
            float boxW = 300.0f + padX * 2.0f;
            float boxH = 20.0f + padY * 2.0f;
            float tpX = cx - boxW * 0.5f;
            if (tpX < 4.0f) tpX = 4.0f;
            if (tpX + boxW > g_viewer.screenW - 4.0f) tpX = g_viewer.screenW - boxW - 4.0f;
            float tpY = cy - boxH;
            if (tpY < minY) tpY = minY;
            HRGN toastRgn = CreateRectRgn((int)tpX, (int)tpY,
                                           (int)(tpX + boxW), (int)(tpY + boxH));
            CombineRgn(hitRgn, hitRgn, toastRgn, RGN_OR); DeleteObject(toastRgn);
        }
    }

    // (#2876) hover 提示面板区域 — 同 toast 语义：实测矩形(渲染帧写入)并入
    // 窗口可见区域，面板落在图片/面板之外不因窗口裁剪截断；首帧兜底估算同
    // toast(300px 保守宽)。toast 显示期间 renderer 不绘制 hover 面板(g_toastRect
    // 避让置 invalid) → 此块自然不命中。
    if (!g_viewer.hoverTipText.empty() &&
        (g_viewer.currentTime < g_viewer.hoverTipHideTime ||
         g_viewer.hoverTipHoverHold)) {
        if (g_hoverTipRect.valid && g_hoverTipRect.x2 > g_hoverTipRect.x1) {
            HRGN tipRgn = CreateRectRgn((int)g_hoverTipRect.x1, (int)g_hoverTipRect.y1,
                                        (int)(g_hoverTipRect.x2 + 1.0f),
                                        (int)(g_hoverTipRect.y2 + 1.0f));
            CombineRgn(hitRgn, hitRgn, tipRgn, RGN_OR); DeleteObject(tipRgn);
        } else {
            // 首帧兜底估算：与 renderer.cpp 渲染逻辑近似(宽度按300px保守值)
            float padX = 24.0f, padY = 12.0f;
            float cx = g_viewer.hoverTipX;
            float cy = g_viewer.hoverTipY - 20.0f;
            float minY = g_viewer.infoBarVisible ? 36.0f : 4.0f;
            float boxW = 300.0f + padX * 2.0f;
            float boxH = 20.0f + padY * 2.0f;
            float tpX = cx - boxW * 0.5f;
            if (tpX < 4.0f) tpX = 4.0f;
            if (tpX + boxW > g_viewer.screenW - 4.0f) tpX = g_viewer.screenW - boxW - 4.0f;
            float tpY = cy - boxH;
            if (tpY < minY) tpY = minY;
            HRGN tipRgn = CreateRectRgn((int)tpX, (int)tpY,
                                        (int)(tpX + boxW), (int)(tpY + boxH));
            CombineRgn(hitRgn, hitRgn, tipRgn, RGN_OR); DeleteObject(tipRgn);
        }
    }

    // 插件UI窗口（如声浪面板）：合并所有可见的非主窗口ImGui窗口到命中区域
    {
        ImGuiContext& g = *GImGui;
        for (ImGuiWindow* window : g.Windows) {
            if (!window->Active || window->Hidden) continue;
            if (window->Flags & ImGuiWindowFlags_ChildWindow) continue;
            const char* name = window->Name;
            if (!name) continue;
            if (strcmp(name, "##fcc") == 0) continue;
            if (strstr(name, "Raw GLFW events") != nullptr) continue;
            if (strstr(name, "###SettingsWin") != nullptr) continue;
            if (strstr(name, "###PhysicsParamsWin") != nullptr) continue;
            if (strstr(name, "###CurvePhysics") != nullptr) continue;
            ImVec2 pos = window->Pos;
            ImVec2 size = window->Size;
            HRGN pluginRgn = CreateRectRgn(
                (int)pos.x, (int)pos.y,
                (int)(pos.x + size.x), (int)(pos.y + size.y));
            CombineRgn(hitRgn, hitRgn, pluginRgn, RGN_OR);
            DeleteObject(pluginRgn);
        }
        // 显式遍历所有打开的Popup窗口（调色板/下拉菜单等），
        // 确保其矩形始终在命中区域内，鼠标事件不会透穿到图片或桌面
        for (int pi = 0; pi < g.OpenPopupStack.Size; pi++) {
            ImGuiWindow* pw = g.OpenPopupStack[pi].Window;
            if (!pw || !pw->Active || pw->Hidden) continue;
            ImVec2 pos = pw->Pos;
            ImVec2 size = pw->Size;
            if (size.x <= 0.0f || size.y <= 0.0f) continue;
            HRGN popupRgn = CreateRectRgn(
                (int)pos.x, (int)pos.y,
                (int)(pos.x + size.x), (int)(pos.y + size.y));
            CombineRgn(hitRgn, hitRgn, popupRgn, RGN_OR);
            DeleteObject(popupRgn);
        }
        // (#2748) lua跳帧帧: lua worker持锁busy>12ms → 本帧lua窗口未Begin
        // (Active=false) → 上面的收集漏掉条等lua窗口 → targetRgn缩小 →
        // SetWindowRgn裁掉条区域(=可见性) → DWM层整条忽隐忽现闪烁。
        // 沿用上帧lua窗口矩形, 与整帧DrawData重放(画面冻结)同源同语义:
        // 画面与命中一起冻结一帧, 视觉连续。正常帧矩形重复并入RGN_OR幂等无害。
        {
            extern int fccLuaReplayGetLuaWinRects(const float** outRects);   // plugin_host.cpp
            const float* lr = nullptr;
            const int lrn = fccLuaReplayGetLuaWinRects(&lr);
            for (int i = 0; i < lrn; i++) {
                const float* r = lr + i * 4;
                HRGN lrg = CreateRectRgn((int)r[0], (int)r[1],
                                         (int)(r[0] + r[2]), (int)(r[1] + r[3]));
                CombineRgn(hitRgn, hitRgn, lrg, RGN_OR);
                DeleteObject(lrg);
            }
        }
    }

    // 安装程序版 — "安装"文字/向导覆盖层区域并入命中区域。
    // SetWindowRgn 在 DComp 窗口同时裁剪渲染+命中: 不并入则文字区域鼠标穿透。
    {
        float bx, by, bw, bh;
        if (selfInstHitRect(&bx, &by, &bw, &bh) && bw > 0 && bh > 0) {
            HRGN br = CreateRectRgn((int)bx, (int)by,
                                    (int)(bx + bw), (int)(by + bh));
            CombineRgn(hitRgn, hitRgn, br, RGN_OR);
            DeleteObject(br);
        }
    }

    // (#3423) 媒体显示矩形并入命中区域 — 视频模式下视频画面是3D场景渲染
    // (非ImGui UI元素), hitRgn不含它: UI隐藏期hitRgn≈空→(#3061)光标恒在
    // 交互区外→穿透恒开→鼠标穿vid窗/穿到桌面=无法交互+控制面板悬停唤起
    // 失效(风主双击4k.mp4实测: 键盘F有效退全屏/鼠标转圈死/面板不显示,
    // 同一根因)。displayQuadAABB=viewer screen坐标系(客户像素域, 与
    // ImGui窗口/渲染管线/cursor_cross同源, 无需换算)。视频/动图/音乐
    // 封面同为媒体主交互区, 与图片矩形同等地位。
    if (g_viewer.isVideo || g_viewer.isAnimatedGif || g_viewer.isMusic) {
        float vx, vy, vw, vh;
        g_viewer.displayQuadAABB(vx, vy, vw, vh);
        if (vw > 1 && vh > 1) {
            HRGN vrg = CreateRectRgn((int)vx, (int)vy,
                                     (int)(vx + vw), (int)(vy + vh));
            CombineRgn(hitRgn, hitRgn, vrg, RGN_OR);
            DeleteObject(vrg);
        }
    }

    // 1. 确定是否为全屏粒子模式 / 桌面背景模式（需整屏黑底可见）
    // 全屏粒子判定=发射器在场(数据在场即激活, #10227)+非图片区scope
    bool particleFullScreen = particles::g_particleUI &&
        particles::g_particleUI->hasMainEmitters() &&
        !particles::g_particleUI->isImageAreaScope();
    bool desktopFullScreen = desktopWallpaperIsActive();
    bool forceFullScreen = particleFullScreen || desktopFullScreen;

    // 2. 更新 s_interactiveRgn(交互区域, 供fccIsPointInteractive) 与
    //    targetRgn(SetWindowRgn 区域 = 交互区域 ∪ 阴影软矩形)
    if (s_interactiveRgn) DeleteObject(s_interactiveRgn);
    HRGN targetRgn;
    if (forceFullScreen) {
        s_interactiveRgn = CreateRectRgn(0, 0, (int)g_viewer.screenW, (int)g_viewer.screenH);
        targetRgn = CreateRectRgn(0, 0, (int)g_viewer.screenW, (int)g_viewer.screenH);
    } else {
        s_interactiveRgn = CreateRectRgn(0, 0, 1, 1);
        CombineRgn(s_interactiveRgn, hitRgn, nullptr, RGN_COPY);
        // 手势进行中: 阴影带并入交互区域(曲线点拖拽/绘制跨带不中断)
        if (btnHeld && softValid) {
            HRGN soft = CreateRectRgn(softX1, softY1, softX2, softY2);
            CombineRgn(s_interactiveRgn, s_interactiveRgn, soft, RGN_OR);
            DeleteObject(soft);
        }
        targetRgn = CreateRectRgn(0, 0, 1, 1);
        CombineRgn(targetRgn, hitRgn, nullptr, RGN_COPY);
        // 阴影软矩形并入 SetWindowRgn 区域(渲染保留; 命中穿透由下方开关负责)
        if (softValid) {
            HRGN soft = CreateRectRgn(softX1, softY1, softX2, softY2);
            CombineRgn(targetRgn, targetRgn, soft, RGN_OR);
            DeleteObject(soft);
        }
        // (#10573) 拖动/缩放轨迹包络并入 — 见软矩形处注释; 仅渲染裁剪兜底,
        // 不影响 s_interactiveRgn 精确命中语义
        if (envValid) {
            HRGN env = CreateRectRgn(envX1, envY1, envX2, envY2);
            CombineRgn(targetRgn, targetRgn, env, RGN_OR);
            DeleteObject(env);
        }
    }
    DeleteObject(hitRgn);

    // UPLW 逐像素 alpha 呈现(纯VM/WARP + #2428 Intel核显默认路径): alpha=0
    // 区域由 Windows 自动鼠标穿透, 无需(且禁止) SetWindowRgn。区域只更新
    // s_interactiveRgn(供 fccIsPointInteractive 判定), 窗口保持全屏但透明
    // 部分穿透。
    // (#2550) 门控判据修正: 旧判据 g_fastRenderMode 漏拦 Intel UPLW 路径 —
    // 该路径特效引擎保留(dx11_context.cpp 呈现分叉: fastRenderMode 不触发),
    // SetWindowRgn 照常提交到 UPLW 窗口, 而窗口区域与 UpdateLayeredWindow
    // 的 layered surface 互斥(ULW 调用成功但内容永不上屏) → Intel 核显真GPU
    // 图片/音乐/3D 全模式无画面(yun UHD630 实测)。dx11UplwActive() 是
    // "像素流走 ULW" 的准确谓词; FL<11_0 老GPU(fast=1 但 blt+SLWA(255)
    // 直呈)不在其列, 照常走区域裁剪(整窗不透明需 region, 跳过=黑屏)。
    // (#2665) 门控谓词改用dx11UplwPresentActive: wid合成期主窗走DComp+SLWA(255)
    // (整窗不透明命中, alpha=0不自动穿透) → 必须照常提交SetWindowRgn区域裁剪,
    // 区域外点击穿透到下层窗口(风主实锤合成期穿透失效)。真UPLW位图路径才跳过。
    if (dx11UplwPresentActive() && !forceFullScreen) {
        if (s_lastSetRgn) { DeleteObject(s_lastSetRgn); s_lastSetRgn = nullptr; }
        DeleteObject(targetRgn);
        return;
    }

    // EqualRgn优化: 仅在区域真正变化时才调用SetWindowRgn
    // (#2703) 手势期全屏化: 拖动/缩放/旋转中区域随图片每帧变化 → 每帧
    // 提交SetWindowRgn, 而DWM侧同步等GPU在弱GPU+特效积压时50~500ms/次
    // (xin UHD620实测日志实锤) → 应用速率<<提交速率 → 裁剪区域滞后数百
    // ms → 图片已渲染到新位置却被旧窗口区域裁掉不可见 = "帧率正常但图片
    // 移动延迟巨大"真凶。手势期一次性扩为全屏区域后停更: 全屏覆盖任意
    // 手势目的地, 零后续提交; 命中语义不变(穿透由下方PtInRegion
    // (s_interactiveRgn)独立判定, btnHeld冻结沿用); 松手后作废缓存, 下帧
    // EqualRgn失配自动恢复精确区域。
    static bool s_gestureRgnFull = false;
    const bool gesture = (g_viewer.isDragging || g_viewer.zoomAnimating ||
                          g_viewer.rotAnimating || g_viewer.offsetAnimating) &&
                         !forceFullScreen;
    if (s_gestureRgnFull && !gesture) {
        // 手势结束: 作废缓存, 强制下一帧恢复精确区域提交
        s_gestureRgnFull = false;
        if (s_lastSetRgn) { DeleteObject(s_lastSetRgn); s_lastSetRgn = nullptr; }
    }
    if (gesture) {
        if (!s_gestureRgnFull) {
            HRGN full = CreateRectRgn(0, 0, (int)g_viewer.screenW,
                                      (int)g_viewer.screenH);
            if (full) {
                s_gestureRgnFull = true;
                if (s_lastSetRgn) {
                    DeleteObject(s_lastSetRgn);
                    s_lastSetRgn = nullptr;
                }
                queueWindowRgn(full);   // 拥有权转移给侧线程
            }
        }
        DeleteObject(targetRgn);   // 本帧构建区域弃用(全屏已覆盖)
    } else if (s_lastSetRgn && EqualRgn(s_lastSetRgn, targetRgn)) {
        DeleteObject(targetRgn);
    } else if (glStormActive()) {
        // #9640: GL初始化风暴期(worker窗口创建/视频rc_create驱动争用窗口) —
        // SetWindowRgn的DWM同步实测卡数十秒(侧线程NtUserSetWindowRgn 27s+),
        // 且win32k锁饿死主线程PeekMessageW(=窗口忙碌40s, 实测mt.mp4视频启动)。
        // 风暴期保留旧区域跳过提交且不更新s_lastSetRgn(风暴结束下一帧
        // EqualRgn失配自动补设); s_interactiveRgn已照常更新, 鼠标命中不受影响。
        DeleteObject(targetRgn);
    } else {
        if (s_lastSetRgn) DeleteObject(s_lastSetRgn);
        s_lastSetRgn = CreateRectRgn(0, 0, 1, 1);
        CombineRgn(s_lastSetRgn, targetRgn, nullptr, RGN_COPY);
        // 图片矩形(当前 offset/scale)交给侧线程. DWM 等 GPU 时主线程继续
        // 收拖拽; 图片外区域不变, 仍可点到其他程序.
        queueWindowRgn(targetRgn);
    }

    // ── 阴影带鼠标穿透开关 ──
    // SetWindowRgn 在 DComp 窗口同时裁剪渲染+命中: 区域须含阴影(否则阴影被
    // 裁掉), 但含阴影则阴影带截获鼠标。矛盾解法(fsOverlay同款机制): 窗口
    // 标记 WS_EX_LAYERED+SLWA(255)(不劫持DComp像素流, 仅使 WS_EX_TRANSPARENT
    // 命中跳过生效), 按光标位置开关 WS_EX_TRANSPARENT:
    //   ON  = 整窗命中跳过 → 阴影带(及区域外)点击/滚轮直达桌面/下层窗口
    //   OFF = 正常交互
    // 手势进行中(btnHeld)冻结当前状态: 图片侧起手的拖拽/绘制跨阴影带不中断,
    // 桌面侧起手的点击继续归桌面(按下时刻状态延续到释放)。
    static bool s_passthroughOn = false;
    if (IsIconic(g_hwnd)) return;  // 最小化时窗口本就不可命中, 保持现状
    bool wantOn = s_passthroughOn;
    // (#3061风主令#15467) fcc 未真正显示 UI/图片之前禁止截断输入 —
    // 首次有效画面上屏之前(加载中/无画面期)恒开穿透: 点击/滚轮直达
    // 下层窗口, 无画面窗口绝不锁死用户(黑屏期"无法操作电脑"根修);
    // 显示过内容后恢复正常命中(下方光标区域/阴影带逻辑接管)。
    // (#3423) wid视频已装载=内容已在vid窗真实显示(mpv直渲独立窗),
    // 主窗gate的renderImage3D不含vid窗画面→everContentShown永不置位
    // →恒穿透→鼠标穿vid窗/穿到桌面=无法交互+面板悬停唤起失效
    // (风主双击4k.mp4实测: 键盘F有效/鼠标转圈死/面板不显示, 判定链
    // 诊断日志实锤 everShown=0 inRgn=1)。vid窗显示即视为"显示过内容"。
    const bool widVideoShown = g_viewer.isVideo && media::widEmbed();
    if (!dx11EverContentShown() && !widVideoShown) {
        wantOn = true;
    } else {
        POINT cp, lc;
        inputcore::cursor(&cp);  // (#3049) 统一输入模块光标真值(与采样器同源)
        if (inputcore::cursorValid()) {
            lc = cp;
            ScreenToClient(g_hwnd, &lc);
            wantOn = !(s_interactiveRgn && PtInRegion(s_interactiveRgn, lc.x, lc.y));
        }
        if (btnHeld) wantOn = s_passthroughOn;   // 手势冻结
    }
    // 每帧核对样式: 穿透位 + WS_EX_LAYERED 在位
    // (插件透明度复位 cb_window_set_opacity(1.0) 会移除 WS_EX_LAYERED →
    //  穿透机制失效; 重新标记并 SLWA(255)=全不透明, 与复位语义一致)
    LONG_PTR exStyle = GetWindowLongPtrW(g_hwnd, GWL_EXSTYLE);
    LONG_PTR wantStyle = exStyle;
    if (wantOn) wantStyle |= WS_EX_TRANSPARENT;
    else wantStyle &= ~WS_EX_TRANSPARENT;
    bool relayer = false;
    if (!g_fastRenderMode && !(wantStyle & WS_EX_LAYERED)) {
        wantStyle |= WS_EX_LAYERED;
        relayer = true;
    }
    if (wantStyle != exStyle) {
        SetWindowLongPtrW(g_hwnd, GWL_EXSTYLE, wantStyle);
        if (relayer)
            SetLayeredWindowAttributes(g_hwnd, 0, 255, LWA_ALPHA);
    }
    s_passthroughOn = wantOn;
    // (#3423) 穿透判定链诊断(2s一条) — 定位视频模式穿透恒开断点
    {
        static DWORD s_penDiagTick = 0;
        DWORD now = GetTickCount();
        if (now - s_penDiagTick > 2000) {
            s_penDiagTick = now;
            bool inRgn = false;
            POINT dcp; inputcore::cursor(&dcp);
            if (inputcore::cursorValid()) {
                ScreenToClient(g_hwnd, &dcp);
                inRgn = s_interactiveRgn && PtInRegion(s_interactiveRgn, dcp.x, dcp.y);
            }
            LOGI("[#3423穿透诊断] wantOn=%d everShown=%d curValid=%d inRgn=%d isVideo=%d\n",
                 (int)wantOn, (int)dx11EverContentShown(),
                 (int)inputcore::cursorValid(), (int)inRgn,
                 (int)g_viewer.isVideo);
        }
    }
}

// ============================================================================
// 窗口类注册 + AppUserModelID
// 窗口类注册 + AppUserModelID
// ============================================================================
static void setAppUserModelID(const wchar_t* appId) {
    HMODULE hShell = LoadLibraryW(L"shell32.dll");
    if (hShell) {
        typedef HRESULT (WINAPI *SetAppIDProc)(PCWSTR);
        SetAppIDProc pfn = (SetAppIDProc)GetProcAddress(hShell,
            "SetCurrentProcessExplicitAppUserModelID");
        if (pfn) pfn(appId);
        FreeLibrary(hShell);
    }
}

// ============================================================================
// 图片隐藏模式的恢复触发 — 任务栏 fcc 图标点击
// 任务栏点击对窗口的两条消息路径：
//   1) 窗口非激活 → 激活: WM_ACTIVATE(WA_ACTIVE/WA_CLICKACTIVE)
//   2) 窗口已激活 → shell 任务栏切换语义: WM_SYSCOMMAND(SC_MINIMIZE)
// 隐藏态下两者都解释为"恢复显示"(后者拦截, 不真最小化 — 否则需点两次)。
// 在主窗口 WndProc 中调用(DX11: main_dx11.cpp；GL: 下方 glForwardWndProc)。
// 返回 true=消息已消费(调用方勿再传 DefWindowProcW)；false=继续默认处理。
// ============================================================================
bool fccHiddenImageRestoreMsg(UINT msg, WPARAM wParam) {
    if (!g_viewer.imageHidden)
        return false;
    if (msg == WM_ACTIVATE) {
        if (LOWORD(wParam) != WA_INACTIVE) {
            g_viewer.imageHidden = false;
            g_viewer.needsUpdate = true;
            g_viewer.showInfoBar();
            dbgPrint("[#1857] 窗口激活(任务栏图标/切回)，恢复图片显示\n");
        }
        return false; // WM_ACTIVATE 仍需 DefWindowProc 完成焦点处理
    }
    if (msg == WM_SYSCOMMAND && (wParam & 0xFFF0) == SC_MINIMIZE) {
        g_viewer.imageHidden = false;
        g_viewer.needsUpdate = true;
        g_viewer.showInfoBar();
        dbgPrint("[#1857] 任务栏点击(SC_MINIMIZE拦截)，恢复图片显示\n");
        return true; // 拦截：不真最小化窗口
    }
    return false;
}

// GL 路径(main.cpp)窗口过程：转发 + 隐藏图片恢复触发
static LRESULT WINAPI glForwardWndProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    if (fccHiddenImageRestoreMsg(msg, wp))
        return 0;
    return DefWindowProcW(h, msg, wp, lp);
}

void registerWindowClass(HICON hIcon) {
    setAppUserModelID(L"Peng.fcc");

    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = glForwardWndProc;
    wc.hInstance = GetModuleHandle(nullptr);
    wc.hIcon = hIcon;
    wc.hIconSm = hIcon;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.lpszClassName = L"fccWindow";
    ATOM atom = RegisterClassExW(&wc);
    dbgPrint("[fcc] RegisterClass: atom=%u 错误=%lu\n", atom, GetLastError());
}

// ============================================================================
// 分层窗口创建
// ============================================================================
HWND createLayeredWindow(int width, int height) {
    // WS_MINIMIZEBOX — 无此样式时窗口已处于前台的情况下点击任务栏图标,
    // shell 既不发 WM_ACTIVATE 也不发 SC_MINIMIZE(零消息) → "点击任务栏恢复
    // 隐藏图片"失效。带上后任务栏获得标准切换语义: 窗口前台时点击图标 →
    // shell 发 SC_MINIMIZE → fccHiddenImageRestoreMsg 在隐藏态拦截转为恢复;
    // 非隐藏态 → DefWindowProc 正常最小化(与信息栏最小化按钮行为一致)。
    // DX11 模式：WS_EX_NOREDIRECTIONBITMAP（DirectComposition 管理合成）
    // VM/BasicRenderDriver 下 DComp 内容不上屏 → 用 HWND 交换链，
    // 此时窗口必须有 DWM 重定向表面 → 创建时就不带 WS_EX_NOREDIRECTIONBITMAP
    DWORD vmCompatEx = WS_EX_TOPMOST | WS_EX_APPWINDOW;
    bool vmCompat = dx11IsBasicRenderDriver();
    // (#2354插线; #2428默认化) Intel UPLW默认路径: 窗口同VM款式(WS_EX_LAYERED
    // 无NOREDIRECTIONBITMAP, 不打SLWA) — UPLW逐像素alpha呈现, 拖动跟手。
    extern bool dx11UplwActive();
    const bool uplwWin = dx11UplwActive() && !vmCompat;
    // (#2545) DComp不可用(wine dcomp stub / FCC_DCOMP_UNAVAILABLE=1)且未走
    // UPLW(FCC_UPLW=0 对照档): 不打 WS_EX_NOREDIRECTIONBITMAP — HWND blt 交换
    // 链需要 DWM 重定向表面(该标志的窗口无重定向表面, blt 内容不上屏, 同
    // VM 兼容段注释)。SLWA(255) 不透明由下方通用行打上(WS_EX_TRANSPARENT
    // 命中跳过载体仍生效)。
    extern bool dx11DCompUnavailable();
    const bool noDcompBlt = dx11DCompUnavailable() && !vmCompat && !uplwWin;
    // WS_EX_LAYERED 两种路径都需要:
    //   VM: UPLW 逐像素 alpha 呈现(弃 SetWindowRgn);
    //   正常 DComp: SLWA(255) 仅标记分层 — 不劫持 DComp 像素流, 但使
    //   WS_EX_TRANSPARENT 命中跳过生效(阴影带鼠标穿透开关的载体,
    //   updateWindowHitRegion 末尾按光标位置开关, fsOverlay 同款机制)
    vmCompatEx |= WS_EX_LAYERED;
    if (!vmCompat && !uplwWin && !noDcompBlt) vmCompatEx |= WS_EX_NOREDIRECTIONBITMAP;
    g_hwnd = CreateWindowExW(
        vmCompatEx,
        L"fccWindow", L"fcc",
        WS_POPUP | WS_MINIMIZEBOX,
        0, 0, width, height,
        nullptr, nullptr, GetModuleHandle(nullptr), nullptr);
    // (#2354) 呈现分叉只按硬件:
    //   纯VM(WARP)=UPLW拥有像素流, 不打SLWA(逐像素alpha);
    //   真GPU(含iGPU)恒 DComp 透明合成 — SLWA(255) 仅标记分层(WS_EX_TRANSPARENT
    //   命中跳过载体), 不劫持 DComp 像素流, 桌面透出。
    //   (旧"真GPU fast=SLWA(255)不透明blt直呈"iGPU门控分支已删: 整窗黑屏,
    //   风主怒斥"带GPU的电脑不如无GPU虚拟机"。)
    if (g_hwnd && !vmCompat && !uplwWin)
        SetLayeredWindowAttributes(g_hwnd, 0, 255, LWA_ALPHA);
    if (vmCompat)
        dbgPrint("[fcc] VM/BasicRenderDriver: 窗口WS_EX_LAYERED+UPLW逐像素alpha呈现 (无SetWindowRgn)\n");
    if (uplwWin)
        dbgPrint("[fcc] Intel UPLW默认路径: 窗口WS_EX_LAYERED逐像素alpha呈现 (拖动跟手, 无SetWindowRgn)\n");

    if (!g_hwnd) {
        dbgPrint("创建分层窗口失败: 错误 %lu\n", GetLastError());
    } else {
        // 看图窗口不是文本框：默认断开 IME，避免快捷键被输入法吞掉
        ImmAssociateContextEx(g_hwnd, nullptr, 0);
        // (#17066) fcc 代理实例(--allow-multi): 置保护属性, killExistingInstance 据此跳过(不杀也不被杀)
        if (g_cliProxyInstance) SetPropW(g_hwnd, L"fcc_cli_proxy", (HANDLE)1);
    }
    return g_hwnd;
}

// ============================================================================
// 始终置顶 — 统一应用入口
// 窗口以 WS_EX_TOPMOST 创建；此函数负责在运行期把 g_config.alwaysOnTop
// 实际同步到窗口 z-order。设置窗勾选、插件 API、启动初始化、
// 桌面壁纸 detach 恢复均走此入口。
// ============================================================================
int fccResolveLaunchShowCmd(bool foregroundFlag) {
    static int s_showCmd = -1;   // -1=未解析(幂等: 首次调用后缓存)
    if (s_showCmd >= 0)
        return s_showCmd;
    STARTUPINFOW si = {};
    GetStartupInfoW(&si);
    if (foregroundFlag) {
        s_showCmd = SW_SHOWNORMAL;
    } else if (si.dwFlags & STARTF_USESHOWWINDOW) {
        // 启动者显式表达显示意图(ShellExecute: explorer/cmd start):
        // wShowWindow 原值透传(SW_SHOWNORMAL 激活; start /min 最小化等保真)
        s_showCmd = si.wShowWindow;
    } else {
        // 无显示意图(CreateProcess 裸启: cmd 直接运行/脚本/守护/自动化)
        s_showCmd = SW_SHOWNOACTIVATE;
    }
    dbgPrint("[焦点] 启动显示策略: showCmd=%d (startup=%s foreground=%d)\n",
             s_showCmd,
             (si.dwFlags & STARTF_USESHOWWINDOW) ? "USESHOWWINDOW" : "none",
             foregroundFlag ? 1 : 0);
    return s_showCmd;
}

int fccLaunchShowCmd() {
    // 调用方须先经 fccResolveLaunchShowCmd 解析(main 窗口显示前已做);
    // 未解析时以 foreground=false 兜底解析(裸 CreateProcess 路径 =
    // NOACTIVATE, 保守不激活)
    return fccResolveLaunchShowCmd(false);
}

static bool hwndInTopmostBand(HWND h) {
    return h && (GetWindowLongPtrW(h, GWL_EXSTYLE) & WS_EX_TOPMOST);
}

void applyAlwaysOnTop() {
    if (!g_hwnd)
        return;
    // 桌面壁纸模式：窗口 reparent 到 WorkerW 且被压至 HWND_BOTTOM，
    // 层级由壁纸模块管理；置顶操作此时无意义且会破坏桌面层叠。
    if (desktopWallpaperIsActive())
        return;
    // 有效顶置 = 本图“设置”覆盖(settingsActive)优先, 否则全局配置
    // (同 imageShadowEnabled 原则: 不改写 g_config, 避免per-image值污染全局)
    bool topmost = imageAlwaysOnTop();
    HWND insertAfter = topmost ? HWND_TOPMOST : HWND_NOTOPMOST;
    if (!SetWindowPos(g_hwnd, insertAfter, 0, 0, 0, 0,
                       SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE)) {
        dbgPrint("[fcc] applyAlwaysOnTop(%d) SetWindowPos 失败: %lu\n",
                 (int)topmost, GetLastError());
    }
}

OwnedDialogTopmostGuard::OwnedDialogTopmostGuard()
    : m_wantTopmost(hwndInTopmostBand(g_hwnd)) {}

OwnedDialogTopmostGuard::~OwnedDialogTopmostGuard() {
    if (hwndInTopmostBand(g_hwnd) == m_wantTopmost)
        return;
    SetWindowPos(g_hwnd, m_wantTopmost ? HWND_TOPMOST : HWND_NOTOPMOST, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    dbgPrint("[fcc] owned 对话框后主窗 topmost band 被迁移(期望%d), 已恢复\n",
             (int)m_wantTopmost);
}

// ============================================================================
// IME：仅 ImGui InputText 需要时启用，其余时间保持关闭
// ============================================================================
static void Fcc_PlatformSetImeData(ImGuiContext *, ImGuiViewport *viewport,
                                   ImGuiPlatformImeData *data) {
    HWND hwnd = (HWND)viewport->PlatformHandleRaw;
    if (!hwnd)
        hwnd = g_hwnd;
    if (!hwnd)
        return;

    bool wantIme = data->WantVisible || data->WantTextInput;
    ImVec2 imePos = data->InputPos;
    // (#2952 R5 风主令) 画布文本直编(Text工具+焦点文本项, imgui 无输入控件):
    // 同样开启 IME 上下文, 候选窗跟随画布光标位置(与 InputText 同一条链)
    if (!wantIme && editor::editorTextEditingActive()) {
        float ex = 0.f, ey = 0.f;
        if (editor::editorTextCaretScreenPos(ex, ey)) {
            wantIme = true;
            imePos = ImVec2(ex, ey);
        }
    }
    ImmAssociateContextEx(hwnd, nullptr, wantIme ? IACE_DEFAULT : 0);
    // OpenGL 路径：ImGui 视口可能是隐藏的 GLFW 窗，实际按键落在分层窗 g_hwnd
    if (g_hwnd && g_hwnd != hwnd)
        ImmAssociateContextEx(g_hwnd, nullptr, wantIme ? IACE_DEFAULT : 0);
    if (!wantIme)
        return;

    if (HIMC himc = ImmGetContext(hwnd)) {
        COMPOSITIONFORM composition_form = {};
        composition_form.ptCurrentPos.x = (LONG)imePos.x;
        composition_form.ptCurrentPos.y = (LONG)imePos.y;
        composition_form.dwStyle = CFS_FORCE_POSITION;
        ImmSetCompositionWindow(himc, &composition_form);
        CANDIDATEFORM candidate_form = {};
        candidate_form.dwStyle = CFS_CANDIDATEPOS;
        candidate_form.ptCurrentPos.x = (LONG)imePos.x;
        candidate_form.ptCurrentPos.y = (LONG)imePos.y;
        ImmSetCandidateWindow(himc, &candidate_form);
        ImmReleaseContext(hwnd, himc);
    }
}

// (#2952 R5) 画布文本直编期 IME 驱动: 编辑态每帧由 editor_ui 调用(候选窗跟随
// 光标位置变化 — imgui 仅在自身 PlatformImeData 变化时才调 SetImeDataFn, 画布
// 编辑没有 imgui 控件, 故须显式驱动); active=false → 恢复"仅输入框启用"关闭态。
void fccImeFollowTextEdit(bool active, float x, float y) {
    static float s_lastX = -1e9f, s_lastY = -1e9f;
    HWND hwnd = g_hwnd;
    if (!hwnd) return;
    if (!active) {
        ImmAssociateContextEx(hwnd, nullptr, 0);
        s_lastX = s_lastY = -1e9f;
        return;
    }
    ImmAssociateContextEx(hwnd, nullptr, IACE_DEFAULT);
    if (std::abs(x - s_lastX) < 0.5f && std::abs(y - s_lastY) < 0.5f) return;   // 位置未变免抖动
    s_lastX = x; s_lastY = y;
    if (HIMC himc = ImmGetContext(hwnd)) {
        COMPOSITIONFORM cf = {};
        cf.dwStyle = CFS_FORCE_POSITION;
        cf.ptCurrentPos.x = (LONG)x;
        cf.ptCurrentPos.y = (LONG)y;
        ImmSetCompositionWindow(himc, &cf);
        CANDIDATEFORM cdf = {};
        cdf.dwStyle = CFS_CANDIDATEPOS;
        cdf.ptCurrentPos.x = (LONG)x;
        cdf.ptCurrentPos.y = (LONG)y;
        ImmSetCandidateWindow(himc, &cdf);
        ImmReleaseContext(hwnd, himc);
    }
}

void setupFccImeHandling() {
    if (g_hwnd)
        ImmAssociateContextEx(g_hwnd, nullptr, 0);
    ImGui::GetPlatformIO().Platform_SetImeDataFn = Fcc_PlatformSetImeData;
}

// (#2952 R5 风主令) WM_IME_COMPOSITION 显式取结果串: 画布文本直编态下
// ImmGetCompositionStringW(GCS_RESULTSTR) → 逐 UTF-16 单元转 WM_CHAR 入队
// (imgui InputQueueCharacters → editorTextInputTick 消费 = 与真实键鼠同链)。
// 返回 true=已消费(不再走 imgui/DefWindowProc, 防双写); false=透传
// (imgui InputText 等仍走原 IME 链, 行为不变)。
// (#2952 R5 验收) IME 上下文是否已关联到主窗: 画布直编态开启(IACE_DEFAULT)/
// 退出时解除(0) → ImmGetContext 非空=IME 链路可用, 空=被禁用(直接证据)。
bool fccImeContextActive() {
    if (!g_hwnd) return false;
    HIMC himc = ImmGetContext(g_hwnd);
    if (!himc) return false;
    ImmReleaseContext(g_hwnd, himc);
    return true;
}

bool fccWndProcImeComposition(void* hwnd_, unsigned int msg, long long lParam) {    HWND hwnd = (HWND)hwnd_;   // 与 platform_win32.h 声明签名一致(void* 跨头通用)
    if (msg != WM_IME_COMPOSITION || !(lParam & GCS_RESULTSTR)) return false;
    if (!editor::editorTextEditingActive()) return false;
    HIMC himc = ImmGetContext(hwnd);
    if (!himc) return false;
    int n = (int)ImmGetCompositionStringW(himc, GCS_RESULTSTR, nullptr, 0);
    bool consumed = false;
    if (n > 0) {
        std::wstring w((size_t)(n / sizeof(wchar_t)), L'\0');
        if (ImmGetCompositionStringW(himc, GCS_RESULTSTR, w.data(), (DWORD)n) >= 0) {
            for (wchar_t wc : w)
                PostMessageW(hwnd, WM_CHAR, (WPARAM)wc, 1);
            g_viewer.needsUpdate = true;   // 结果上屏唤醒出帧
            consumed = true;
        }
    }
    ImmReleaseContext(hwnd, himc);
    return consumed;
}

// ============================================================================
// 隐藏 GLFW 窗口（使其完全透明）— 仅 OpenGL 模式
// ============================================================================

// ============================================================================
// 快速渲染模式(VM) UpdateLayeredWindow 呈现 — DX11路径专用
// GPU渲染回读 → 预乘alpha DIB → UPLW。逐像素alpha由Windows合成,
// 鼠标在alpha=0区域自动穿透 → 无需 SetWindowRgn, 图片永远完整。
// ============================================================================
bool ensureFastUplwDC(int w, int h) {
    static int s_dcW = 0, s_dcH = 0;
    static HDC s_dc = nullptr;
    static HBITMAP s_bmp = nullptr;
    static void* s_bits = nullptr;
    g_uplwDC = nullptr;  // 外部先失效
    if (s_dc && s_bmp && s_dcW == w && s_dcH == h) {
        g_uplwDC = s_dc;
        g_uplwBits = s_bits;
        return true;
    }
    if (s_bmp) { DeleteObject(s_bmp); s_bmp = nullptr; }
    if (s_dc) { DeleteDC(s_dc); s_dc = nullptr; }
    HDC screenDC = GetDC(nullptr);
    if (!screenDC) return false;
    BITMAPINFO bi = {};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;  // top-down
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    s_dc = CreateCompatibleDC(screenDC);
    if (s_dc) {
        s_bmp = CreateDIBSection(screenDC, &bi, DIB_RGB_COLORS, &s_bits, nullptr, 0);
        if (s_bmp) {
            HBITMAP old = (HBITMAP)SelectObject(s_dc, s_bmp);
            if (old) DeleteObject(old);
            s_dcW = w; s_dcH = h;
            g_uplwDC = s_dc;
            g_uplwBits = s_bits;
        }
    }
    ReleaseDC(nullptr, screenDC);
    return g_uplwDC != nullptr;
}

// (#2354) UPLW 呈现失败计数(env: dx11.uplwFails) — 呈现链诊断:
// 持续增长=窗口/DC/尺寸失效(此前静默return无任何痕迹, 远程无从判读)。
static unsigned s_uplwFails = 0;
unsigned platformUplwFailCount() { return s_uplwFails; }

// (#2560) UPLW 上屏唯一实现 — hwnd/像素缓冲/尺寸参数化, 主链 presentFastUplw
// (g_hwnd + g_dx11.width/height) 与 warp_boot 先行期共用本函数同一 DIB/DC 缓存
// 与同一条 ULW 调用。此前 warp_boot 另写一套(自建DIB+自算监视器物理尺寸+CPU
// 双线性), 尺寸语义与主链权威(窗口/DIB = SM_CXSCREEN DIP)打架: ULW把窗口重设
// 成物理尺寸=图被额外放大1.75倍(偏大)+居中错位+逐像素alpha命中错位(鼠标失效)。
// bgra=行主序 top-down 预乘BGRA, 必须与 w×h 紧凑行一致(逐行直拷, 不做缩放)。
// (#2642性能) 拆分: CompositeBeginH=DIB就绪返回bits指针 / FlushH=纯ULW上屏;
// 本函数=Begin+memcpy+Flush 组合(行为零变化); 缩放冻结帧合成直写DIB
// (platformUplwCompositeBegin/Flush 主链包装)省一次33MB memcpy。
static uint8_t* uplwCompositeBeginH(HWND hwnd, int w, int h) {
    if (!hwnd || !IsWindow(hwnd)) {
        if (++s_uplwFails == 1 || (s_uplwFails % 600) == 0)
            dbgPrint("[UPLW] 失败(hwnd无效) 累计%u\n", s_uplwFails);
        return nullptr;
    }
    if (w <= 0 || h <= 0) {
        if (++s_uplwFails == 1 || (s_uplwFails % 600) == 0)
            dbgPrint("[UPLW] 失败(尺寸无效 %dx%d) 累计%u\n", w, h, s_uplwFails);
        return nullptr;
    }
    if (!ensureFastUplwDC(w, h)) {
        if (++s_uplwFails == 1 || (s_uplwFails % 600) == 0)
            dbgPrint("[UPLW] 失败(DC创建失败 %dx%d) 累计%u\n", w, h, s_uplwFails);
        return nullptr;
    }
    return (uint8_t*)g_uplwBits;
}

static void uplwFlushH(HWND hwnd, int w, int h) {
    POINT ptSrc = { 0, 0 };
    SIZE sizeWnd = { w, h };
    BLENDFUNCTION blend = { AC_SRC_OVER, 0, 255, AC_SRC_ALPHA };
    if (UpdateLayeredWindow(hwnd, nullptr, nullptr, &sizeWnd,
                            g_uplwDC, &ptSrc, 0, &blend, ULW_ALPHA)) {
        // (#2220) 首帧内容就绪 → 显示窗口(fast 模式延迟显示, 见 main_dx11
        // createLayeredWindow 后 deferShow): 窗口出现时已带完整内容,
        // ULW 像素 alpha 命中即刻有效; 语义与原主流程 SW_SHOWNORMAL 一致
        // (激活+任务栏)。仅首帧一次。
        static bool s_shownOnce = false;
        if (!s_shownOnce) {
            s_shownOnce = true;
            // (#2595) FCC_HEADLESS=1: UPLW首帧兜底显示同样抑制(隐藏窗照常UPLW)
            static const bool s_headless =
                [] { const char* e = fcc::envGet("FCC_HEADLESS"); return e && e[0] == '1'; }();
            // (#2925) 启动显示策略统一入口(同 main_dx11 主窗口显示:
            // explorer/cmd start/--foreground 才激活, 其余不抢焦点)
            if (!s_headless)
                ShowWindow(hwnd, fccLaunchShowCmd());
        }
    } else {
        ++s_uplwFails;
        dbgPrint("UpdateLayeredWindow 失败: 错误 %lu (累计%u)\n",
                 GetLastError(), s_uplwFails);
    }
}

// (#2642) 主链合成直写接口: Begin返回DIB位图(调用方直写合成) + Flush上屏
uint8_t* platformUplwCompositeBegin(int w, int h) {
    return uplwCompositeBeginH(g_hwnd, w, h);
}

void platformUplwFlush(int w, int h) { uplwFlushH(g_hwnd, w, h); }

void platformUplwPresent(HWND hwnd, uint8_t* bgra, int w, int h) {
    if (!bgra) {
        if (++s_uplwFails == 1 || (s_uplwFails % 600) == 0)
            dbgPrint("[UPLW] 失败(bgra无效) 累计%u\n", s_uplwFails);
        return;
    }
    uint8_t* bits = uplwCompositeBeginH(hwnd, w, h);
    if (!bits) return;
    // DIB 即预乘BGRA, 直接按行拷贝
    memcpy(bits, bgra, (size_t)w * h * 4);
    uplwFlushH(hwnd, w, h);
}

// 主链 UPLW 呈现入口(尺寸权威 = g_dx11.width/height) — 实现见 platformUplwPresent
void presentFastUplw(uint8_t* bgra /* 行主序 top-down, 已预乘 */) {
    platformUplwPresent(g_hwnd, bgra, g_dx11.width, g_dx11.height);
}

// ============================================================================
// 全屏粒子(发射位置=5)专用呈现层 — 全穿透 DComp overlay 窗口
// 本模块只负责窗口生命周期/样式/层级; 像素呈现由 dx11FsOverlayEnsure/
// Present (dx11_context.cpp) 在同设备 DComp 合成交换链上 GPU 完成。
// 层级: overlay整窗覆盖(不设窗口区域) — 全屏粒子必须铺满整屏, 特效编辑面板
// (主窗ImGui)之上同样有粒子; overlay命中全穿透, 面板照常可交互。
// 为什么独立窗口: SetWindowRgn在DComp窗口同时裁剪渲染+命中(区域=可见性=
// 命中), 单窗口无法"粒子可见且鼠标穿透" — 区域方案粒子拦截鼠标且
// tile未覆盖处闪烁。WS_EX_TRANSPARENT = 整窗点击/悬停穿透直达桌面,
// 鼠标吸引/驱离由GetCursorPos全局轮询驱动, 不依赖窗口消息 → 穿透与交互
// 天然共存(先处理交互再穿透)。WS_EX_NOREDIRECTIONBITMAP = DComp呈现,
// 主循环零CPU拷贝(UPLW方案4K全屏DIB逐帧上传只有~50fps, 不可用)。
// 注意: 桌面壁纸模式(WorkerW子窗口)下隐藏 — topmost overlay会盖住桌面。
// ============================================================================
namespace {
HWND s_fsOvlHwnd = nullptr;
bool s_fsOvlShown = false;
bool s_fsOvlFailed = false; // 创建持续失败→永久停用(防每帧刷错误日志)

// overlay命中穿透机制 — WS_EX_LAYERED|WS_EX_TRANSPARENT+SLWA(255)。
// ① WS_EX_TRANSPARENT对NOREDIRECTIONBITMAP窗口无命中穿透(WindowFromPoint
//    返回本窗)=整屏拦截+点击无法归焦
// ② WM_NCHITTEST→HTTRANSPARENT: WindowFromPoint查询可跳过但真实点击
//    仅同线程转发 — 桌面/其他进程区域投递不可靠, 弃用
// ③ WS_EX_LAYERED是命中穿透的正确开关(与UPLW全穿透同款机制);
//    SLWA(alpha=255)非ULW路径: 不劫持呈现像素流, 仅标志窗口为layered使
//    WS_EX_TRANSPARENT命中跳过生效 — DComp合成交换链若不上屏则回退
//    去NOREDIRECTIONBITMAP(重定向表面存在, DComp visual全窗覆盖)
static BOOL fsOvlApplyLayered(HWND h) {
    return SetLayeredWindowAttributes(h, 0, 255, LWA_ALPHA);
}

static LRESULT CALLBACK fsOvlWndProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    return DefWindowProcW(h, msg, wp, lp);
}

bool fsOvlCreate() {
    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = fsOvlWndProc;
    wc.hInstance = GetModuleHandle(nullptr);
    wc.lpszClassName = L"fccFsOverlay";
    RegisterClassExW(&wc); // 重复注册失败无害
    // 尺寸=主窗口rect (FS世界坐标域=g_dx11尺寸=主窗客户区, 物理px)
    RECT mr = {0, 0, 0, 0};
    if (g_hwnd && IsWindow(g_hwnd))
        GetWindowRect(g_hwnd, &mr);
    int sw = mr.right - mr.left, sh = mr.bottom - mr.top;
    if (sw <= 0 || sh <= 0) {
        sw = GetSystemMetrics(SM_CXSCREEN);
        sh = GetSystemMetrics(SM_CYSCREEN);
    }
    s_fsOvlHwnd = CreateWindowExW(
        WS_EX_NOREDIRECTIONBITMAP | WS_EX_LAYERED | WS_EX_TRANSPARENT |
            WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_TOPMOST,
        L"fccFsOverlay", L"", WS_POPUP, mr.left, mr.top, sw, sh,
        (g_hwnd && IsWindow(g_hwnd)) ? g_hwnd : nullptr, // owner=主窗
        nullptr, GetModuleHandle(nullptr), nullptr);
    if (!s_fsOvlHwnd)
        return false;
    fsOvlApplyLayered(s_fsOvlHwnd); // alpha=255: 视觉全显, 命中全穿透
    // 置于主窗正上方(同 topmost band), 不抢激活
    if (g_hwnd && IsWindow(g_hwnd))
        SetWindowPos(s_fsOvlHwnd, g_hwnd, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    return true;
}

// overlay z-order/band 跟随主窗的机制说明:
// ① owner关系(上方CreateWindowExW hWndParent=g_hwnd): 系统自动维护 —
//    主窗开/关顶置(TOPMOST/NOTOPMOST切换)时overlay的WS_EX_TOPMOST即时跟随
//    同band迁移; 主窗激活被提升时系统把owned窗口一并带到主窗上方; 主窗最小化
//    时overlay自动隐藏(恢复自动显示)。无owner时关顶置overlay滞留topmost band
//    浮在所有窗口上、开顶置overlay滞留普通band被其他窗口盖住。
// ② 顺序例外: applyAlwaysOnTop的SetWindowPos(主窗,HWND_TOPMOST)会把主窗提到
//    overlay上方(owner机制只跟band不动顺序) → acquire每帧检测ovl不在主窗上方
//    则SetWindowPos(ovl,主窗)归位(一次修复顺序+band,insertAfter=主窗自动继承
//    其band: 顶置=TOPMOST盖所有窗口, 非顶置=普通band可被正常覆盖)。
// ③ 检测器必须从主窗向上遍历z-order找overlay(允许中间隔窗口): 系统窗口
//    (MSCTFIME UI/ThumbnailDeviceHelperWnd等)会插在两窗之间, 精确匹配
//    GetWindow(ovl,GW_HWNDPREV)==主窗会每帧误判抖动。

// 不对overlay设窗口区域(不按粒子面板矩形抠洞): 抠洞=面板矩形内粒子被裁掉
// = "特效编辑面板遮挡全屏粒子"(风主实锤), 且逐帧SetWindowRgn触发DWM重组。
// 面板与粒子同屏时粒子在上、面板经穿透层照常可交互。
} // namespace

/// 确保overlay窗口存在且可见, 返回hwnd (主线程consume每帧调用, 幂等轻量)。
/// 壁纸模式/创建失败/连续失败自停用 → 返回nullptr (调用方跳过呈现)。
HWND platformFsOverlayAcquire() {
    if (s_fsOvlFailed)
        return nullptr;
    if (desktopWallpaperIsActive()) { // 壁纸模式隐藏(见上注)
        platformFsOverlayHide();
        return nullptr;
    }
    if (!s_fsOvlHwnd || !IsWindow(s_fsOvlHwnd)) {
        s_fsOvlShown = false;
        if (!fsOvlCreate()) {
            s_fsOvlFailed = true;
            return nullptr;
        }
    } else {
        // owner关系防御性校验 — 壁纸模式SetParent(主窗,WorkerW)不断链,
        // 但系统行为无契约保证, 断链则band跟随失效, 重设自愈(幂等)。
        if (g_hwnd && IsWindow(g_hwnd) &&
            GetWindow(s_fsOvlHwnd, GW_OWNER) != g_hwnd)
            SetWindowLongPtrW(s_fsOvlHwnd, GWLP_HWNDPARENT, (LONG_PTR)g_hwnd);
        // 跟随主窗移动/缩放 (1:1像素映射前提=overlay rect≡主窗客户区;
        // 主窗WS_POPUP无边框→GetWindowRect即客户区)。
        // 最小化时owner机制已自动隐藏overlay, 跳过同步(rect=-32000无意义,
        // 恢复时顺序/位置由系统与下帧检测恢复)。
        RECT mr = {0, 0, 0, 0}, or_ = {0, 0, 0, 0};
        if (g_hwnd && IsWindow(g_hwnd) && !IsIconic(g_hwnd)) {
            GetWindowRect(g_hwnd, &mr);
            GetWindowRect(s_fsOvlHwnd, &or_);
            bool posChanged = (mr.left != or_.left || mr.top != or_.top ||
                               mr.right != or_.right || mr.bottom != or_.bottom);
            // z-order检测 — overlay必须在主窗上方(允许中间隔系统窗口,
            // 见fsOvlCreate上方注释③)。开顶置瞬间/第三方提窗时主窗会压过overlay
            // → 归位一次修复(顺序+band)。第三方窗口激活不误判: 它只压到两窗
            // 之上, 主窗与overlay相对顺序不变。
            bool ovlAbove = false;
            HWND h = g_hwnd;
            for (int guard = 0; guard < 64 && h; ++guard) {
                h = GetWindow(h, GW_HWNDPREV);
                if (h == s_fsOvlHwnd) {
                    ovlAbove = true;
                    break;
                }
            }
            if (posChanged || !ovlAbove) {
                // insertAfter=主窗(勿用HWND_TOPMOST: 非顶置模式主窗移动时会把
                // overlay误提为topmost浮在所有窗口上):
                // 归位主窗正上方+自动继承主窗band
                SetWindowPos(s_fsOvlHwnd, g_hwnd, mr.left, mr.top,
                             mr.right - mr.left, mr.bottom - mr.top,
                             SWP_NOACTIVATE | SWP_NOOWNERZORDER);
            }
        }
    }
    if (!s_fsOvlShown) {
        // (#2595) FCC_HEADLESS=1: FS overlay显示同样抑制(无人值守跑批零桌面干扰)
        static const bool s_headless =
            [] { const char* e = fcc::envGet("FCC_HEADLESS"); return e && e[0] == '1'; }();
        if (!s_headless) ShowWindow(s_fsOvlHwnd, SW_SHOWNA); // 不抢激活
        s_fsOvlShown = true;
    }
    return s_fsOvlHwnd;
}

/// 隐藏FS overlay (FS未渲染/粒子关闭/切视频时调用; 隐藏后呈现调用方跳过)
void platformFsOverlayHide() {
    if (s_fsOvlHwnd && s_fsOvlShown && IsWindow(s_fsOvlHwnd)) {
        ShowWindow(s_fsOvlHwnd, SW_HIDE);
        s_fsOvlShown = false;
    }
}

/// 销毁FS overlay (程序退出; DComp交换链由dx11FsOverlayRelease另行释放)
void platformFsOverlayShutdown() {
    if (s_fsOvlHwnd && IsWindow(s_fsOvlHwnd))
        DestroyWindow(s_fsOvlHwnd);
    s_fsOvlHwnd = nullptr;
    s_fsOvlShown = false;
    s_fsOvlFailed = false;
}

// ============================================================================
// 剪贴板：文件本体 + 路径文本
// ============================================================================
// 与 shellapi.h 中 DROPFILES 布局一致（1 字节对齐），避免头文件包含顺序问题
#pragma pack(push, 1)
struct FccDropFiles {
    DWORD pFiles;
    POINT pt;
    BOOL fNC;
    BOOL fWide;
};
#pragma pack(pop)

// 文件→剪贴板共用内核：CF_HDROP + CF_UNICODETEXT；
// cut=true 时附加 CFSTR_PREFERREDDROPEFFECT=DROPEFFECT_MOVE
// (资源管理器读到后粘贴=移动文件, 标准 Explorer 剪切语义)
static bool fileToClipboardImpl(const std::string& utf8Path, bool cut) {
    if (utf8Path.empty())
        return false;

    int wlen = MultiByteToWideChar(CP_UTF8, 0, utf8Path.c_str(), -1, nullptr, 0);
    if (wlen <= 0)
        return false;
    std::wstring wpath(static_cast<size_t>(wlen - 1), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8Path.c_str(), -1, wpath.data(), wlen);

    // CF_HDROP: 宽路径 + 双重 NUL 终止
    size_t dropSize = sizeof(FccDropFiles) + (wpath.size() + 2) * sizeof(wchar_t);
    HGLOBAL hDrop = GlobalAlloc(GMEM_MOVEABLE, dropSize);
    if (!hDrop)
        return false;
    auto* df = static_cast<FccDropFiles*>(GlobalLock(hDrop));
    memset(df, 0, dropSize);
    df->pFiles = sizeof(FccDropFiles);
    df->fWide = TRUE;
    wchar_t* dropDst = reinterpret_cast<wchar_t*>(reinterpret_cast<char*>(df) + sizeof(FccDropFiles));
    memcpy(dropDst, wpath.c_str(), (wpath.size() + 1) * sizeof(wchar_t));
    dropDst[wpath.size() + 1] = L'\0';
    GlobalUnlock(hDrop);

    // 纯文本路径（供记事本 / VS Code 等粘贴）
    size_t textBytes = (wpath.size() + 1) * sizeof(wchar_t);
    HGLOBAL hText = GlobalAlloc(GMEM_MOVEABLE, textBytes);
    if (!hText) {
        GlobalFree(hDrop);
        return false;
    }
    memcpy(GlobalLock(hText), wpath.c_str(), textBytes);
    GlobalUnlock(hText);

    // 剪切: "Preferred DropEffect" = DROPEFFECT_MOVE(2, objidl.h; 不引ole头用字面量)
    UINT prefFmt = 0;
    HGLOBAL hPref = nullptr;
    if (cut) {
        prefFmt = RegisterClipboardFormatW(L"Preferred DropEffect");
        if (prefFmt) {
            hPref = GlobalAlloc(GMEM_MOVEABLE, sizeof(DWORD));
            if (hPref) {
                *static_cast<DWORD*>(GlobalLock(hPref)) = 2; // DROPEFFECT_MOVE
                GlobalUnlock(hPref);
            }
        }
    }

    if (!OpenClipboard(g_hwnd)) {
        GlobalFree(hDrop);
        GlobalFree(hText);
        if (hPref) GlobalFree(hPref);
        return false;
    }
    EmptyClipboard();
    // 成功后所有权交给剪贴板，勿再 GlobalFree
    bool ok = SetClipboardData(CF_HDROP, hDrop) != nullptr;
    if (!ok)
        GlobalFree(hDrop);
    if (!SetClipboardData(CF_UNICODETEXT, hText))
        GlobalFree(hText);
    if (hPref) {
        if (!SetClipboardData(prefFmt, hPref))
            GlobalFree(hPref);
    }
    CloseClipboard();
    return ok;
}

bool copyFileToClipboard(const std::string& utf8Path) {
    return fileToClipboardImpl(utf8Path, false);
}

bool cutFileToClipboard(const std::string& utf8Path) {
    return fileToClipboardImpl(utf8Path, true);
}

bool copyTextToClipboard(const std::string& utf8Text) {
    if (utf8Text.empty())
        return false;
    int wlen = MultiByteToWideChar(CP_UTF8, 0, utf8Text.c_str(), -1, nullptr, 0);
    if (wlen <= 0)
        return false;
    size_t textBytes = static_cast<size_t>(wlen) * sizeof(wchar_t);
    HGLOBAL hText = GlobalAlloc(GMEM_MOVEABLE, textBytes);
    if (!hText)
        return false;
    MultiByteToWideChar(CP_UTF8, 0, utf8Text.c_str(), -1,
                        static_cast<wchar_t*>(GlobalLock(hText)), wlen);
    GlobalUnlock(hText);
    if (!OpenClipboard(g_hwnd)) {
        GlobalFree(hText);
        return false;
    }
    EmptyClipboard();
    bool ok = SetClipboardData(CF_UNICODETEXT, hText) != nullptr;
    if (!ok)
        GlobalFree(hText);
    CloseClipboard();
    return ok;
}

// ============================================================================
// WASAPI 会话音量查询/设置(#2118 诊断 → #2154 自愈恢复)
// ============================================================================
#include <mmdeviceapi.h>
#include <audiopolicy.h>
#include <functional>
#pragma comment(lib, "ole32")

// 遍历默认渲染设备上本进程的全部音频会话(视频/音乐/MIDI/bgm可能各建会话),
// 对每个会话调用 fn; fn 返回 true 计入返回值。返回 fn 命中的会话数。
static int forEachSelfSession(const std::function<bool(IAudioSessionControl2*)>& fn) {
    // COM 自备初始化配对(调用线程可能未初始化COM — GUI主线程非必然);
    // 已初始化返回S_FALSE同样SUCCEEDED, 须配对CoUninitialize。
    // RPC_E_CHANGED_MODE(线程为MTA)时沿用既有COM, 不做配对。
    const HRESULT hrInit = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    const bool needUninit = SUCCEEDED(hrInit);

    int matched = 0;
    IMMDeviceEnumerator* devEnum = nullptr;
    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                  IID_PPV_ARGS(&devEnum));
    if (FAILED(hr) || !devEnum) {
        if (needUninit) CoUninitialize();
        return 0;
    }

    IMMDevice* dev = nullptr;
    hr = devEnum->GetDefaultAudioEndpoint(eRender, eMultimedia, &dev);
    devEnum->Release();
    if (FAILED(hr) || !dev) {
        if (needUninit) CoUninitialize();
        return 0;
    }

    IAudioSessionManager2* mgr = nullptr;
    hr = dev->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL,
                       nullptr, (void**)&mgr);
    dev->Release();
    if (FAILED(hr) || !mgr) {
        if (needUninit) CoUninitialize();
        return 0;
    }

    IAudioSessionEnumerator* sesEnum = nullptr;
    hr = mgr->GetSessionEnumerator(&sesEnum);
    mgr->Release();
    if (FAILED(hr) || !sesEnum) {
        if (needUninit) CoUninitialize();
        return 0;
    }

    int count = 0;
    if (SUCCEEDED(sesEnum->GetCount(&count))) {
        const DWORD selfPid = GetCurrentProcessId();
        for (int i = 0; i < count; i++) {
            IAudioSessionControl* ctrl = nullptr;
            if (FAILED(sesEnum->GetSession(i, &ctrl)) || !ctrl) continue;
            IAudioSessionControl2* ctrl2 = nullptr;
            if (SUCCEEDED(ctrl->QueryInterface(&ctrl2)) && ctrl2) {
                DWORD pid = 0;
                if (SUCCEEDED(ctrl2->GetProcessId(&pid)) && pid == selfPid) {
                    if (fn(ctrl2)) matched++;
                }
                ctrl2->Release();
            }
            ctrl->Release();
        }
    }
    sesEnum->Release();
    if (needUninit) CoUninitialize();
    return matched;
}

float win32QueryAppSessionVolume() {
    // 多会话取最小值 = 当前最受限程度
    float result = -1.0f;
    forEachSelfSession([&](IAudioSessionControl2* ctrl2) {
        ISimpleAudioVolume* sav = nullptr;
        if (SUCCEEDED(ctrl2->QueryInterface(&sav)) && sav) {
            float v = 1.0f;
            if (SUCCEEDED(sav->GetMasterVolume(&v)))
                result = (result < 0.0f) ? v : std::min(result, v);
            sav->Release();
            return true;
        }
        return false;
    });
    return result;
}

int win32SetAppSessionVolume(float v01) {
    if (v01 < 0.0f) v01 = 0.0f;
    if (v01 > 1.0f) v01 = 1.0f;
    return forEachSelfSession([&](IAudioSessionControl2* ctrl2) {
        ISimpleAudioVolume* sav = nullptr;
        if (SUCCEEDED(ctrl2->QueryInterface(&sav)) && sav) {
            HRESULT hr = sav->SetMasterVolume(v01, nullptr);
            sav->Release();
            return SUCCEEDED(hr);
        }
        return false;
    });
}

// ============================================================================
// (#16628) 系统光标隐藏/显示 — 自身状态跟踪防ShowCursor计数漂移;
// 退出fcc强制恢复(cleanupPlatformWin32兜底)。
// ============================================================================
static std::atomic<bool> s_cursorHidden{false};

void fccSetCursorHidden(bool hidden) {
    bool expect = s_cursorHidden.exchange(hidden);
    if (expect == hidden) return;   // 状态未变, 防重复ShowCursor计数漂移
    ShowCursor(hidden ? FALSE : TRUE);
}

bool fccCursorHidden() { return s_cursorHidden.load(); }

// ============================================================================
// 清理（关闭时调用）
// ============================================================================
void cleanupPlatformWin32() {
    platformFsOverlayShutdown(); // FS全穿透overlay一并清理
    trayShutdown();              // (#3415) 托盘图标移除(退出时NIM_DELETE)
    if (s_cursorHidden.exchange(false)) ShowCursor(TRUE); // (#16628) 退出强制恢复光标
    if (s_interactiveRgn) { DeleteObject(s_interactiveRgn); s_interactiveRgn = nullptr; }
    if (s_lastSetRgn) { DeleteObject(s_lastSetRgn); s_lastSetRgn = nullptr; }
    if (g_hwnd) DestroyWindow(g_hwnd);
}

#endif // _WIN32
