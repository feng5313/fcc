// ============================================================================
// fcc Settings UI — Right-click menu + Settings window
// Based on ImGui. Config changes are immediate. Persisted to fcc.json.
// ============================================================================
#pragma once
#include "config.h"
#include "tip_dismiss.h"   // TipKnownEntry (#2860 knownTips 持久化)
#include <cstdint>
#include <string>
#include <unordered_set>
#include <vector>

// Initialize settings system (loads fcc.json if exists)
void settingsInit(const std::string& exeDir);

// FPS 模式: 0=垂直同步(绿), 1=自定义FPS上限(蓝, customFpsCap 10~300), 2=无限制(橙)
// 根据 fpsMode 设置 g_config.vsync 和 g_config.maxFps
void applyFpsMode(int mode);

// Save settings to fcc.json — 轻量置脏，实际写盘由 settingsTick()
// 500ms 节流合并驱动（每帧调用一次）。需要立即落盘用 settingsSaveNow()。
void settingsSave();

// 真正的全量写盘（粒子 preset + keybindings + pretty-print）。
// §5-1 diff化: 与上次写出快照深比较，无变化则跳过序列化与写盘。
// 返回 true = 本次确实落盘（供写盘次数统计）。
bool settingsSaveNow();

// (#2220) 配置只读模式 — gen 进程(--gen-shader-cache 安装期预热)在内存中
// 临时改动插件开关等(免重 DLL 开销), 退出落盘会把内存态毒化进用户 fcc.json
// (实测 mpv_enabled:false 被持久化 → 装机后视频/音乐不可用)。
// gen 启动时置 true: settingsSaveNow/settingsFlushPending 全部跳过。
void settingsSetReadOnly(bool readOnly);

// 每帧 tick：脏且距上次落盘 ≥500ms 才写盘（主循环/设置窗口帧末调用）。
// 返回 true 表示本帧执行了写盘。
bool settingsTick();

// (#2400) 程序化语言切换 — 与设置面板语言radio完全同语义(I18n::setLanguage +
// fcc.json"language"持久化; #2624 起 language.json 已废除)。code未注册返回false。
// 仅主线程调用(跨线程经fcc::mainThreadSync路由)。
bool settingsSetLanguage(const std::string& code);

// Flush dirty config to disk (for instant exit before ExitProcess)
void settingsFlushPending();

/// 刷盘（最多 waitMs）后立刻结束进程，退出码 exitCode。不返回。
/// 必须用此函数退出：TerminateProcess 避免 DLL_PROCESS_DETACH 卡死。
[[noreturn]] void fccForceExitNow(int exitCode = 0, int waitMs = 400);

/// 温和退出（--gen-shader-cache 安装期预热用）：同 fccForceExitNow 的
/// 前置清理（钩子/配置落盘），但用 ExitProcess 而非 TerminateProcess —
/// 走 DLL_PROCESS_DETACH 给 NV 驱动 GLCache 落盘机会（TerminateProcess
/// 下 gen 编译的 GL 程序缓存 100% 丢失，安装后首跑全量冷编译）。
/// gen 场景 mpv 等重 DLL 已禁用，无 detach 卡死顾虑。
[[noreturn]] void fccGracefulExitNow(int exitCode = 0);

/// #3532 退出首步：立即停止全部音频输出（媒体播放器 mpv/播放器MIDI、图片
/// BGM、音效域 wav/ogg/MIDI），之后的后台清理链（落盘/线程回收，可达数秒）
/// 期间不再有声音外放。所有退出路径（fccForceExitNow/fccGracefulExitNow/
/// 主循环兜底链）在隐藏窗口后最先调用；幂等，仅首次执行。
void fccExitSilenceAudio();

/// 退出前置钩子 — fccForceExitNow 在任何动作前调用（可阻塞≤2s）。
/// main_dx11 注册为 --lua 结果排水（所有退出路径统一: WM_CLOSE/WM_QUIT/
/// shouldExit 检查/错误退出 全覆盖）。空指针=无钩子。
using FccPreExitFn = void (*)();
extern FccPreExitFn g_fccPreExitHook;

