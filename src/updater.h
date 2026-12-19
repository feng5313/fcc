// ============================================================================
// updater.h — fcc 自动更新（#3550 VSCode 式静默后台更新）
// ============================================================================
// 明文白名单模块：纯「检查/下载/静默安装」通用设施，无任何金额/资格语义，
// 不依赖 src/pay（自含 SHA-256，不引 pay_crypto）。
//
// 检查链：GitHub API IP 直连（绕 DNS 污染，Host 头保持域名，证书仅忽略 CN
// 不匹配）×N → GitHub 域名 → fcc.zyfun.com /api/v1/update 回退。
// 检查触发：notifyUserFileOpen()（用户打开文件，距上次检查 <24h 静默跳过）
// 与 checkNow()（关于页手动按钮，绕过节流）。
//
// 更新模型（#3550 风主令，参考 VSCode）：
//   * 下载在【独立 stage 进程】执行（父进程退出不影响下载）：
//     worker 复制自身 exe → %TEMP%\fcc_upd_stage.exe，写计划文件
//     %TEMP%\fcc_upd_plan.json，拉起 `stage --update-download <plan>`；
//     stage 只做「下载 → SHA-256 校验 → 阶段状态 ready」，然后退出 ——
//     绝不安装、绝不重启。安装包驻留 %TEMP%\fcc_update_<ver>.exe。
//   * 主进程 watcher 轮询阶段状态文件 %TEMP%\fcc_upd_state.json，ready →
//     状态 READY（关于页「更新已就绪」，退出时自动安装）。
//   * 退出时（onAppExit）：READY → 分离拉起 `stage --update-install <plan>`；
//     stage 等本进程退出、确认安装目录无其他主程序实例后：复核 SHA → 备份
//     配置与程序 → `/S` 静默安装 → 版本校验 → 写注册表结果标记
//     (HKCU\Software\FanSeeSee\pay_upd\result = "ok <ver>" / "rollback ...")。
//   * 下次启动 init() 读标记：「ok」→ Toast 一次「已更新到风吹吹 xx。」并清空
//     重试计数；「rollback」→ Toast 一次回滚提示并计入重试。
//   * 自动重试（最多 5 次）：下载/校验失败、进度停滞取消、安装回滚均按
//     【目标版本】计数（注册表 pay_upd\retry = "<ver> <count> <nextFt>"，
//     跨重启续期）；worker 定时唤醒重试（延迟 1/5/15/30/60 分钟）；用户主动
//     取消不计；成功或版本变更清零；超限后该版本不再自动下载（关于页仍可手动）。
//   * 关于页「下载并安装」（auto 关时手动路径）= 下载就绪后立即安装并重启
//     （用户显式行为）；READY 态另有「重启以更新」按钮。
//
// 边界与契约：
//   * 全部网络调用在 worker/stage 进程（net_http 同步 API，主线程禁用）。
//   * 失败静默（不弹错误窗；Toast 仅三种：remind 模式发现新版本、更新成功
//     后下次启动、更新失败回滚完成后的下次启动提示）。
//   * 绝不破坏用户设置与数据：安装器 payload 不含 fcc.json（self_installer.h）；
//     安装前仍额外备份到 %LOCALAPPDATA%\fcc\backup\<旧ver>\，安装器退出码非 0
//     或新版本号校验失败 → 回滚备份。
//   * 下载产物只落 %TEMP%\fcc_update_<ver>.exe（+下载中 .part）。
//   * 自动更新默认开（update.auto_enabled 默认 true；compat v1→v2 迁移存量）。
// ============================================================================
#pragma once

#include <cstdint>
#include <string>

