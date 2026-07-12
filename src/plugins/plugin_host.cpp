// ============================================================================
// icc Plugin Host — runtime DLL loading for SR and MPV plugins
// MPV plugin is loaded asynchronously to avoid blocking UI startup.
// ============================================================================
#include "plugin_host.h"
#include "../log.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include <cstring>

PluginHost& PluginHost::instance() {
    static PluginHost inst;
    return inst;
}

PluginHost::~PluginHost() {
    unload();
}

// Helper macro for resolving function pointers
#ifdef _WIN32
#define RESOLVE_FN(dll, type, name) \
    (type)GetProcAddress((HMODULE)dll, name)
#else
#define RESOLVE_FN(dll, type, name) nullptr
#endif

bool PluginHost::loadSR() {
#ifdef _WIN32
    HMODULE dll = LoadLibraryA("icc_sr_plugin.dll");
    if (!dll) {
        // Try relative to exe directory
        char exePath[MAX_PATH];
        if (GetModuleFileNameA(nullptr, exePath, MAX_PATH) > 0) {
            char* lastSlash = strrchr(exePath, '\\');
            if (lastSlash) {
                *lastSlash = '\0';
                std::string path = std::string(exePath) + "\\icc_sr_plugin.dll";
                dll = LoadLibraryA(path.c_str());
            }
        }
    }
    if (!dll) {
        dbgPrint("[Plugin] SR plugin DLL not found (icc_sr_plugin.dll)\n");
        return false;
    }

    m_srDll = dll;
    m_srFuncs.init              = RESOLVE_FN(dll, bool(*)(const char*,const char*,int,int,int), "sr_plugin_init");
    m_srFuncs.shutdown          = RESOLVE_FN(dll, void(*)(), "sr_plugin_shutdown");
    m_srFuncs.submit            = RESOLVE_FN(dll, void(*)(const char*,const uint8_t*,int,int,int,int,int,int,int,const char*), "sr_plugin_submit");
    m_srFuncs.submit_multilevel = RESOLVE_FN(dll, void(*)(const char*,const char*,int,int,int,int,int,const char*), "sr_plugin_submit_multilevel");
    m_srFuncs.has_result        = RESOLVE_FN(dll, bool(*)(), "sr_plugin_has_result");
    m_srFuncs.pop_result        = RESOLVE_FN(dll, bool(*)(SrPluginResult*), "sr_plugin_pop_result");
    m_srFuncs.free_result       = RESOLVE_FN(dll, void(*)(SrPluginResult*), "sr_plugin_free_result");
    m_srFuncs.has_cached        = RESOLVE_FN(dll, bool(*)(const char*), "sr_plugin_has_cached");
    m_srFuncs.pop_cached        = RESOLVE_FN(dll, bool(*)(const char*, SrPluginResult*), "sr_plugin_pop_cached");
    m_srFuncs.clear_cache_for_image = RESOLVE_FN(dll, void(*)(const char*), "sr_plugin_clear_cache_for_image");
    m_srFuncs.clear_all_cache   = RESOLVE_FN(dll, void(*)(), "sr_plugin_clear_all_cache");
    m_srFuncs.cache_size_bytes  = RESOLVE_FN(dll, size_t(*)(), "sr_plugin_cache_size_bytes");
    m_srFuncs.is_busy           = RESOLVE_FN(dll, bool(*)(), "sr_plugin_is_busy");
    m_srFuncs.is_ready          = RESOLVE_FN(dll, bool(*)(), "sr_plugin_is_ready");
    m_srFuncs.has_pending       = RESOLVE_FN(dll, bool(*)(), "sr_plugin_has_pending");

    // Verify critical functions
    if (!m_srFuncs.init || !m_srFuncs.submit || !m_srFuncs.pop_result) {
        dbgPrint("[Plugin] SR plugin: missing required exports\n");
        FreeLibrary(dll);
        m_srDll = nullptr;
        return false;
    }

    dbgPrint("[Plugin] SR plugin loaded successfully\n");
    return true;
#else
    return false;
#endif
}

