#pragma once
// ============================================================================
// icc Plugin Host — loads SR and MPV plugin DLLs at runtime
// MPV plugin is loaded asynchronously on a background thread.
// ============================================================================
#include "sr_plugin_api.h"
#include "mpv_plugin_api.h"
#include <string>
#include <atomic>
#include <thread>

// ============================================================================
// SR Plugin function-pointer table
// ============================================================================
struct SrPluginFuncs {
    bool  (*init)(const char*, const char*, int, int, int);
    void  (*shutdown)();
    void  (*submit)(const char*, const uint8_t*, int, int, int, int, int, int, int, const char*);
    void  (*submit_multilevel)(const char*, const char*, int, int, int, int, int, const char*);
    bool  (*has_result)();
    bool  (*pop_result)(SrPluginResult*);
    void  (*free_result)(SrPluginResult*);
    bool  (*has_cached)(const char*);
    bool  (*pop_cached)(const char*, SrPluginResult*);
    void  (*clear_cache_for_image)(const char*);
    void  (*clear_all_cache)();
    size_t (*cache_size_bytes)();
    bool  (*is_busy)();
    bool  (*is_ready)();
    bool  (*has_pending)();
};

// ============================================================================
// MPV Plugin function-pointer table
// ============================================================================
struct MpvPluginFuncs {
    VideoPluginHandle* (*create)();
    void  (*destroy)(VideoPluginHandle*);
    bool  (*init)(VideoPluginHandle*, bool);
    void  (*shutdown)(VideoPluginHandle*);
    bool  (*load_file)(VideoPluginHandle*, const char*, double, bool);
    bool  (*render_to_fbo)(VideoPluginHandle*, unsigned int, int, int);
    bool  (*render_to_sw)(VideoPluginHandle*, uint8_t*, int, int);
    bool  (*is_ready)(VideoPluginHandle*);
    bool  (*has_video)(VideoPluginHandle*);
    bool  (*has_audio)(VideoPluginHandle*);
    bool  (*first_frame_ready)(VideoPluginHandle*);
    bool  (*file_changed)(VideoPluginHandle*);
    int   (*frame_w)(VideoPluginHandle*);
    int   (*frame_h)(VideoPluginHandle*);
    void  (*set_volume)(VideoPluginHandle*, int);
    int   (*volume)(VideoPluginHandle*);
    void  (*seek)(VideoPluginHandle*, double);
    void  (*seek_relative)(VideoPluginHandle*, double);
    void  (*set_speed)(VideoPluginHandle*, double);
    double (*speed)(VideoPluginHandle*);
    void  (*toggle_pause)(VideoPluginHandle*);
    void  (*set_paused)(VideoPluginHandle*, bool);
    bool  (*is_paused)(VideoPluginHandle*);
    double (*duration)(VideoPluginHandle*);
    double (*position)(VideoPluginHandle*);
    void   (*set_loop)(VideoPluginHandle*, bool);
    bool   (*loop)(VideoPluginHandle*);
    // Track list
    int    (*track_count)(VideoPluginHandle*);
    bool   (*track_info)(VideoPluginHandle*, int, char*, int, int*, char*, int, char*, int, bool*);
    void   (*set_sid)(VideoPluginHandle*, int);
    int    (*get_sid)(VideoPluginHandle*);
    void   (*set_aid)(VideoPluginHandle*, int);
    int    (*get_aid)(VideoPluginHandle*);
    // Audio channels
    int    (*audio_channels)(VideoPluginHandle*);
    void   (*set_audio_channels)(VideoPluginHandle*, const char*);
    void   (*audio_channel_mode)(VideoPluginHandle*, char*, int);
};

// ============================================================================
// Plugin Manager
// ============================================================================
class PluginHost {
public:
    // Load SR plugin synchronously (fast), start async MPV load if enabled.
    bool load(bool srEnabled, bool mpvEnabled);
    void unload();

    // SR plugin (always synchronous)
    bool srAvailable() const { return m_srLoaded; }
    const SrPluginFuncs* sr() const { return m_srLoaded ? &m_srFuncs : nullptr; }

    // MPV plugin — may still be loading async; check mpvAvailable()
    bool mpvAvailable() const { return m_mpvLoaded.load(std::memory_order_acquire); }
    bool mpvLoading() const { return m_mpvLoading.load(std::memory_order_acquire); }
    // True if async load has completed and failed (DLL missing, etc.)
    bool mpvFailed() const { return m_mpvFailed.load(std::memory_order_acquire); }
    // Block until MPV plugin finishes loading (max 10s), returns true if available
    bool waitForMPV(int timeoutMs = 10000);
    const MpvPluginFuncs* mpv() const {
        return m_mpvLoaded.load(std::memory_order_acquire) ? &m_mpvFuncs : nullptr;
    }

    static PluginHost& instance();

private:
    PluginHost() = default;
    ~PluginHost();

    bool loadSR();
    bool loadMPV();   // runs on background thread
    bool loadMPVAsync();

#ifdef _WIN32
    void* m_srDll = nullptr;   // HMODULE
    void* m_mpvDll = nullptr;
#endif

    bool m_srLoaded = false;
    std::atomic<bool> m_mpvLoaded{false};
    std::atomic<bool> m_mpvLoading{false};
    std::atomic<bool> m_mpvFailed{false};  // set when async load finished but failed
    std::thread m_mpvThread;

    SrPluginFuncs m_srFuncs{};
    MpvPluginFuncs m_mpvFuncs{};

    std::string m_lastError;
};

// Global accessor
inline PluginHost& plugins() { return PluginHost::instance(); }
