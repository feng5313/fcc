#pragma once
// ============================================================================
// str_convert.h — 宽窄字符/路径编码转换（全局单一定义）
//
// 全局唯一实现，任何调用点改动一处即全局生效。
//
// 共享模式：主体与各插件 DLL 均静态编译此文件，无跨 DLL 符号问题。
//
// 语义要点：
//   - Windows: fs::path 内部是 wchar_t，MSVC 下 .string() 返回系统代码页(ACP)
//     编码而非 UTF-8，必须经 WideCharToMultiByte(CP_UTF8) 中转。
//   - 非 Windows: fs::path 原生 char(UTF-8)，直接 .string()。
// ============================================================================
#include <string>
#include <filesystem>

namespace fcc {

// ── 纯字符串转换 ──────────────────────────────────────────────────────────
// UTF-16(wstring) → UTF-8(string)。空串返回空。
std::string wideToUtf8(const std::wstring& ws);

// UTF-8(string) → UTF-16(wstring)。空串返回空。
std::wstring utf8ToWide(const std::string& s);

// C 指针重载（null/空指针防护语义）：
// 传入 nullptr 或空串返回空容器，绝不解引用。
std::string wideToUtf8(const wchar_t* ws);
std::wstring utf8ToWide(const char* utf8);

// ── 路径转换（fs::path ↔ UTF-8）───────────────────────────────────────────
// fs::path 全路径 → UTF-8 string。Windows 走 wchar 中转（.string() 是 ACP！）。
std::string pathToUtf8(const std::filesystem::path& p);

// fs::path 文件名部分 → UTF-8 string（渲染角标/日志常用，仅取 filename）。
std::string pathFilenameToUtf8(const std::filesystem::path& p);

// UTF-8 string → fs::path。Windows 走 wchar 中转；空串返回空 path。
std::filesystem::path utf8ToPath(const std::string& utf8);

}  // namespace fcc
