// ============================================================================
// icc MPV Plugin Implementation — wraps VideoPlayer with C API
// This file is compiled into icc_mpv_plugin.dll
// ============================================================================
#include "mpv_plugin_api.h"
#include "icc_plugin_api.h"
#include "video_player.h"
#include "music_cover.h"
#include "../log.h"

#include <exception>
#include <cstdarg>
#include <cstdio>
#include <cstring>

// ============================================================================
// 全局封面浏览器（单例：同一时间只有一个活跃的音乐播放器）
// ============================================================================
static MusicCover s_coverBrowser;
static bool s_coverOverrideActive = false;
static const IccHostApi* s_hostApi = nullptr;

// Plugin logging via host API (DLL's own dbgPrint is inactive)
void pluginLog(const char* fmt, ...) {
    char buf[4096];
    va_list args;
    va_start(args, fmt);
    vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    // Direct stderr output (bypasses g_debugEnabled which is false in DLL)
    fputs(buf, stderr);
    fflush(stderr);
    // Also via host API if available
    if (s_hostApi && s_hostApi->log) {
        s_hostApi->log("%s", buf);
    }
}

// Get embedded icc.png data from host API
bool getEmbeddedIccPng(const uint8_t** outData, int* outSize) {
    if (!s_hostApi || !s_hostApi->get_embedded_resource) return false;
    auto* data = s_hostApi->get_embedded_resource("icc.png", outSize);
    if (data && outSize && *outSize > 0) {
        *outData = data;
        return true;
    }
    return false;
}

// Track the active VideoPlayer handle for plugin_update access
// (reserved for future use)

// VideoPluginHandle is just a wrapper around VideoPlayer*
struct VideoPluginHandle {
    VideoPlayer* player;
};

