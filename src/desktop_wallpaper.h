#pragma once
// ============================================================================
// fcc — 桌面背景：把当前图片/视频帧/音乐封面设为系统壁纸，
// 并将本进程标记为桌面模式（不被其他 fcc 进程杀死），登录后自动恢复。
//
// 窗口属性名: L"fcc_desktop_mode"（与 fcc_resident / fcc_plugin_busy 同级保护）
// ============================================================================
#include <string>

#ifdef _WIN32

/// 当前进程是否处于桌面背景模式
bool desktopWallpaperIsActive();

/// fcc.json 中是否启用了桌面背景（用于登录恢复）
bool desktopWallpaperConfigEnabled();

/// 登录恢复用的媒体路径（空=无）
std::string desktopWallpaperRestorePath();

/// 桌面背景适应模式（与 Windows 系统同名设置一致）
enum class DesktopWallpaperFitMode {
  Clone = 2,    ///< 克隆：保持当前缩放比例、位置、旋转不变
  Fit = 0,      ///< 适应：保持宽高比缩放到屏幕内，多余区域黑色（WallpaperStyle=6）
  Stretch = 1,  ///< 拉伸：拉伸到整个屏幕（WallpaperStyle=2）
};

/// 将当前打开的图片 / 视频当前帧 / 音乐当前封面设为 桌面背景，
/// 并把本进程标为桌面模式（保护 + WorkerW 底层显示 + 开机自启）。
bool desktopWallpaperEnable(DesktopWallpaperFitMode mode = DesktopWallpaperFitMode::Fit);

/// 取消桌面背景：恢复先前系统壁纸、解除桌面模式、移除开机自启。
/// 可从任意 fcc 进程调用（会终止桌面模式进程）。
bool desktopWallpaperDisable();

/// 卸载器专用：无窗口恢复原系统壁纸、移除开机自启、清 PID 标记并复位配置。
/// 供 CLI `--desktop-wallpaper-off` 在卸载前 headless 调用（不弹 Toast、不动窗口）。
bool desktopWallpaperDisableForUninstall();

/// 当前是否处于可取消状态（本进程桌面模式 / 配置已启用 / 桌面进程仍在）
bool desktopWallpaperCanCancel();

/// 窗口创建后调用：若处于桌面模式则挂到 WorkerW、去置顶、全屏适应整图。
void desktopWallpaperApplyWindow();

/// 启动参数 --desktop-wallpaper 或配置启用时，在建列表前注入恢复路径。
/// 返回 true 表示应按桌面模式启动。
bool desktopWallpaperPrepareStartup(bool cliFlag, std::string& pathArg);

/// 供 killExistingInstance / killMusicInstances：该 PID 是否为桌面背景进程
bool desktopWallpaperIsProtectedPid(unsigned long pid);

/// 检测是否有外部程序修改了桌面壁纸（如用户在 Windows 设置中更换）。
/// 若壁纸不再是 fcc 设置的文件，返回 true。
/// 由主循环每帧调用（WndProc 中设置标志，主循环消费）。
bool desktopWallpaperConsumeExternalChange();

/// WndProc 调用：当收到 SPI_SETDESKWALLPAPER 广播时通知桌面壁纸模块。
/// 内部会忽略 fcc 自身触发的壁纸修改。
void desktopWallpaperNotifySettingChange(unsigned int wParam);

/// 应用窗口对桌面（主屏）的覆盖率 0..1 — EnumWindows 网格光栅化，
/// 内部缓存轮询≥1s（#2334 桌面壁纸模式帧率分档）。
double desktopWallpaperCoverage();

/// 覆盖率分档帧率上限：>50%→20fps，>75%→10fps，0=不限（降档带迟滞）。
/// 仅桌面壁纸模式激活时有意义。
int desktopWallpaperFpsCap();

/// 全被应用窗口覆盖→本帧跳过渲染（进≥99.5%/退≤98.5%迟滞，#2334）。
bool desktopWallpaperFullyCovered();

/// 注入模拟覆盖率驱动分档状态机（测试/调试，env desktop.coverageOverride）；
/// <0=关闭注入恢复实测值。
void desktopWallpaperSetCoverageOverride(double v);
double desktopWallpaperGetCoverageOverride();

#endif // _WIN32
