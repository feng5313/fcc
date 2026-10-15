// ============================================================================
// mpv_fetch.h — libmpv-2.dll 按需下载共享设施
// ----------------------------------------------------------------------------
// dll(117MB)超过 GitHub 单文件限制, 不再随仓库/安装包分发, 改为:
//   * 本地开发: scripts/fetch_libmpv.bat (curl 下载到 3rd/mpv/libmpv-2.dll)
//   * 安装程序: 安装向导末尾按选项下载到安装目录 plugins/
//   * 已安装用户: 设置→扩展→一键下载
// 全部经同一 URL 候选链(环境变量 FCC_LIBMPV_URL 可覆盖, 便于镜像/内网测试)。
//
// 运行中重下载的占位换名机制: dll 正被本进程插件加载时无法替换,
// 下载产物暂存为 *.dll.new 并返回 PendingRestart; 下次启动在插件
// 加载前 applyPendingSwaps() 完成换名(见 main_dx11.cpp plugins().load 之前)。
//
// 注意: fetchTo/applyPendingSwap 为同步阻塞, 仅允许在 worker 线程/
// 启动主线程调用(见 net_http.h)。
// ============================================================================
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>

namespace mpvfetch {

enum class FetchResult {
    Ok,               // 下载并落位成功
    PendingRestart,   // 已下载到 *.new, dll 被占用 — 重启后由 applyPendingSwaps 生效
    Fail,             // 失败(errUtf8 填充中文键, 供 _() 翻译)
};

// libmpv-2.dll 下载 URL(UTF-8; 静态缓冲, 进程内恒定)
const char* downloadUrl();

// exe 旁 plugins 子目录(UTF-8, 无尾斜杠)
std::string exePluginsDirUtf8();

// <dirUtf8>/libmpv-2.dll 是否存在且大小合理(>1MB)
bool dllPresentIn(const std::string& dirUtf8);

// 同步下载 libmpv-2.dll 到 <dirUtf8>/libmpv-2.dll(或运行中被占用时到
// libmpv-2.dll.new)。多源回退(镜像→直连→镜像2), 每源 3 分钟接收超时。
// onProgress(可选): 每接收一块调用 (已收字节, 总字节; 总量未知=0)。
// cancel(可选,#10359): 置位即中止下载(当前源与后续源都不再尝试, 返回 Fail;
// "取消"与"网络失败"调用方以 cancel 标志定性)。
FetchResult fetchTo(
    const std::string& dirUtf8, std::string* errUtf8,
    const std::function<void(uint64_t, uint64_t)>& onProgress = {},
    const std::atomic<bool>* cancel = nullptr);

// 启动期(插件加载前)调用: 遍历目录内全部 *.dll.new 占位文件换名为正式 dll
// (libmpv 一键下载与插件市场下载共用机制 — 运行中被占用的 dll 先落 .new,
// 重启后本函数在插件加载前完成换名, 此刻必成功)。
// 返回换名文件数(0=无占位)。失败项静默保留(残留 .new 等下次启动再试)。
int applyPendingSwaps(const std::string& dirUtf8);

// 启动期调用: 清理 *.dll.deleted 占位(设置「扩展」页删除被加载插件时的
// 改名产物; 加载中的 dll 不可删但可改名, 重启后插件不再加载, 此处删文件)。
// 返回清理文件数。
int cleanDeletedPlugins(const std::string& dirUtf8);

// 启动期调用: 清理 <exe>/extensions/*.deleted 占位目录(扩展删除时部分
// 文件被占用 res.fpk 等的改名兜底; 重启后无实例占用, 此处整目录删除)。
// 返回清理目录数。
int cleanDeletedExtensions();

}  // namespace mpvfetch