bool PluginHost::loadMPV() {
#ifdef _WIN32
    HMODULE dll = LoadLibraryA("icc_mpv_plugin.dll");
    if (!dll) {
        char exePath[MAX_PATH];
        if (GetModuleFileNameA(nullptr, exePath, MAX_PATH) > 0) {
            char* lastSlash = strrchr(exePath, '\\');
            if (lastSlash) {
                *lastSlash = '\0';
                std::string path = std::string(exePath) + "\\icc_mpv_plugin.dll";
                dll = LoadLibraryA(path.c_str());
            }
        }
    }
    if (!dll) {
        dbgPrint("[Plugin] MPV plugin DLL not found (icc_mpv_plugin.dll)\n");
        return false;
    }

    m_mpvDll = dll;
    m_mpvFuncs.create            = RESOLVE_FN(dll, VideoPluginHandle*(*)(), "vp_create");
    m_mpvFuncs.destroy           = RESOLVE_FN(dll, void(*)(VideoPluginHandle*), "vp_destroy");
    m_mpvFuncs.init              = RESOLVE_FN(dll, bool(*)(VideoPluginHandle*, bool), "vp_init");
    m_mpvFuncs.shutdown          = RESOLVE_FN(dll, void(*)(VideoPluginHandle*), "vp_shutdown");
    m_mpvFuncs.load_file         = RESOLVE_FN(dll, bool(*)(VideoPluginHandle*, const char*, double, bool), "vp_load_file");
    m_mpvFuncs.render_to_fbo     = RESOLVE_FN(dll, bool(*)(VideoPluginHandle*, unsigned int, int, int), "vp_render_to_fbo");
    m_mpvFuncs.render_to_sw      = RESOLVE_FN(dll, bool(*)(VideoPluginHandle*, uint8_t*, int, int), "vp_render_to_sw");
    m_mpvFuncs.is_ready          = RESOLVE_FN(dll, bool(*)(VideoPluginHandle*), "vp_is_ready");
    m_mpvFuncs.has_video         = RESOLVE_FN(dll, bool(*)(VideoPluginHandle*), "vp_has_video");
    m_mpvFuncs.has_audio         = RESOLVE_FN(dll, bool(*)(VideoPluginHandle*), "vp_has_audio");
    m_mpvFuncs.first_frame_ready = RESOLVE_FN(dll, bool(*)(VideoPluginHandle*), "vp_first_frame_ready");
    m_mpvFuncs.file_changed      = RESOLVE_FN(dll, bool(*)(VideoPluginHandle*), "vp_file_changed");
    m_mpvFuncs.frame_w           = RESOLVE_FN(dll, int(*)(VideoPluginHandle*), "vp_frame_w");
    m_mpvFuncs.frame_h           = RESOLVE_FN(dll, int(*)(VideoPluginHandle*), "vp_frame_h");
    m_mpvFuncs.set_volume        = RESOLVE_FN(dll, void(*)(VideoPluginHandle*, int), "vp_set_volume");
    m_mpvFuncs.volume            = RESOLVE_FN(dll, int(*)(VideoPluginHandle*), "vp_volume");
    m_mpvFuncs.seek              = RESOLVE_FN(dll, void(*)(VideoPluginHandle*, double), "vp_seek");
    m_mpvFuncs.seek_relative     = RESOLVE_FN(dll, void(*)(VideoPluginHandle*, double), "vp_seek_relative");
    m_mpvFuncs.set_speed         = RESOLVE_FN(dll, void(*)(VideoPluginHandle*, double), "vp_set_speed");
    m_mpvFuncs.speed             = RESOLVE_FN(dll, double(*)(VideoPluginHandle*), "vp_speed");
    m_mpvFuncs.toggle_pause      = RESOLVE_FN(dll, void(*)(VideoPluginHandle*), "vp_toggle_pause");
    m_mpvFuncs.set_paused        = RESOLVE_FN(dll, void(*)(VideoPluginHandle*, bool), "vp_set_paused");
    m_mpvFuncs.is_paused         = RESOLVE_FN(dll, bool(*)(VideoPluginHandle*), "vp_is_paused");
    m_mpvFuncs.duration          = RESOLVE_FN(dll, double(*)(VideoPluginHandle*), "vp_duration");
    m_mpvFuncs.position          = RESOLVE_FN(dll, double(*)(VideoPluginHandle*), "vp_position");
    m_mpvFuncs.set_loop          = RESOLVE_FN(dll, void(*)(VideoPluginHandle*, bool), "vp_set_loop");
    m_mpvFuncs.loop              = RESOLVE_FN(dll, bool(*)(VideoPluginHandle*), "vp_loop");
    m_mpvFuncs.track_count       = RESOLVE_FN(dll, int(*)(VideoPluginHandle*), "vp_track_count");
    m_mpvFuncs.track_info        = RESOLVE_FN(dll, bool(*)(VideoPluginHandle*, int, char*, int, int*, char*, int, char*, int, bool*), "vp_track_info");
    m_mpvFuncs.set_sid           = RESOLVE_FN(dll, void(*)(VideoPluginHandle*, int), "vp_set_sid");
    m_mpvFuncs.get_sid           = RESOLVE_FN(dll, int(*)(VideoPluginHandle*), "vp_get_sid");
    m_mpvFuncs.set_aid           = RESOLVE_FN(dll, void(*)(VideoPluginHandle*, int), "vp_set_aid");
    m_mpvFuncs.get_aid           = RESOLVE_FN(dll, int(*)(VideoPluginHandle*), "vp_get_aid");
    m_mpvFuncs.audio_channels    = RESOLVE_FN(dll, int(*)(VideoPluginHandle*), "vp_audio_channels");
    m_mpvFuncs.set_audio_channels= RESOLVE_FN(dll, void(*)(VideoPluginHandle*, const char*), "vp_set_audio_channels");
    m_mpvFuncs.audio_channel_mode= RESOLVE_FN(dll, void(*)(VideoPluginHandle*, char*, int), "vp_audio_channel_mode");

    // Verify critical functions
    if (!m_mpvFuncs.create || !m_mpvFuncs.init || !m_mpvFuncs.render_to_sw) {
        dbgPrint("[Plugin] MPV plugin: missing required exports\n");
        FreeLibrary(dll);
        m_mpvDll = nullptr;
        return false;
    }

    dbgPrint("[Plugin] MPV plugin loaded successfully (async)\n");
    return true;
#else
    return false;
#endif
}

