#pragma once
// ============================================================================
// text_encoding.h — 文本文件编码自动检测与转换 (共享模块)
// fcc.exe 与 fcc_mpv_plugin.dll 均编译此文件（静态共享，无跨DLL符号问题）
//
// 检测顺序（#1603）:
//   1. UTF-8 BOM (EF BB BF)     → 去BOM返回
//   2. UTF-16 LE/BE BOM         → 转UTF-8
//   3. 严格 UTF-8 验证           → 原样返回
//   4. 系统ANSI代码页 (GetACP)   → DBCS(CJK)结构校验后转换（i18n: 936/950/932/949…）
//   5. 全部失败                  → U+FFFD 清洗（保证下游 ImGui 不乱码）
// ============================================================================
#include <string>

// 自动检测编码并转换为 UTF-8。neverFallback=false 时最后一步做 U+FFFD 清洗。
std::string textDetectToUTF8(const std::string& raw, bool sanitizeOnFail = true);

// 严格验证字节序列是否为合法 UTF-8（拒绝 overlong/代理区/>U+10FFFF）
bool textIsValidUTF8(const std::string& s);

// 将非法 UTF-8 字节替换为 U+FFFD（尽力保留合法部分）
std::string textSanitizeUTF8(const std::string& s);

// 系统 ANSI 代码页（Windows: GetACP() 缓存；其他平台假定 UTF-8 返回 0）
int textSystemACP();

// 仅尝试系统 ANSI 代码页转换（UTF-8/UTF-16 不在此处理）。
// 字节序列通过 DBCS 结构校验且 MultiByteToWideChar 严格转换成功时返回非空；
// 失败返回空（调用方可继续尝试其他编码，如 Latin-1）。
std::string textTryACP(const std::string& raw);

// UTF-8 ↔ UTF-16 (Win32)。非 Windows 平台空实现
std::wstring textUtf8ToWide(const char* utf8, int len = -1);
std::string textWideToUtf8(const wchar_t* ws, size_t len);

// 读文本文件（Windows 用宽字符路径支持中文路径），内容自动转 UTF-8。
// 成功返回 true 并填充 content。
bool textReadFileAuto(const std::string& path, std::string& content);
