#pragma once
// ============================================================================
// icc VideoPlayer — thin wrapper that delegates to icc_mpv_plugin.dll
// The actual mpv implementation lives in the plugin DLL.
// If the plugin is not loaded, all methods return false/0 gracefully.
// ============================================================================

#include <string>
#include <cstdint>
#include <atomic>

// Forward declaration from plugin API
struct VideoPluginHandle;

class VideoPlayer {
public:
    VideoPlayer();
    ~VideoPlayer();

    // Initialize: loads MPV plugin (if not already loaded) and creates player
    bool init();
    void shutdown();

    // Load new file (instant — reuses existing mpv instance)
    bool loadFile(const std::string& path, double startTime = -1.0, bool startPaused = false);

    // Render current frame to FBO (GL mode) or software buffer (DX11 mode)
    bool renderToFBO(unsigned int fbo, int w, int h);
    bool renderToSW(uint8_t* outPixels, int w, int h);

    bool isReady() const;
    bool hasVideo() const;
    bool hasAudio() const;
    bool fileChanged() const;
    bool firstFrameReady() const;

    int frameW() const;
    int frameH() const;

    void setVolume(int vol);
    int volume() const;

    void seek(double seconds);
    void seekRelative(double delta);

    void setSpeed(double speed);
    double speed() const;

    void togglePause();
    void setPaused(bool paused);
    bool isPaused() const;

    double duration() const;
    double position() const;

    void setLoop(bool loop) { m_loop = loop; }

    // Backward compat
    bool open(const std::string& path) { if (!init()) return false; return loadFile(path); }
    void close() {}
    bool isOpen() const;
    void resize(int, int, int, int) {}

private:
    VideoPluginHandle* m_handle = nullptr;
    bool m_loop = true;
};
