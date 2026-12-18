#pragma once
// ============================================================================
// fcc — Windows 平台层：分层窗口、呈现、argv、单实例
// ============================================================================

#ifdef _WIN32

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>
#include <windows.h>

struct GLFWwindow;

/// #2228 进程退出中标志: fccDirMutexAcquire 等待循环每轮检查 → 立即放弃
/// 等锁返回nullptr(调用方降级跑旧版)。hot_reload::shutdown 置位 — 排空期
/// 卡在 ShBuild 目录锁等待(10s泵消息)的后台编译线程秒退, 退出不再排空分钟级。
extern std::atomic<bool> g_fccExiting;

/// 启用 Per-Monitor DPI 感知（须在创建窗口 / GetSystemMetrics 之前调用）
void enableDpiAwareness();

/// (#2925) 启动前台激活策略 — 解析(进程生命周期内首次调用, 幂等)。
/// 允许抢前台焦点的只有两类启动: ① 启动者经 ShellExecute 显式表达
/// "显示窗口"意图(STARTUPINFO 带 STARTF_USESHOWWINDOW — explorer 双击
/// exe/桌面图标/右键菜单/关联文件、cmd start 均属此类, wShowWindow
/// 原值透传保真); ② 命令行显式 --foreground(更新完成重启/看门狗重启/
/// 分享自重启等用户主动语义的间接启动)。其余(cmd 直接运行/脚本/守护
/// 进程/事务自动测试/--exit-sec)一律 SW_SHOWNOACTIVATE: 显示窗口但不
/// 激活, 不抢用户当前应用的键盘焦点 — 抢焦点后用户继续打字的击键全部
/// 路由给本程序 = "后台实例响应其它应用输入导致状态混乱"的根因。
/// foregroundFlag: 命令行是否带 --foreground(优先级最高)。
int fccResolveLaunchShowCmd(bool foregroundFlag);

/// (#2925) 已解析的启动显示命令(未解析时保守返回 SW_SHOWNOACTIVATE)。
int fccLaunchShowCmd();

/// 刷新并缓存主显示器（或指定窗口所在显示器）的 DPI 缩放（96 DPI = 1.0）
float refreshDpiScale(HWND hwnd = nullptr);

/// 当前缓存的 DPI 缩放因子
float dpiScale();

/// 逻辑像素 → 物理像素
float dpi(float logicalPx);
int dpii(int logicalPx);

/// 从 Windows 命令行获取 Unicode 安全的 UTF-8 argv
std::vector<std::string> getUtf8Argv();

/// (#2545) Wine 环境检测（Linux wine 运行 Windows 版 fcc.exe）。
/// ntdll!wine_get_version 仅 wine 存在（原生 Windows 无此导出），
/// GetModuleHandle+GetProcAddress 探测零副作用，结果进程内缓存。
/// 用途：呈现降级（wine dcomp 为纯 stub）/unix 路径参数转换/
/// mpv GL interop 短路/warpboot 跳过/d3dcompiler 原生检测提示。
bool fccRunningUnderWine();

/// (#2545) wine 版本串（如 "wine-11.0"，wine 内部静态缓冲，进程内常驻）；
/// 非 wine 环境返回 nullptr。隐式完成 fccRunningUnderWine() 探测。
const char* fccWineVersion();

/// 终止已存在的同路径 fcc.exe 进程（单实例强制）
/// killResident=false: 驻留(速退关)实例受保护, 仅终止速退实例
///   （"允许多开"开启时速退新实例仅替换旧速退实例）
/// killResident=true: 严格单实例 — 连驻留实例一并终止, 保留新的关闭老的
///   （"允许多开"未勾选时）。壁纸模式(fcc_desktop_mode/PID文件)、截屏进程、
///   插件忙碌实例在任何模式下都受保护不受影响。
/// (#3509) 音乐模式实例(fcc_music_mode)不共享判定：非音乐启动不杀之
void killExistingInstance(bool killResident = false);

