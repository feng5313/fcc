#pragma once
// ============================================================================
// fcc — 图片另存为（格式转换）
// Ctrl+S 弹出 Win32 Save As 对话框，选择目标格式，
// 解码原图→ 编码（PNG/JPEG/BMP/TGA/WebP/AVIF/WebM/GIF/FCP/光标格式）→ 替换后缀保存。
// 命令行 --convert / convert 子命令无 UI 直接转换（支持动画源→动画目标）。
// ============================================================================
#include <functional>
#include <string>
#include <vector>
#include <cstdint>

/// GIF89a 编码出口: RGBA 帧序列(或单帧) + 逐帧延时(ms, <=0 → 100ms) → GIF 字节。
/// 空返回 = 编码失败。编辑模式"另存为 GIF"共用此编码器(单一实现, 无重复)。
std::vector<uint8_t> encodeGifBytes(const std::vector<std::vector<uint8_t>>& frames,
                                    const std::vector<int>& delaysMs, int w, int h);

/// 弹出"另存为"对话框，选择目标图片格式并保存（GUI 模式）。
/// 返回 true 表示保存成功。
bool showSaveAsDialog();

/// 帧变换回调（CLI resize/rotate 用）:
/// 输入帧 RGBA+尺寸 → 输出变换后像素与新尺寸（输出像素必须 w*h*4 RGBA）
/// 返回 false = 变换失败
using FrameTransformFn = std::function<bool(const uint8_t* rgba, int w, int h,
                                            std::vector<uint8_t>& out, int& outW, int& outH)>;

/// 命令行格式转换（无 UI）。
/// srcPath: 源图片路径（静态/动画均支持）
/// dstPath: 目标图片路径（扩展名决定格式）
/// jpegQuality: JPEG 质量（1-100，0=用 ini 默认值）
/// frameTransform: 可选逐帧变换（resize/rotate），空=纯转换
/// 返回 true 表示成功，错误信息已输出到 stdout。
bool convertImageEx(const std::string& srcPath, const std::string& dstPath,
                    int jpegQuality, const FrameTransformFn& frameTransform);

/// convertImage 兼容包装（无帧变换）
bool convertImage(const std::string& srcPath, const std::string& dstPath, int jpegQuality);

/// CLI 输出函数（-mwindows 下绕过 printf 直接 WriteFile 到控制台）
void cliPrint(const char* fmt, ...);

// stdout 是否真实控制台(非管道/重定向) — 管道消费者按 ACP 解码,
// UTF-8 中文会乱码, 调用方(如 --installer)据此切换英文文案。
bool cliIsRealConsole();

/// 设置 CLI 输出句柄（由 main 在 AttachConsole 后调用）
void setCliOutput(void* handle);

/// 写原始字节到控制台（供插件API使用，与cliPrint共用同一fd）
int consoleWrite(const char* data, int len);

