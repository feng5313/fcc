#pragma once
#include <string>

// 本进程 exe 目录 (UTF-8, 正斜杠, 无尾斜杠)
std::string fccExeDir();

// 运行期 .cache 根目录 (UTF-8, 正斜杠)。
// 安装 GUI: 已安装 %LOCALAPPDATA%\fcc\.cache(若已预热) → exe/.cache
std::string fccCacheDir();

void fccEnsureCacheDir();