/// (#3355) gen-thumb 缩略图生成进程单实例保护 — 无头进程无窗口属性, 现有
/// 窗口/PID 保护覆盖不到, 新启动 fcc.exe 实例的 killExistingInstance 会误杀。
/// 启动时创建命名事件 Local\FccGenThumb_<pid> 并持有句柄(进程退出自动销毁,
/// 无陈旧标记、无 PID 复用误判、天然支持并发)。
void fccGenThumbMarkSelf();
/// 目标 PID 是否为存活的 gen-thumb 生成进程(命名事件探测, killExistingInstance 跳过用)
bool fccGenThumbProtectedPid(DWORD pid);

/// 终止其他音乐模式 fcc.exe 进程（即使处于速退关闭(驻留)也终止）
void killMusicInstances();

/// GPU驱动初始化串行锁(#2108): 机器级命名互斥(同名对象跨进程+同进程线程间
/// 均生效)。NV驱动对GL上下文创建有全局串行锁, 并发创建无界排队(实测: 双开
/// GL CreateWindow 11.6s; 编译风暴下无并行fcc也>20s未返回 → "鱼十几秒~2分钟"
/// +双开忙碌光标根因)。fcc全部GL ctx创建(glfw worker/legacy+热重载bg共享窗口)
/// 进本锁 → 串行化, 有界等待超时照跑(临界区=两次窗口创建~40-300ms, 不死锁)。
/// D3D11CreateDevice刻意不入锁: 设备创建实测仅~200-300ms且与GL互踩代价小,
/// 入锁会把有特效图的出图推后~300ms破650ms目标。
/// 返回true=持锁(须gpuInitLockRelease归还); false=超时/失败, 调用方无锁直跑。
bool gpuInitLockAcquire(DWORD timeoutMs);
void gpuInitLockRelease();

/// 目录级跨实例互斥(#2217): 锁名 = Local\Fcc<suffix>_<exe目录hash16>。
/// 场景: 同目录多个fcc实例并发"编译shader/生成cache"(D3DCompile+驱动
/// DXBC→ISA JIT+磁盘cache写)会打NV驱动机器级编译锁互踢(实测卡死)且
/// cache文件交叉损坏 — 同目录实例在锁上串行, 异目录(安装版/开发树)
/// 互不拖累。等待用MsgWaitForMultipleObjects+泵消息(主线程窗口不失
/// 响应); 超时返回nullptr=调用方降级直跑/用旧版, 宁可短暂并发不卡死。
/// 返回非null=持锁(须fccDirMutexRelease归还); WAIT_ABANDONED(持锁进程
/// 已死)视为获得锁正常继续。
void* fccDirMutexAcquire(const char* suffix, DWORD timeoutMs);
void fccDirMutexRelease(void* h);

/// RAII形态: 构造acquire/析构release; h==nullptr(超时降级)时析构no-op。
struct FccDirMutexGuard {
    void* h = nullptr;
    explicit FccDirMutexGuard(const char* suffix, DWORD timeoutMs)
        : h(fccDirMutexAcquire(suffix, timeoutMs)) {}
    ~FccDirMutexGuard() { if (h) fccDirMutexRelease(h); }
    FccDirMutexGuard(const FccDirMutexGuard&) = delete;
    FccDirMutexGuard& operator=(const FccDirMutexGuard&) = delete;
};

/// #9640 GL窗口创建阶段门: 粒子worker窗口/共享窗/MakeCurrent创建阶段完成
/// 信号(manual-reset一次性)。视频预读的mpv装载(解码器探测在驱动层创建
/// D3D/CUDA对象)须等此门 — 与窗口创建并发会互踢NV驱动全局锁(实测
/// CreateWindow 8.7~13.7s + 主线程消息泵7.7~12.7s忙碌)。
/// glWindowPhaseMarkDone: 各窗口创建路径完成/失败/禁用判定处调用(幂等)。
/// glWindowPhaseWait: 有界等待, false=超时(调用方照跑)。事件惰性创建,
/// 首个调用者创建后全局共享(C++11 magic static线程安全)。
void glWindowPhaseMarkDone();
bool glWindowPhaseWait(DWORD maxMs);
/// 阶段是否已完成(非阻塞查询)
bool glWindowPhaseDone();
/// #9640 GL初始化风暴计数 — 视频插件rc_create/lite-GL创建的驱动争用窗口。
/// 风暴期SetWindowRgn的DWM同步会卡数十秒且其win32k锁饿死主线程消息泵
/// (实测mt.mp4忙碌40s), 区域提交跳过等风暴结束(Begin/End成对, RAII保证)。
void glStormBegin();
void glStormEnd();
bool glStormActive();

