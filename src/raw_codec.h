#pragma once
// ============================================================================
// raw_codec.h — RAW 数码底片解码封装 (LibRaw, LGPL-2.1, 静态链接, 未修改源码)
//
// 支持 CRW/CR2/CR3, NEF/NRW, ARW/SRF/SR2, DNG, RAF, ORF, RW2, PEF, X3F 等
// 主流相机 RAW 格式(相机型号支持面 = LibRaw 内建列表)。
// 输出查看器取向: 相机白平衡 + sRGB + 8bit + EXIF 自动旋转。
// ============================================================================
#include "image_decoder.h"

#include <cstdint>
#include <string>

/// 扩展名(带点, 如 ".cr3"; 需已转小写)是否为 RAW 底片格式
bool isRawExt(const std::string& extWithDot);

/// 解码 RAW 文件 → RGBA (线程安全, 每次调用独立 LibRaw 实例)
/// maxDim>0 且原片足够大时启用 LibRaw half_size(去马赛克前 2x2 合并),
/// 供缩略图/首屏加速; origW/origH 恒为真实原片尺寸
PixelData decodeRawFile(const std::string& path, int maxDim = 0);

/// 从内存字节解码 RAW(按内容识别; 供 decodeMemory 兜底)
/// data 须在返回前保持有效
PixelData decodeRawFromMemory(const uint8_t* data, size_t size, int maxDim = 0);