namespace upd {

// ---- 生命周期 ----

// 启动接线（main_dx11.cpp 在 settingsInit 之后调用一次）：注册 Env（update.*）、
// 读取上次安装结果标记、恢复就绪/重试状态、收养在途下载进程、启动 worker
// 线程。uiProcess=false（壁纸工作进程等后台形态）时：不消费结果标记（留给
// 下次 UI 主进程弹 Toast）、退出时不触发安装。
void init(bool uiProcess = true);

// 每帧主线程 tick（renderer.cpp settingsTick() 之后调用）：派发待发 Toast、
// 一次性清理 %TEMP% 残留更新产物（就绪安装包与在途下载跳过）、手动安装路径
// 请求进程退出（重启自身前的优雅退出）。
void tick();

// 用户手动检查（关于页按钮；绕过 24h 节流）。忙碌时忽略。
void checkNow();

// 用户打开文件（main_dx11.cpp 启动文件加载完成处调用；仅主 UI 进程）→
// worker 线程异步自动检查；距上次检查（含失败）<24h 静默跳过。
void notifyUserFileOpen();

// 进程退出路径调用（settings_ui.cpp 两退出路径 requestCancel 之前）：
// READY（安装包已就绪）→ 分离拉起安装 stage（本进程退出后静默安装，不重启）。
// 仅 UI 主进程有效；mock 形态无副作用。
void onAppExit();

// 请求取消（退出路径调用；只停 worker 线程 —— 绝不杀独立下载进程）。
void requestCancel();

// ---- 下载 / 安装控制（UI 关于页 / auto 链 / debug-server 共用）----

// 发起独立进程下载（仅 AVAILABLE 状态有效 —— 复用最近一次检查到的
// 版本/sha/url）。applyWhenReady=true：就绪后立即安装并重启（关于页「下载
// 并安装」手动路径）；false：就绪后等待退出时安装（auto 链）。已在途时忽略。
void startDownload(bool applyWhenReady = true);

// 取消下载（关于页「取消下载」按钮；置位后 watcher 线程杀 stage 进程并清理
// 产物，状态回 AVAILABLE；用户主动取消不计入自动重试）。安装阶段不可取消。
void cancelDownload();

// 立即安装已就绪的更新并重启（关于页「重启以更新」；仅 READY 有效）。
void installNow();

// ---- stage 入口（main_dx11.cpp 极早期拦截 --update-download / --update-install）----

// installOnly=false：按计划文件下载 + 校验，就绪后退出（0=就绪，1=失败）。
// installOnly=true：按计划文件安装已就绪的安装包（等父进程退出 → 复核 SHA →
// 备份 → /S → 版本校验 → 结果标记）。返回进程退出码：0=成功（计划 restart=1
// 时已拉起新版本），1=失败（已回滚+写标记），2=其他实例仍在运行，推迟到下次退出。
int runUpdateStage(const std::string& planPathUtf8, bool installOnly);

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

// ---- 自动重试（#3550；纯逻辑，注册表读写在外层）----
constexpr int kMaxAutoRetries = 5;   // 失败后最多自动重试次数（总尝试 ≤ 6）

struct RetryRec {
    std::string ver;        // 计数所属目标版本（版本变更即清零）
    int count = 0;          // 已失败次数（≥1 表示有未完成的重试链）
    int64_t nextFt = 0;     // 下次重试时刻（FILETIME；0=无计划）
};
// 第 failureCount 次失败后的重试延迟（ms）：1/5/15/30/60 分钟；超限 → 0
uint32_t retryDelayMsFor(int failureCount);
// 失败次数是否已耗尽自动重试（count > kMaxAutoRetries）
bool retriesExhausted(int failureCount);
// 注册表 pay_upd\retry 记录编解码（"<ver> <count> <nextFt>"；解析失败=false）
bool parseRetryRec(const std::string& s, RetryRec& out);
std::string formatRetryRec(const RetryRec& r);
// 安装结果标记 "ok <ver>"：提取 ver（其余形态 → false）
bool parseOkResult(const std::string& result, std::string& ver);
// 安装结果标记 "rollback <reason> <ver>"：提取 ver（无版本尾注 → false）
bool parseRollbackVer(const std::string& result, std::string& ver);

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
