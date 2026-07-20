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
// 鼠标穿透：通过 SetWindowRgn 设置窗口命中区域为图片矩形
// 对于 WS_EX_NOREDIRECTIONBITMAP 窗口，DComp渲染不受region影响
// region只控制鼠标命中区域
// ============================================================================
static HRGN s_lastRgn = nullptr;

void setResidentMode(bool enabled) {
    if (!g_hwnd) return;
    if (enabled) {
        SetPropW(g_hwnd, L"fcc_resident", (HANDLE)1);
        dbgPrint("[驻留] 已启用\n");
    } else {
        RemovePropW(g_hwnd, L"fcc_resident");
        dbgPrint("[驻留] 已禁用\n");
    }
}

void updateMousePassthrough(bool mouseOnImage) {
    // 不再使用 — 由 updateWindowHitRegion 替代
}

// 更新窗口命中区域为图片矩形+阴影，区域外鼠标穿透到桌面
// 注意：SetWindowRgn会裁剪DComp渲染，因此窗口区域必须包含所有可见渲染区域(含阴影)
// 粒子全屏模式: 必须合并全屏矩形使粒子可见, 同时通过WM_NCHITTEST实现区域外透传

// 交互区域RGN (不含粒子全屏), 用于WM_NCHITTEST判定
static HRGN s_interactiveRgn = nullptr;

