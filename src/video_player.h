#pragma once
// ============================================================================
// icc VideoPlayer — thin wrapper around icc_mpv_plugin.dll
// All real work is done by the plugin DLL loaded at runtime via PluginHost.
// ============================================================================

#include <string>
#include <cstdint>
#include <vector>
#include <cstring>

// Opaque plugin handle (defined in mpv_plugin_api.h)
struct VideoPluginHandle;

class VideoPlayer {
public:
    VideoPlayer() = default;
    ~VideoPlayer();

    bool init();
    void shutdown();

    bool loadFile(const std::string& path, double startTime = -1.0, bool startPaused = false);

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
    int volume() const { return m_volume; }

    void seek(double seconds);
    void seekRelative(double delta);

    void setSpeed(double speed);
    double speed() const;

    void togglePause();
    void setPaused(bool paused);
    bool isPaused() const;

    double duration() const;
    double position() const;

    void setLoop(bool loop);
    bool loop() const { return m_loop; }

    void frameStep(bool forward);

    // Track list
    struct TrackInfo {
        char type[8]{};
        int id = 0;
        char title[64]{};
        char lang[16]{};
        bool selected = false;
    };
    std::vector<TrackInfo> getTracks() const;
    void setSid(int id);
    int getSid() const;
    void setAid(int id);
    int getAid() const;

    // Audio channels
    int getAudioChannels() const;
    void setAudioChannels(const char* mode);
    std::string getAudioChannelMode() const;

    // ---- Music cover browsing ----
    int musicCoverBuild(const std::string& musicPath);
    int musicCoverNavigate(int direction);
    bool musicCoverGetPixels(const uint8_t** outPx, int* outW, int* outH);
    int musicCoverIndex() const;
    int musicCoverCount() const;
    std::string musicCoverLabel() const;
    void musicCoverReset();
    bool musicCoverAvailable() const;

    bool open(const std::string& path) { if (!init()) return false; return loadFile(path); }
    void close() {}
    bool isOpen() const { return m_handle != nullptr; }
    void resize(int, int, int, int) {}

private:
    VideoPluginHandle* m_handle = nullptr;
    bool m_loop = true;
    int m_volume = 30;
};