extern "C" {

VideoPluginHandle* vp_create() {
    auto* h = new VideoPluginHandle;
    h->player = new VideoPlayer();
    return h;
}

void vp_destroy(VideoPluginHandle* h) {
    if (!h) return;
    try {
        if (h->player) {
            h->player->shutdown();
            delete h->player;
        }
    } catch (...) {
        dbgPrint("[插件] vp_destroy 异常(已捕获)\n");
    }
    delete h;
}

bool vp_init(VideoPluginHandle* h, bool useDx11) {
    if (!h || !h->player) return false;
    try {
        return h->player->init(useDx11);
    } catch (const std::exception& e) {
        dbgPrint("[插件] vp_init 异常: %s\n", e.what());
        return false;
    } catch (...) {
        dbgPrint("[插件] vp_init 未知异常\n");
        return false;
    }
}

void vp_shutdown(VideoPluginHandle* h) {
    if (!h || !h->player) return;
    try { h->player->shutdown(); }
    catch (...) { dbgPrint("[插件] vp_shutdown 异常(已捕获)\n"); }
}

bool vp_load_file(VideoPluginHandle* h, const char* path, double startTime, bool startPaused) {
    if (!h || !h->player || !path) return false;
    try {
        return h->player->loadFile(path, startTime, startPaused);
    } catch (const std::exception& e) {
        dbgPrint("[插件] vp_load_file 异常: %s\n", e.what());
        return false;
    } catch (...) {
        dbgPrint("[插件] vp_load_file 未知异常\n");
        return false;
    }
}

bool vp_render_to_fbo(VideoPluginHandle* h, unsigned int fbo, int w, int hgt) {
    if (!h || !h->player) return false;
    try {
        return h->player->renderToFBO(fbo, w, hgt);
    } catch (...) {
        dbgPrint("[插件] vp_render_to_fbo 异常(已捕获)\n");
        return false;
    }
}

bool vp_render_to_sw(VideoPluginHandle* h, uint8_t* outPixels, int w, int hgt) {
    if (!h || !h->player) return false;
    try {
        return h->player->renderToSW(outPixels, w, hgt);
    } catch (...) {
        dbgPrint("[插件] vp_render_to_sw 异常(已捕获)\n");
        return false;
    }
}

bool vp_is_ready(VideoPluginHandle* h) {
    return h && h->player ? h->player->isReady() : false;
}

bool vp_has_video(VideoPluginHandle* h) {
    return h && h->player ? h->player->hasVideo() : false;
}

bool vp_has_audio(VideoPluginHandle* h) {
    return h && h->player ? h->player->hasAudio() : false;
}

bool vp_first_frame_ready(VideoPluginHandle* h) {
    return h && h->player ? h->player->firstFrameReady() : false;
}

bool vp_file_changed(VideoPluginHandle* h) {
    return h && h->player ? h->player->fileChanged() : false;
}

int vp_frame_w(VideoPluginHandle* h) {
    return h && h->player ? h->player->frameW() : 0;
}

int vp_frame_h(VideoPluginHandle* h) {
    return h && h->player ? h->player->frameH() : 0;
}

void vp_set_volume(VideoPluginHandle* h, int vol) {
    if (h && h->player) try { h->player->setVolume(vol); } catch(...) {}
}

int vp_volume(VideoPluginHandle* h) {
    return h && h->player ? h->player->volume() : 0;
}

void vp_seek(VideoPluginHandle* h, double seconds) {
    if (h && h->player) try { h->player->seek(seconds); } catch(...) {}
}

void vp_seek_relative(VideoPluginHandle* h, double delta) {
    if (h && h->player) try { h->player->seekRelative(delta); } catch(...) {}
}

void vp_set_speed(VideoPluginHandle* h, double speed) {
    if (h && h->player) try { h->player->setSpeed(speed); } catch(...) {}
}

double vp_speed(VideoPluginHandle* h) {
    if (!h || !h->player) return 1.0;
    try { return h->player->speed(); } catch(...) { return 1.0; }
}

void vp_toggle_pause(VideoPluginHandle* h) {
    if (h && h->player) try { h->player->togglePause(); } catch(...) {}
}

void vp_set_paused(VideoPluginHandle* h, bool paused) {
    if (h && h->player) try { h->player->setPaused(paused); } catch(...) {}
}

bool vp_is_paused(VideoPluginHandle* h) {
    if (!h || !h->player) return false;
    try { return h->player->isPaused(); } catch(...) { return false; }
}

double vp_duration(VideoPluginHandle* h) {
    if (!h || !h->player) return 0;
    try { return h->player->duration(); } catch(...) { return 0; }
}

double vp_position(VideoPluginHandle* h) {
    if (!h || !h->player) return 0;
    try { return h->player->position(); } catch(...) { return 0; }
}

void vp_set_loop(VideoPluginHandle* h, bool loop) {
    if (h && h->player) try { h->player->setLoop(loop); } catch(...) {}
}

bool vp_loop(VideoPluginHandle* h) {
    return h && h->player ? h->player->loop() : true;
}

bool vp_eof_reached(VideoPluginHandle* h) {
    return h && h->player ? h->player->eofReached() : false;
}

// ---- Track list ----
int vp_track_count(VideoPluginHandle* h) {
    if (!h || !h->player) return 0;
    try { return h->player->trackCount(); } catch(...) { return 0; }
}

bool vp_track_info(VideoPluginHandle* h, int idx,
                   char* type, int type_sz, int* id,
                   char* title, int title_sz, char* lang, int lang_sz, bool* selected) {
    if (!h || !h->player) return false;
    try {
        return h->player->trackInfo(idx, type, type_sz, id, title, title_sz, lang, lang_sz, selected);
    } catch(...) { return false; }
}

void vp_set_sid(VideoPluginHandle* h, int id) {
    if (h && h->player) try { h->player->setSid(id); } catch(...) {}
}
int vp_get_sid(VideoPluginHandle* h) {
    if (!h || !h->player) return 0;
    try { return h->player->getSid(); } catch(...) { return 0; }
}
void vp_set_aid(VideoPluginHandle* h, int id) {
    if (h && h->player) try { h->player->setAid(id); } catch(...) {}
}
int vp_get_aid(VideoPluginHandle* h) {
    if (!h || !h->player) return 0;
    try { return h->player->getAid(); } catch(...) { return 0; }
}

int vp_audio_channels(VideoPluginHandle* h) {
    if (!h || !h->player) return 2;
    try { return h->player->getAudioChannels(); } catch(...) { return 2; }
}
void vp_set_audio_channels(VideoPluginHandle* h, const char* mode) {
    if (h && h->player) try { h->player->setAudioChannels(mode); } catch(...) {}
}
void vp_audio_channel_mode(VideoPluginHandle* h, char* buf, int buf_sz) {
    if (!h || !h->player || !buf || buf_sz <= 0) { if (buf && buf_sz>0) buf[0]=0; return; }
    try {
        auto s = h->player->getAudioChannelMode();
        strncpy(buf, s.c_str(), buf_sz-1); buf[buf_sz-1]=0;
    } catch(...) { buf[0] = 0; }
}

// ---- Music cover browsing ----
int vp_music_cover_build(VideoPluginHandle* h, const char* musicPath) {
    if (!musicPath) return 0;
    try { return s_coverBrowser.build(musicPath); }
    catch(...) { return 0; }
}
int vp_music_cover_navigate(VideoPluginHandle* h, int direction) {
    try { return s_coverBrowser.navigate(direction); }
    catch(...) { return 0; }
}
bool vp_music_cover_get_pixels(VideoPluginHandle* h, const uint8_t** outPx, int* outW, int* outH) {
    if (!outPx || !outW || !outH) return false;
    try { return s_coverBrowser.getPixels(outPx, outW, outH); }
    catch(...) { return false; }
}
int vp_music_cover_index(VideoPluginHandle* h) {
    return s_coverBrowser.index();
}
int vp_music_cover_count(VideoPluginHandle* h) {
    return s_coverBrowser.count();
}
void vp_music_cover_label(VideoPluginHandle* h, char* buf, int buf_sz) {
    if (!buf || buf_sz <= 0) return;
    try {
        auto& s = s_coverBrowser.label();
        strncpy(buf, s.c_str(), buf_sz-1); buf[buf_sz-1]=0;
    } catch(...) { buf[0]=0; }
}
void vp_music_cover_reset(VideoPluginHandle* h) {
    try { s_coverBrowser.reset(); }
    catch(...) {}
}
bool vp_music_cover_source_path(VideoPluginHandle* h, char* buf, int buf_sz) {
    if (!buf || buf_sz <= 0) return false;
    try {
        if (!s_coverBrowser.isDirectoryFile()) return false;
        auto& s = s_coverBrowser.sourcePath();
        if (s.empty()) return false;
        strncpy(buf, s.c_str(), buf_sz-1); buf[buf_sz-1]=0;
        return true;
    } catch(...) { return false; }
}
bool vp_music_cover_raw_data(VideoPluginHandle* h, const uint8_t** outData, int* outSize) {
    if (!outData || !outSize) return false;
    try {
        return s_coverBrowser.getRawData(outData, outSize);
    } catch(...) { return false; }
}

} // extern "C"

