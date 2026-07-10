#pragma once
// ============================================================================
// icc VideoPlayer — Original mpv implementation (compiled into icc_mpv_plugin.dll)
// This is the actual mpv player, separated from the main app's thin wrapper.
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

    bool init();
    void shutdown();

    bool loadFile(const std::string& path, double startTime = -1.0, bool startPaused = false);
    bool renderToFBO(unsigned int fbo, int w, int h);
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

    bool open(const std::string& path) { if (!init()) return false; return loadFile(path); }
    void close() { }
    bool isOpen() const { return m_mpvGl != nullptr; }
    void resize(int, int, int, int) {}

private:
    bool m_hasVideo = false;
    bool m_hasAudio = false;
    bool m_loop = true;
    bool m_fileChanged = false;
    bool m_fileLoaded = false;
    bool m_firstFrameReady = false;
    bool m_videoReconfigured = false;

    int m_frameW = 0;
    int m_frameH = 0;
    double m_duration = 0;
    double m_position = 0;
    double m_speed = 1.0;
    int m_volume = 30;
    double m_pendingSeek = -1.0;
    bool m_paused = false;
    bool m_pendingPause = false;

    mpv_handle* m_mpv = nullptr;
    mpv_render_context* m_mpvGl = nullptr;
    std::atomic<bool> m_needRender{false};

    static void* s_getProcAddress(void* ctx, const char* name);
    static void s_updateCallback(void* ctx);
};
