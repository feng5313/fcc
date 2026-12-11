// ============================================================================
// updater.h — fcc 自动更新（#13830 重构）
// ============================================================================
// 明文白名单模块：纯「检查/下载/静默安装」通用设施，无任何金额/资格语义，
// 不依赖 src/pay（自含 SHA-256，不引 pay_crypto）。
//
// 检查链（#13830 风主令）：GitHub API IP 直连（绕 DNS 污染，Host 头保持
// 域名，证书仅忽略 CN 不匹配）×N → GitHub 域名 → fcc.zyfun.com
// /api/v1/update 回退（GitHub 确认不可达/限速时）。全部候选失败 → FAILED，
// UI 提示「未检查到新版本。」；检查到无更新 → 「暂无新版本」。
//
// 下载编排（独立进程，#13830 风主令）：
//   下载在【独立进程】中执行，父进程退出不影响下载：
//   worker 完成检查后复制自身 exe → %TEMP%\fcc_upd_stage.exe，写计划文件
//   %TEMP%\fcc_upd_plan.json（url/fallback_url/sha256/ver/install_dir/
//   backup_dir/restart_args），拉起
//   `"%TEMP%\fcc_upd_stage.exe" --update-download <plan>`（分离进程），
//   本进程状态置 DOWNLOADING（UI「下载中...」+ 取消按钮），异步 watcher
//   线程轮询 stage 存活与阶段状态文件 %TEMP%\fcc_upd_state.json
//   （download/verify/install/ok/fail），阶段镜像到 UI；取消=杀 stage 进程。
//   stage（main() 极早期拦截，无 UI/无插件/无配置加载）依次：
//   下载(主 URL 失败→fcc.zyfun.com/dl/ 回退) → SHA-256 校验 → 备份配置 →
//   `/S` 静默安装（安装器 killOldInDir 处理 fcc.exe 进程占用锁定）→
//   GetFileVersionInfo 校验安装目录 fcc.exe 版本 → 成功按原命令行重启
//   新 fcc.exe；失败回滚配置备份 + 写注册表结果标记
//   (HKCU\Software\FlowSeeSee\pay_upd\result)，下次启动 Toast 提示。
//   启动时 init() 读计划文件 + PID 收养已在途的下载进程（重启场景恢复
//   「下载中...」状态）。
//
// 边界与契约：
//   * 全部网络调用在 worker/stage 进程（net_http 同步 API，主线程禁用）。
//   * 失败静默（不弹错误窗；Toast 仅两种：remind 模式发现新版本、
//     更新失败回滚完成后的下次启动提示）。
//   * 绝不破坏用户设置与数据：安装器 payload 不含 fcc.json
//     （self_installer.h）；安装前仍额外备份到 %LOCALAPPDATA%\fcc\backup\<旧ver>\，
//     安装器退出码非 0 或新版本号校验失败 → 回滚备份。
//   * 下载产物只落 %TEMP%\fcc_update_<ver>.exe（+下载中 .part）。
//   * 自动更新默认关（update.auto_enabled 默认 false）。
// ============================================================================
#pragma once

#include <string>

namespace upd {

// ---- 生命周期 ----

// 启动接线（main_dx11.cpp 在 settingsInit 之后调用一次）：
// 注册 Env（update.*）、读取上次安装结果标记、收养在途下载进程
// （%TEMP% 计划文件 + PID 存活 → DOWNLOADING 状态 + watcher）、启动
// worker 线程。worker 无定时首检/轮询 — 纯事件驱动（#12500）：仅
// notifyUserFileOpen()（用户打开文件，距上次检查含失败 <24h 静默跳过：
// 一天最多自动检查一次，链接等失败不重试）与 checkNow()（关于页手动
// 按钮，绕过节流）触发，全部网络在 worker 线程异步执行。
void init();

// 每帧主线程 tick（renderer.cpp settingsTick() 之后调用）：
// 派发待发 Toast（remind 新版本 / 回滚完成）、一次性清理 %TEMP% 残留更新
// 产物（有在途下载时跳过）、install 阶段请求进程退出（重启自身前的优雅退出）。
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

// 请求取消（退出路径调用；只停 worker 线程 —— 绝不杀独立下载进程：
// 父进程退出不影响下载，#13830）。
void requestCancel();

// ---- 下载控制（UI 关于页 / auto 链共用） ----

// 发起独立进程下载+静默安装（关于页「下载并安装」按钮；仅 AVAILABLE
// 状态有效 —— 复用最近一次检查到的版本/sha/url）。已在途时忽略。
void startDownload();

// 取消下载（关于页「取消下载」按钮；置位后 watcher 线程杀 stage 进程
// 并清理产物，状态回 AVAILABLE）。安装阶段不可取消。
void cancelDownload();

// ---- stage 入口（main_dx11.cpp 极早期拦截 --update-download <plan>）----

// 执行计划文件描述的下载+安装编排（见文件头）。
// 返回进程退出码：0=成功（新 fcc.exe 已拉起），1=失败（已回滚+写标记）。
int runUpdateStage(const std::string& planPathUtf8);

// ---- UI（settings_ui.cpp 关于页「付费或捐赠」区块之后挂载；ImGui 渲染线程）----

void renderAboutUpdateSection();

// ---- 版本信息与纯解析函数（全构建形态可见；无副作用，供核心与单测共用）----
struct ReleaseInfo {
    std::string version;    // tag_name 去 v 前缀
    std::string sha256;     // body 中 "sha256: <64hex>"（小写）
    std::string assetUrl;   // assets[].browser_download_url（匹配 fcc-setup-<ver>-x64.exe）
};

bool parseVersion(const std::string& s, int out[3]);        // "v0.38.067"→{0,38,67}
int  compareVersion(const std::string& a, const std::string& b); // -1/0/1, 解析失败=0
bool extractSha256(const std::string& body, std::string& outHex);
bool parseReleaseJson(const std::string& json, ReleaseInfo& out);
// fcc.zyfun.com /api/v1/update JSON：{"tag","asset","url","sha256","size"}
// （GitHub 不可达回退源；tag/url/sha256 三字段齐备且合法才算成功）
bool parseSiteUpdateJson(const std::string& json, ReleaseInfo& out);
bool shouldSkipCheck(long long lastCheckFt, long long nowFt); // <24h → true

// ---- 测试钩子（-DUPDATER_TESTS，交付版不含）----
#ifdef UPDATER_TESTS
bool sha256HexForTest(const void* data, size_t n, std::string& outHex);
const char* mockPayloadShaForTest();   // mock payload 的 SHA-256（hex）
bool backupConfigsForTest(const char* installDir, const char* backupDir);
int  rollbackConfigsForTest(const char* backupDir, const char* installDir);
bool backupProgramsForTest(const char* installDir, const char* backupDir);
bool rollbackProgramsForTest(const char* backupDir, const char* installDir);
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