// ============================================================================
// Standard icc Plugin API — icc_plugin_get_api()
// Allows this DLL to be loaded as a standard third-party plugin
// ============================================================================

// Standard API video funcs table — wraps the same VideoPlayer
static void* std_create() {
    return vp_create();
}
static void std_destroy(void* handle) {
    vp_destroy((VideoPluginHandle*)handle);
}
static bool std_init(void* handle, bool useDx11) {
    return vp_init((VideoPluginHandle*)handle, useDx11);
}
static void std_shutdown(void* handle) {
    vp_shutdown((VideoPluginHandle*)handle);
}
static bool std_load_file(void* handle, const char* path, double startTime, bool paused) {
    return vp_load_file((VideoPluginHandle*)handle, path, startTime, paused);
}
static bool std_render_to_sw(void* handle, uint8_t* out, int w, int h) {
    return vp_render_to_sw((VideoPluginHandle*)handle, out, w, h);
}
static bool std_render_to_fbo(void* handle, unsigned int fbo, int w, int h) {
    return vp_render_to_fbo((VideoPluginHandle*)handle, fbo, w, h);
}
static bool std_is_ready(void* handle) {
    return vp_is_ready((VideoPluginHandle*)handle);
}
static bool std_has_video(void* handle) {
    return vp_has_video((VideoPluginHandle*)handle);
}
static bool std_has_audio(void* handle) {
    return vp_has_audio((VideoPluginHandle*)handle);
}
static bool std_first_frame_ready(void* handle) {
    return vp_first_frame_ready((VideoPluginHandle*)handle);
}
static bool std_file_changed(void* handle) {
    return vp_file_changed((VideoPluginHandle*)handle);
}
static int std_frame_w(void* handle) {
    return vp_frame_w((VideoPluginHandle*)handle);
}
static int std_frame_h(void* handle) {
    return vp_frame_h((VideoPluginHandle*)handle);
}
static void std_set_volume(void* handle, int vol) {
    vp_set_volume((VideoPluginHandle*)handle, vol);
}
static int std_volume(void* handle) {
    return vp_volume((VideoPluginHandle*)handle);
}
static void std_seek(void* handle, double seconds) {
    vp_seek((VideoPluginHandle*)handle, seconds);
}
static void std_seek_relative(void* handle, double delta) {
    vp_seek_relative((VideoPluginHandle*)handle, delta);
}
static void std_set_speed(void* handle, double speed) {
    vp_set_speed((VideoPluginHandle*)handle, speed);
}
static double std_speed(void* handle) {
    return vp_speed((VideoPluginHandle*)handle);
}
static void std_toggle_pause(void* handle) {
    vp_toggle_pause((VideoPluginHandle*)handle);
}
static void std_set_paused(void* handle, bool paused) {
    vp_set_paused((VideoPluginHandle*)handle, paused);
}
static bool std_is_paused(void* handle) {
    return vp_is_paused((VideoPluginHandle*)handle);
}
static double std_duration(void* handle) {
    return vp_duration((VideoPluginHandle*)handle);
}
static double std_position(void* handle) {
    return vp_position((VideoPluginHandle*)handle);
}
static void std_set_loop(void* handle, bool loop) {
    vp_set_loop((VideoPluginHandle*)handle, loop);
}
static bool std_loop(void* handle) {
    return vp_loop((VideoPluginHandle*)handle);
}
static int std_track_count(void* handle) {
    return vp_track_count((VideoPluginHandle*)handle);
}
static bool std_track_info(void* handle, int idx,
                           char* type, int type_sz, int* id,
                           char* title, int title_sz, char* lang, int lang_sz, bool* selected) {
    return vp_track_info((VideoPluginHandle*)handle, idx, type, type_sz, id, title, title_sz, lang, lang_sz, selected);
}
static void std_set_sid(void* handle, int id) {
    vp_set_sid((VideoPluginHandle*)handle, id);
}
static int std_get_sid(void* handle) {
    return vp_get_sid((VideoPluginHandle*)handle);
}
static void std_set_aid(void* handle, int id) {
    vp_set_aid((VideoPluginHandle*)handle, id);
}
static int std_get_aid(void* handle) {
    return vp_get_aid((VideoPluginHandle*)handle);
}
static int std_audio_channels(void* handle) {
    return vp_audio_channels((VideoPluginHandle*)handle);
}
static void std_set_audio_channels(void* handle, const char* mode) {
    vp_set_audio_channels((VideoPluginHandle*)handle, mode);
}
static void std_audio_channel_mode(void* handle, char* buf, int sz) {
    vp_audio_channel_mode((VideoPluginHandle*)handle, buf, sz);
}

