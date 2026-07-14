#pragma once
#include <cstdarg>
#include <string>

/// 启用/禁用调试日志输出，logDir指定日志写入目录
void setDebugEnabled(bool enabled, const std::string& logDir = "");

/// 调试打印 — 仅在 --debug 模式下输出（写日志文件 + stderr + OutputDebugString）
void dbgPrint(const char* fmt, ...);
