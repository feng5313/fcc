#pragma once
// ============================================================================
// icc — 统一调试日志
// 替代 main.cpp 和 video_player.cpp 中的重复 dbgPrint() 实现
// ============================================================================

#include <cstdarg>

/// 调试打印 — 写入 stderr + Windows OutputDebugString + 临时日志文件
void dbgPrint(const char* fmt, ...);
