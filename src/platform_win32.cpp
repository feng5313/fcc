// ============================================================================
// fcc — Windows 平台层实现
// ============================================================================
#include "platform_win32.h"

#ifdef _WIN32

#include "log.h"
#include "gl_helpers.h"
#include "viewer.h"
#include "config.h"
#include "adaptive_quality.h" // #7817 阴影降级查询(命中区域同步)
#include "curve.h" // #8523 imageShadowEnabled(本图"设置"阴影覆盖, 命中区域同步)
#include "settings_ui.h"
#include "font_registry.h"
#include "particle/particle_ui.h"
#include "desktop_wallpaper.h"
#include "music_control_panel.h"
#include "video_control_panel.h"

#include <imgui.h>
#include <imgui_internal.h>

#include <cstdio>
#include <cstring>
#include <cmath>
#include <atomic>
#include <shellapi.h>
#include <tlhelp32.h>
#include <windowsx.h>
#include <imm.h>
#pragma comment(lib, "imm32")

// #1637: 安装程序版"安装"入口/向导覆盖层命中矩形(self_installer.cpp 提供)
extern "C" bool selfInstHitRect(float* px, float* py, float* pw, float* ph);

#ifndef FCC_USE_DX11
#ifndef GLFW_INCLUDE_NONE
#define GLFW_INCLUDE_NONE
#endif
#include <GLFW/glfw3.h>
#define GLFW_EXPOSE_NATIVE_WIN32
#include <GLFW/glfw3native.h>
#endif