/// 注册窗口类 + 设置过程 AppUserModelID 用于任务栏
void registerWindowClass(HICON hIcon);

/// 创建用于逐像素 alpha 呈现的分层窗口
HWND createLayeredWindow(int width, int height);

/// 确保离屏 DC 位图与 FBO 尺寸匹配（双缓冲）
bool ensureOffscreenDC(int w, int h);

/// 通过 UpdateLayeredWindow 呈现 FBO 像素缓冲区到分层窗口
void presentLayeredWindow();

/// 使 GLFW 窗口全透明（仅作为 GL 上下文容器）
void hideGlfwWindow(GLFWwindow* win);

/// 全局分层窗口句柄
extern HWND g_hwnd;

/// 窗口当前是否为前台顶层(GetForegroundWindow()==g_hwnd)。
/// NOREDIRECTIONBITMAP 壁纸窗口可能永不前台 — 壁纸模式调用方需叠加
/// desktopWallpaperIsActive() 判定独占态。
bool platformWindowIsForeground();

/// 将 g_config.alwaysOnTop 立即应用到窗口 z-order（TOPMOST/NOTOPMOST）。
/// 桌面壁纸模式激活期间跳过（窗口已 reparent 到 WorkerW，由壁纸模块自行管理层级）。
/// 勾选设置"始终置顶"、插件 window_set_always_on_top、启动初始化均走此统一入口。
void applyAlwaysOnTop();

/// owned 系统模态对话框(hwndOwner=g_hwnd)期间的 RAII 守卫: Win32 owned 链共享
/// topmost band, 对话框内部的 z-order 操作可能把 owner 一并迁出 topmost band;
/// 析构时按进入前快照恢复。仅用 Win32 查询/设置, 主线程与 worker 线程均可构造。
class OwnedDialogTopmostGuard {
public:
    OwnedDialogTopmostGuard();
    ~OwnedDialogTopmostGuard();
    OwnedDialogTopmostGuard(const OwnedDialogTopmostGuard&) = delete;
    OwnedDialogTopmostGuard& operator=(const OwnedDialogTopmostGuard&) = delete;
private:
    bool m_wantTopmost;
};

/// 将文件同时以 CF_HDROP（资源管理器粘贴文件）和 CF_UNICODETEXT（编辑器粘贴路径）放入剪贴板
bool copyFileToClipboard(const std::string& utf8Path);

/// 剪切文件到剪贴板：同 copyFileToClipboard，并附加
/// CFSTR_PREFERREDDROPEFFECT=DROPEFFECT_MOVE（资源管理器粘贴=移动而非复制）
bool cutFileToClipboard(const std::string& utf8Path);

/// 纯文本放入剪贴板（CF_UNICODETEXT，供"复制文件路径"等）
bool copyTextToClipboard(const std::string& utf8Text);

/// (#16628) 隐藏/显示系统鼠标光标(扩展/插件通道)。退出fcc时强制恢复
/// (cleanupPlatformWin32 兜底: 隐藏态必 ShowCursor(TRUE))。
void fccSetCursorHidden(bool hidden);
/// 当前是否处于隐藏态(本模块自身状态跟踪)。
bool fccCursorHidden();

/// 清理平台资源（关闭时调用）
void cleanupPlatformWin32();

/// 绑定 ImGui IME：仅 InputText 激活时启用，看图/快捷键时关闭（防中文输入法抢键）
void setupFccImeHandling();

/// (#2952 R5) 画布文本直编期 IME 驱动：编辑态每帧开启并把候选窗定位到画布光标
/// (客户区坐标)；active=false 恢复"仅输入框启用"关闭态。
void fccImeFollowTextEdit(bool active, float x, float y);

