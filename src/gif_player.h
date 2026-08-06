#pragma once
// ============================================================================
// gif_player.h — 基于 AnimatedGIF (bitbank2) 的 GIF 动画播放器
//
// 功能：
//   - 从文件加载 GIF 到内存
//   - 逐帧解码为 RGBA 像素（含 disposal 处理）
//   - 按帧延迟自动推进
//   - 提供 RGBA 帧数据供主线程上传 GPU 纹理
//
// 线程安全：
//   - load/unload 必须在主线程
//   - update() 在主线程每帧调用，返回是否需要重新上传纹理
// ============================================================================
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

class GifPlayer {
public:
    GifPlayer();
    ~GifPlayer();

    /// 从文件加载 GIF（主线程调用）
    /// 成功后可通过 getFrameRGBA() 获取第一帧
    bool load(const std::string& path);

    /// 释放资源（主线程调用）
    void unload();

    /// 每帧调用：根据时间推进动画
    /// dtSeconds: 距上次调用的秒数
    /// 返回 true 表示帧已变化，需要重新上传纹理
    bool update(double dtSeconds);

    /// 获取当前帧 RGBA 像素（与画布同尺寸）
    /// 返回 nullptr 表示未加载
    const uint8_t* getFrameRGBA() const;

    int getWidth() const;
    int getHeight() const;

    /// 是否已加载且为动画 GIF（>1 帧）
    bool isAnimated() const;

    /// 是否已加载（含单帧 GIF）
    bool isLoaded() const;

    /// 重置到第一帧
    void reset();

    // Impl 需要被 cpp 中的 free function (draw callback) 访问
    struct Impl;
private:
    std::unique_ptr<Impl> m_impl;
};
