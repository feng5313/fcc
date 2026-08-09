#pragma once
// ============================================================================
// image_meta.h — 图片元数据读写 (JPEG APP段 / PNG tEXt chunk)
//
// 支持格式:
//   JPEG: 自定义 APP2 段 "FCCmeta\0" + JSON payload
//   PNG:  tEXt chunk keyword="fcc-meta" + JSON payload
//
// 不支持的格式返回 false / 空字符串, 调用方回退到 .fcc.json
// ============================================================================
#include <string>
#include <cstdint>
#include <vector>

namespace image_meta {

/// 检查文件格式是否支持内嵌元数据
bool supportsMetadata(const std::string& imagePath);

/// 从图片文件读取fcc元数据JSON字符串
/// 返回空字符串表示无数据或读取失败
std::string readMeta(const std::string& imagePath);

/// 从内存中的图片数据读取fcc元数据JSON字符串
/// 用于内嵌图片(如程序内置fcc.jpg)无法通过文件路径访问的场景
std::string readMetaFromMemory(const uint8_t* data, size_t size);

/// 将fcc元数据JSON字符串写入图片文件
/// 返回 true 表示成功
bool writeMeta(const std::string& imagePath, const std::string& data);

/// 将fcc元数据JSON字符串注入到内存中的图片数据
/// srcData/srcSize: 原始图片字节 (JPEG 或 PNG)
/// meta: JSON字符串
/// 返回注入元数据后的图片字节；失败返回空vector
std::vector<uint8_t> writeMetaToMemory(const uint8_t* srcData, size_t srcSize,
                                        const std::string& meta);

} // namespace image_meta
