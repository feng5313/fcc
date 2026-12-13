// ============================================================================
// tray_icon.cpp — (#3415) 系统托盘 + 桌面快捷方式实现 (Windows)
//
// 托盘窗口: 隐藏 WS_POPUP 窗口(主线程创建, 主循环 PeekMessageW 泵分发),
// Shell_NotifyIconW 挂回调消息; WndProc: 右键弹菜单/左键双击恢复主窗。
// 单例保护: 托盘态置主窗属性 fcc_tray_mode → killExistingInstance 跳过。
// ============================================================================

#ifdef _WIN32

#include "tray_icon.h"
#include "platform_win32.h"   // g_hwnd / killExistingInstance 保护属性约定
#include "str_convert.h"      // utf8ToWide
#include "log.h"
#include "i18n.h"             // 默认tooltip走i18n(_()宏)

#include <shlobj.h>           // SHGetKnownFolderPath / FOLDERID_Desktop
#include <shlwapi.h>
#include <objbase.h>          // CoInitializeEx / CoCreateInstance / CLSID_ShellLink
#include <vector>
#include <string>

// WM_MOUSELEAF 部分SDK头未暴露(悬浮离开事件, #16625)
#ifndef WM_MOUSELEAF
#define WM_MOUSELEAF 0x02BC
#endif

namespace {

constexpr UINT WM_TRAYCALLBACK = WM_APP + 0x473;
constexpr wchar_t kTrayClass[] = L"fccTrayWindow";
constexpr int kMenuIdBase = 1001;

struct TrayMenuItem {
    std::wstring label;
    TrayMenuFn fn = nullptr;
    void* userdata = nullptr;
    bool separator = false;
};

HWND s_trayHwnd = nullptr;
bool s_trayActive = false;
HICON s_trayIcon = nullptr;          // 当前托盘图标(拥有所有权时销毁)
bool s_trayIconOwned = false;        // true = LoadImage 加载(需 DestroyIcon)
HMENU s_trayMenu = nullptr;          // 当前弹出菜单(拥有所有权)
std::vector<TrayMenuItem> s_items;
// (#16625) 悬浮进入/离开事件回调(NOTIFYICON_VERSION_4: WM_MOUSEHOVER/WM_MOUSELEAF)
TrayMenuFn s_hoverEnter = nullptr;
TrayMenuFn s_hoverLeave = nullptr;
void* s_hoverUd = nullptr;

// exe 内嵌默认图标(res/fcc.ico → IDI_ICON1=101, res/resource.rc.in)
HICON loadDefaultIcon() {
    HICON h = LoadIconW(nullptr, (LPCWSTR)MAKEINTRESOURCE(101));
    if (!h) h = LoadIconW(nullptr, (LPCWSTR)IDI_APPLICATION);
    return h;
}

// 自定义 .ico 文件加载; 失败回落 exe 内嵌默认图标
HICON loadIconFile(const std::wstring& pathW) {
    HICON h = (HICON)LoadImageW(nullptr, pathW.c_str(), IMAGE_ICON, 0, 0,
                                LR_LOADFROMFILE | LR_DEFAULTSIZE);
    return h ? h : loadDefaultIcon();
}

void rebuildMenu() {
    if (s_trayMenu) { DestroyMenu(s_trayMenu); s_trayMenu = nullptr; }
    HMENU m = CreatePopupMenu();
    if (!m) return;
    for (size_t i = 0; i < s_items.size(); i++) {
        const auto& it = s_items[i];
        int id = kMenuIdBase + (int)i;
        if (it.separator) AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
        else AppendMenuW(m, MF_STRING, id, it.label.c_str());
    }
    s_trayMenu = m;   // 菜单经TrackPopupMenu弹出(NOTIFYICONDATA无hMenu成员)
}

void showTrayMenu() {
    if (!s_trayMenu || !s_trayHwnd) return;
    POINT pt = {};
    GetCursorPos(&pt);
    SetForegroundWindow(s_trayHwnd);   // TrackPopupMenu 前置(菜单点击后正确消失)
    TrackPopupMenu(s_trayMenu, TPM_RIGHTBUTTON, pt.x, pt.y, 0, s_trayHwnd, nullptr);
    PostMessageW(s_trayHwnd, WM_NULL, 0, 0);
}

LRESULT CALLBACK TrayWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_TRAYCALLBACK) {
        UINT ev = (UINT)lParam;
        if (ev == WM_RBUTTONUP) { showTrayMenu(); return 0; }
        if (ev == WM_LBUTTONDBLCLK) { trayUninstall(); return 0; }
        // (#16625) 悬浮进入/离开事件响应(VERSION_4下shell投递)
        if (ev == WM_MOUSEHOVER) { if (s_hoverEnter) s_hoverEnter(s_hoverUd); return 0; }
        if (ev == WM_MOUSELEAF)  { if (s_hoverLeave)  s_hoverLeave(s_hoverUd);  return 0; }
        return 0;
    }
    if (msg == WM_COMMAND) {
        int id = LOWORD(wParam);
        if (id >= kMenuIdBase && id < kMenuIdBase + (int)s_items.size()) {
            const auto& it = s_items[id - kMenuIdBase];
            if (it.fn) it.fn(it.userdata);   // 主线程执行
        }
        return 0;
    }
    if (msg == WM_DESTROY) { s_trayHwnd = nullptr; return 0; }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