/// #10645 用户退出前置确认：市场下载任务进行中时弹窗确认
/// （[继续下载]=不退出 / [仍然退出]=取消下载后正常退出链）。
/// requestAppExitConfirm: 交互退出路径（WM_CLOSE/键鼠 exit/菜单退出）调用；
/// 返回 true=无下载任务可照常退出；false=已弹确认框（本次不退出）。
/// 程序化退出（RPC/--exit-sec/壁纸变更等）不经此门卫，自动化不被模态框挂死。
bool requestAppExitConfirm();
/// 退出确认弹窗渲染 — 每帧无条件调用（renderer 全局弹层；下载任务结束
/// 自动撤窗不退出）。
void drawExitConfirmPopup();

// Render right-click context menu (call inside ImGui frame)
// Returns true if a menu item was clicked (consumes the right-click)
void renderContextMenu();

// ---- 文件操作（右键菜单"文件操作"二级菜单与快捷键共用入口） ----
// "打开..."媒体文件选择对话框 — 菜单项与快捷键 open_file(默认O)共用
void openFileDialogPicker();
// "打开为图层..."图片选择对话框 — 编辑器菜单与 open_as_layer(默认Shift+O)共用
void openAsLayerPickerDialog();
// 打开"重命名当前文件"对话框(F2/菜单"文件操作→文件改名")
// 确认后排队 pendingRename*, 由 processPendingRename 帧头消费
void requestRenameCurrentFile();
// 重命名对话框渲染(ImGui帧内, 与 renderContextMenu 同层调用)
void renderRenameDialog();
// 重命名对话框是否打开 — 输入层据此拦截全局快捷键透传(Esc/Enter归对话框)
bool isRenameDialogOpen();

// Render settings window (call inside ImGui frame, after main window End)
void renderSettingsWindow();

// 用系统文件管理器(资源管理器)打开 exe 所在目录 — 关于页按钮与
// 快捷键 open_install_dir(默认 Ctrl+Shift+O) 共用入口。
// 返回 false=打开失败(已弹 toast)。
bool openInstallDir();

// Check if settings window is open
bool isSettingsOpen();

// Check if a point (screen coordinates) is inside the settings window
bool isPointInSettingsWindow(float x, float y);

// Check if settings window rect is valid (has been rendered at least once)
bool isSettingsWinValid();

// Get settings window screen rect (left, top, right, bottom)
// Returns true if valid, false otherwise
bool getSettingsWindowRect(float& left, float& top, float& right, float& bottom);

// Open/close settings window
void openSettings();
void closeSettings();

// Toggle settings window
void toggleSettings();

// Open settings window to a specific tab (0=General, 1=Physics, 2=Input, 3=扩展)
void openSettingsToTab(int tab);

// 打开设置窗口并定位「关于」页（纯 tab 切换通用机制，复用 s_forceTabSwitch）
void openSettingsToAbout();

// Toggle keybind (Input) settings tab: close if already on that tab, else open/switch to it
void toggleKeybindSettings();
bool isKeybindSettingsOpen();

// Returns true if mouse/keyboard should be consumed by settings UI
bool settingsConsumesInput();

// Get the path to fcc.json (for cleanup in tests)
std::string settingsJsonPath();

// 附加键写入 fcc.json: 存入内存设置并置脏(单一写者 settingsTick 合并落盘)。
// jsonText=该键值的 JSON 文本。用于非 config 字段的全局持久化(编辑器工具参数等),
// 避免自行读写整份 fcc.json 与 settingsSaveNow 全量写回互相覆盖。
void settingsSetExtraJson(const char* key, const std::string& jsonText);

// Returns true if the right-click context menu popup is currently open
bool isContextMenuOpen();

// Save current image curves/physics/rotation into file metadata (or .fcc.json for embedded)
// Returns true on success. Caller should show toast.
bool saveCurrentToFileMetadata();

// ---- 物理参数窗口 (per-image) ----
void openPhysicsParams();
void closePhysicsParams();
void togglePhysicsParams();
bool isPhysicsParamsOpen();
bool isPointInPhysicsParamsWindow(float x, float y);
bool getPhysicsParamsWindowRect(float &left, float &top, float &right, float &bottom);
bool isPhysicsParamsWinValid();
void renderPhysicsParamsWindow();

