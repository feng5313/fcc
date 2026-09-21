#pragma once
#include <filesystem>
#include <string>

// 本进程 exe 目录 (UTF-8, 正斜杠, 无尾斜杠)
std::string fccExeDir();

// 运行期 .cache 根目录 (UTF-8, 正斜杠)。
// 安装 GUI: 已安装 %LOCALAPPDATA%\fcc\.cache(若已预热) → exe/.cache
std::string fccCacheDir();

void fccEnsureCacheDir();

// 创建目录(已存在则无操作)并确保隐藏属性。.fcc_cache 等应用内部目录用:
// Windows 补 FILE_ATTRIBUTE_HIDDEN(老目录幂等修复); POSIX "." 前缀天然隐藏。
void fccEnsureHiddenDir(const std::filesystem::path& dir);
