#pragma once
// ============================================================================
// icc — 图像解码管线
// 线程安全解码：后台线程解码为 RGBA 像素，主线程上传至 GL 纹理。
// 支持：stb_image, OpenCV, SVG (nanosvg), ICO (Win32), 罕见格式通过 ffmpeg
// ============================================================================

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

/// 解码后的像素数据（通过 shared_ptr 实现线程安全的驱逐）
struct PixelData {
    std::shared_ptr<std::vector<uint8_t>> pixels;
    int w = 0, h = 0;               // 实际像素尺寸（可能因 GPU 限制被降采样）
    int origW = 0, origH = 0;        // 原始图像尺寸（降采样前）
    bool downsampled = false;        // 是否被降采样
};

/// 检查文件扩展名是否为动画 GIF
bool isAnimatedGif(const std::string& path);

/// 通过 nanosvg 解码 SVG
PixelData decodeSVG(const std::string& path);

/// 通过 Win32 解码 ICO（仅 Windows）
#ifdef _WIN32
PixelData decodeICO(const std::string& path);

/// 通过 ffmpeg.exe 管道解码（用于 PCX, WebP, TIFF 及其他罕见格式）
PixelData decodeViaFfmpeg(const std::string& path);
#endif

/// 解码文件为 RGBA 像素（线程安全，无 GL 调用）
PixelData decodeFile(const std::string& path);

/// 带可选最大尺寸限制的解码（对大图进行降采样）
PixelData decodeFileDownsampled(const std::string& path, int maxDim);
