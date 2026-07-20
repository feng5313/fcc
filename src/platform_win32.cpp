// ============================================================================
// fcc — Windows 平台层实现
// ============================================================================
#include "platform_win32.h"

#ifdef _WIN32

#include "log.h"
#include "gl_helpers.h"
#include "viewer.h"
#include "config.h"
#include "settings_ui.h"
#include "font_registry.h"
#include "particle/particle_demo.h"

#include <imgui.h>
#include <imgui_internal.h>

#include <cstdio>
#include <cstring>
#include <cmath>
#include <shellapi.h>
#include <tlhelp32.h>
#include <windowsx.h>

#ifndef FCC_USE_DX11
#ifndef GLFW_INCLUDE_NONE
#define GLFW_INCLUDE_NONE
#endif
#include <GLFW/glfw3.h>
#define GLFW_EXPOSE_NATIVE_WIN32
#include <GLFW/glfw3native.h>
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
// 单实例强制（驻留模式实例受保护，非驻留实例被终止）
// ============================================================================
void killExistingInstance() {
    DWORD myPid = GetCurrentProcessId();
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap != INVALID_HANDLE_VALUE) {
        PROCESSENTRY32W pe = {};
        pe.dwSize = sizeof(pe);
        if (Process32FirstW(snap, &pe)) {
            do {
                if (_wcsicmp(pe.szExeFile, L"fcc.exe") == 0 && pe.th32ProcessID != myPid) {
                    // 检查目标进程是否受保护（驻留模式 或 插件忙碌）
                    bool isProtected = false;
                    HWND hw = nullptr;
                    while ((hw = FindWindowExW(nullptr, hw, L"fccWindow", nullptr)) != nullptr) {
                        DWORD wndPid = 0;
                        GetWindowThreadProcessId(hw, &wndPid);
                        if (wndPid != pe.th32ProcessID) continue;
                        // 驻留模式
                        if (GetPropW(hw, L"fcc_resident")) { isProtected = true; break; }
                        // 插件忙碌（任意 fcc_plugin_* 属性）
                        if (GetPropW(hw, L"fcc_plugin_busy")) { isProtected = true; break; }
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
                        dbgPrint("[fcc] 已终止非驻留实例 PID=%lu\n", pe.th32ProcessID);
                    }
                }
            } while (Process32NextW(snap, &pe));
        }
        CloseHandle(snap);
    }
}

// ============================================================================
// 音乐模式单实例：终止其他音乐模式的 fcc.exe 进程（即使驻留模式也终止）
// ============================================================================
void killMusicInstances() {
    DWORD myPid = GetCurrentProcessId();
    HWND hw = nullptr;
    while ((hw = FindWindowExW(nullptr, hw, L"fccWindow", nullptr)) != nullptr) {
        DWORD wndPid = 0;
        GetWindowThreadProcessId(hw, &wndPid);
        if (wndPid == myPid || wndPid == 0) continue;
        // 只终止标记了 fcc_music_mode 的实例
        if (!GetPropW(hw, L"fcc_music_mode")) continue;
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
// 鼠标穿透：SetWindowRgn (系统级命中区域) + WM_NCHITTEST (per-event回退)
//
// 对于 WS_EX_NOREDIRECTIONBITMAP 窗口, SetWindowRgn 只控制命中测试区域
// DComp visual tree 在区域外继续渲染(若为true)
//
// 策略:
//   1. SetWindowRgn 设置交互区域(图片+UI面板) → 系统自动将区域外鼠标透传到桌面
//   2. WM_NCHITTEST 作为 per-event 回退 (forceClient时强制HTCLIENT)
//   3. 永不使用 WS_EX_TRANSPARENT (会导致窗口对鼠标完全不可见, 连WM_NCHITTEST都不调用)
// ============================================================================
static WNDPROC g_origWndProc = nullptr;
static HRGN s_interactiveRgn = nullptr;

HRGN getInteractiveRgn() { return s_interactiveRgn; }

void setResidentMode(bool enabled) {
    if (!g_hwnd) return;
    if (enabled) SetPropW(g_hwnd, L"fcc_resident", (HANDLE)1);
    else RemovePropW(g_hwnd, L"fcc_resident");
}
void updateMousePassthrough(bool mouseOnImage) {
    // 已由 updateWindowHitRegion 中的 SetWindowRgn 替代
}

// 鼠标位置缓存 (由 WM_MOUSEMOVE 更新, 供 updateWindowHitRegion 使用)
static POINT s_lastMouseMove = {0, 0};
static bool s_hasMousePos = false;

static LRESULT CALLBACK fccWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_NCHITTEST) {
        // 强制HTCLIENT: 菜单/拖拽/设置窗口/物理参数窗口打开时
        bool forceClient = isContextMenuOpen() || g_viewer.isDragging ||
                           isSettingsOpen() || isPhysicsParamsOpen() || isCurvePhysicsOpen();
        if (forceClient)
            return HTCLIENT;
        
        POINT pt = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        ScreenToClient(hwnd, &pt);
        bool inRegion = s_interactiveRgn && PtInRegion(s_interactiveRgn, pt.x, pt.y);
        
        if (inRegion)
            return HTCLIENT;
        return HTTRANSPARENT;
    }
    if (msg == WM_MOUSEMOVE) {
        s_lastMouseMove = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        s_hasMousePos = true;
    }
    return g_origWndProc ? CallWindowProc(g_origWndProc, hwnd, msg, wp, lp) : DefWindowProcW(hwnd, msg, wp, lp);
}