#ifdef FCC_USE_DX11
// #1650: VM 检测（dx11_context.cpp）— 决定窗口是否带 WS_EX_NOREDIRECTIONBITMAP
#include "dx11_context.h"
#endif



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
static float g_dpiScale = 1.0f;
#ifdef FCC_USE_DX11
// #7812: 快速渲染模式 UPLW 呈现资源 (presentFastUplw 内部管理)
HDC g_uplwDC = nullptr;
void* g_uplwBits = nullptr;
void presentFastUplw(uint8_t* bgra);
#endif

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
// 单实例强制（速退开启实例总是被终止；驻留实例仅在 killResident=false 时受保护）
// #8463: killResident=true = 严格单实例（未勾选"允许多开"）— 驻留实例一并终止,
//        保留新的关闭老的; 壁纸模式/截屏/插件忙碌实例仍受保护不受影响。
// 注意：仅当目标进程与本进程的 exe 完整路径相同时才视为"同一实例"。
//       不同路径（例如 D:\work\fcc\build\debug\fcc.exe 与发布版安装路径）互不影响。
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
                if (_wcsicmp(pe.szExeFile, L"fcc.exe") == 0 && pe.th32ProcessID != myPid) {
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
                        // 速退关闭(驻留): killResident=true(严格单实例 #8463)时不再受保护
                        if (!killResident && GetPropW(hw, L"fcc_resident")) { isProtected = true; break; }
                        // 插件忙碌（任意 fcc_plugin_* 属性）
                        if (GetPropW(hw, L"fcc_plugin_busy")) { isProtected = true; break; }
                        // 桌面背景模式：不被其他 fcc 进程替代/杀死（任何模式下保护 #8463）
                        if (GetPropW(hw, L"fcc_desktop_mode")) { isProtected = true; break; }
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
// 音乐模式单实例：终止其他音乐模式的 fcc.exe 进程（即使速退关闭(驻留)也终止）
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
// 鼠标穿透：SetWindowRgn 精确命中区域
// updateWindowHitRegion构建交互区域 → s_interactiveRgn + SetWindowRgn
// 区域外鼠标穿透到桌面（SetWindowRgn裁剪窗口命中区域）
//
// EqualRgn优化: SetWindowRgn只在区域真正变化时调用
// 图片静止时区域不变→跳过SetWindowRgn→避免DWM每帧重组合
// 拖拽/动画时区域变化→正常调用SetWindowRgn
// ============================================================================
static HRGN s_interactiveRgn = nullptr;  // 精确交互区域（不含阴影），供fccIsPointInteractive + SetWindowRgn
static HRGN s_lastSetRgn = nullptr;  // 上次SetWindowRgn的区域，用于EqualRgn对比
HRGN getInteractiveRgn() { return s_interactiveRgn; }

// #1778-R3: 粒子warmup gate期间置true — SetWindowRgn的DWM合成会同步等GPU,
// phys绑定工作(~2s)占用GPU时首次调用实测阻塞1.9s; gate解除后置false,
// 区域变化帧自然补设(见updateWindowHitRegion尾部)
// #1778-R6b(Z6b): v5前此gate为死代码(无调用者)=1.7s hit段卡死仍在; 改atomic
// (Z6a收尾job在worker线程开关)并由调用方配合invalidateHitRegionCache强制补设
static std::atomic<bool> s_hitRgnDeferred{false};
void setHitRgnDeferred(bool deferred) { s_hitRgnDeferred.store(deferred); }

// #1778 Z6b: 使EqualRgn缓存失效 — gate期间跳过的SetWindowRgn在gate解除后
// 若区域恰不再变化将被永久漏设(区域陈旧=鼠标穿透错位), 强制下一帧补设一次
void invalidateHitRegionCache() {
    if (s_lastSetRgn) { DeleteObject(s_lastSetRgn); s_lastSetRgn = nullptr; }
}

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
// SetWindowRgn设置窗口命中区域（DComp窗口同时也裁剪渲染，因此须含阴影）
void updateWindowHitRegion() {
    if (!g_hwnd) return;

    HRGN hitRgn = CreateRectRgn(0, 0, 0, 0);

    // 顶部信息栏触发条：始终存在（即使信息栏隐藏），
    // 保证鼠标移到屏幕顶部时能被检测到 → 触发显示信息栏
    {
        HRGN topStrip = CreateRectRgn(0, 0, (int)g_viewer.screenW, 8);
        CombineRgn(hitRgn, hitRgn, topStrip, RGN_OR);
        DeleteObject(topStrip);
    }

    // 图片区域（含阴影——SetWindowRgn在DComp窗口同时裁剪渲染和命中）
    if (g_viewer.dimsLoaded) {
        float cx = g_viewer.screenW * 0.5f + g_viewer.offsetX;
        float cy = g_viewer.screenH * 0.5f + g_viewer.offsetY;
        float halfW = g_viewer.baseW * g_viewer.scale * 0.5f;
        float halfH = g_viewer.baseH * g_viewer.scale * 0.5f;
        // #8523: imageShadowEnabled()=本图"设置"覆盖优先(与渲染一致)
        float shadowPx = imageShadowEnabled() ? (g_config.shadowBlur + g_config.shadowSpread) : 0.0f;
#ifdef FCC_USE_DX11
        // #7806: 快速渲染模式禁用阴影 → 命中区域也不含阴影边距(与渲染一致)
        if (g_fastRenderMode) shadowPx = 0.0f;
#endif
        // #7817: 自适应画质降级第1档阴影关闭 → 命中区域同步(与渲染一致)
        if (aq::shadowOff()) shadowPx = 0.0f;
        float rad = g_viewer.rotation * 3.14159265f / 180.0f;
        float c = fabsf(cosf(rad)), s = fabsf(sinf(rad));
        float bbHalfW = halfW * c + halfH * s;
        float bbHalfH = halfW * s + halfH * c;
        int x1 = std::max(0, (int)(cx - bbHalfW - shadowPx));
        int y1 = std::max(0, (int)(cy - bbHalfH - shadowPx));
        int x2 = std::min((int)g_viewer.screenW, (int)(cx + bbHalfW + shadowPx));
        int y2 = std::min((int)g_viewer.screenH, (int)(cy + bbHalfH + shadowPx));
        if (x2 > x1 && y2 > y1) {
            HRGN imgRgn = CreateRectRgn(x1, y1, x2, y2);
            CombineRgn(hitRgn, hitRgn, imgRgn, RGN_OR);
            DeleteObject(imgRgn);
        }
    }

    // 信息栏
    if (g_viewer.infoBarVisible) {
        HRGN bar = CreateRectRgn(0, 0, (int)g_viewer.screenW, 40);
        CombineRgn(hitRgn, hitRgn, bar, RGN_OR);
        DeleteObject(bar);
    }

    // 视频/音乐面板区域（仅面板可见时纳入，不含触发区扩展）
    {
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

    // 设置窗口
    if (isSettingsOpen()) {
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
    if (isPhysicsParamsOpen()) {
        float winLeft, winTop, winRight, winBottom;
        if (getPhysicsParamsWindowRect(winLeft, winTop, winRight, winBottom)) {
            HRGN sr = CreateRectRgn((int)winLeft, (int)winTop, (int)winRight, (int)winBottom);
            CombineRgn(hitRgn, hitRgn, sr, RGN_OR); DeleteObject(sr);
        }
    }
    if (isCurvePhysicsOpen()) {
        float winLeft, winTop, winRight, winBottom;
        if (getCurvePhysicsWindowRect(winLeft, winTop, winRight, winBottom)) {
            HRGN sr = CreateRectRgn((int)winLeft, (int)winTop, (int)winRight, (int)winBottom);
            CombineRgn(hitRgn, hitRgn, sr, RGN_OR); DeleteObject(sr);
        }
    }

    // 关联提示窗口
    if (isAssocPromptOpen()) {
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

    // 粒子面板
    if (particles::g_particleUI && particles::g_particleUI->isPanelOpen()) {
        float pl, pt, pr, pb;
        particles::g_particleUI->getPanelRect(pl, pt, pr, pb);
        if (particles::g_particleUI->isPanelRectValid() && pr > pl && pb > pt) {
            HRGN pr2 = CreateRectRgn((int)pl, (int)pt, (int)pr, (int)pb);
            CombineRgn(hitRgn, hitRgn, pr2, RGN_OR); DeleteObject(pr2);
        }
    }


    // Toast 提示区域（Toast 可能在信息栏/图片/面板之外，需要纳入窗口可见区域）
    if (!g_viewer.toastText.empty() && g_viewer.currentTime < g_viewer.toastHideTime) {
        // 估算 Toast 矩形：与 renderer.cpp 中 toast 渲染逻辑一致
        // tpY 至少 36（信息栏下方），toastX/toastY 为鼠标位置快照
        float padX = 24.0f, padY = 12.0f;
        float cx = g_viewer.toastX;
        float cy = g_viewer.toastY - 20.0f;
        float minY = g_viewer.infoBarVisible ? 36.0f : 4.0f;
        // 用保守估算：toast 宽度≈300px, 高度≈40px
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
    }

    // #1637: 安装程序版 — "安装"文字/向导覆盖层区域并入命中区域。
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

    // 1. 确定是否为全屏粒子模式 / 桌面背景模式（需整屏黑底可见）
    bool particleFullScreen = particles::g_particleUI &&
        particles::g_particleUI->isActive() &&
        !particles::g_particleUI->isImageAreaScope();
    bool desktopFullScreen = desktopWallpaperIsActive();
    bool forceFullScreen = particleFullScreen || desktopFullScreen;

    // 2. 更新 s_interactiveRgn（与 SetWindowRgn 一致，供fccIsPointInteractive使用）
    if (s_interactiveRgn) DeleteObject(s_interactiveRgn);
    HRGN targetRgn;
    if (forceFullScreen) {
        s_interactiveRgn = CreateRectRgn(0, 0, (int)g_viewer.screenW, (int)g_viewer.screenH);
        targetRgn = CreateRectRgn(0, 0, (int)g_viewer.screenW, (int)g_viewer.screenH);
    } else {
        s_interactiveRgn = CreateRectRgn(0, 0, 1, 1);
        CombineRgn(s_interactiveRgn, hitRgn, nullptr, RGN_COPY);
        targetRgn = CreateRectRgn(0, 0, 1, 1);
        CombineRgn(targetRgn, hitRgn, nullptr, RGN_COPY);
    }
    DeleteObject(hitRgn);

#ifdef FCC_USE_DX11
    // #7812: 快速渲染模式 — UPLW 逐像素 alpha 呈现: alpha=0 区域由 Windows
    // 自动鼠标穿透, 无需(且禁止) SetWindowRgn。区域只更新 s_interactiveRgn
    // (供 fccIsPointInteractive 判定), 窗口保持全屏但透明部分穿透。
    if (g_fastRenderMode && !forceFullScreen) {
        if (s_lastSetRgn) { DeleteObject(s_lastSetRgn); s_lastSetRgn = nullptr; }
        DeleteObject(targetRgn);
        return;
    }
#endif

    // EqualRgn优化: 仅在区域真正变化时才调用SetWindowRgn
    if (s_lastSetRgn && EqualRgn(s_lastSetRgn, targetRgn)) {
        DeleteObject(targetRgn);
    } else {
        if (s_lastSetRgn) DeleteObject(s_lastSetRgn);
        s_lastSetRgn = CreateRectRgn(0, 0, 1, 1);
        CombineRgn(s_lastSetRgn, targetRgn, nullptr, RGN_COPY);
        // #1778-R3: 粒子warmup锁期间延迟SetWindowRgn — phys dispatch提交后
        // 驱动锁ctx做~2s绑定工作, SetWindowRgn的DWM合成同步等GPU → 首次调用
        // 实测阻塞1.9s(帧时序hit段); gate期间跳过, s_lastSetRgn保持旧值,
        // gate解除后首个变化帧自然补设(区域计算照常, 鼠标穿透判定用s_interactiveRgn不受影响)
        if (!s_hitRgnDeferred) {
            SetWindowRgn(g_hwnd, targetRgn, FALSE);
        } else {
            DeleteObject(targetRgn);
            dbgPrint("[fcc] updateWindowHitRegion: SetWindowRgn延迟(粒子warmup锁期间)\n");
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

void registerWindowClass(HICON hIcon) {
    setAppUserModelID(L"Peng.fcc");

    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = DefWindowProcW;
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
#ifdef FCC_USE_DX11
    // DX11 模式：WS_EX_NOREDIRECTIONBITMAP（DirectComposition 管理合成）
    // #1650: VM/BasicRenderDriver 下 DComp 内容不上屏 → 用 HWND 交换链，
    // 此时窗口必须有 DWM 重定向表面 → 创建时就不带 WS_EX_NOREDIRECTIONBITMAP
    DWORD vmCompatEx = WS_EX_TOPMOST | WS_EX_APPWINDOW;
    bool vmCompat = dx11IsBasicRenderDriver();
    if (!vmCompat) vmCompatEx |= WS_EX_NOREDIRECTIONBITMAP;
    else vmCompatEx |= WS_EX_LAYERED;  // #7812: UPLW逐像素alpha呈现, 弃SetWindowRgn
    g_hwnd = CreateWindowExW(
        vmCompatEx,
        L"fccWindow", L"fcc",
        WS_POPUP,
        0, 0, width, height,
        nullptr, nullptr, GetModuleHandle(nullptr), nullptr);
    if (vmCompat)
        dbgPrint("[fcc] VM/BasicRenderDriver: 窗口WS_EX_LAYERED+UPLW逐像素alpha呈现 (无SetWindowRgn)\n");
#else
    // OpenGL 模式：使用 WS_EX_LAYERED（UpdateLayeredWindow 管理合成）
    g_hwnd = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_APPWINDOW,
        L"fccWindow", L"fcc",
        WS_POPUP,
        0, 0, width, height,
        nullptr, nullptr, GetModuleHandle(nullptr), nullptr);
#endif

    if (!g_hwnd) {
        dbgPrint("创建分层窗口失败: 错误 %lu\n", GetLastError());
    } else {
        // 看图窗口不是文本框：默认断开 IME，避免快捷键被输入法吞掉
        ImmAssociateContextEx(g_hwnd, nullptr, 0);
    }
    return g_hwnd;
}

// ============================================================================
// 始终置顶 — 统一应用入口
// 窗口以 WS_EX_TOPMOST 创建；此函数负责在运行期把 g_config.alwaysOnTop
// 实际同步到窗口 z-order。设置窗勾选、插件 API、启动初始化、
// 桌面壁纸 detach 恢复均走此入口（#1623 修复"始终置顶"设置无效）。
// ============================================================================
void applyAlwaysOnTop() {
    if (!g_hwnd)
        return;
    // 桌面壁纸模式：窗口 reparent 到 WorkerW 且被压至 HWND_BOTTOM，
    // 层级由壁纸模块管理；置顶操作此时无意义且会破坏桌面层叠。
    if (desktopWallpaperIsActive())
        return;
    HWND insertAfter = g_config.alwaysOnTop ? HWND_TOPMOST : HWND_NOTOPMOST;
    if (!SetWindowPos(g_hwnd, insertAfter, 0, 0, 0, 0,
                      SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE)) {
        dbgPrint("[fcc] applyAlwaysOnTop(%d) SetWindowPos 失败: %lu\n",
                 (int)g_config.alwaysOnTop, GetLastError());
    }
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

    const bool wantIme = data->WantVisible || data->WantTextInput;
    ImmAssociateContextEx(hwnd, nullptr, wantIme ? IACE_DEFAULT : 0);
    // OpenGL 路径：ImGui 视口可能是隐藏的 GLFW 窗，实际按键落在分层窗 g_hwnd
    if (g_hwnd && g_hwnd != hwnd)
        ImmAssociateContextEx(g_hwnd, nullptr, wantIme ? IACE_DEFAULT : 0);
    if (!wantIme)
        return;

    if (HIMC himc = ImmGetContext(hwnd)) {
        COMPOSITIONFORM composition_form = {};
        composition_form.ptCurrentPos.x = (LONG)data->InputPos.x;
        composition_form.ptCurrentPos.y = (LONG)data->InputPos.y;
        composition_form.dwStyle = CFS_FORCE_POSITION;
        ImmSetCompositionWindow(himc, &composition_form);
        CANDIDATEFORM candidate_form = {};
        candidate_form.dwStyle = CFS_CANDIDATEPOS;
        candidate_form.ptCurrentPos.x = (LONG)data->InputPos.x;
        candidate_form.ptCurrentPos.y = (LONG)data->InputPos.y;
        ImmSetCandidateWindow(himc, &candidate_form);
        ImmReleaseContext(hwnd, himc);
    }
}

void setupFccImeHandling() {
    if (g_hwnd)
        ImmAssociateContextEx(g_hwnd, nullptr, 0);
    ImGui::GetPlatformIO().Platform_SetImeDataFn = Fcc_PlatformSetImeData;
}

// ============================================================================
// 隐藏 GLFW 窗口（使其完全透明）— 仅 OpenGL 模式
// ============================================================================
#ifndef FCC_USE_DX11
void hideGlfwWindow(GLFWwindow* win) {
    HWND glfwHwnd = glfwGetWin32Window(win);
    if (glfwHwnd) {
        LONG_PTR exStyle = GetWindowLongPtr(glfwHwnd, GWL_EXSTYLE);
        SetWindowLongPtr(glfwHwnd, GWL_EXSTYLE, exStyle | WS_EX_LAYERED);
        SetLayeredWindowAttributes(glfwHwnd, 0, 0, LWA_ALPHA);
    }
}

// ============================================================================
// 用于 UpdateLayeredWindow 的离屏 DC — 仅 OpenGL 模式
// ============================================================================
bool ensureOffscreenDC(int w, int h) {
    static int s_dcW = 0, s_dcH = 0;
    if (g_offscreenDC[0] && g_offscreenBmp[0] && s_dcW == w && s_dcH == h) return true;

    for (int i = 0; i < 2; i++) {
        if (g_offscreenBmp[i]) { DeleteObject(g_offscreenBmp[i]); g_offscreenBmp[i] = nullptr; }
        if (g_offscreenDC[i]) { DeleteDC(g_offscreenDC[i]); g_offscreenDC[i] = nullptr; }
    }

    HDC screenDC = GetDC(nullptr);
    if (!screenDC) return false;

    BITMAPINFO bi = {};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;

    for (int i = 0; i < 2; i++) {
        g_offscreenDC[i] = CreateCompatibleDC(screenDC);
        if (!g_offscreenDC[i]) { ReleaseDC(nullptr, screenDC); return false; }
        g_offscreenBmp[i] = CreateDIBSection(screenDC, &bi, DIB_RGB_COLORS, &g_offscreenBits[i], nullptr, 0);
        if (!g_offscreenBmp[i]) { DeleteDC(g_offscreenDC[i]); g_offscreenDC[i] = nullptr; ReleaseDC(nullptr, screenDC); return false; }
        HBITMAP oldBmp = (HBITMAP)SelectObject(g_offscreenDC[i], g_offscreenBmp[i]);
        if (oldBmp) DeleteObject(oldBmp);
    }
    ReleaseDC(nullptr, screenDC);
    s_dcW = w; s_dcH = h;
    return true;
}

// ============================================================================
// 通过 UpdateLayeredWindow 呈现 — 仅 OpenGL 模式
// ============================================================================
void presentLayeredWindow() {
    if (!g_hwnd || !IsWindow(g_hwnd) || !g_pixelBuffer) return;
    int w = g_fboW, h = g_fboH;
    if (w <= 0 || h <= 0) return;

    ensureOffscreenDC(w, h);
    if (!g_offscreenDC[0] || !g_offscreenBmp[0]) return;

    unsigned char* dst = (unsigned char*)g_offscreenBits[0];
    int rowBytes = w * 4;
    for (int y = 0; y < h; y++) {
        memcpy(dst + y * rowBytes, g_pixelBuffer + (h - 1 - y) * rowBytes, rowBytes);
    }

    POINT ptSrc = { 0, 0 };
    SIZE sizeWnd = { w, h };
    BLENDFUNCTION blend = { AC_SRC_OVER, 0, 255, AC_SRC_ALPHA };
    if (!UpdateLayeredWindow(g_hwnd, nullptr, nullptr, &sizeWnd, g_offscreenDC[0], &ptSrc, 0, &blend, ULW_ALPHA)) {
        dbgPrint("UpdateLayeredWindow 失败: 错误 %lu\n", GetLastError());
        g_hwnd = nullptr;
    }
}
#endif // !FCC_USE_DX11

// ============================================================================
// #7812: 快速渲染模式(VM) UpdateLayeredWindow 呈现 — DX11路径专用
// GPU渲染回读 → 预乘alpha DIB → UPLW。逐像素alpha由Windows合成,
// 鼠标在alpha=0区域自动穿透 → 无需 SetWindowRgn, 图片永远完整。
// ============================================================================
#ifdef FCC_USE_DX11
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

void presentFastUplw(uint8_t* bgra /* 行主序 top-down, 已预乘 */) {
    if (!g_hwnd || !IsWindow(g_hwnd)) return;
    int w = g_dx11.width, h = g_dx11.height;
    if (w <= 0 || h <= 0 || !bgra) return;
    if (!ensureFastUplwDC(w, h)) return;

    // DIB 即预乘BGRA, 直接按行拷贝
    memcpy(g_uplwBits, bgra, (size_t)w * h * 4);

    POINT ptSrc = { 0, 0 };
    SIZE sizeWnd = { w, h };
    BLENDFUNCTION blend = { AC_SRC_OVER, 0, 255, AC_SRC_ALPHA };
    if (!UpdateLayeredWindow(g_hwnd, nullptr, nullptr, &sizeWnd,
                             g_uplwDC, &ptSrc, 0, &blend, ULW_ALPHA)) {
        dbgPrint("UpdateLayeredWindow 失败: 错误 %lu\n", GetLastError());
    }
}
#endif

// ============================================================================
// #1855R2: 全屏粒子(发射位置=5)专用呈现层 — UPLW 全穿透 overlay 窗口
// FS粒子像素由主线程consume写入本模块的DIB并UpdateLayeredWindow呈现。
// 为什么独立窗口: SetWindowRgn在DComp窗口同时裁剪渲染+命中(区域=可见性=
// 命中), 单窗口无法"粒子可见且鼠标穿透" — 区域方案实测粒子拦截鼠标且
// tile未覆盖处闪烁。WS_EX_LAYERED|WS_EX_TRANSPARENT = 整窗点击/悬停全穿透
// (经典click-through overlay), 鼠标吸引/驱离由GetCursorPos全局轮询驱动,
// 不依赖窗口消息 → 穿透与交互天然共存(先处理交互再穿透)。
// 像素格式: 预乘BGRA bottom-up (GL GL_BGRA直出+GL混合已预乘, DIB正高度
// =bottom-up行序一致零翻转)。
// 注意: 桌面壁纸模式(WorkerW子窗口)下隐藏 — topmost overlay会盖住桌面。
// ============================================================================
namespace {
HWND s_fsOvlHwnd = nullptr;
HDC s_fsOvlDc = nullptr;
HBITMAP s_fsOvlBmp = nullptr;
void *s_fsOvlBits = nullptr;
int s_fsOvlW = 0, s_fsOvlH = 0;
bool s_fsOvlShown = false;
bool s_fsOvlFailed = false; // UPLW连续失败→永久隐藏(防每帧刷错误日志)

bool fsOvlEnsureWindow() {
    if (s_fsOvlHwnd && IsWindow(s_fsOvlHwnd))
        return true;
    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = DefWindowProcW;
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
        WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW |
            WS_EX_TOPMOST,
        L"fccFsOverlay", L"", WS_POPUP, mr.left, mr.top, sw, sh, nullptr,
        nullptr, GetModuleHandle(nullptr), nullptr);
    if (!s_fsOvlHwnd)
        return false;
    // 置于主窗正上方(同 topmost band), 不抢激活
    if (g_hwnd && IsWindow(g_hwnd))
        SetWindowPos(s_fsOvlHwnd, g_hwnd, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    return true;
}

bool fsOvlEnsureDC(int w, int h) {
    if (s_fsOvlDc && s_fsOvlBmp && s_fsOvlW == w && s_fsOvlH == h)
        return true;
    if (s_fsOvlBmp) { DeleteObject(s_fsOvlBmp); s_fsOvlBmp = nullptr; }
    if (s_fsOvlDc) { DeleteDC(s_fsOvlDc); s_fsOvlDc = nullptr; }
    HDC screenDC = GetDC(nullptr);
    if (!screenDC) return false;
    BITMAPINFO bi = {};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = +h; // bottom-up: 与GL回读行序一致, 零翻转
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    s_fsOvlDc = CreateCompatibleDC(screenDC);
    if (s_fsOvlDc)
        s_fsOvlBmp = CreateDIBSection(screenDC, &bi, DIB_RGB_COLORS,
                                      &s_fsOvlBits, nullptr, 0);
    ReleaseDC(nullptr, screenDC);
    if (s_fsOvlBmp) {
        HBITMAP old = (HBITMAP)SelectObject(s_fsOvlDc, s_fsOvlBmp);
        if (old) DeleteObject(old);
        s_fsOvlW = w;
        s_fsOvlH = h;
        return true;
    }
    if (s_fsOvlDc) { DeleteDC(s_fsOvlDc); s_fsOvlDc = nullptr; }
    return false;
}

// RT像素(w×h)最近邻放大到DIB(dw×dh)。整数倍走快路径(行复制+纵向memcpy),
// 非整数倍走通用最近邻。4K屏: RT=1920×1080 → DIB=3840×2160, 2×整数快路径。
void fsOvlStretchCopy(const uint8_t *src, int w, int h, uint8_t *dst, int dw, int dh) {
    if (dw == w && dh == h) { // 同尺寸直拷
        memcpy(dst, src, (size_t)w * h * 4);
        return;
    }
    if (dw % w == 0 && dh % h == 0) { // 整数倍: 行内像素复制+行memcpy
        const int sx = dw / w, sy = dh / h;
        const size_t dstRowBytes = (size_t)dw * 4;
        for (int y = 0; y < h; y++) {
            const uint32_t *srcRow = (const uint32_t *)(src + (size_t)y * w * 4);
            uint8_t *dstBase = dst + (size_t)y * sy * dstRowBytes;
            if (sx == 1) {
                memcpy(dstBase, srcRow, dstRowBytes);
            } else {
                uint32_t *dstRow = (uint32_t *)dstBase;
                for (int x = 0; x < w; x++) {
                    uint32_t p = srcRow[x];
                    for (int i = 0; i < sx; i++)
                        dstRow[x * sx + i] = p;
                }
            }
            for (int yy = 1; yy < sy; yy++)
                memcpy(dstBase + yy * dstRowBytes, dstBase, dstRowBytes);
        }
        return;
    }
    // 通用最近邻
    for (int y = 0; y < dh; y++) {
        const uint8_t *srcRow = src + (size_t)((int)((float)y * h / dh)) * w * 4;
        uint32_t *dstRow = (uint32_t *)(dst + (size_t)y * dw * 4);
        for (int x = 0; x < dw; x++)
            dstRow[x] = ((const uint32_t *)srcRow)[(int)((float)x * w / dw)];
    }
}
} // namespace

/// 呈现一帧FS粒子像素 (主线程consume调用; bgra=预乘BGRA bottom-up, 尺寸w×h=RT)
/// 实测UPLW不拉伸: psize≠位图尺寸时整窗不绘制(临时实验V3/V4证实) → DIB=窗口
/// (全屏)尺寸, RT像素本地放大后拷入DIB, UPLW psize=窗口尺寸。
/// 粒子面板/信息栏打开时从overlay抠洞 — 视觉层级与旧swapchain合成一致
/// (面板在鱼之上, 鱼不遮挡编辑UI); 洞内点击本就穿透到主窗面板, 交互不变。
void platformFsOverlayUpdate(const uint8_t *bgra, int w, int h) {
    if (!bgra || w <= 0 || h <= 0 || s_fsOvlFailed)
        return;
    if (desktopWallpaperIsActive()) { // 壁纸模式隐藏(见上注)
        platformFsOverlayHide();
        return;
    }
    if (!fsOvlEnsureWindow()) {
        s_fsOvlFailed = true;
        return;
    }
    RECT mr = {0, 0, 0, 0};
    GetWindowRect(s_fsOvlHwnd, &mr);
    int dw = mr.right - mr.left, dh = mr.bottom - mr.top;
    if (dw <= 0 || dh <= 0) {
        s_fsOvlFailed = true;
        return;
    }
    if (!fsOvlEnsureDC(dw, dh)) {
        s_fsOvlFailed = true;
        return;
    }
    fsOvlStretchCopy(bgra, w, h, (uint8_t *)s_fsOvlBits, dw, dh);

    // 抠洞 (仅在面板/信息栏矩形变化时重建region, 防每帧SetWindowRgn的DWM开销)
    static float s_lastHole[4] = {-1, -1, -1, -1}; // pl,pt,pr,pb (含信息栏合并)
    float hole[4] = {-1, -1, -1, -1};
    if (particles::g_particleUI && particles::g_particleUI->isPanelOpen() &&
        particles::g_particleUI->isPanelRectValid()) {
        float pl, pt, pr, pb;
        particles::g_particleUI->getPanelRect(pl, pt, pr, pb);
        if (pr > pl && pb > pt) {
            hole[0] = pl; hole[1] = pt; hole[2] = pr; hole[3] = pb;
        }
    }
    bool holeChanged = memcmp(hole, s_lastHole, sizeof(hole)) != 0;
    if (holeChanged) {
        RECT mr = {0, 0, 0, 0};
        GetWindowRect(s_fsOvlHwnd, &mr);
        int sw = mr.right - mr.left, sh = mr.bottom - mr.top;
        HRGN ovlRgn = CreateRectRgn(0, 0, sw, sh);
        if (hole[2] > hole[0] && hole[3] > hole[1]) {
            HRGN panelRgn = CreateRectRgn((int)hole[0], (int)hole[1],
                                          (int)hole[2] + 1, (int)hole[3] + 1);
            CombineRgn(ovlRgn, ovlRgn, panelRgn, RGN_DIFF);
            DeleteObject(panelRgn);
        }
        SetWindowRgn(s_fsOvlHwnd, ovlRgn, FALSE); // 调用后系统持有ovlRgn
        memcpy(s_lastHole, hole, sizeof(hole));
    }

    RECT mr2 = {0, 0, 0, 0};
    GetWindowRect(s_fsOvlHwnd, &mr2);
    POINT ptSrc = {0, 0};
    SIZE sizeWnd = {mr2.right - mr2.left, mr2.bottom - mr2.top};
    BLENDFUNCTION blend = {AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
    if (!UpdateLayeredWindow(s_fsOvlHwnd, nullptr, nullptr, &sizeWnd,
                             s_fsOvlDc, &ptSrc, 0, &blend, ULW_ALPHA)) {
        // 首次失败重试一次(窗口首帧rect未就绪等瞬态); 仍失败→永久放弃
        static int s_failN = 0;
        if (++s_failN > 8) {
            s_fsOvlFailed = true;
            dbgPrint("[fcc] FS overlay UPLW持续失败, 停用 (err=%lu)\n",
                     GetLastError());
        }
        return;
    }
    if (!s_fsOvlShown) {
        ShowWindow(s_fsOvlHwnd, SW_SHOWNA); // 不抢激活
        s_fsOvlShown = true;
    }
}

/// 隐藏FS overlay (FS未渲染/粒子关闭/切视频时调用; 隐藏后跳过UPLW零开销)
void platformFsOverlayHide() {
    if (s_fsOvlHwnd && s_fsOvlShown && IsWindow(s_fsOvlHwnd)) {
        ShowWindow(s_fsOvlHwnd, SW_HIDE);
        s_fsOvlShown = false;
    }
}

/// 销毁FS overlay (程序退出)
void platformFsOverlayShutdown() {
    if (s_fsOvlBmp) { DeleteObject(s_fsOvlBmp); s_fsOvlBmp = nullptr; }
    if (s_fsOvlDc) { DeleteDC(s_fsOvlDc); s_fsOvlDc = nullptr; }
    if (s_fsOvlHwnd && IsWindow(s_fsOvlHwnd))
        DestroyWindow(s_fsOvlHwnd);
    s_fsOvlHwnd = nullptr;
    s_fsOvlBits = nullptr;
    s_fsOvlShown = false;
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

bool copyFileToClipboard(const std::string& utf8Path) {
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

    if (!OpenClipboard(g_hwnd)) {
        GlobalFree(hDrop);
        GlobalFree(hText);
        return false;
    }
    EmptyClipboard();
    // 成功后所有权交给剪贴板，勿再 GlobalFree
    bool ok = SetClipboardData(CF_HDROP, hDrop) != nullptr;
    if (!ok)
        GlobalFree(hDrop);
    if (!SetClipboardData(CF_UNICODETEXT, hText))
        GlobalFree(hText);
    CloseClipboard();
    return ok;
}

// ============================================================================
// 清理（关闭时调用）
// ============================================================================
void cleanupPlatformWin32() {
#ifndef FCC_USE_DX11
    for (int i = 0; i < 2; i++) {
        if (g_offscreenBmp[i]) DeleteObject(g_offscreenBmp[i]);
        if (g_offscreenDC[i]) DeleteDC(g_offscreenDC[i]);
    }
#endif
    platformFsOverlayShutdown(); // #1855R2: FS全穿透overlay一并清理
    if (s_interactiveRgn) { DeleteObject(s_interactiveRgn); s_interactiveRgn = nullptr; }
    if (s_lastSetRgn) { DeleteObject(s_lastSetRgn); s_lastSetRgn = nullptr; }
    if (g_hwnd) DestroyWindow(g_hwnd);
}

#endif // _WIN32
