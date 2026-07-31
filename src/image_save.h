#pragma once
// ============================================================================
// fcc — 图片另存为（格式转换）
// Ctrl+S 弹出 Win32 Save As 对话框，选择目标格式，
// 解码原图→ stb_image_write 编码（PNG/JPEG/BMP/TGA）→ 替换后缀保存。
// WebP/GIF/TIFF/PCX 仅支持解码，不支持另存为这些格式。
// 命令行 --convert 模式无 UI 直接转换。
// ============================================================================
#include <string>

/// 弹出"另存为"对话框，选择目标图片格式并保存（GUI 模式）。
/// 返回 true 表示保存成功。
bool showSaveAsDialog();

/// 命令行格式转换（无 UI）。
/// srcPath: 源图片路径
/// dstPath: 目标图片路径（扩展名决定格式）
/// jpegQuality: JPEG 质量（1-100，0=用 ini 默认值）
/// 返回 true 表示成功，错误信息已输出到 stdout。
bool convertImage(const std::string& srcPath, const std::string& dstPath, int jpegQuality);

/// CLI 输出函数（-mwindows 下绕过 printf 直接 WriteFile 到控制台）
void cliPrint(const char* fmt, ...);

/// 设置 CLI 输出句柄（由 main 在 AttachConsole 后调用）
void setCliOutput(void* handle);

/// 写原始字节到控制台（供插件API使用，与cliPrint共用同一fd）
int consoleWrite(const char* data, int len);
