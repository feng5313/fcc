// ============================================================================
// plugin_market.h — 插件/扩展市场: GitHub 搜索 + 下载安装
// ----------------------------------------------------------------------------
// 设置「扩展」页安装区(添加本地/URL下载/搜索)后端:
//   * searchAsync:  GitHub 仓库搜索(fcc-plugin-* / fcc-extension- 前缀,
//                   客户端按前缀过滤保证精确), 双查询合并按 star 排序;
//                   详情=UI用浏览器打开仓库主页(不走API, 无限流问题)
//   * downloadAsync: 下载仓库 zip(候选序: 分支×[codeload直连, gh-proxy镜像]
//                   ×[系统浏览器代理, 绕代理](#10650 自动尝试两种情况);
//                   慢速看门狗: 非最终候选 15s 窗口均速<32KB/s 自动换源,
//                   进度(got/total)经 dlSnap() 供 UI 显示),
//                   内存解析(3rd/zip_reader.h, STORED+DEFLATE), 剥根目录,
//                   分类安装: fcc-plugin-* → plugins/*.dll(fcc_前缀校验);
//                   fcc-extension-* → extensions/<repo>/整包;
//                   无前缀(URL输入)按内容嗅探(根级dll→插件, *.lua→扩展);
//                   cancelDownload 请求取消(net层分块间+落盘逐文件检查,
//                   半装产物清理), 状态经 dlSnap() 轮询(phase/task);
//   * removeAsync: 删除已安装(扩展目录/插件dll, 占用回退见实现; 插件
//                   同步清理安装标记条目)
//   * checkUpdates: 已安装包的安装标记(扩展 extensions/<pkg>/
//                   .fcc_install.json; 插件 plugins/.fcc_market.json,
//                   键=dll文件名, #2981)的 t 与 GitHub pushed_at 比对,
//                   有新 push → 列表行尾亮[更新](插件/扩展行同款)。
//                   10 分钟限频 + 静默失败(匿名限额 core 60/h)。
// 运行中被占用的 dll 走 *.dll.new 占位换名(重启生效, 与 libmpv 一键下载
// 同机制, 启动期 applyPendingSwaps)。全部网络调用在 worker 线程,
// UI 经 *Snap() 快照读(互斥锁保护)。
// ============================================================================
#pragma once

#include <cstdint>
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
    // ---- 付费声明(搜索后并发拉取仓库根 fcc_market.json; 失败=免费显示) ----
    bool declFetched = false;    // 已尝试拉取清单
    bool paid = false;           // 收费
    std::string price;           // 价格展示串("¥12")
    int trialDays = 30;          // 声明试用期天数(保底30在 extpay 侧执行)
    std::string payUrl;          // 付费页面(作者收款页)
    std::string payId;           // 清单自定义记账id(空=name)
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
// 状态机: Working(phase=FetchingMeta 查询仓库元信息 / Downloading 下载 zip /
//         Installing 解压落盘) → Done(成功) / Failed(失败) / Cancelled(用户取消);
// UI 据 phase/task 在插件/扩展列表渲染"下载中[取消]→安装中"行,
// Downloading 时 got/total 供进度显示(风主令: "下载中"后加进度)。
enum class DlSt { Idle, Working, Done, Failed, Cancelled };
enum class DlPhase { FetchingMeta, Downloading, Installing };
struct DlSnap {
    DlSt st = DlSt::Idle;
    DlPhase phase = DlPhase::Downloading;  // Working 时的子阶段
    uint64_t task = 0;                     // 任务代次(每次启动+1; Done一次性处理去重)
    std::string repo;           // 当前任务仓库 "owner/repo"
    std::string message;        // 进度/成功/失败提示(中文键, 供 _() 翻译)
    bool pendingRestart = false;  // dll被占用 → *.dll.new 已落位, 重启生效
    uint64_t got = 0;           // Downloading 已收字节(onProgress 上报)
    uint64_t total = 0;         // 总字节(Content-Length; 0=未知/chunked)
};

// repoOrUrl: "owner/repo" 或浏览器 URL
// (https://github.com/owner/repo[/tree/branch|/blob/..] 可带 .git)。
// branchHint: 已知默认分支(搜索结果/安装标记)时传入 — 跳过元信息API查询
// (直连 api.github.com 慢网络下可省数分钟), 仅 hint 无效时才回退查询。
// 返回是否真正启动(busy 时忽略并返回 false; 单任务串行)。
bool downloadAsync(const std::string& repoOrUrl,
                   const std::string& branchHint = "");
DlSnap dlSnap();

// 请求取消当前下载任务: net 层接收分块间+各阶段检查点生效
// (流动数据即时中止; 服务器停滞时最迟一个接收超时窗口)。
void cancelDownload();

// 取消并等待 worker 退出(≤maxMs; Installing 阶段逐文件清理半装产物,
// Downloading 阶段无落盘即时返回)。退出前确认路径用(#10645)。
void cancelDownloadAndWait(uint32_t maxMs);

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
    std::string branch;  // 安装时默认分支(.fcc_install.json 记录; 可空=旧标记)
};

void checkUpdatesAsync();  // 触发一次检测(10分钟限频内/进行中则忽略)
std::vector<UpdateInfo> updatesSnap();       // 待更新包快照(UI 每帧轮询)
void clearUpdateFlag(const std::string& pkg);  // 用户已处理, 清除标记

}  // namespace market
