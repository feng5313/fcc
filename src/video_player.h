#pragma once
// ============================================================================
// icc VideoPlayer — 持久 libmpv 实例
// 整个会话唯一的 mpv 实例。切换视频 = loadfile（瞬时）。
// ============================================================================

#include <string>
#include <cstdint>
#include <atomic>

typedef struct mpv_handle mpv_handle;
typedef struct mpv_render_context mpv_render_context;

class VideoPlayer {
public:
    VideoPlayer();
    ~VideoPlayer();

    // 初始化 mpv + 渲染上下文（在 GL 线程启动时调用一次）
    bool init();
    void shutdown();

    // 加载新文件（瞬时 — 重用现有 mpv 实例）
    // startTime: 如果 >= 0，文件加载后跳转到此位置
    // startPaused: 如果为 true，加载后暂停
    bool loadFile(const std::string& path, double startTime = -1.0, bool startPaused = false);

    // 渲染当前帧到 FBO（每帧从 GL 线程调用）
    // 返回 true 表示实际渲染了新帧
    bool renderToFBO(unsigned int fbo, int w, int h);

    // 软件渲染: 渲染到CPU像素缓冲区(DX11模式用)
    // outPixels: RGBA缓冲区, 至少 w*h*4 字节
    // 返回 true 表示实际渲染了新帧
    bool renderToSW(uint8_t* outPixels, int w, int h);

    bool isReady() const { return m_mpvGl != nullptr; }
    bool hasVideo() const { return m_hasVideo; }
    bool hasAudio() const { return m_hasAudio; }
    bool fileChanged() const { return m_fileChanged; }
    bool firstFrameReady() const { return m_firstFrameReady; }

    int frameW() const { return m_frameW; }
    int frameH() const { return m_frameH; }

    void setVolume(int vol);
    int volume() const { return m_volume; }

    void seek(double seconds);
    void seekRelative(double delta);

    void setSpeed(double speed);
    double speed() const { return m_speed; }

    void togglePause();
    void setPaused(bool paused);
    bool isPaused() const { return m_paused; }

    double duration() const { return m_duration; }
    double position() const;

    void setLoop(bool loop) { m_loop = loop; }

    // 向后兼容 — open = init + loadFile
    bool open(const std::string& path) { if (!init()) return false; return loadFile(path); }
    void close() { /* 不关闭 — 保持实例存活 */ }
    bool isOpen() const { return m_mpvGl != nullptr; }
    void resize(int, int, int, int) {}

private:
    bool m_hasVideo = false;
    bool m_hasAudio = false;
    bool m_loop = true;
    bool m_fileChanged = false; // loadFile 时设置，首次渲染时清除
    bool m_fileLoaded = false;  // 收到 mpv FILE_LOADED 事件
    bool m_firstFrameReady = false; // 有效尺寸 + 至少渲染过一次
    bool m_videoReconfigured = false; // MPV_EVENT_VIDEO_RECONFIG 收到 = 真实帧可用

    int m_frameW = 0;
    int m_frameH = 0;
    double m_duration = 0;
    double m_position = 0;
    double m_speed = 1.0;
    int m_volume = 30;
    double m_pendingSeek = -1.0;  // 文件加载后跳转到此位置
    bool m_paused = false;
    bool m_pendingPause = false;  // 文件加载后应用暂停

    mpv_handle* m_mpv = nullptr;
    mpv_render_context* m_mpvGl = nullptr;
    std::atomic<bool> m_needRender{false};

    static void* s_getProcAddress(void* ctx, const char* name);
    static void s_updateCallback(void* ctx);
};
