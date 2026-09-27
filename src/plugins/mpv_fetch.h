// ============================================================================
// mpv_fetch.h — libmpv-2.dll 按需下载共享设施
// ----------------------------------------------------------------------------
// dll(117MB)超过 GitHub 单文件限制, 不再随仓库/安装包分发, 改为:
//   * 本地开发: scripts/fetch_libmpv.bat (curl 下载到 3rd/mpv/dll/)
//   * 安装程序: 安装向导末尾按选项下载到安装目录 plugins/
//   * 已安装用户: 设置→插件→一键下载
// 全部经同一 URL(环境变量 FCC_LIBMPV_URL 可覆盖, 便于镜像/内网测试)。
// 注意: fetch() 为同步阻塞下载, 仅允许在 worker 线程调用(见 net_http.h)。
// ============================================================================
#pragma once

#include <string>

namespace mpvfetch {

// libmpv-2.dll 下载 URL(UTF-8; 静态缓冲, 进程内恒定)
const char* downloadUrl();

// exe 旁 plugins 子目录(UTF-8, 含尾部反斜杠前的完整路径, 无尾斜杠)
std::string exePluginsDirUtf8();

// <dirUtf8>/libmpv-2.dll 是否存在且大小合理(>1MB)
bool dllPresentIn(const std::string& dirUtf8);

// 同步下载 libmpv-2.dll 到 <dirUtf8>/libmpv-2.dll。
// 临时文件 .part 下载 + 尺寸校验 + 原子替换。失败时 errUtf8 填充中文键
// (供 _() 翻译), 返回 false; 成功返回 true。
bool fetchTo(const std::string& dirUtf8, std::string* errUtf8);

}  // namespace mpvfetch
