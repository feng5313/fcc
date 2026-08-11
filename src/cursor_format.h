#pragma once
// ============================================================================
// cursor_format.h — CUR / ANI / XCursor(X11) 格式读写
//
// 参照 win2xcur (Python) 的解析逻辑，纯 C++ 实现，不依赖外部库。
// 支持：
//   .cur  — Windows 光标文件 (ICO 子集，含 hotspot)
//   .ani  — Windows 动画光标文件 (RIFF/ACON)
//   .xcur — X11 光标文件 (Xcursor 格式)
//
// 解码后统一输出 RGBA 像素 + hotspot + 帧延迟。
// 编码支持从 RGBA 像素生成 .cur / .ani / .xcur。
// ============================================================================

#include <cstdint>
#include <string>
#include <vector>

namespace cursor {

// ---------------------------------------------------------------------------
// 数据结构
// ---------------------------------------------------------------------------

/// 单帧图像：RGBA 像素 + 热点
struct CursorImage {
    std::vector<uint8_t> rgba;   // RGBA 像素数据，行优先
    int width = 0;
    int height = 0;
    int hotX = 0;                // 热点 X
    int hotY = 0;                // 热点 Y
    int nominal = 0;             // XCursor 名义尺寸（如 32 表示 32x32 光标）

    CursorImage clone() const { return *this; }
};

/// 动画帧：一个或多个尺寸的图像 + 帧延迟
struct CursorFrame {
    std::vector<CursorImage> images;  // 多尺寸（通常只有一个）
    double delay = 0.0;               // 秒

    CursorFrame clone() const {
        CursorFrame f;
        f.images.reserve(images.size());
        for (auto& img : images) f.images.push_back(img.clone());
        f.delay = delay;
        return f;
    }
};

// ---------------------------------------------------------------------------
// 格式检测
// ---------------------------------------------------------------------------

/// 判断字节流是否为 .cur 文件
bool isCUR(const uint8_t* data, size_t size);

/// 判断字节流是否为 .ani 文件 (RIFF...ACON)
bool isANI(const uint8_t* data, size_t size);

/// 判断字节流是否为 .xcur 文件 (Xcur magic)
bool isXCursor(const uint8_t* data, size_t size);

/// 根据扩展名判断是否为光标格式
bool isCursorExt(const std::string& ext);

// ---------------------------------------------------------------------------
// 解码
// ---------------------------------------------------------------------------

/// 解码 .cur → 单帧（可能含多个分辨率图像）
/// 返回 false 表示失败
bool decodeCUR(const uint8_t* data, size_t size, std::vector<CursorFrame>& outFrames);

/// 解码 .ani → 多帧动画
bool decodeANI(const uint8_t* data, size_t size, std::vector<CursorFrame>& outFrames);

/// 解码 .xcur → 多帧（可能含多个尺寸 + 动画帧）
bool decodeXCursor(const uint8_t* data, size_t size, std::vector<CursorFrame>& outFrames);

// ---------------------------------------------------------------------------
// 编码
// ---------------------------------------------------------------------------

/// RGBA → .cur 字节（单帧，多分辨率）
/// frame: 只使用 images[0]（单分辨率）
/// 返回编码后的字节
std::vector<uint8_t> encodeCUR(const CursorFrame& frame);

/// 多分辨率 → .ico 字节（ICO格式, type=1, PNG-based）
/// frame.images 中的每个图像作为一个分辨率子帧
/// 合规尺寸: 16, 24, 32, 48, 64, 128, 256 (其它尺寸将被忽略)
std::vector<uint8_t> encodeICO(const CursorFrame& frame);

/// 多帧 → .ani 字节
/// frames: 动画帧列表（每帧 images[0] 被使用）
std::vector<uint8_t> encodeANI(const std::vector<CursorFrame>& frames);

/// RGBA → .xcur 字节（多帧多尺寸）
std::vector<uint8_t> encodeXCursor(const std::vector<CursorFrame>& frames);

// ---------------------------------------------------------------------------
// 辅助
// ---------------------------------------------------------------------------

/// 预乘 alpha（XCursor 格式存储预乘像素）
void premultiplyAlpha(uint8_t* rgba, size_t count);

/// 反预乘 alpha
void unpremultiplyAlpha(uint8_t* rgba, size_t count);

} // namespace cursor
