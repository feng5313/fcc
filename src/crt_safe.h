#pragma once
// ============================================================================
// crt_safe.h — MSVC C4996 弃用警告统一收口（#3086 / docs/refine1.md G-5）
//
// MSVC /W3 对 getenv/fopen/_wfopen 报 C4996（CRT 弃用策略），全项目存量
// 300+ 调用点。三者无真实安全增益点：调用方全部按返回值/NULL 判错（错误码
// 语义从未被消费），且项目仅构建 MSVC（build.bat 强制 MSVC 工具链；CI 无
// MinGW 矩阵；既有 fopen_s 先例亦无平台守卫）。逐处改 _s 变体收益为零、
// 结构化改动风险为正，故单点封装：
//   - 本文件是 4996 的唯一 pragma 豁免点，审计点唯一；
//   - fcc::envGet / fcc::fileOpen / fcc::wfopen 与原函数零行为差异；
//   - 未来若需真安全化（错误码/线程快照缓存），只改此处。
// 有界性真风险函数（strncpy/strcpy/sscanf 等）不在此收口，逐处修复。
// ============================================================================
#include <cstdio>
#include <cstdlib>

namespace fcc {

#pragma warning(push)
#pragma warning(disable : 4996)
// 读环境变量；不存在返回 nullptr（与 getenv 一致）
inline const char* envGet(const char* name) noexcept { return std::getenv(name); }

// 宽字符名读环境变量；不存在返回 nullptr（与 _wgetenv 一致）
inline const wchar_t* wenvGet(const wchar_t* name) noexcept { return _wgetenv(name); }

// 打开文件；失败返回 nullptr（与 fopen 一致）
inline FILE* fileOpen(const char* path, const char* mode) noexcept {
    return std::fopen(path, mode);
}

// 宽字符路径版；失败返回 nullptr（与 _wfopen 一致）
inline FILE* wfopen(const wchar_t* path, const wchar_t* mode) noexcept {
    return _wfopen(path, mode);
}
#pragma warning(pop)

} // namespace fcc
