#pragma once
// ============================================================================
// cursor_player.h — Animated Cursor (.ani) 播放器
//
// 接口与 GifPlayer / WebpPlayer 一致，便于在 image_ops.cpp 中统一使用。
//
// 线程安全：
//   - load/unload 必须在主线程
//   - update() 在主线程每帧调用，返回是否需要重新上传纹理
// ============================================================================
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

class CursorPlayer {
public:
    CursorPlayer();
    ~CursorPlayer();

    bool loadAsync(const std::string& path);
    bool load(const std::string& path);
    bool loadImpl(const std::string& path);
    void unload();
    /// #1550 非阻塞取消在飞加载（同 GifPlayer::abortLoad）
    void abortLoad();

    /// 快速检查文件是否为动画光标（只读文件头，不完整解码）
    static bool isAnimatedFile(const std::string& path);

    bool isLoading() const;

    bool update(double dtSeconds);
    const uint8_t* getFrameRGBA() const;
    int getWidth() const;
    int getHeight() const;
    bool isAnimated() const;
    bool isLoaded() const;
    void reset();

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};
