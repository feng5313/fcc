#pragma once
// ============================================================================
// webm_player.h — WebM(AV1) 动画播放器
//
// 基于 webmc::decodeWebMFrames (mkvparser + libaom) 预解码所有帧到内存，
// 按逐帧时长推进播放。接口与 GifPlayer/WebpPlayer 一致。
//
// 线程安全：
//   - load/unload 必须在主线程
//   - update() 在主线程每帧调用，返回是否需要重新上传纹理
// ============================================================================
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

class WebmPlayer {
public:
    WebmPlayer();
    ~WebmPlayer();

    /// 异步加载 WebM(AV1)（启动后台线程预解码所有帧）
    bool loadAsync(const std::string& path);

    /// 同步加载（阻塞）
    bool load(const std::string& path);

    /// 内部加载实现
    bool loadImpl(const std::string& path);

    void unload();

    /// 非阻塞取消在飞加载（同 GifPlayer::abortLoad）
    void abortLoad();

    /// 是否正在加载中
    bool isLoading() const;

    /// 快速检查文件是否为可解码的 AV1 WebM（只读文件头+探测）
    static bool isAv1WebMFile(const std::string& path);

    /// AV1 WebM 且无音频轨 → 走内置看图播放器(保留布料/粒子等图片特性)。
    /// 有音轨的AV1 webm返回false → 交由MPV完整音视频播放(智能路由方案B)
    static bool isAv1WebMNoAudio(const std::string& path);

    /// 每帧调用：根据时间推进动画，返回是否有新帧
    bool update(double dtSeconds);

    const uint8_t* getFrameRGBA() const;
    int getWidth() const;
    int getHeight() const;
    bool isAnimated() const;   // frameCount > 1
    bool isLoaded() const;
    void reset();

    // ------------------------------------------------------------------
    // 播放控制(看图模式视频面板接管)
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
