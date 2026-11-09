// ============================================================================
// updater.h — fcc 自动更新（docs/pay.md §4.5 / §8 P5）
// ============================================================================
// 明文白名单模块（docs/pay.md §3.1）：纯「检查/下载/静默安装」通用设施，
// 无任何金额/资格语义，不依赖 src/pay（自含 SHA-256，不引 pay_crypto）。
//
// 边界与契约：
//   * 全部网络调用在 worker 线程（net_http 同步 API，主线程禁用）。
//   * 失败静默（不弹错误窗；Toast 仅两种：remind 模式发现新版本、
//     更新失败回滚完成后的下次启动提示）。
//   * 绝不破坏用户设置与数据：安装器 payload 不含 fcc.json
//     （self_installer.h）；安装前仍额外备份到 %LOCALAPPDATA%\fcc\backup\<旧ver>\，
//     安装器退出码非 0 或新版本号校验失败 → 回滚备份。
//   * 下载产物只落 %TEMP%\fcc_update_<ver>.exe。
//   * 自动更新默认关（update.auto_enabled 默认 false）。
//
// 安装编排（stage 模式，绕开 /S 安装器 killOldInDir 杀父进程问题）：
//   /S 安装器会终止安装目录内全部 fcc.exe（含发起更新的本进程，见
//   self_installer_gui.inc killOldInDir）→ 本进程无法亲自等待安装器。
//   流程：worker 完成下载/校验/备份后，复制自身 exe → %TEMP%\fcc_upd_stage.exe，
//   写计划文件 %TEMP%\fcc_upd_plan.json，拉起
//   `"%TEMP%\fcc_upd_stage.exe" --update-orchestrate <plan>`（分离进程），
//   本进程随即优雅退出。stage 进程在 main() 极早期拦截该参数（无 UI/无插件/
//   无配置加载），执行：等待安装器退出(≤10min) → GetFileVersionInfo 校验安装
//   目录 fcc.exe 版本号 → 成功：按原命令行（去除 --exit-sec/--debug-server 类
//   调试参数）重启新 fcc.exe；失败：回滚配置备份 + 写注册表结果标记
//   (HKCU\Software\FlowSeeSee\pay_upd\result)，下次启动 Toast 提示。
// ============================================================================
#pragma once

#include <string>

namespace upd {

// ---- 生命周期 ----

// 启动接线（main_dx11.cpp 在 settingsInit 之后调用一次）：
// 注册 Env（update.*）、读取上次安装结果标记、启动 worker 线程。
// worker 无定时首检/轮询 — 纯事件驱动（#12500）：仅 notifyUserFileOpen()
// （用户打开文件，距上次检查含失败 <24h 静默跳过：一天最多自动检查一次，
// 链接等失败不重试）与 checkNow()（关于页手动按钮，绕过节流）触发，
// 全部网络在 worker 线程异步执行。
void init();

// 每帧主线程 tick（renderer.cpp settingsTick() 之后调用）：
// 派发待发 Toast（remind 新版本 / 回滚完成）、一次性清理 %TEMP% 残留更新产物、
// INSTALLING 完成后请求进程退出（重启自身前的优雅退出）。
void tick();

// 用户手动检查（关于页按钮；绕过 24h 节流，用户显式行为不受一天一次限制；
// 无论成败照常更新 last_check → 随后 24h 内不再自动检查）。
// 忙碌（Checking/Downloading/Verifying/Installing）时忽略。
void checkNow();

// 用户打开文件（main_dx11.cpp 启动文件加载完成处调用；仅主 UI 进程，
// --gen-thumb 缩略图 / --desktop-wallpaper 壁纸等后台进程永不调用）
// → worker 线程异步自动检查；距上次检查（含失败）<24h 静默跳过：
// 一天最多自动检查一次，链接等失败不重试（#12500）。
void notifyUserFileOpen();

// 请求取消（退出路径调用；worker 在每个步骤间隙检查标志）。
void requestCancel();

// ---- stage 编排（main_dx11.cpp 极早期拦截 --update-orchestrate <plan>）----

// 执行计划文件描述的安装编排（等待/校验/重启/回滚，见文件头）。
// 返回进程退出码：0=成功（新 fcc.exe 已拉起），1=失败（已回滚+写标记）。
int runOrchestrator(const std::string& planPathUtf8);

// ---- UI（settings_ui.cpp 关于页「付费支持」区块之后挂载；ImGui 渲染线程）----

void renderAboutUpdateSection();

// ---- 版本信息与纯解析函数（全构建形态可见；无副作用，供核心与单测共用）----
struct ReleaseInfo {
    std::string version;    // tag_name 去 v 前缀
    std::string sha256;     // body 中 "sha256: <64hex>"（小写）
    std::string assetUrl;   // assets[].browser_download_url（匹配 fcc-setup-<ver>-x64.exe）
};

bool parseVersion(const std::string& s, int out[3]);        // "v1.2.13"→{1,2,13}
int  compareVersion(const std::string& a, const std::string& b); // -1/0/1, 解析失败=0
bool extractSha256(const std::string& body, std::string& outHex);
bool parseReleaseJson(const std::string& json, ReleaseInfo& out);
bool shouldSkipCheck(long long lastCheckFt, long long nowFt); // <24h → true

// ---- 测试钩子（-DUPDATER_TESTS，交付版不含）----
#ifdef UPDATER_TESTS
bool sha256HexForTest(const void* data, size_t n, std::string& outHex);
const char* mockPayloadShaForTest();   // mock payload 的 SHA-256（hex）
bool backupConfigsForTest(const char* installDir, const char* backupDir);
int  rollbackConfigsForTest(const char* backupDir, const char* installDir);
// 注入：http 层（返回伪造 HttpResult）/ 目录（安装/备份根/临时）——隔离真实网络与 %LOCALAPPDATA%
void setHttpForTest(const char* (*fn)(const char* url));   // 返回 JSON 或 nullptr=模拟传输失败
void setDirsForTest(const char* installDir, const char* backupRoot,
                    const char* tempDir, const char* currentVersion);
void setAutoForTest(bool autoEnabled, bool remindEnabled);
void resetForTest();
// 状态机驱动（同步执行一次完整检查+auto 链，供三态断言）
void runCheckOnceForTest();
const char* stateStrForTest();
const char* latestForTest();
long long lastCheckFtForTest();  // 注入形态记录的 last_check（失败也更新, #12500）
#endif

} // namespace upd
