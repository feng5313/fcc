#pragma once
// ============================================================================
// image_transform.h — 像素级几何变换（CLI resize/rotate 共用）
// 输入输出均为 RGBA8888 行优先紧凑缓冲。
// ============================================================================
#include <cstdint>
#include <string>
#include <vector>

/// 缩放 RGBA 图像
///   缩小(比例<1): box-filter 区域平均（保真防摩尔纹，与解码降采样一致）
///   放大(比例≥1): 双线性插值（预乘alpha加权，透明边缘不发黑）
/// 输入 w/h 必须有效(>0)；targetW/targetH 至少为 1
/// 失败(内存不足/非法参数)返回空 vector
std::vector<uint8_t> resizeRGBA(const uint8_t* rgba, int w, int h,
                                int targetW, int targetH);

/// 90°整数倍无损旋转（像素重排，零重采样）
/// quarterTurns: 1=顺时针90°, 2=180°, 3=逆时针90°(=顺时针270°)
/// 90°/270° 时输出宽高互换。失败返回空 vector
std::vector<uint8_t> rotateRGBAQuarters(const uint8_t* rgba, int w, int h,
                                        int quarterTurns);

/// 任意角度旋转（顺时针，度数制）：双线性插值 + 画布扩大容纳整个图像，
/// 空白区域填充 bgColor (#RRGGBB, alpha=255)
/// outW/outH 输出画布尺寸。失败返回空 vector
std::vector<uint8_t> rotateRGBAAny(const uint8_t* rgba, int w, int h,
                                   double degrees, const uint8_t bgColor[3],
                                   int& outW, int& outH);
