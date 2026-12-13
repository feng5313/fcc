#pragma once
// ============================================================================
// tray_icon.h — (#3415) 系统托盘 + 桌面快捷方式核心模块 (Windows)
//
// 能力:
//   - 把运行中的 fcc 主窗口缩小为系统托盘图标(隐藏主窗 + Shell_NotifyIcon),
//     并置窗口属性 fcc_tray_mode → killExistingInstance 单例保护(任何模式不杀)
//   - 默认图标 = exe 内嵌资源 IDI_ICON1(res/fcc.ico); 支持自定义 .ico 文件
//   - 托盘菜单注册(标签/回调/分隔线), 点击回调在主线程执行
//   - 托盘图标事件: 右键弹菜单, 左键双击恢复主窗口
//   - 桌面快捷方式(.lnk): 目标=当前exe+自定义参数, 自定义图标 —
//     用于扩展/插件生成"启动自身"的桌面入口
//
// 线程: 所有函数须在主线程调用(调用方经 fcc::mainThreadSync 编组)。
// ============================================================================

#ifdef _WIN32

#include <windows.h>

/// 托盘菜单项回调(主线程执行)。userdata = 注册时传入的指针。
typedef void (*TrayMenuFn)(void* userdata);

/// 缩小为托盘: 隐藏主窗口 + 添加托盘图标。
/// iconPathUtf8: 自定义 .ico 路径(NULL/空 = exe 内嵌默认图标 fcc.ico);
/// tooltipUtf8: 悬停提示(NULL = "风吹吹")。返回 true = 成功。
bool trayInstall(const char* iconPathUtf8, const char* tooltipUtf8);

/// 恢复主窗口 + 移除托盘图标(解除 fcc_tray_mode 单例保护)。
void trayUninstall();

/// 当前是否处于托盘态。
bool trayIsActive();

/// 运行期更换托盘图标(iconPathUtf8 NULL/空 = exe 内嵌默认图标)。
bool traySetIcon(const char* iconPathUtf8);

/// 注册托盘菜单项(追加; 菜单即时重建)。label UTF-8。
void trayMenuAdd(const char* labelUtf8, TrayMenuFn fn, void* userdata);

/// 注册托盘菜单分隔线。
void trayMenuSeparator();

/// 清空全部托盘菜单项。
void trayMenuClear();

/// 注册托盘图标悬浮进入/离开事件回调(主线程执行; NULL = 注销对应回调)。
/// 依赖 NOTIFYICON_VERSION_4(trayInstall 自动设置)。
void traySetHoverEvents(TrayMenuFn onEnter, TrayMenuFn onLeave, void* userdata);

/// 在桌面生成快捷方式 .lnk: 目标 = 当前 exe + argsUtf8(参数串),
/// 图标 = iconPathUtf8(NULL/空 = exe 自身图标), 工作目录 = exe 目录。
/// nameUtf8: 快捷方式名(不含 .lnk 后缀)。返回 true = 成功。
bool trayCreateDesktopShortcut(const char* nameUtf8, const char* argsUtf8,
                               const char* iconPathUtf8);

/// 退出清理: 移除托盘图标 + 销毁托盘窗口(cleanupPlatformWin32 调用)。
void trayShutdown();

#endif // _WIN32