bool PluginHost::loadMPVAsync() {
    m_mpvLoading.store(true, std::memory_order_release);
    bool ok = loadMPV();
    m_mpvLoaded.store(ok, std::memory_order_release);
    m_mpvFailed.store(!ok, std::memory_order_release);
    m_mpvLoading.store(false, std::memory_order_release);
    return ok;
}

bool PluginHost::waitForMPV(int timeoutMs) {
    if (m_mpvLoaded.load(std::memory_order_acquire)) return true;
    int waited = 0;
    while (m_mpvLoading.load(std::memory_order_acquire) && waited < timeoutMs) {
        Sleep(10);
        waited += 10;
    }
    return m_mpvLoaded.load(std::memory_order_acquire);
}

bool PluginHost::load(bool srEnabled, bool mpvEnabled) {
    // SR plugin: load synchronously (fast)
    if (srEnabled) {
        m_srLoaded = loadSR();
    } else {
        dbgPrint("[Plugin] SR plugin disabled in config\n");
    }

    // MPV plugin: load asynchronously (DLL load + mpv init can be slow)
    if (mpvEnabled) {
        dbgPrint("[Plugin] Starting async MPV plugin load...\n");
        // 先设置 loading 标志，防止 waitForMPV() 在线程启动前误判为失败
        m_mpvLoading.store(true, std::memory_order_release);
        m_mpvThread = std::thread([this]() { loadMPVAsync(); });
        m_mpvThread.detach();
    } else {
        dbgPrint("[Plugin] MPV plugin disabled in config\n");
        m_mpvFailed.store(true, std::memory_order_release);
    }

    return m_srLoaded;  // MPV is async, don't wait
}

void PluginHost::unload() {
#ifdef _WIN32
    // Wait for async loading to finish if still in progress
    while (m_mpvLoading.load(std::memory_order_acquire)) {
        Sleep(1);
    }
    if (m_srDll) { FreeLibrary((HMODULE)m_srDll); m_srDll = nullptr; }
    if (m_mpvDll) { FreeLibrary((HMODULE)m_mpvDll); m_mpvDll = nullptr; }
#endif
    m_srLoaded = false;
    m_mpvLoaded.store(false, std::memory_order_release);
    m_mpvFailed.store(false, std::memory_order_release);
}
