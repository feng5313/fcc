// ============================================================================
// plugin_market.h — 插件/扩展市场: GitHub 搜索 + 下载安装
// ----------------------------------------------------------------------------
// 设置「扩展」页"获取更多"区块后端:
//   * searchAsync:  GitHub 仓库搜索(fcc-plugin-* / fcc-extension- 前缀,
//                   客户端按前缀过滤保证精确), 双查询合并按 star 排序;
//                   详情=UI用浏览器打开仓库主页(不走API, 无限流问题)
//   * downloadAsync: 下载仓库 zip(codeload 直连 + gh-proxy 镜像回退),
//                   内存解析(3rd/zip_reader.h, STORED+DEFLATE), 剥根目录,
//                   分类安装: fcc-plugin-* → plugins/*.dll(fcc_前缀校验);
//                   fcc-extension-* → extensions/<repo>/整包;
//                   无前缀(URL输入)按内容嗅探(根级dll→插件, *.lua→扩展)
//   * removeAsync: 删除已安装(扩展目录/插件dll, 占用回退见实现)
//   * checkUpdates: 已安装扩展的安装标记(.fcc_install.json 的 t)与
//                   GitHub pushed_at 比对, 有新 push → 列表行尾亮[更新]。
//                   10 分钟限频 + 静默失败(匿名限额 core 60/h)。
// 运行中被占用的 dll 走 *.dll.new 占位换名(重启生效, 与 libmpv 一键下载
// 同机制, 启动期 applyPendingSwaps)。全部网络调用在 worker 线程,
// UI 经 *Snap() 快照读(互斥锁保护)。
// ============================================================================
#pragma once

#include <string>
#include <vector>

namespace market {

// ---- 搜索 ----
struct Repo {
    std::string fullName;    // "owner/repo"
    std::string name;        // "fcc-plugin-xxx"
    std::string description;
    int stars = 0;
    std::string branch;      // default_branch("main"/"master"/...)
    std::string htmlUrl;     // 浏览器页
    std::string updatedAt;   // ISO 日期
};

enum class SearchSt { Idle, Searching, Done, Failed };
struct SearchSnap {
    SearchSt st = SearchSt::Idle;
    std::vector<Repo> repos;
    std::string error;
};

// 触发一次异步搜索(进行中则忽略)。结果经 searchSnap() 轮询。
void searchAsync();
SearchSnap searchSnap();

// ---- 下载安装 ----
enum class DlSt { Idle, Working, Done, Failed };
struct DlSnap {
    DlSt st = DlSt::Idle;
    std::string repo;           // 当前任务仓库 "owner/repo"
    std::string message;        // 进度/成功/失败提示(中文键, 供 _() 翻译)
    bool pendingRestart = false;  // dll被占用 → *.dll.new 已落位, 重启生效
};

// repoOrUrl: "owner/repo" 或浏览器 URL
// (https://github.com/owner/repo[/tree/branch|/blob/..] 可带 .git)。
// busy 时忽略(单任务串行)。
void downloadAsync(const std::string& repoOrUrl);
DlSnap dlSnap();

// ---- 删除已安装(仅非内置; 设置「扩展」页删除按钮/RPC market.remove 同源) ----
enum class RmKind { Extension, Plugin };
enum class RmSt { Idle, Working, Done, Failed };
struct RmSnap {
    RmSt st = RmSt::Idle;
    RmKind kind = RmKind::Extension;
    std::string name;
    std::string message;   // 成功/失败提示(中文键, 供 _() 翻译)
};

// kind=Extension: 删除 extensions/<name>/ 整目录(热重载 watcher 自动卸载)
// kind=Plugin:    plugins/<name>(*.dll) 改名 *.dll.deleted — 被本进程加载的
//                 dll 无法删除但可改名, 启动期 cleanDeletedPlugins() 清理;
//                 内置插件与 libmpv-2.dll 拒删。
// 两者均同步清理 uninstall_manifest.txt 对应行。busy 时忽略(单任务串行)。
void removeAsync(RmKind kind, const std::string& name);
RmSnap removeSnap();

// ---- 更新检测(扩展页打开时 UI 自动触发) ----
// updateWorker 逐包读安装标记与 pushed_at 比对, 命中的包经 updatesSnap()
// 在扩展列表行尾亮[更新]按钮(点击 = downloadAsync 重装, 再 clearUpdateFlag)。
struct UpdateInfo {
    std::string pkg;   // 扩展目录名(=包名)
    std::string repo;  // "owner/repo"
};

void checkUpdatesAsync();  // 触发一次检测(10分钟限频内/进行中则忽略)
std::vector<UpdateInfo> updatesSnap();       // 待更新包快照(UI 每帧轮询)
void clearUpdateFlag(const std::string& pkg);  // 用户已处理, 清除标记

}  // namespace market