// ---- 线框独立物理参数窗口 (per-curve) ----
void openCurvePhysicsParams(int curveIdx);
void closeCurvePhysicsParams();
// Toggle: same curve → close; different/closed → open for curveIdx
void toggleCurvePhysicsParams(int curveIdx);
bool isCurvePhysicsOpen();
int curvePhysicsCurveIdx();
bool isPointInCurvePhysicsWindow(float x, float y);
bool getCurvePhysicsWindowRect(float &left, float &top, float &right, float &bottom);
void renderCurvePhysicsWindow();

// ---- 自动匹配轮廓参数调节窗口 ----
// 打开时快照曲线+像素, 滑块实时重新拟合预览, 确认/取消
// openAutoFitContourWindow: 打开指定曲线的调节窗口(返回1=成功, 0=像素不可用/
// 索引无效) — 仅右键菜单入口使用(唯一弹面板的路径)
int openAutoFitContourWindow(int curveIdx);
// autoFitContourDirect: 热键(Shift+A)直接匹配 — 默认参数一次性拟合落盘,
// 不弹调节面板(返回1=会话已发起, 0=像素不可用/索引无效, 2=已有会话在途被忽略)
int autoFitContourDirect(int curveIdx);
void renderAutoFitContourWindow();
bool isAutoFitContourWindowOpen();

// (#2272 RPC) 调节窗口参数读写 — 与真人拖滑条同一路径(改参数→防抖→
// 后台refit→主线程写回), 供 debug-server RPC 自动化测试/UI无障碍控制。
struct AutoFitParamsOverride {
    int has = 0;        // 位掩码: 1=tolerance 2=feather 4=precision 8=mode 16=semantic
    float tolerance = 0, feather = 0, precision = 0;
    int mode = 0, semantic = -1; // semantic: 0=关 1=按线框属性
};
struct AutoFitStateSnapshot {
    bool valid = false;         // 窗口打开且快照有效
    int curveIdx = -1;
    float tolerance = 0, feather = 0, precision = 0;
    int mode = 1, semantic = 0;
    bool busy = false;          // 后台拟合在途
    bool lastFitOk = false;
    float snapRatio = 0;
    int anchors = 0;            // 最近成功结果的控制点数
};
// setAutoFitParams: 窗口打开时覆盖给出字段并触发refit(等价滑块变动);
// 窗口未开时返回0。
int setAutoFitParams(const AutoFitParamsOverride &o);
// getAutoFitState: 当前参数+最近拟合状态快照(窗口未开valid=false)。
AutoFitStateSnapshot getAutoFitState();

// External flag: set by input handler when right-click is detected
// (used to trigger context menu)
extern bool g_contextMenuTriggered;
extern float g_contextMenuX, g_contextMenuY;
extern bool g_contextMenuOnCtrlPt; // 右键在控制点上触发 → 精简菜单
extern int g_contextMenuCtrlPtCurve; // 右键菜单触发时控制点所属曲线索引(-1=不在控制点上)
extern int g_contextMenuCtrlPtAnchor; // 右键菜单触发时控制点的锚点索引(-1=不在控制点上)

// ---- 首次启动文件关联提示窗口 ----
// 参照设置窗口的独立 ImGui 窗口（非 modal popup）
void renderAssocPrompt();
void checkAssocPromptOnStartup();
bool isAssocPromptOpen();
void closeAssocPrompt();
bool isPointInAssocPrompt(float x, float y);
bool getAssocPromptRect(float& left, float& top, float& right, float& bottom);

// 图片进入隐藏态前统一关闭设置类窗口 — 隐藏期间此类窗口不渲染,
/// 且 updateViewerFrameLogic 会对仍打开的设置窗口自动恢复图片 → 主动关闭避免
/// "隐藏被自动恢复抵消"(信息栏隐藏开关/图片参数勾选框/切图应用per-image隐藏
/// 共用)。各close为纯标志复位, 未打开时调用安全无副作用; 恢复显示后可重开。
void closeSettingsClassWindowsOnHide();

// ---- 文件关联设置区块（设置窗口/安装向导共用）----
// 在当前 ImGui 窗口内绘制文件关联区块（自动/图片/视频/音乐 分组复选，
// 直接读写注册表，7-Zip SystemPage 方式）。
// configDirty: 传入设置窗口的脏标记指针（可为 nullptr，安装向导用）。
// videoMusicAvail(#10358): 覆盖视频/音乐组展示判定; nullptr=沿用
// plugins().mpvAvailable()(设置窗口语义), 安装向导传 libmpv 播放能力判定。
void renderFileAssociationSection(bool* configDirty,
                                  const bool* videoMusicAvail = nullptr);