void updateWindowHitRegion() {
    if (!g_hwnd || !g_viewer.dimsLoaded) return;
    
    // 右键菜单打开时：命中区域 = 全屏
    if (isContextMenuOpen()) {
        HRGN fullRgn = CreateRectRgn(0, 0, (int)g_viewer.screenW, (int)g_viewer.screenH);
        SetWindowRgn(g_hwnd, fullRgn, FALSE);
        if (s_interactiveRgn) { DeleteObject(s_interactiveRgn); s_interactiveRgn = nullptr; }
        return;
    }

    // 拖拽中：命中区域 = 全屏
    if (g_viewer.isDragging) {
        HRGN fullRgn = CreateRectRgn(0, 0, (int)g_viewer.screenW, (int)g_viewer.screenH);
        SetWindowRgn(g_hwnd, fullRgn, FALSE);
        if (s_interactiveRgn) { DeleteObject(s_interactiveRgn); s_interactiveRgn = nullptr; }
        return;
    }

    float cx = g_viewer.screenW * 0.5f + g_viewer.offsetX;
    float cy = g_viewer.screenH * 0.5f + g_viewer.offsetY;
    float halfW = g_viewer.baseW * g_viewer.scale * 0.5f;
    float halfH = g_viewer.baseH * g_viewer.scale * 0.5f;
    // 阴影扩展：SetWindowRgn会裁剪DComp渲染，区域必须包含阴影区域
    float shadowPx = g_config.shadowEnabled ? (g_config.shadowBlur + g_config.shadowSpread) : 0.0f;
    // 任意角度的轴对齐包围盒：bbHalfW = |halfW*cos| + |halfH*sin|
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
    // 信息栏可见时，合并顶部条带（DComp渲染需要窗口区域覆盖）
    if (g_viewer.infoBarVisible) {
        HRGN bar = CreateRectRgn(0, 0, (int)g_viewer.screenW, 40);
        CombineRgn(rgn, rgn, bar, RGN_OR);
        DeleteObject(bar);
    }
    // 视频播放时，合并面板触发区域（确保鼠标能进入面板区域）
    // 面板不可见时也需要包含触发区域，否则鼠标穿透到桌面导致面板永远无法显示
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
            float panelY = imgCY + dispH * 0.5f; // 视频底部
            if (panelY + panelH > g_viewer.screenH)
                panelY = g_viewer.screenH - panelH;
            if (panelY < 0) panelY = 0;
            if (panelX < 0) { panelW += panelX; panelX = 0; }
            if (panelX + panelW > g_viewer.screenW) panelW = g_viewer.screenW - panelX;
            // 触发区域：面板位置向上扩展 panelH*0.8
            int trigY1 = (int)(panelY - panelH * 0.8f);
            int trigY2 = (int)(panelY + panelH);
            if (trigY1 < 0) trigY1 = 0;
            HRGN panel = CreateRectRgn((int)panelX, trigY1,
                                       (int)(panelX + panelW), trigY2);
            CombineRgn(rgn, rgn, panel, RGN_OR);
            DeleteObject(panel);
            // 歌词区域：面板顶部上方，全屏宽度（歌词可能比图片宽）
            // 使用实际歌词显示高度（动态计算），fallback=50px
            float lyricH = g_lyricsDisplayHeight > 0 ? g_lyricsDisplayHeight : 50.0f;
            int lyricTop = std::max(0, (int)(panelY - 10.0f - lyricH));
            int lyricBot = std::min((int)g_viewer.screenH, (int)(panelY - 10.0f));
            if (lyricBot > lyricTop) {
                HRGN lyric = CreateRectRgn(0, lyricTop,
                                           (int)g_viewer.screenW, lyricBot);
                CombineRgn(rgn, rgn, lyric, RGN_OR);
                DeleteObject(lyric);
            }
        }
    }
    // 设置窗口/右键菜单打开时：命中区域 = 图片区域 ∪ 设置窗口矩形
    // 设置窗口内鼠标由ImGui处理(不透传到图片)，设置窗口外的非图片区域仍透传到桌面
    if (isSettingsOpen()) {
        float winLeft, winTop, winRight, winBottom;
        if (getSettingsWindowRect(winLeft, winTop, winRight, winBottom)) {
            HRGN settingsRgn = CreateRectRgn(
                (int)winLeft, (int)winTop,
                (int)winRight, (int)winBottom);
            CombineRgn(rgn, rgn, settingsRgn, RGN_OR);
            DeleteObject(settingsRgn);
        } else {
            // Fallback: 设置窗口刚开始还没渲染, 用估算区域
            HRGN settingsRgn = CreateRectRgn(
                (int)(g_viewer.screenW * 0.1f), (int)(g_viewer.screenH * 0.1f),
                (int)(g_viewer.screenW * 0.9f), (int)(g_viewer.screenH * 0.9f));
            CombineRgn(rgn, rgn, settingsRgn, RGN_OR);
            DeleteObject(settingsRgn);
        }
    }

    // 物理参数窗口打开时：合并窗口矩形到命中区域
    if (isPhysicsParamsOpen()) {
        float winLeft, winTop, winRight, winBottom;
        if (getPhysicsParamsWindowRect(winLeft, winTop, winRight, winBottom)) {
            HRGN ppRgn = CreateRectRgn(
                (int)winLeft, (int)winTop,
                (int)winRight, (int)winBottom);
            CombineRgn(rgn, rgn, ppRgn, RGN_OR);
            DeleteObject(ppRgn);
        } else {
            HRGN ppRgn = CreateRectRgn(
                (int)(g_viewer.screenW * 0.15f), (int)(g_viewer.screenH * 0.15f),
                (int)(g_viewer.screenW * 0.85f), (int)(g_viewer.screenH * 0.85f));
            CombineRgn(rgn, rgn, ppRgn, RGN_OR);
            DeleteObject(ppRgn);
        }
    }

    // 线框物理参数窗口打开时：合并窗口矩形到命中区域
    if (isCurvePhysicsOpen()) {
        float winLeft, winTop, winRight, winBottom;
        if (getCurvePhysicsWindowRect(winLeft, winTop, winRight, winBottom)) {
            HRGN cpRgn = CreateRectRgn(
                (int)winLeft, (int)winTop,
                (int)winRight, (int)winBottom);
            CombineRgn(rgn, rgn, cpRgn, RGN_OR);
            DeleteObject(cpRgn);
        } else {
            HRGN cpRgn = CreateRectRgn(
                (int)(g_viewer.screenW * 0.2f), (int)(g_viewer.screenH * 0.2f),
                (int)(g_viewer.screenW * 0.8f), (int)(g_viewer.screenH * 0.8f));
            CombineRgn(rgn, rgn, cpRgn, RGN_OR);
            DeleteObject(cpRgn);
        }
    }

    // 粒子面板打开时：合并面板矩形到命中区域
    if (particles::g_particleDemo && particles::g_particleDemo->isPanelOpen()) {
        float pl, pt, pr, pb;
        particles::g_particleDemo->getPanelRect(pl, pt, pr, pb);
        if (particles::g_particleDemo->isPanelRectValid() && pr > pl && pb > pt) {
            HRGN particleRgn = CreateRectRgn((int)pl, (int)pt, (int)pr, (int)pb);
            CombineRgn(rgn, rgn, particleRgn, RGN_OR);
            DeleteObject(particleRgn);
        } else {
            // 首帧还没有有效rect，用估算区域
            HRGN particleRgn = CreateRectRgn(
                (int)(g_viewer.screenW * 0.6f), (int)(g_viewer.screenH * 0.1f),
                (int)(g_viewer.screenW * 0.95f), (int)(g_viewer.screenH * 0.9f));
            CombineRgn(rgn, rgn, particleRgn, RGN_OR);
            DeleteObject(particleRgn);
        }
    }

    // 保存交互区域 (不含粒子全屏), 用于WM_NCHITTEST透传判定
    // 先创建rgn的副本
    if (s_interactiveRgn) { DeleteObject(s_interactiveRgn); s_interactiveRgn = nullptr; }

    // 粒子全屏模式: 合并全屏矩形到渲染区域, 使粒子在图片外也可见
    // SetWindowRgn会裁剪DComp渲染, 必须覆盖全屏才能看到全屏粒子
    // 交互区域(rgn)已保存副本供WM_NCHITTEST使用, 非交互区域鼠标透传到桌面
    bool particleFullscreen = (particles::g_particleDemo &&
                               particles::g_particleDemo->isActive() &&
                               particles::g_particleDemo->getScope() == particles::ParticleDemo::Scope::FullScreen);
    if (particleFullscreen) {
        // 保存交互区域副本 (用于WM_NCHITTEST)
        s_interactiveRgn = CreateRectRgn(0, 0, 1, 1);
        CombineRgn(s_interactiveRgn, rgn, nullptr, RGN_COPY);
        // 合并全屏矩形
        HRGN fullRgn = CreateRectRgn(0, 0, (int)g_viewer.screenW, (int)g_viewer.screenH);
        CombineRgn(rgn, rgn, fullRgn, RGN_OR);
        DeleteObject(fullRgn);
    }

    SetWindowRgn(g_hwnd, rgn, FALSE);
    // SetWindowRgn takes ownership, 不需要DeleteObject(rgn)
}

// ============================================================================
// 自定义窗口过程: 处理WM_NCHITTEST实现区域外鼠标透传
// 当粒子全屏模式激活时, 窗口区域=全屏(粒子需要可见), 但非交互区域
// (图片/面板/信息栏等之外)的鼠标事件需透传到桌面
// ============================================================================
static WNDPROC g_origWndProc = nullptr;

static LRESULT CALLBACK fccWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_NCHITTEST && s_interactiveRgn) {
        POINT pt = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        // 屏幕坐标 → 窗口坐标
        if (ScreenToClient(hwnd, &pt)) {
            // 注意: 我们的窗口是POPUP全屏, 客户区=窗口区=屏幕区
            // ScreenToClient对于(0,0)起源的窗口等于不变
            if (PtInRegion(s_interactiveRgn, pt.x, pt.y)) {
                return HTCLIENT; // 在交互区域内 → 接收鼠标
            }
        }
        // 交互区域外 → 透传到桌面
        return HTTRANSPARENT;
    }
    return g_origWndProc ? CallWindowProc(g_origWndProc, hwnd, msg, wp, lp) : DefWindowProcW(hwnd, msg, wp, lp);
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