void updateWindowHitRegion() {
    if (!g_hwnd || !g_viewer.dimsLoaded) return;

    // 构建交互区域 (图片 + UI面板)
    float cx = g_viewer.screenW * 0.5f + g_viewer.offsetX;
    float cy = g_viewer.screenH * 0.5f + g_viewer.offsetY;
    float halfW = g_viewer.baseW * g_viewer.scale * 0.5f;
    float halfH = g_viewer.baseH * g_viewer.scale * 0.5f;
    float shadowPx = g_config.shadowEnabled ? (g_config.shadowBlur + g_config.shadowSpread) : 0.0f;
    float rad = g_viewer.rotation * 3.14159265f / 180.0f;
    float c = fabsf(cosf(rad)), s = fabsf(sinf(rad));
    float bbHalfW = halfW * c + halfH * s;
    float bbHalfH = halfW * s + halfH * c;
    int x1 = std::max(0, (int)(cx - bbHalfW - shadowPx));
    int y1 = std::max(0, (int)(cy - bbHalfH - shadowPx));
    int x2 = std::min((int)g_viewer.screenW, (int)(cx + bbHalfW + shadowPx));
    int y2 = std::min((int)g_viewer.screenH, (int)(cy + bbHalfH + shadowPx));
    if (x2 <= x1 || y2 <= y1) return;
    HRGN rgn = CreateRectRgn(x1, y1, x2, y2);
    // 信息栏
    if (g_viewer.infoBarVisible) {
        HRGN bar = CreateRectRgn(0, 0, (int)g_viewer.screenW, 40);
        CombineRgn(rgn, rgn, bar, RGN_OR);
        DeleteObject(bar);
    }
    // 视频面板触发区域
    {
        bool isVideoMedia = (g_viewer.isVideo || g_viewer.isAnimatedGif || g_viewer.isMusic);
        if (isVideoMedia && g_viewer.dimsLoaded && g_viewer.baseW > 0) {
            float panelH = (float)g_config.videoPanelHeight;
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
            int trigY1 = (int)(panelY - panelH * 0.8f);
            int trigY2 = (int)(panelY + panelH);
            if (trigY1 < 0) trigY1 = 0;
            HRGN panel = CreateRectRgn((int)panelX, trigY1, (int)(panelX + panelW), trigY2);
            CombineRgn(rgn, rgn, panel, RGN_OR);
            DeleteObject(panel);
            float lyricH = g_lyricsDisplayHeight > 0 ? g_lyricsDisplayHeight : 50.0f;
            int lyricTop = std::max(0, (int)(panelY - 10.0f - lyricH));
            int lyricBot = std::min((int)g_viewer.screenH, (int)(panelY - 10.0f));
            if (lyricBot > lyricTop) {
                HRGN lyric = CreateRectRgn(0, lyricTop, (int)g_viewer.screenW, lyricBot);
                CombineRgn(rgn, rgn, lyric, RGN_OR);
                DeleteObject(lyric);
            }
        }
    }
    // 设置窗口
    if (isSettingsOpen()) {
        float winLeft, winTop, winRight, winBottom;
        if (getSettingsWindowRect(winLeft, winTop, winRight, winBottom)) {
            HRGN sr = CreateRectRgn((int)winLeft, (int)winTop, (int)winRight, (int)winBottom);
            CombineRgn(rgn, rgn, sr, RGN_OR); DeleteObject(sr);
        } else {
            HRGN sr = CreateRectRgn((int)(g_viewer.screenW*0.1f), (int)(g_viewer.screenH*0.1f),
                                    (int)(g_viewer.screenW*0.9f), (int)(g_viewer.screenH*0.9f));
            CombineRgn(rgn, rgn, sr, RGN_OR); DeleteObject(sr);
        }
    }
    if (isPhysicsParamsOpen()) {
        float winLeft, winTop, winRight, winBottom;
        if (getPhysicsParamsWindowRect(winLeft, winTop, winRight, winBottom)) {
            HRGN sr = CreateRectRgn((int)winLeft, (int)winTop, (int)winRight, (int)winBottom);
            CombineRgn(rgn, rgn, sr, RGN_OR); DeleteObject(sr);
        }
    }
    if (isCurvePhysicsOpen()) {
        float winLeft, winTop, winRight, winBottom;
        if (getCurvePhysicsWindowRect(winLeft, winTop, winRight, winBottom)) {
            HRGN sr = CreateRectRgn((int)winLeft, (int)winTop, (int)winRight, (int)winBottom);
            CombineRgn(rgn, rgn, sr, RGN_OR); DeleteObject(sr);
        }
    }
    // 粒子面板
    if (particles::g_particleDemo && particles::g_particleDemo->isPanelOpen()) {
        float pl, pt, pr, pb;
        particles::g_particleDemo->getPanelRect(pl, pt, pr, pb);
        if (particles::g_particleDemo->isPanelRectValid() && pr > pl && pb > pt) {
            HRGN pr2 = CreateRectRgn((int)pl, (int)pt, (int)pr, (int)pb);
            CombineRgn(rgn, rgn, pr2, RGN_OR); DeleteObject(pr2);
        } else {
            HRGN pr2 = CreateRectRgn((int)(g_viewer.screenW*0.6f), (int)(g_viewer.screenH*0.1f),
                                     (int)(g_viewer.screenW*0.95f), (int)(g_viewer.screenH*0.9f));
            CombineRgn(rgn, rgn, pr2, RGN_OR); DeleteObject(pr2);
        }
    }

    // === 鼠标透传: WM_NCHITTEST + WS_EX_TRANSPARENT 双重机制 ===
    // WM_NCHITTEST: per-event 精确判断, 区域内HTCLIENT / 区域外HTTRANSPARENT
    //   注意: HTTRANSPARENT 对 TOPMOST 窗口可能不穿透到桌面(只在 TOPMOST 层查找)
    // WS_EX_TRANSPARENT: 窗口级透传, 弥补 HTTRANSPARENT 对 TOPMOST 的不足
    //   动态切换: 鼠标在交互区域内→移除(可接收事件), 外→添加(穿透)
    //   使用 WM_MOUSEMOVE 缓存的位置(s_lastMouseMove), 避免GetCursorPos竞态
    if (s_interactiveRgn) { DeleteObject(s_interactiveRgn); s_interactiveRgn = nullptr; }
    s_interactiveRgn = CreateRectRgn(0, 0, 1, 1);
    CombineRgn(s_interactiveRgn, rgn, nullptr, RGN_COPY);
    DeleteObject(rgn);

    // WS_EX_TRANSPARENT 动态切换
    // 关键: WS_EX_TRANSPARENT启用时窗口收不到任何鼠标事件(包括WM_MOUSEMOVE)!
    // 所以必须用GetCursorPos(而非WM_MOUSEMOVE缓存)来判断鼠标位置
    // 并且: 面板/设置打开时永远不启用WS_EX_TRANSPARENT(否则面板按钮失效)
    {
        bool forceClient = isContextMenuOpen() || g_viewer.isDragging ||
                           isSettingsOpen() || isPhysicsParamsOpen() || isCurvePhysicsOpen();
        // 粒子面板打开时不启用透明
        bool panelOpen = (particles::g_particleDemo && particles::g_particleDemo->isPanelOpen());
        
        bool inInteractive = false;
        if (s_interactiveRgn) {
            POINT curPt;
            GetCursorPos(&curPt);
            ScreenToClient(g_hwnd, &curPt);
            inInteractive = PtInRegion(s_interactiveRgn, curPt.x, curPt.y) != 0;
        }
        // wantReceive: 鼠标在交互区域内, 或有强制接收的情况, 或面板打开
        bool wantReceive = inInteractive || forceClient || panelOpen;

        LONG_PTR exStyle = GetWindowLongPtr(g_hwnd, GWL_EXSTYLE);
        bool currentlyTransparent = (exStyle & WS_EX_TRANSPARENT) != 0;

        if (wantReceive && currentlyTransparent) {
            SetWindowLongPtr(g_hwnd, GWL_EXSTYLE, exStyle & ~WS_EX_TRANSPARENT);
        } else if (!wantReceive && !currentlyTransparent) {
            SetWindowLongPtr(g_hwnd, GWL_EXSTYLE, exStyle | WS_EX_TRANSPARENT);
        }
    }
}


// ============================================================================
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
    g_hwnd = CreateWindowExW(
        WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOPMOST | WS_EX_APPWINDOW,
        L"fccWindow", L"fcc",
        WS_POPUP,
        0, 0, width, height,
        nullptr, nullptr, GetModuleHandle(nullptr), nullptr);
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
        // 子类化窗口过程: 安装自定义WM_NCHITTEST处理器
        g_origWndProc = (WNDPROC)SetWindowLongPtr(g_hwnd, GWLP_WNDPROC, (LONG_PTR)fccWndProc);
    }
    return g_hwnd;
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
// 清理（关闭时调用）
// ============================================================================
void cleanupPlatformWin32() {
#ifndef FCC_USE_DX11
    for (int i = 0; i < 2; i++) {
        if (g_offscreenBmp[i]) DeleteObject(g_offscreenBmp[i]);
        if (g_offscreenDC[i]) DeleteDC(g_offscreenDC[i]);
    }
#endif
    if (g_hwnd) DestroyWindow(g_hwnd);
}

#endif // _WIN32