static IccVideoPluginFuncs s_videoFuncs = {
    std_create, std_destroy, std_init, std_shutdown,
    std_load_file, std_render_to_sw, std_render_to_fbo,
    std_is_ready, std_has_video, std_has_audio,
    std_first_frame_ready, std_file_changed,
    std_frame_w, std_frame_h,
    std_set_volume, std_volume,
    std_seek, std_seek_relative,
    std_set_speed, std_speed,
    std_toggle_pause, std_set_paused, std_is_paused,
    std_duration, std_position,
    std_set_loop, std_loop,
    std_track_count, std_track_info,
    std_set_sid, std_get_sid,
    std_set_aid, std_get_aid,
    std_audio_channels, std_set_audio_channels, std_audio_channel_mode
};

static bool std_plugin_init(const IccHostApi* host) {
    s_hostApi = host;

    // Register plugin keybind actions for music cover navigation
    if (host && host->keybind_register_action && host->keybind_register_binding) {
        // Cover navigation callback
        auto coverNavCb = [](const char* actionId, void* /*userdata*/) {
            if (!s_hostApi) return;
            if (s_coverBrowser.count() <= 1) return;
            int dir = (strcmp(actionId, "music_next_cover") == 0) ? 1 : -1;
            s_coverBrowser.navigate(dir);
            // Ask host to sync overlay key + redraw
            if (s_hostApi->sync_music_overlay)
                s_hostApi->sync_music_overlay();
        };

        host->keybind_register_action(
            "music_next_cover", "音乐模式下一张封面", "音乐封面",
            coverNavCb, nullptr);
        host->keybind_register_action(
            "music_prev_cover", "音乐模式上一张封面", "音乐封面",
            coverNavCb, nullptr);

        // Default bindings: Ctrl+Shift+→ / Ctrl+Shift+←
        // ICC_KEY_RIGHT=262, ICC_KEY_LEFT=263, ICC_MOD_CTRL=1, ICC_MOD_SHIFT=2
        host->keybind_register_binding(
            "music_next_cover", 0 /*ICC_INPUT_KEYBOARD*/,
            262 /*ICC_KEY_RIGHT*/, 1|2 /*Ctrl+Shift*/, "Ctrl+Shift+\xe2\x86\x92"/*→*/);
        host->keybind_register_binding(
            "music_prev_cover", 0 /*ICC_INPUT_KEYBOARD*/,
            263 /*ICC_KEY_LEFT*/, 1|2 /*Ctrl+Shift*/, "Ctrl+Shift+\xe2\x86\x90"/*←*/);
    }

    return true;
}
static void std_plugin_shutdown() {
    s_hostApi = nullptr;
}
static void std_plugin_update(double curTime) {
    if (!s_hostApi) return;
    // 音乐封面：所有封面（含内嵌图片）都通过 display override 显示
    // 不再依赖 mpv 视频帧渲染（对音乐文件不可靠）
    static int s_lastSentIdx = -2;
    static std::string s_lastMusicPath;  // 追踪音乐文件路径，检测切歌

    int curIdx = s_coverBrowser.index();
    int curCount = s_coverBrowser.count();

    // 检测封面列表变化（切歌后build重建了列表）
    static int s_lastCount = -1;
    static std::string s_lastCoverPath;
    std::string curLabel = s_coverBrowser.label();
    std::string curMusicPath = s_coverBrowser.lastPath();
    bool listChanged = (curCount != s_lastCount) || (curLabel != s_lastCoverPath);
    bool pathChanged = (curMusicPath != s_lastMusicPath);

    if (curCount >= 1) {
        if (curIdx != s_lastSentIdx || listChanged || pathChanged) {
            const uint8_t* px = nullptr;
            int w = 0, h = 0;
            if (s_coverBrowser.getPixels(&px, &w, &h) && px && w > 0 && h > 0) {
                s_hostApi->set_display_override(px, w, h);
                s_coverOverrideActive = true;
                pluginLog("[封面] 更新封面: idx=%d pathChanged=%d label='%s' musicPath='%s' %dx%d\n",
                          curIdx, (int)pathChanged, curLabel.c_str(), curMusicPath.c_str(), w, h);
            }
            s_lastSentIdx = curIdx;
            s_lastCount = curCount;
            s_lastCoverPath = curLabel;
            s_lastMusicPath = curMusicPath;
        }
    } else if (s_coverOverrideActive) {
        s_hostApi->clear_display_override();
        s_coverOverrideActive = false;
        s_lastSentIdx = -2;
        s_lastMusicPath.clear();
    }
}

static IccPluginApi s_pluginApi = {
    ICC_PLUGIN_API_VERSION,
    ICC_CAT_VIDEO,
    "mpv_player",
    "MPV-based video playback plugin (standard API)",
    std_plugin_init,
    std_plugin_shutdown,
    std_plugin_update,
    &s_videoFuncs,
    {nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr}
};

extern "C" {
const IccPluginApi* icc_plugin_get_api(void) {
    return &s_pluginApi;
}
} // extern "C"
