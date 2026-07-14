// ============================================================================
// icc Plugin Manager — loads standard third-party plugins
//
// Features:
// 1. Scans plugin directory for *.dll files
// 2. Each DLL exports icc_plugin_get_api()
// 3. Plugin receives IccHostApi callbacks for full control
// 4. Supports Python bridge plugins
// ============================================================================
#pragma once
#include "icc_plugin_api.h"
#include "mpv_plugin_api.h"   // backward compat
#include "sr_plugin_api.h"    // backward compat
#include <string>
#include <vector>
#include <memory>
#include <atomic>
#include <thread>
#include <functional>
#include <unordered_map>
#include <mutex>

// ============================================================================
// Loaded plugin info
// ============================================================================
struct LoadedPlugin {
    std::string dllPath;
    std::string name;
    std::string description;
    IccPluginCategory category;
    const IccPluginApi* api = nullptr;
    void* dllHandle = nullptr;
    bool initialized = false;
};

// ============================================================================
// Host API builder — creates the callback table that plugins receive
// ============================================================================
class PluginHost {
public:
    static PluginHost& instance();

    // Load all plugins from plugin directory (beside exe)
    // Also loads legacy mpv/sr plugins for backward compatibility
    bool load(bool srEnabled, bool mpvEnabled);
    void unload();

    // ---- Standard plugin access ----
    const std::vector<LoadedPlugin>& plugins() const { return m_plugins; }

    // Find plugin by category
    const LoadedPlugin* findByCategory(IccPluginCategory cat) const;

    // Get video plugin funcs (from standard API or legacy)
    const IccVideoPluginFuncs* videoFuncs() const;
    void* videoHandle() const { return m_videoHandle; }

    // Get image proc plugin funcs
    const IccImageProcPluginFuncs* imageProcFuncs() const;

    // ---- Host API (for building callback table) ----
    const IccHostApi* hostApi() const { return m_hostApi.get(); }

    // ---- Update all plugins (called each frame) ----
    void update(double curTime);

    // ---- Legacy compatibility (for existing code) ----
    bool mpvAvailable() const;
    bool mpvLoading() const;
    bool mpvFailed() const;
    bool waitForMPV(int timeoutMs = 10000);

    // ---- Runtime enable/disable (called by settings UI) ----
    void toggleMpv(bool enabled);
    void toggleOpencv(bool enabled);

    // Legacy MPV funcs struct — defined here for backward compat
    struct MpvPluginFuncsLegacy {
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
        int    (*track_count)(VideoPluginHandle*);
        bool   (*track_info)(VideoPluginHandle*, int, char*, int, int*, char*, int, char*, int, bool*);
        void   (*set_sid)(VideoPluginHandle*, int);
        int    (*get_sid)(VideoPluginHandle*);
        void   (*set_aid)(VideoPluginHandle*, int);
        int    (*get_aid)(VideoPluginHandle*);
        int    (*audio_channels)(VideoPluginHandle*);
        void   (*set_audio_channels)(VideoPluginHandle*, const char*);
        void   (*audio_channel_mode)(VideoPluginHandle*, char*, int);
    };

    // Legacy SR funcs struct
    struct SrPluginFuncsLegacy {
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

    // Legacy accessors (backward compat with existing code)
    const MpvPluginFuncsLegacy* mpv() const {
        return m_mpvLoaded.load(std::memory_order_acquire) ? &m_mpvFuncs : nullptr;
    }
    const SrPluginFuncsLegacy* sr() const {
        return m_srLoaded ? &m_srFuncs : nullptr;
    }
    bool srAvailable() const { return m_srLoaded; }

    // ---- Python bridge ----
    bool pythonAvailable() const { return m_pythonInitialized; }
    int  pythonExec(const char* script);
    int  pythonExecFile(const char* path);
    const char* pythonEval(const char* expr);

    // ---- Input event broadcast to plugins ----
    void broadcastInputEvent(int eventType, int key, int x, int y, int modifiers);

    // ---- UI draw callback broadcast ----
    void broadcastUIDraw();

    // ---- Menu item registration ----
    struct MenuItem {
        std::string label;
        std::function<void()> callback;
    };
    std::vector<MenuItem>& menuItems() { return m_menuItems; }

private:
    PluginHost();
    ~PluginHost();

    // Scan and load standard plugins
    void scanPlugins(const std::string& dir);
    bool loadStandardPlugin(const std::string& path);

    // Legacy loaders (backward compat)
    bool loadSRLegacy();
    bool loadMPVLegacy();
    bool loadMPVAsync();

    // Build host API table
    void buildHostApi();

    // Python init
    void initPython();

    std::vector<LoadedPlugin> m_plugins;
    std::unique_ptr<IccHostApi> m_hostApi;

    // Video plugin state (standard or legacy)
    void* m_videoHandle = nullptr;
    std::unique_ptr<IccVideoPluginFuncs> m_videoFuncs;

    // Image proc plugin state
    std::unique_ptr<IccImageProcPluginFuncs> m_imgProcFuncs;

    // Legacy state
    bool m_srLoaded = false;
    std::atomic<bool> m_mpvLoaded{false};
    std::atomic<bool> m_mpvLoading{false};
    std::atomic<bool> m_mpvFailed{false};
    std::atomic<bool> m_pluginsScanning{false};  // standard plugins scanning in progress
    std::thread m_mpvThread;
    std::thread m_scanThread;
    std::mutex m_pluginsMutex;  // protects m_plugins during async scan

#ifdef _WIN32
    void* m_srDll = nullptr;
    void* m_mpvDll = nullptr;
#endif

    // Legacy SR funcs
    SrPluginFuncsLegacy m_srFuncs{};

    // Legacy MPV funcs
    MpvPluginFuncsLegacy m_mpvFuncs{};

    // Python state
    bool m_pythonInitialized = false;
    std::string m_pythonResult;  // buffer for pythonEval

    // Input callbacks from plugins
    struct InputCallback {
        bool (*callback)(int, int, int, int, int, void*);
        void* userdata;
    };
    std::vector<InputCallback> m_inputCallbacks;

    // UI draw callbacks
    struct UIDrawCallback {
        void (*callback)(void*);
        void* userdata;
    };
    std::vector<UIDrawCallback> m_uiDrawCallbacks;

    // Menu items from plugins
    std::vector<MenuItem> m_menuItems;

    std::string m_lastError;
};

// Global accessor
inline PluginHost& plugins() { return PluginHost::instance(); }