// 计算文件关联区块在给定内容宽度下占用的总高度（像素）。
// 与 renderFileAssociationSection 布局逐行同源模拟（改布局必须同步改这里!）。
// videoMusicAvail: 与 renderFileAssociationSection 同值(两处必须一致)。
float calcFileAssociationSectionHeight(float contentWidth,
                                       const bool* videoMusicAvail = nullptr);

// ---- 渐进式提示 (toast hint) ----
// 受频率限制的toast提示：每5分钟最多1次，总共最多maxCount次。
// 提示次数持久化到 fcc.json。返回 true 表示本次弹出了toast。
// durationSec: 显示时长(秒); <0 = 使用全局 g_config.toastDuration。
bool tryShowHintToast(const std::string& hintKey, const std::string& text,
                      int maxCount = 5, double cooldownSec = 300.0,
                      double durationSec = -1.0);

// (#3022 风主令#15341) 「按鼠标右键查看功能菜单。」引导 toast —
// renderer 每帧调用(前台图就绪后): 安装/分享程序每次运行弹一次(顶部居中,
// 不占已安装配额), 已安装 fcc 前三次打开各弹一次(次数落 fcc.json hintCounts)。
// 「不再提示」(#2836)/「禁用」(#14327)经 showToast 统一生效; 每进程至多一次。
void onboardMenuHintTick();

// ---- toast「不再提示」屏蔽集合 (#2836) ----
// 用户点击 toast 尾部链接后，以提示文本哈希为身份记入 fcc.json
// dismissedTips（16 进制字符串数组，规避 JS 系生态 2^53 精度丢失）。
// tipsDismissedLoad 仅主线程（settingsInit→tipDismissInit）调用；
// tipsDismissedStore 仅主线程（WndProc 点击路径）调用。
bool tipsDismissedLoad(std::unordered_set<uint64_t>& out);
void tipsDismissedStore(const std::unordered_set<uint64_t>& in);  // 写回+置脏

// ---- 已知 toast 清单 (#2860)：设置面板「提示引导」勾选框数据源 ----
// s_userSettings["knownTips"]（[{h:16进制哈希, t:文本}]，点击「不再提示」顺序，#3316）。
// tipsKnownLoad 仅主线程（settingsInit→tipDismissInit）调用；
// tipsKnownStore 仅主线程（tipKnownFlush / settingsTick 路径）调用。
bool tipsKnownLoad(std::vector<TipKnownEntry>& out);
void tipsKnownStore(const std::vector<TipKnownEntry>& in);  // 写回+置脏

// ---- 本地扩展/插件目录管理 (#9320) ----
// UI「添加本地扩展」按钮与 market.add_local / market.remove_local /
// market.list_local RPC 同一实现（所有 UI 功能可经 API 调用）。
struct LocalPkgResult {
    bool ok = false;
    std::string kind;   // "extension" | "plugin"(仅 add 有效)
    std::string pkg;    // 目录 basename(=扩展包名)
    std::string dir;    // 输入目录(UTF-8)
    std::string error;  // 失败原因(成功为空)
};
// 添加本地目录为扩展/插件(自动识别: 递归含*.lua→扩展, 根级fcc_*.dll→插件;
// 不复制不链接, 绝对路径注册进 config; 扩展即时运行期装载)。
LocalPkgResult addLocalPkgDir(const std::string& dirU8);
// 移除本地目录注册(本地文件不动); 扩展附带运行期清场(回调卸载)。
LocalPkgResult removeLocalPkgDir(const std::string& dirU8);
// 已注册本地目录清单(kind: "extension"(默认) | "plugin")
std::vector<std::string> localPkgDirs(const std::string& kind = "extension");

// debug-server 查询: 设置页"文件关联"列表实际数据（与 renderFileAssociationSection
// 完全同源的数据快照; rpcDebug op=assoc_list 消费 — 运行期真实状态, 非日志旁证）
struct SettingsAssocListDebug {
    const char* group;              // 组标题
    std::vector<std::string> exts;  // 实际将渲染的扩展名列表
    bool fromPlugin;                // true=动态"插件"组(插件自声明格式)
};
std::vector<SettingsAssocListDebug> settingsAssocListForDebug();
