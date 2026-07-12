#pragma once
// ============================================================================
// icc — 统一调试日志
// 仅在 --debug 模式下输出，否则零开销
// ============================================================================

#include <cstdarg>

/// 启用/禁用调试日志输出
void setDebugEnabled(bool enabled);

/// 调试打印 — 仅在 --debug 模式下输出（写日志文件 + stderr + OutputDebugString）
void dbgPrint(const char* fmt, ...);
