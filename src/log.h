#pragma once
#include <cstdarg>
#include <string>

/// 启用/禁用调试日志输出，logDir指定日志写入目录
void setDebugEnabled(bool enabled, const std::string& logDir = "");

/// 查询当前调试日志是否启用（默认关闭；仅 --debug/--log/--test-all/--auto-test 开启）
bool logDebugEnabled();

/// 获取日志目录（供崩溃处理器写 callstack 文件用）
std::string getLogDir();

/// 调试打印 — 在 debug 模式下输出（写日志文件 + stderr + OutputDebugString）
void dbgPrint(const char* fmt, ...);