bool ensureTrayWindow() {
    if (s_trayHwnd) return true;
    WNDCLASSW wc = {};
    wc.lpfnWndProc = TrayWndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = kTrayClass;
    if (!RegisterClassW(&wc)) return false;
    s_trayHwnd = CreateWindowExW(0, kTrayClass, L"", WS_POPUP, 0, 0, 0, 0,
                                 nullptr, nullptr, wc.hInstance, nullptr);
    return s_trayHwnd != nullptr;
}

} // namespace

bool trayInstall(const char* iconPathUtf8, const char* tooltipUtf8) {
    if (!ensureTrayWindow()) {
        LOGW("[tray] 托盘窗口创建失败\n");
        return false;
    }
    // 图标: 自定义 .ico 优先, 失败/未给 = exe 内嵌默认(fcc.ico)
    HICON icon = nullptr;
    if (iconPathUtf8 && *iconPathUtf8) {
        icon = loadIconFile(fcc::utf8ToWide(iconPathUtf8));
        s_trayIconOwned = true;
    } else {
        icon = loadDefaultIcon();
        s_trayIconOwned = false;   // exe 资源图标, 不销毁
    }
    if (s_trayIcon && s_trayIconOwned) DestroyIcon(s_trayIcon);
    s_trayIcon = icon;

    // 默认tooltip走i18n(风主#16623: 新增ui文字需支持i18n); 未注册译文时tr回落key本身
    std::wstring tip = (tooltipUtf8 && *tooltipUtf8)
        ? fcc::utf8ToWide(tooltipUtf8) : fcc::utf8ToWide(_("风吹吹"));
    if (tip.size() > 127) tip.resize(127);

    NOTIFYICONDATAW nid = {};
    nid.cbSize = sizeof(nid);
    nid.hWnd = s_trayHwnd;
    nid.uID = 1;
    // VERSION_4: 悬浮进入/离开事件(WM_MOUSEHOVER/WM_MOUSELEAF)投递前提(#16625)
    nid.uVersion = NOTIFYICON_VERSION_4;
    nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    nid.uCallbackMessage = WM_TRAYCALLBACK;
    nid.hIcon = s_trayIcon;
    lstrcpynW(nid.szTip, tip.c_str(), 128);
    if (!Shell_NotifyIconW(NIM_ADD, &nid)) {
        LOGW("[tray] Shell_NotifyIcon NIM_ADD 失败 err=%lu\n", GetLastError());
        return false;
    }
    // VERSION_4 下 szTip 需经 NIM_MODIFY 生效(NIM_ADD 的 szTip 被忽略)
    NOTIFYICONDATAW tipNid = {};
    tipNid.cbSize = sizeof(tipNid);
    tipNid.hWnd = s_trayHwnd;
    tipNid.uID = 1;
    tipNid.uFlags = NIF_TIP;
    lstrcpynW(tipNid.szTip, tip.c_str(), 128);
    Shell_NotifyIconW(NIM_MODIFY, &tipNid);
    rebuildMenu();

    // 主窗口隐藏 + 单例保护属性(killExistingInstance 任何模式跳过)
    if (g_hwnd) {
        SetPropW(g_hwnd, L"fcc_tray_mode", (HANDLE)1);
        ShowWindow(g_hwnd, SW_HIDE);
    }
    s_trayActive = true;
    LOGI("[tray] 已缩小为托盘图标\n");
    return true;
}

void trayUninstall() {
    if (!s_trayActive) return;
    NOTIFYICONDATAW nid = {};
    nid.cbSize = sizeof(nid);
    nid.hWnd = s_trayHwnd;
    nid.uID = 1;
    Shell_NotifyIconW(NIM_DELETE, &nid);
    if (s_trayIcon && s_trayIconOwned) { DestroyIcon(s_trayIcon); }
    s_trayIcon = nullptr;
    s_trayIconOwned = false;
    if (s_trayMenu) { DestroyMenu(s_trayMenu); s_trayMenu = nullptr; }
    s_items.clear();
    if (g_hwnd) {
        RemovePropW(g_hwnd, L"fcc_tray_mode");
        ShowWindow(g_hwnd, SW_SHOW);
        SetForegroundWindow(g_hwnd);
    }
    s_trayActive = false;
    LOGI("[tray] 已恢复主窗口\n");
}

