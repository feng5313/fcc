#pragma once
// ============================================================================
// webp_player.h — Animated WebP 播放器
//
// 基于 libwebp 的 demux + decode API，逐帧解码 Animated WebP。
// 接口与 GifPlayer 一致，便于在 image_ops.cpp 中统一使用。
//
// 线程安全：
//   - load/unload 必须在主线程
//   - update() 在主线程每帧调用，返回是否需要重新上传纹理
// ============================================================================
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

class WebpPlayer {
public:
    WebpPlayer();
    ~WebpPlayer();

    bool loadAsync(const std::string& path);
    bool load(const std::string& path);
    bool loadImpl(const std::string& path);
    void unload();
    /// #1550 非阻塞取消在飞加载（同 GifPlayer::abortLoad）
    void abortLoad();

    /// 快速检查文件是否为 Animated WebP（只读文件头，不完整解码）
    static bool isAnimatedFile(const std::string& path);

    bool isLoading() const;

    bool update(double dtSeconds);
    const uint8_t* getFrameRGBA() const;
    int getWidth() const;
    int getHeight() const;
    bool isAnimated() const;
    bool isLoaded() const;
    void reset();

    // ------------------------------------------------------------------
    // #7422: 播放控制(看图模式视频面板接管)
    // ------------------------------------------------------------------
    void setPaused(bool p);
    bool isPaused() const;
    void setSpeed(double s);          // 0.25~4.0
    double getSpeed() const;
    void setLoop(bool on);
    bool isLooped() const;
    double duration() const;          // 总时长(秒)
    double position() const;          // 当前位置(秒)
    void seek(double tSeconds);
    void stepFrame(int dir);
    int currentFrame() const;         // 当前帧序(0基)
    int totalFrames() const;

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};