/// (#2952 R5) WndProc 钩子：WM_IME_COMPOSITION 且 GCS_RESULTSTR 时显式取组合结果
/// 串并转 WM_CHAR 入队（画布文本直编态）。true=已消费，false=透传原链。
bool fccWndProcImeComposition(void* hwnd, unsigned int msg, long long lParam);

/// (#2952 R5 验收) IME 上下文是否已关联主窗（编辑态 true / 退出 false）
bool fccImeContextActive();

/// 设置/取消速退关闭(驻留)模式
void setResidentMode(bool enabled);

/// 更新窗口交互区域 + 动态WS_EX_TRANSPARENT鼠标穿透
void updateWindowHitRegion();

/// 兼容旧调用. SetWindowRgn 在侧线程执行, 不因该标记丢掉区域更新.
void setHitRgnDeferred(bool deferred);

/// gate解除后强制下一帧补设SetWindowRgn(清EqualRgn缓存防漏设)
void invalidateHitRegionCache();

/// 获取当前交互区域 (供input_handler判断鼠标是否在交互区域)
HRGN getInteractiveRgn();

/// (#2220) 交互区域矩形快照(最多 maxRects 个) — 快速渲染模式 UPLW 呈现前
/// 按区域提升 alpha≥1, 使 OS 级命中测试跟随权威交互区域而非内容 alpha。
/// 返回矩形数; 主线程调用。
int fccInteractiveRectsSnapshot(RECT* out, int maxRects);

/// 查询本进程 WASAPI 会话音量(Windows音量混合器按应用记忆的百分比)。
/// 音频会话在进程首次音频输出后才存在; 多会话取最小值(最受限)。
/// 返回 0.0~1.0；-1 = 无会话/查询失败。
float win32QueryAppSessionVolume();

/// 设置本进程全部 WASAPI 会话音量为 v01(#2154 自愈恢复100%用)。
/// 返回成功设置的会话数(0=无会话/失败)。
int win32SetAppSessionVolume(float v01);

/// 图片隐藏模式恢复触发 — 在主窗口 WndProc 中调用。
/// WM_ACTIVATE(激活)且图片隐藏 → 恢复显示(不消费消息)；
/// WM_SYSCOMMAND(SC_MINIMIZE)且图片隐藏 → 恢复显示并拦截(任务栏已激活态
/// 单击的切换语义, 不真最小化)。其余情况直接返回 false。
/// 返回 true=消息已消费(勿再传 DefWindowProcW)。
bool fccHiddenImageRestoreMsg(UINT msg, WPARAM wParam);

// === 全屏粒子(发射位置=5)全穿透DComp overlay窗口 ===
// WS_EX_LAYERED+SLWA(255)|WS_EX_TRANSPARENT|NOREDIRECTIONBITMAP = 命中全穿透
// (注: 单纯WS_EX_TRANSPARENT对NOREDIRECTIONBITMAP无效, LAYERED是穿透
// 开关, 见platform_win32.cpp fsOvlCreate注释)+GPU呈现(零CPU拉伸)。
// 鼠标吸引/驱离由GetCursorPos全局轮询驱动, 穿透与交互共存。
// 像素呈现: dx11FsOverlayEnsure/Present (dx11_context.h)。
/// 确保overlay窗口存在且可见(整窗覆盖, 不按面板抠洞), 返回hwnd; 壁纸模式/失败→nullptr
HWND platformFsOverlayAcquire();
/// 隐藏overlay (FS未渲染/粒子关闭/切视频; 隐藏后呈现调用方跳过)
void platformFsOverlayHide();
/// 销毁overlay (程序退出; DComp交换链由dx11FsOverlayRelease另行释放)
void platformFsOverlayShutdown();

#endif // _WIN32

#ifndef _WIN32
// 非 Windows：DPI 缩放恒为 1
inline float dpiScale() { return 1.0f; }
inline float dpi(float logicalPx) { return logicalPx; }
inline int dpii(int logicalPx) { return logicalPx; }
inline float win32QueryAppSessionVolume() { return -1.0f; }
inline int win32SetAppSessionVolume(float) { return 0; }
#endif