bool trayIsActive() { return s_trayActive; }

bool traySetIcon(const char* iconPathUtf8) {
    if (!s_trayActive || !s_trayHwnd) return false;
    HICON icon;
    if (iconPathUtf8 && *iconPathUtf8) {
        icon = loadIconFile(fcc::utf8ToWide(iconPathUtf8));
        s_trayIconOwned = true;
    } else {
        icon = loadDefaultIcon();
        s_trayIconOwned = false;
    }
    if (!icon) return false;
    if (s_trayIcon && s_trayIconOwned) DestroyIcon(s_trayIcon);
    s_trayIcon = icon;
    NOTIFYICONDATAW nid = {};
    nid.cbSize = sizeof(nid);
    nid.hWnd = s_trayHwnd;
    nid.uID = 1;
    nid.uFlags = NIF_ICON;
    nid.hIcon = s_trayIcon;
    return Shell_NotifyIconW(NIM_MODIFY, &nid) != FALSE;
}

void trayMenuAdd(const char* labelUtf8, TrayMenuFn fn, void* userdata) {
    TrayMenuItem it;
    it.label = fcc::utf8ToWide(labelUtf8 ? labelUtf8 : "");
    it.fn = fn;
    it.userdata = userdata;
    s_items.push_back(std::move(it));
    rebuildMenu();
}

void trayMenuSeparator() {
    TrayMenuItem it;
    it.separator = true;
    s_items.push_back(std::move(it));
    rebuildMenu();
}

void trayMenuClear() {
    s_items.clear();
    rebuildMenu();
}

void traySetHoverEvents(TrayMenuFn onEnter, TrayMenuFn onLeave, void* userdata) {
    s_hoverEnter = onEnter;
    s_hoverLeave = onLeave;
    s_hoverUd = userdata;
}

bool trayCreateDesktopShortcut(const char* nameUtf8, const char* argsUtf8,
                               const char* iconPathUtf8) {
    if (!nameUtf8 || !*nameUtf8) return false;
    // COM 初始化(插件/RPC线程可能未初始化; apartment-threaded 足够)
    bool comInit = false;
    HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (SUCCEEDED(hr)) comInit = true;

    wchar_t desktopMaxPath[MAX_PATH] = {};
    PWSTR desktopW = nullptr;
    bool ok = false;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Desktop, 0, nullptr, &desktopW))) {
        std::wstring lnk = std::wstring(desktopW) + L"\\" + fcc::utf8ToWide(nameUtf8) + L".lnk";
        CoTaskMemFree(desktopW);

        wchar_t exeMaxPath[MAX_PATH] = {};
        GetModuleFileNameW(nullptr, exeMaxPath, MAX_PATH);

        IShellLinkW* sl = nullptr;
        if (SUCCEEDED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER,
                                      IID_PPV_ARGS(&sl)))) {
            sl->SetPath(exeMaxPath);
            if (argsUtf8 && *argsUtf8) sl->SetArguments(fcc::utf8ToWide(argsUtf8).c_str());
            // 工作目录 = exe 目录(相对资源路径解析基准)
            wchar_t exeDir[MAX_PATH] = {};
            wcscpy_s(exeDir, exeMaxPath);
            PathRemoveFileSpecW(exeDir);
            sl->SetWorkingDirectory(exeDir);
            // 图标: 自定义优先, 未给/加载失败 = exe 自身图标
            std::wstring iconW;
            if (iconPathUtf8 && *iconPathUtf8) iconW = fcc::utf8ToWide(iconPathUtf8);
            if (!iconW.empty() && PathFileExistsW(iconW.c_str()))
                sl->SetIconLocation(iconW.c_str(), 0);
            else
                sl->SetIconLocation(exeMaxPath, 0);

            IPersistFile* pf = nullptr;
            if (SUCCEEDED(sl->QueryInterface(IID_PPV_ARGS(&pf)))) {
                ok = SUCCEEDED(pf->Save(lnk.c_str(), TRUE));
                pf->Release();
            }
            sl->Release();
        }
    } else {
        (void)desktopMaxPath;
    }
    if (comInit) CoUninitialize();
    if (!ok) LOGW("[tray] 桌面快捷方式创建失败: %s\n", nameUtf8);
    return ok;
}

void trayShutdown() {
    if (!s_trayActive) return;
    NOTIFYICONDATAW nid = {};
    nid.cbSize = sizeof(nid);
    nid.hWnd = s_trayHwnd;
    nid.uID = 1;
    Shell_NotifyIconW(NIM_DELETE, &nid);
    s_trayActive = false;
}

#endif // _WIN32