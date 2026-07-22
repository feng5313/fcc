// ============================================================================
// fcc MPV Plugin Implementation — wraps VideoPlayer with C API
// This file is compiled into fcc_mpv_plugin.dll
// ============================================================================
#include "mpv_plugin_api.h"
#include "fcc_plugin_api.h"
#include "video_player.h"
#include "music_cover.h"
#include "music_lyrics.h"
#include "airwave.h"
#include "../log.h"

#include <exception>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <algorithm>

// ============================================================================
// 全局封面浏览器（单例：同一时间只有一个活跃的音乐播放器）
// ============================================================================
static MusicCover s_coverBrowser;
static MusicLyrics s_lyrics;
static VideoPluginHandle* s_activeHandle = nullptr;
static bool s_coverOverrideActive = false;
static bool s_coverForceNone = false;
static const FccHostApi* s_hostApi = nullptr;
static bool s_airwavePanelJustOpened = false;

// 延迟持久化封面标签
static std::pair<std::string, std::string> s_pendingSaveLabel;
static double s_saveLabelTimer = 0.0;
static double s_lastPluginUpdateTime = 0.0;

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

// Get embedded fcc.jpg data from host API
bool getEmbeddedFccPng(const uint8_t** outData, int* outSize) {
    if (!s_hostApi || !s_hostApi->get_embedded_resource) return false;
    auto* data = s_hostApi->get_embedded_resource("fcc.jpg", outSize);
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
    s_activeHandle = h;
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
void vp_music_cover_select(VideoPluginHandle* h, int idx) {
    try { s_coverBrowser.select(idx); }
    catch(...) {}
}
int vp_music_cover_item_source(VideoPluginHandle* h, int idx) {
    try { return s_coverBrowser.itemSourceAt(idx); }
    catch(...) { return 0; }
}
void vp_music_cover_item_label(VideoPluginHandle* h, int idx, char* buf, int buf_sz) {
    if (!buf || buf_sz <= 0) return;
    try {
        auto& s = s_coverBrowser.itemLabelAt(idx);
        strncpy(buf, s.c_str(), buf_sz-1); buf[buf_sz-1]=0;
    } catch(...) { buf[0]=0; }
}
bool vp_music_cover_load_file(VideoPluginHandle* h, const char* path) {
    if (!path) return false;
    try { return s_coverBrowser.loadExternalFile(path); }
    catch(...) { return false; }
}
void vp_music_cover_set_none_mode(VideoPluginHandle* h, bool enabled) {
    s_coverForceNone = enabled;
    // Persist to config
    if (s_hostApi && s_hostApi->config_set_bool)
        s_hostApi->config_set_bool("musicCoverForceNone", enabled);
}
bool vp_music_cover_get_none_mode(VideoPluginHandle* h) {
    return s_coverForceNone;
}

// ---- Music lyrics ----
bool vp_music_lyrics_build(VideoPluginHandle* h, const char* musicPath) {
    if (!musicPath) return false;
    try {
        VideoPlayer* player = (h && h->player) ? h->player : nullptr;
        s_lyrics.build(musicPath, player);
        return s_lyrics.hasLyrics();
    } catch(...) { return false; }
}
bool vp_music_lyrics_has(VideoPluginHandle* h) {
    return s_lyrics.hasLyrics();
}
bool vp_music_lyrics_synced(VideoPluginHandle* h) {
    return s_lyrics.isSynced();
}
int vp_music_lyrics_count(VideoPluginHandle* h) {
    return s_lyrics.count();
}
void vp_music_lyrics_current_line(VideoPluginHandle* h, double pos, char* buf, int buf_sz) {
    if (!buf || buf_sz <= 0) return;
    buf[0] = 0;
    try {
        std::string line = s_lyrics.currentLine(pos);
        strncpy(buf, line.c_str(), buf_sz - 1);
        buf[buf_sz - 1] = 0;
    } catch(...) {}
}
void vp_music_lyrics_line_at_offset(VideoPluginHandle* h, double pos, int offset, char* buf, int buf_sz) {
    if (!buf || buf_sz <= 0) return;
    buf[0] = 0;
    try {
        std::string line = s_lyrics.lineAtOffset(pos, offset);
        strncpy(buf, line.c_str(), buf_sz - 1);
        buf[buf_sz - 1] = 0;
    } catch(...) {}
}

// ---- Music lyrics multi-source ----
int vp_music_lyrics_source_count(VideoPluginHandle* h) {
    return s_lyrics.sourceCount();
}
void vp_music_lyrics_source_label(VideoPluginHandle* h, int idx, char* buf, int buf_sz) {
    if (!buf || buf_sz <= 0) return;
    buf[0] = 0;
    try {
        std::string label = s_lyrics.sourceLabel(idx);
        strncpy(buf, label.c_str(), buf_sz - 1);
        buf[buf_sz - 1] = 0;
    } catch(...) {}
}
int vp_music_lyrics_selected_source(VideoPluginHandle* h) {
    return s_lyrics.selectedSource();
}
void vp_music_lyrics_select_source(VideoPluginHandle* h, int idx) {
    s_lyrics.selectSource(idx);
}

} // extern "C"

// ============================================================================
// Standard fcc Plugin API — fcc_plugin_get_api()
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

static FccVideoPluginFuncs s_videoFuncs = {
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

// ============================================================================
// 音乐模式双击：三态切换 — 全屏 / 图片原尺寸 / 默认宽度(music_cover_width)
// ============================================================================
static int s_musicDisplayMode = 0; // 0=默认宽度, 1=原尺寸, 2=全屏
// 保存双击前的原始位置（用户进入音乐模式的初始面板位置）
static bool s_homeSaved = false;
static float s_homeOffsetX = 0.0f, s_homeOffsetY = 0.0f;
static float s_homeScale = 1.0f;

static void handleMusicDoubleClick() {
    if (!s_hostApi) return;

    int screenW = 0, screenH = 0;
    s_hostApi->viewer_get_screen_size(&screenW, &screenH);

    int imgW = 0, imgH = 0;
    s_hostApi->viewer_get_image_size(&imgW, &imgH);

    if (imgW <= 0 || imgH <= 0) return;

    // 从默认宽度离开时：保存当前位置作为"home"，这样用户拖动后下次恢复的是最新位置
    if (s_musicDisplayMode == 0) {
        s_homeOffsetX = s_hostApi->viewer_get_offset_x ? s_hostApi->viewer_get_offset_x() : 0.0f;
        s_homeOffsetY = s_hostApi->viewer_get_offset_y ? s_hostApi->viewer_get_offset_y() : 0.0f;
        s_homeScale = s_hostApi->viewer_get_scale ? s_hostApi->viewer_get_scale() : 1.0f;
        s_homeSaved = true;
    }

    // 三态循环: 默认宽度(0) → 原尺寸(1) → 全屏(2) → 默认宽度(0)
    s_musicDisplayMode = (s_musicDisplayMode + 1) % 3;

    float newBaseW = 0, newBaseH = 0;

    if (s_musicDisplayMode == 0) {
        // 默认宽度 (music_cover_width)
        int coverW = s_hostApi->config_get_int ?
                     s_hostApi->config_get_int("music_cover_width") : 1280;
        newBaseW = std::min((float)coverW, (float)screenW * 0.95f);
        newBaseH = newBaseW * (float)imgH / (float)imgW;
    } else if (s_musicDisplayMode == 1) {
        // 图片原尺寸（如果超出屏幕则缩放到适合）
        newBaseW = (float)imgW;
        newBaseH = (float)imgH;
        float maxW = (float)screenW * 0.95f;
        float maxH = (float)screenH * 0.82f;
        if (newBaseW > maxW || newBaseH > maxH) {
            float ratio = std::min(maxW / newBaseW, maxH / newBaseH);
            newBaseW *= ratio;
            newBaseH *= ratio;
        }
    } else {
        // 全屏：宽度填满屏幕宽度
        float maxW = (float)screenW * 0.95f;
        float ratio = maxW / (float)imgW;
        newBaseW = (float)imgW * ratio;
        newBaseH = (float)imgH * ratio;
    }
    s_hostApi->viewer_set_base_size(newBaseW, newBaseH);
    // 默认宽度：恢复双击前的初始面板位置；原尺寸：保留用户当前偏移；全屏：居中
    if (s_musicDisplayMode == 0) {
        // 恢复初始位置（直接设scale不走动画，避免动画期间offset被篡改）
        if (s_hostApi->viewer_set_scale_direct)
            s_hostApi->viewer_set_scale_direct(s_homeScale);
        else
            s_hostApi->viewer_set_scale(s_homeScale);
        s_hostApi->viewer_set_offset(s_homeOffsetX, s_homeOffsetY);
    } else if (s_musicDisplayMode == 2) {
        s_hostApi->viewer_set_scale(1.0f);
        s_hostApi->viewer_set_offset(0.0f, 0.0f);
    } else {
        // 原尺寸：保留当前偏移
        s_hostApi->viewer_set_scale(1.0f);
    }

    // 验证实际值
    float verW = 0, verH = 0;
    s_hostApi->viewer_get_base_size(&verW, &verH);

    pluginLog("[音乐] 双击: mode=%d screen=%dx%d img=%dx%d setBase=%.0fx%.0f verBase=%.0fx%.0f offset=(%.1f,%.1f)\n",
              s_musicDisplayMode, screenW, screenH, imgW, imgH,
              newBaseW, newBaseH, verW, verH,
              s_musicDisplayMode == 0 ? s_homeOffsetX : 0.0f,
              s_musicDisplayMode == 0 ? s_homeOffsetY : 0.0f);
}

static bool std_plugin_init(const FccHostApi* host) {
    s_hostApi = host;

    // Restore persisted cover "none" mode
    if (host && host->config_get_bool)
        s_coverForceNone = host->config_get_bool("musicCoverForceNone");

    // 声浪系统初始化
    if (host) {
        // 从配置加载参数
        bool awEnabled = host->config_get_bool ? host->config_get_bool("airwaveEnabled") : true;
        float awBeat = host->config_get_float ? host->config_get_float("airwaveBeatMult") : 50.0f;
        float awBass = host->config_get_float ? host->config_get_float("airwaveBassMult") : 500.0f;
        float awIdle = host->config_get_float ? host->config_get_float("airwaveIdleMult") : 1.0f;
        float awVol = host->config_get_float ? host->config_get_float("airwaveVolume") : 1.0f;
        float awDur = host->config_get_float ? host->config_get_float("airwaveDuration") : 0.5f;
        float awWL = host->config_get_float ? host->config_get_float("airwaveWavelength") : 0.4f;
        float awFreq = host->config_get_float ? host->config_get_float("airwaveFrequency") : 2.0f;

        airwave::g_airwave.setEnabled(awEnabled);
        airwave::g_airwave.setMultipliers(awBeat, awBass, awIdle);
        airwave::g_airwave.setVolume(awVol);
        airwave::g_airwave.setDuration(awDur);
        airwave::g_airwave.setWavelength(awWL);
        airwave::g_airwave.setFrequency(awFreq);
        airwave::g_airwave.setHostApi(host);

        // 声浪基础力度 = airwaveBaseForce × forceFactor
        float awBaseForce = host->config_get_float ? host->config_get_float("airwaveBaseForce") : 0.03f;
        float forceFactor = host->config_get_float ? host->config_get_float("forceFactor") : 0.001f;
        airwave::g_airwave.setBaseWindForce(awBaseForce * forceFactor);

        // GPU 初始化 (获取 DX11 device)
        if (host->get_dx11_device) {
            void* device = nullptr;
            void* context = nullptr;
            host->get_dx11_device(&device, &context);
            if (device && context) {
                airwave::g_airwave.init(device, context);
            }
        }
    }

    // Register plugin keybind actions for music cover navigation
    if (host && host->keybind_register_action && host->keybind_register_binding) {
        // Cover navigation callback
        auto coverNavCb = [](const char* actionId, void* /*userdata*/) {
            if (!s_hostApi) return;
            if (s_coverBrowser.count() <= 1) return;
            int dir = (strcmp(actionId, "music_next_cover") == 0) ? 1 : -1;
            s_coverBrowser.navigate(dir);
            // 持久化由 std_plugin_update 统一延迟处理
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
        // FCC_KEY_RIGHT=262, FCC_KEY_LEFT=263, FCC_MOD_CTRL=1, FCC_MOD_SHIFT=2
        host->keybind_register_binding(
            "music_next_cover", 0 /*FCC_INPUT_KEYBOARD*/,
            262 /*FCC_KEY_RIGHT*/, 1|2 /*Ctrl+Shift*/, "Ctrl+Shift+\xe2\x86\x92"/*→*/);
        host->keybind_register_binding(
            "music_prev_cover", 0 /*FCC_INPUT_KEYBOARD*/,
            263 /*FCC_KEY_LEFT*/, 1|2 /*Ctrl+Shift*/, "Ctrl+Shift+\xe2\x86\x90"/*←*/);

        // 声浪监控面板切换: J键
        // J键行为: 仅切换声浪面板显示/隐藏, 不影响声浪开关
        auto airwavePanelCb = [](const char* /*actionId*/, void* /*userdata*/) {
            bool panelOpen = s_hostApi && s_hostApi->config_get_bool &&
                             s_hostApi->config_get_bool("airwavePanelOpen");
            if (s_hostApi && s_hostApi->config_set_bool)
                s_hostApi->config_set_bool("airwavePanelOpen", !panelOpen);
            if (!panelOpen)
                s_airwavePanelJustOpened = true;
            pluginLog("[声浪] J键回调: 面板=%s\n", !panelOpen ? "打开" : "关闭");
        };
        host->keybind_register_action(
            "toggle_airwave_panel", "声浪监控面板", "音乐封面",
            airwavePanelCb, nullptr);
        // GLFW_KEY_J = 74, no mods
        host->keybind_register_binding(
            "toggle_airwave_panel", 0 /*FCC_INPUT_KEYBOARD*/,
            74 /*J*/, 0 /*no mods*/, "J");
    }

    // Register input callback for music mode double-click detection
    if (host && host->input_register) {
        host->input_register([](int eventType, int key, int x, int y,
                                int modifiers, void* /*userdata*/) -> bool {
            if (!s_hostApi) return false;

            // event_type 3 = mouse_down, 4 = mouse_up; key 0 = LMB
            if (key != 0) return false;
            // Only handle in music mode
            if (!s_hostApi->viewer_get_is_music ||
                !s_hostApi->viewer_get_is_music()) return false;

            if (eventType == 4) { // mouse_up (click complete)
                float now = s_hostApi->ui_get_time ? s_hostApi->ui_get_time() : 0;

                static float s_lastClickTime = 0;
                static float s_lastClickX = 0, s_lastClickY = 0;
                float prevTime = s_lastClickTime;
                s_lastClickTime = now;

                // Double-click: same position within 350ms
                bool isDouble = (now - prevTime > 0 && now - prevTime < 0.35f) &&
                                std::abs((float)x - s_lastClickX) < 10 &&
                                std::abs((float)y - s_lastClickY) < 10;
                s_lastClickX = (float)x;
                s_lastClickY = (float)y;

                if (isDouble) {
                    // Reset to avoid triple-click triggering twice
                    s_lastClickTime = 0;
                    handleMusicDoubleClick();
                    return true; // consume the event
                }
            }
            return false; // let host handle single click
        }, nullptr);
    }

    // 注册声浪面板 UI (仅音乐模式下, J键开关)
    if (host && host->ui_register_draw) {
        host->ui_register_draw([](void* /*userdata*/) {
            if (!s_hostApi) return;
            // 仅音乐模式下显示
            if (!s_hostApi->viewer_get_is_music || !s_hostApi->viewer_get_is_music())
                return;
            // 面板可见性由 airwavePanelOpen 决定 (与声浪开关独立)
            bool panelVisible = s_hostApi->config_get_bool &&
                                s_hostApi->config_get_bool("airwavePanelOpen");
            if (!panelVisible) return;
            if (!s_hostApi->ui_begin) return;

            // ── 面板定位: 跟随图片 + 可拖拽 + 边缘吸附 ──
            // 核心原理: 区分"用户拖拽面板" vs "图片移动导致跟随目标变化"
            //   记录每帧SetWindowPos设置的坐标(lastSetX/Y), 下一帧比较面板实际位置:
            //   - 实际位置 ≈ lastSet → 无人拖面板 → 继续跟随(即使图片在快速移动)
            //   - 实际位置 ≠ lastSet → 用户拖了面板 → 切换自由模式
            static float s_lastSetX = -1e9f, s_lastSetY = -1e9f;
            static bool s_userDragged = false;

            // J键刚打开: 重置到跟随模式 (面板初始位置在图片右侧)
            bool justOpened = s_airwavePanelJustOpened;
            if (s_airwavePanelJustOpened) {
                s_airwavePanelJustOpened = false;
                s_userDragged = false;
                s_lastSetX = -1e9f;
                s_lastSetY = -1e9f;
            }

            float imgX = 20, imgY = 100, imgW = 300, imgH = 400;
            if (s_hostApi->image_get_rect)
                s_hostApi->image_get_rect(&imgX, &imgY, &imgW, &imgH);
            float screenW = 1920, screenH = 1080;
            if (s_hostApi->viewer_get_screen_size) {
                int sw, sh;
                s_hostApi->viewer_get_screen_size(&sw, &sh);
                screenW = (float)sw;
                screenH = (float)sh;
            }

            // ── 面板高度跟随图片显示高度 ──
            float desiredPanelH = imgH;

            // 自动关闭: 仅在图片尺寸变化时触发 (避免静态时反复关闭)
            static float s_prevImgW = -1.0f;
            bool imgWChanged = (s_prevImgW >= 0.0f && std::abs(imgW - s_prevImgW) > 1.0f);
            s_prevImgW = imgW;

            static float s_prevImgH = -1.0f;
            bool imgHChanged = (s_prevImgH >= 0.0f && std::abs(imgH - s_prevImgH) > 1.0f);
            s_prevImgH = imgH;
            bool imgScaleChanged = imgWChanged || imgHChanged;

            const float PANEL_W = 280;
            const float PANEL_MARGIN = 8;

            // 检查水平空间: 右侧 imgX+imgW ~ screenW, 左侧 0 ~ imgX
            float rightSpace = screenW - (imgX + imgW);
            float leftSpace = imgX;
            bool horizontalFits = (rightSpace >= PANEL_W + PANEL_MARGIN) ||
                                  (leftSpace >= PANEL_W + PANEL_MARGIN);

            // 高度太小 或 水平空间不够 → 自动关闭 (仅在图片缩放变化时)
            const float PANEL_CLOSE_HEIGHT = 200.0f;
            if (imgScaleChanged && (imgH < PANEL_CLOSE_HEIGHT || !horizontalFits)) {
                if (s_hostApi->config_set_bool)
                    s_hostApi->config_set_bool("airwavePanelOpen", false);
                return;
            }

            // ── 预计算跟随位置 (在ui_begin之前, 用于消除首帧闪烁) ──
            float initPanelW = 280;
            float followX = imgX + imgW;
            float followY = imgY + imgH - desiredPanelH;
            if (followX + initPanelW > screenW) {
                followX = imgX - initPanelW - 8;
                if (followX < 4) followX = 4;
            }
            if (followY < 4) followY = 4;
            if (followY + desiredPanelH > screenH) followY = screenH - desiredPanelH - 4;

            // ui_begin: 刚打开时传入精确位置(无flag32→SetNextWindowPos在Begin内部生效, 消除首帧闪烁)
            //          正常运行时用flag32让位置由后续逻辑管理
            bool panelOpen;
            if (justOpened) {
                panelOpen = s_hostApi->ui_begin("声浪##airwave", followX, followY, 280, desiredPanelH, 2);
            } else {
                panelOpen = s_hostApi->ui_begin("声浪##airwave", 0, 0, 280, desiredPanelH, 2 | 32);
            }
            if (!panelOpen) {
                if (s_hostApi->config_set_bool)
                    s_hostApi->config_set_bool("airwavePanelOpen", false);
                return;
            }

            // 面板宽高
            float panelW = initPanelW, panelH = desiredPanelH;
            if (s_hostApi->ui_get_window_size) {
                float pw, ph;
                s_hostApi->ui_get_window_size(&pw, &ph);
                if (pw > 50) panelW = pw;
            }

            // 重新计算跟随位置 (用实际面板宽度, 因为窗口可能比初始280宽)
            followX = imgX + imgW;
            followY = imgY + imgH - panelH;  // 底部对齐
            if (followX + panelW > screenW) {
                followX = imgX - panelW - 8;
                if (followX < 4) followX = 4;
            }
            if (followY < 4) followY = 4;
            if (followY + panelH > screenH) followY = screenH - panelH - 4;

            // ── 位置管理 ──
            if (s_hostApi->ui_get_window_pos && s_hostApi->ui_set_window_pos) {
                float curWX, curWY;
                s_hostApi->ui_get_window_pos(&curWX, &curWY);

                if (!s_userDragged) {
                    // 跟随模式: 检测用户是否拖拽了面板标题栏
                    // 比较 curWX vs 上次设置的跟随位置(lastSetX), 不是当前followX
                    // → 图片移动只改变followX, 不影响curWX, 因此不会误判
                    if (s_lastSetX > -1e8f) {
                        float dx = curWX - s_lastSetX;
                        float dy = curWY - s_lastSetY;
                        if (dx * dx + dy * dy > 10 * 10)
                            s_userDragged = true;
                    }
                    if (!s_userDragged) {
                        s_hostApi->ui_set_window_pos(followX, followY);
                        s_lastSetX = followX;
                        s_lastSetY = followY;
                    }
                } else {
                    // 自由模式: 检测面板是否被拖回图片附近 → 吸附恢复跟随
                    float dx = curWX - followX;
                    float dy = curWY - followY;
                    if (dx * dx + dy * dy < 120 * 120) {
                        s_userDragged = false;
                        s_hostApi->ui_set_window_pos(followX, followY);
                        s_lastSetX = followX;
                        s_lastSetY = followY;
                    }
                }
            }

            // ── 面板高度跟随图片高度 (仅跟随模式) ──
            if (!s_userDragged && s_hostApi->ui_set_window_size) {
                s_hostApi->ui_set_window_size(panelW, desiredPanelH);
            }
            // 获取实际面板高度 (用于后续布局)
            if (s_hostApi->ui_get_window_size) {
                float pw, ph;
                s_hostApi->ui_get_window_size(&pw, &ph);
                panelH = ph;
            }

                // 声浪开关 + 恢复默认
                bool awEnabled = airwave::g_airwave.isEnabled();
                if (s_hostApi->ui_checkbox("声浪开关", &awEnabled)) {
                    airwave::g_airwave.setEnabled(awEnabled);
                    if (s_hostApi->config_set_bool)
                        s_hostApi->config_set_bool("airwaveEnabled", awEnabled);
                }
                if (s_hostApi->ui_same_line) s_hostApi->ui_same_line();
                if (s_hostApi->ui_button("恢复默认")) {
                    // 全图气动: 有线框→0, 无线框→1 (与update逻辑一致)
                    bool hasCurves = s_hostApi->physics_has_curves ? s_hostApi->physics_has_curves() : false;
                    float defIdle = hasCurves ? 0.0f : 1.0f;
                    const float defs[] = {1.0f, 0.16f, 0.4f, 2.0f, 50.0f, 100.0f, defIdle, 11.0f, 10.0f};
                    const char* keys[] = {"airwaveVolume","airwaveDuration","airwaveWavelength","airwaveFrequency","airwaveBeatMult","airwaveBassMult","airwaveIdleMult","airwaveDirection","airwaveAeroDirection"};
                    for (int i = 0; i < 9; i++)
                        if (s_hostApi->config_set_float) s_hostApi->config_set_float(keys[i], defs[i]);
                    airwave::g_airwave.setVolume(1.0f);
                    airwave::g_airwave.setDuration(0.16f);
                    airwave::g_airwave.setWavelength(0.4f);
                    airwave::g_airwave.setFrequency(2.0f);
                    airwave::g_airwave.setMultipliers(50.0f, 100.0f, defIdle);
                    airwave::g_airwave.setDirection(11.0f);
                    airwave::g_airwave.setAeroDirection(10.0f);
                }

                s_hostApi->ui_separator();

                // 声浪总体参数
                    float awVol = s_hostApi->config_get_float ? s_hostApi->config_get_float("airwaveVolume") : 1.0f;
                    if (s_hostApi->ui_slider_float("力度系数", &awVol, 0, 2)) {
                        if (s_hostApi->config_set_float) s_hostApi->config_set_float("airwaveVolume", awVol);
                        airwave::g_airwave.setVolume(awVol);
                    }
                    float awDir = s_hostApi->config_get_float ? s_hostApi->config_get_float("airwaveDirection") : 11.0f;
                    if (s_hostApi->ui_slider_float("力度方向", &awDir, 0, 12)) {
                        if (s_hostApi->config_set_float) s_hostApi->config_set_float("airwaveDirection", awDir);
                        airwave::g_airwave.setDirection(awDir);
                    }
                    float awDur = s_hostApi->config_get_float ? s_hostApi->config_get_float("airwaveDuration") : 0.16f;
                    if (s_hostApi->ui_slider_float("持续时间", &awDur, 0, 0.5f)) {
                        if (s_hostApi->config_set_float) s_hostApi->config_set_float("airwaveDuration", awDur);
                        airwave::g_airwave.setDuration(awDur);
                    }
                    float awWL = s_hostApi->config_get_float ? s_hostApi->config_get_float("airwaveWavelength") : 0.4f;
                    if (s_hostApi->ui_slider_float("波纹波长", &awWL, 0.01f, 2.0f)) {
                        if (s_hostApi->config_set_float) s_hostApi->config_set_float("airwaveWavelength", awWL);
                        airwave::g_airwave.setWavelength(awWL);
                    }
                    float awFreq = s_hostApi->config_get_float ? s_hostApi->config_get_float("airwaveFrequency") : 2.0f;
                    if (s_hostApi->ui_slider_float("波纹频率", &awFreq, 0, 10)) {
                        if (s_hostApi->config_set_float) s_hostApi->config_set_float("airwaveFrequency", awFreq);
                        airwave::g_airwave.setFrequency(awFreq);
                    }

                    s_hostApi->ui_separator();

                    // 力度倍率设置
                    float beatMult = s_hostApi->config_get_float ? s_hostApi->config_get_float("airwaveBeatMult") : 50.0f;
                    if (s_hostApi->ui_slider_float("律动力度", &beatMult, 0, 100)) {
                        if (s_hostApi->config_set_float) s_hostApi->config_set_float("airwaveBeatMult", beatMult);
                    }
                    float bassMult = s_hostApi->config_get_float ? s_hostApi->config_get_float("airwaveBassMult") : 100.0f;
                    if (s_hostApi->ui_slider_float("重低音力度", &bassMult, 0, 200)) {
                        if (s_hostApi->config_set_float) s_hostApi->config_set_float("airwaveBassMult", bassMult);
                    }
                    // 全图气动: 始终可调, 有线框默认0但允许用户手动改
                    float idleMult = s_hostApi->config_get_float ? s_hostApi->config_get_float("airwaveIdleMult") : 1.0f;
                    if (s_hostApi->ui_slider_float("全图气动", &idleMult, 0, 2)) {
                        if (s_hostApi->config_set_float)
                            s_hostApi->config_set_float("airwaveIdleMult", idleMult);
                    }
                    float awAeroDir = s_hostApi->config_get_float ? s_hostApi->config_get_float("airwaveAeroDirection") : 10.0f;
                    if (s_hostApi->ui_slider_float("气动方向", &awAeroDir, 0, 12)) {
                        if (s_hostApi->config_set_float) s_hostApi->config_set_float("airwaveAeroDirection", awAeroDir);
                        airwave::g_airwave.setAeroDirection(awAeroDir);
                    }
                    airwave::g_airwave.setMultipliers(beatMult, bassMult, idleMult);

                    s_hostApi->ui_separator();

                    // 实时曲线图 — 自适应高度: 单个曲线 min 8px, max 120px
                    // 高度不够(单曲线<8px) → 隐藏所有曲线图, 仅保留控制面板
                    bool showCurves = false;
                    float plotH = 0;
                    int histCount = airwave::g_airwave.getHistoryCount();
                    int histOff = airwave::g_airwave.getHistoryOffset();

                    if (s_hostApi->ui_get_content_region_avail) {
                        float availW, availH;
                        s_hostApi->ui_get_content_region_avail(&availW, &availH);
                        float reservedBottom = 30.0f; // 律动/重低音指示器
                        float usableH = availH - reservedBottom;
                        plotH = usableH / 3.0f;
                        if (plotH > 120.0f) plotH = 120.0f;
                        if (plotH >= 8.0f) showCurves = true;
                    }

                    if (showCurves && s_hostApi->ui_plot_lines_sized) {
                        // 顺序: 声浪力度(上) → 低音能量(中) → 综合强度(下)

                        // 声浪力度: 自动scale
                        float maxForce = 0;
                        for (int i = 0; i < histCount; i++)
                            maxForce = std::max(maxForce, airwave::g_airwave.getForceHistory()[i]);
                        if (maxForce < 1e-10f) maxForce = 1e-5f;
                        s_hostApi->ui_plot_lines_sized("声浪力度", airwave::g_airwave.getForceHistory(),
                                                 histCount, 0.0f, maxForce * 1.2f, nullptr, histOff, plotH);

                        // 低音能量: scale自动找最大值
                        float maxBass = 0;
                        for (int i = 0; i < histCount; i++)
                            maxBass = std::max(maxBass, airwave::g_airwave.getBassHistory()[i]);
                        if (maxBass < 1e-10f) maxBass = 1e-4f;
                        s_hostApi->ui_plot_lines_sized("低音能量", airwave::g_airwave.getBassHistory(),
                                                 histCount, 0.0f, maxBass * 1.2f, nullptr, histOff, plotH);

                        s_hostApi->ui_plot_lines_sized("综合强度", airwave::g_airwave.getIntensityHistory(),
                                                 histCount, 0.0f, 1.0f, nullptr, histOff, plotH);
                    } else if (showCurves && s_hostApi->ui_plot_lines) {
                        // 回退: 旧API固定高度
                        // 声浪力度
                        float maxForce = 0;
                        for (int i = 0; i < histCount; i++)
                            maxForce = std::max(maxForce, airwave::g_airwave.getForceHistory()[i]);
                        if (maxForce < 1e-10f) maxForce = 1e-5f;
                        s_hostApi->ui_plot_lines("声浪力度", airwave::g_airwave.getForceHistory(),
                                                 histCount, 0.0f, maxForce * 1.2f, nullptr, histOff);

                        // 低音能量
                        float maxBass = 0;
                        for (int i = 0; i < histCount; i++)
                            maxBass = std::max(maxBass, airwave::g_airwave.getBassHistory()[i]);
                        if (maxBass < 1e-10f) maxBass = 1e-4f;
                        s_hostApi->ui_plot_lines("低音能量", airwave::g_airwave.getBassHistory(),
                                                 histCount, 0.0f, maxBass * 1.2f, nullptr, histOff);

                        s_hostApi->ui_plot_lines("综合强度", airwave::g_airwave.getIntensityHistory(),
                                                 histCount, 0.0f, 1.0f, nullptr, histOff);
                    }

                    // 事件指示器: 律动 / 重低音 固定位置并排显示
                    // 有事件→亮色, 无事件→暗色 (0.3秒平滑消退)
                    // 独立检测beatFlag和bassBurstFlag, 不再互斥
                    static double s_beatFlashTime = -10;
                    static double s_bassFlashTime = -10;
                    airwave::AnalysisResult aw = airwave::g_airwave.getAnalysis();
                    double nowT = s_hostApi->ui_get_time ? s_hostApi->ui_get_time() : 0;
                    if (aw.beatFlag)
                        s_beatFlashTime = nowT;
                    if (aw.bassBurstFlag)
                        s_bassFlashTime = nowT;

                    float beatAlpha = std::max(0.0f, 1.0f - (float)(nowT - s_beatFlashTime) / 0.3f);
                    float bassAlpha = std::max(0.0f, 1.0f - (float)(nowT - s_bassFlashTime) / 0.3f);
                    // 律动: 暗→亮 (0.2*0.4=暗灰 → 0.2*1=青蓝)
                    s_hostApi->ui_text_colored(0.2f * (0.4f + 0.6f * beatAlpha),
                                                0.8f * (0.4f + 0.6f * beatAlpha),
                                                1.0f * (0.4f + 0.6f * beatAlpha), 1.0f, "律动");
                    if (s_hostApi->ui_same_line) s_hostApi->ui_same_line();
                    // 重低音: 暗→亮 (1.0*0.4=暗红 → 1.0*1=红)
                    s_hostApi->ui_text_colored(1.0f * (0.4f + 0.6f * bassAlpha),
                                                0.2f * (0.4f + 0.6f * bassAlpha),
                                                0.1f * (0.4f + 0.6f * bassAlpha), 1.0f, "重低音");

                s_hostApi->ui_end();
        }, nullptr);
    }

    return true;
}
static void std_plugin_shutdown() {
    airwave::g_airwave.shutdown();
    s_hostApi = nullptr;
}
static void std_plugin_update(double curTime) {
    if (!s_hostApi) return;
    static int s_lastSentIdx = -2;
    static std::string s_lastMusicPath;
    static uint32_t s_lastBuildGen = 0;
    static std::string s_lastFingerprint;  // 上次实际送显的封面指纹

    int curIdx = s_coverBrowser.index();
    int curCount = s_coverBrowser.count();
    uint32_t curBuildGen = s_coverBrowser.buildGen();

    static int s_lastCount = -1;
    static std::string s_lastCoverPath;
    std::string curLabel = s_coverBrowser.label();
    std::string curMusicPath = s_coverBrowser.lastPath();
    bool pathChanged = (curMusicPath != s_lastMusicPath);
    bool buildChanged = (curBuildGen != s_lastBuildGen);
    bool listChanged = (curCount != s_lastCount) || (curLabel != s_lastCoverPath);
    bool needUpdate = (curIdx != s_lastSentIdx) || listChanged || pathChanged || buildChanged;

    // 切歌后恢复用户上次查看的封面
    if ((pathChanged || buildChanged) && !curMusicPath.empty() && curCount > 1) {
        // 检查切歌前实际显示的封面是否为 fcc.jpg
        // 注意：build() 会 reset() 将 m_idx 清零，此时 curLabel 已是新歌曲的第一张封面，
        // 不能用 curLabel 判断切歌前的状态，必须用 s_lastFingerprint 追溯
        bool wasFccJpg = (s_lastFingerprint == "fcc.jpg");
        if (s_coverForceNone || wasFccJpg) {
            // "无"/默认封面模式：切歌时始终选中 fcc.jpg，不恢复上次封面
            if (s_coverBrowser.navigateToLabel("fcc.jpg")) {
                pluginLog("[封面] none模式: 切歌选中 fcc.jpg\n");
                curIdx = s_coverBrowser.index();
                curLabel = s_coverBrowser.label();
                needUpdate = true;
                if (s_hostApi->sync_music_overlay)
                    s_hostApi->sync_music_overlay();
            }
        } else if (s_hostApi->get_music_cover_label) {
            char savedLabel[256];
            bool found = s_hostApi->get_music_cover_label(curMusicPath.c_str(), savedLabel, sizeof(savedLabel));
            pluginLog("[封面] 恢复检查: pathChg=%d buildChg=%d path='%s' found=%d label='%s'\n",
                      (int)pathChanged, (int)buildChanged, curMusicPath.c_str(), (int)found,
                      found ? savedLabel : "(none)");
            if (found) {
                if (s_coverBrowser.navigateToLabel(savedLabel)) {
                    pluginLog("[封面] 恢复上次封面: '%s'\n", savedLabel);
                    curIdx = s_coverBrowser.index();
                    curLabel = s_coverBrowser.label();
                    needUpdate = true;
                    // 封面已恢复 → 通知本体更新 overlay key + 旋转状态
                    if (s_hostApi->sync_music_overlay)
                        s_hostApi->sync_music_overlay();
                }
            }
        }
    }

    if (curCount >= 1) {
        if (needUpdate) {
            // 指纹对比：如果新封面与当前显示的封面完全相同，跳过切图流程
            const std::string& curFp = s_coverBrowser.fingerprint();
            if (!s_lastFingerprint.empty() && curFp == s_lastFingerprint) {
                pluginLog("[封面] 跳过切图(相同封面): fp='%s' idx=%d label='%s' path='%s'\n",
                          curFp.c_str(), curIdx, curLabel.c_str(), curMusicPath.c_str());
                // 封面像素未变，但 label/path 可能变了 → 仍需同步 overlay key
                // 以确保正确的物理曲线(.fcc.json)被加载
                if (s_hostApi->sync_music_overlay)
                    s_hostApi->sync_music_overlay();
                if (!curMusicPath.empty() && !curLabel.empty()) {
                    s_pendingSaveLabel.first = curMusicPath;
                    s_pendingSaveLabel.second = curLabel;
                    s_saveLabelTimer = 1.0;
                }
                s_lastSentIdx = curIdx;
                s_lastCount = curCount;
                s_lastCoverPath = curLabel;
                s_lastMusicPath = curMusicPath;
                s_lastBuildGen = curBuildGen;
            } else {
                const uint8_t* px = nullptr;
                int w = 0, h = 0;
                if (s_coverBrowser.getPixels(&px, &w, &h) && px && w > 0 && h > 0) {
                    s_hostApi->set_display_override(px, w, h);
                    s_coverOverrideActive = true;
                    s_lastFingerprint = curFp;
                    pluginLog("[封面] 更新封面: idx=%d gen=%d pathChg=%d buildChg=%d label='%s' path='%s' %dx%d\n",
                              curIdx, curBuildGen, (int)pathChanged, (int)buildChanged,
                              curLabel.c_str(), curMusicPath.c_str(), w, h);
                    // 同步 overlay key: 更新 g_overlay.currentImage 为封面对应的 key
                    // → 触发 checkSoftBodyRebuild() 从 .fcc.json 加载物理曲线
                    // → 柔体重建 → 声浪 physics_set_direct_wind 才能生效
                    if (s_hostApi->sync_music_overlay)
                        s_hostApi->sync_music_overlay();
                    if (!curMusicPath.empty() && !curLabel.empty()) {
                        s_pendingSaveLabel.first = curMusicPath;
                        s_pendingSaveLabel.second = curLabel;
                        s_saveLabelTimer = 1.0;
                    }
                    // 成功才更新跟踪变量：避免 getPixels 失败时 display override 永远不更新
                    s_lastSentIdx = curIdx;
                    s_lastCount = curCount;
                    s_lastCoverPath = curLabel;
                    s_lastMusicPath = curMusicPath;
                    s_lastBuildGen = curBuildGen;
                } else {
                    pluginLog("[封面] getPixels失败: idx=%d gen=%d count=%d (不更新跟踪变量，下帧重试)\n",
                              curIdx, curBuildGen, curCount);
                    // 不更新 s_lastMusicPath/s_lastBuildGen，下一帧自动重试
                }
            }
        }
    } else if (s_coverOverrideActive) {
        s_hostApi->clear_display_override();
        s_coverOverrideActive = false;
        s_lastSentIdx = -2;
        s_lastMusicPath.clear();
        s_lastBuildGen = 0;
        s_lastFingerprint.clear();
    }

    // ── 歌词重试：mpv metadata可能延迟可用 ──
    if (s_lyrics.needsRetry() && s_activeHandle && s_activeHandle->player) {
        s_lyrics.tryEmbedded(s_activeHandle->player);
    }

    // ── 声浪系统更新 ──
    // 仅在音乐模式下运行 (有音频播放器且当前为音乐模式)
    static std::string s_lastAirwavePath;
    static double s_lastUpdateTime = 0;
    static float s_airwaveAccumulator = 0;
    static bool s_prevPanelOpen = false;
    if (s_hostApi && s_hostApi->viewer_get_is_music && s_hostApi->viewer_get_is_music()) {
        // 检测airwavePanelOpen变化: false→true时设置justOpened标记(重置面板跟随位置)
        if (s_hostApi->config_get_bool) {
            bool curPanelOpen = s_hostApi->config_get_bool("airwavePanelOpen");
            if (curPanelOpen && !s_prevPanelOpen) {
                s_airwavePanelJustOpened = true;
            }
            s_prevPanelOpen = curPanelOpen;
        }
        // 每帧从g_config同步参数到声浪系统（设置窗口中的修改也生效）
        if (s_hostApi->config_get_float && s_hostApi->config_get_bool) {
            airwave::g_airwave.setEnabled(s_hostApi->config_get_bool("airwaveEnabled"));
            airwave::g_airwave.setVolume(s_hostApi->config_get_float("airwaveVolume"));
            airwave::g_airwave.setDuration(s_hostApi->config_get_float("airwaveDuration"));
            airwave::g_airwave.setWavelength(s_hostApi->config_get_float("airwaveWavelength"));
            airwave::g_airwave.setFrequency(s_hostApi->config_get_float("airwaveFrequency"));
            // 全图气动(idleMult): 直接使用g_config值
            // idleMult的自动默认逻辑由setCurrentImage统一处理:
            //   - 有线框 + 无持久化声浪设置 → idleMult=0
            //   - 用户修改面板slider → 持久化到.fcc.json, 切回时恢复
            float idleMult = s_hostApi->config_get_float("airwaveIdleMult");
            airwave::g_airwave.setMultipliers(
                s_hostApi->config_get_float("airwaveBeatMult"),
                s_hostApi->config_get_float("airwaveBassMult"),
                idleMult);
            // 声浪基础力度 = airwaveBaseForce × forceFactor
            float awBaseForce = s_hostApi->config_get_float("airwaveBaseForce");
            float forceFactor = s_hostApi->config_get_float("forceFactor");
            airwave::g_airwave.setBaseWindForce(awBaseForce * forceFactor);
            airwave::g_airwave.setDirection(s_hostApi->config_get_float("airwaveDirection"));
            airwave::g_airwave.setAeroDirection(s_hostApi->config_get_float("airwaveAeroDirection"));
        }

        // 获取当前播放器状态
        if (s_activeHandle && s_activeHandle->player) {
            bool isPaused = false;
            try { isPaused = s_activeHandle->player->isPaused(); } catch(...) {}

            // 获取当前音乐文件路径
            const char* curSource = nullptr;
            if (s_hostApi->get_current_file_path)
                curSource = s_hostApi->get_current_file_path();

            if (curSource && !isPaused) {
                std::string musicPath(curSource);
                // 文件变化时重新解码
                if (musicPath != s_lastAirwavePath) {
                    s_lastAirwavePath = musicPath;
                    airwave::g_airwave.loadMusic(musicPath);
                }

                // 每帧更新声浪 (获取播放位置)
                double playPos = 0;
                try { playPos = s_activeHandle->player->position(); } catch(...) {}

                // 固定60Hz更新声浪, 与渲染帧率完全解耦
                // 原因: GPU分析readback在高fps下stall; 能量导数随fps变化
                double curTime = s_hostApi->ui_get_time ? s_hostApi->ui_get_time() : 0;
                float frameDt = (s_lastUpdateTime > 0)
                    ? std::clamp((float)(curTime - s_lastUpdateTime), 0.001f, 0.1f)
                    : 1.0f / 60.0f;
                s_lastUpdateTime = curTime;

                constexpr float AIRWAVE_FIXED_DT = 1.0f / 60.0f;
                s_airwaveAccumulator += frameDt;
                // 封顶累加器：防止卡顿后级联（每次卡顿都积攒大量待执行步数）
                if (s_airwaveAccumulator > AIRWAVE_FIXED_DT * 4)
                    s_airwaveAccumulator = AIRWAVE_FIXED_DT * 2;
                int maxSteps = 4; // 限制最大追赶步数, 防止卡顿后连续触发
                while (s_airwaveAccumulator >= AIRWAVE_FIXED_DT && maxSteps-- > 0) {
                    s_airwaveAccumulator -= AIRWAVE_FIXED_DT;
                    airwave::g_airwave.update(playPos, AIRWAVE_FIXED_DT);
                }
            } else {
                // 暂停时: 关闭直接风力, 但仍需处理cloth override状态变化
                if (s_hostApi->physics_set_direct_wind)
                    s_hostApi->physics_set_direct_wind(false, 0, 0, 0, 0);
                // 暂停时也调用update以处理cloth override (idleMult=0时关闭布料)
                airwave::g_airwave.update(0.0, 0.0f);
            }
        }
    } else {
        // 非音乐模式: 关闭直接风力+布料风力, 恢复布料override和forceDisable, 清除路径
        if (s_hostApi && s_hostApi->physics_set_direct_wind)
            s_hostApi->physics_set_direct_wind(false, 0, 0, 0, 0);
        if (s_hostApi && s_hostApi->physics_set_cloth_wind)
            s_hostApi->physics_set_cloth_wind(false, 0, 0);
        // 恢复布料override和forceDisable (airwave不活跃时应该恢复原状)
        airwave::g_airwave.restoreClothOverride();
        if (s_hostApi && s_hostApi->physics_set_cloth_force_disable)
            s_hostApi->physics_set_cloth_force_disable(false);
        s_lastAirwavePath.clear();
        s_lastUpdateTime = 0;
        s_airwaveAccumulator = 0;
    }

    // 延迟持久化封面标签
    if (s_saveLabelTimer > 0) {
        s_saveLabelTimer -= curTime - s_lastPluginUpdateTime;
        s_lastPluginUpdateTime = curTime;
        if (s_saveLabelTimer <= 0) {
            s_saveLabelTimer = 0;
            if (s_hostApi->set_music_cover_label && !s_pendingSaveLabel.first.empty())
                s_hostApi->set_music_cover_label(s_pendingSaveLabel.first.c_str(),
                                                 s_pendingSaveLabel.second.c_str());
            s_pendingSaveLabel.first.clear();
            s_pendingSaveLabel.second.clear();
        }
    } else {
        s_lastPluginUpdateTime = curTime;
    }
}

static FccPluginApi s_pluginApi = {
    FCC_PLUGIN_API_VERSION,
    FCC_CAT_VIDEO,
    "mpv_player",
    "MPV-based video playback plugin (standard API)",
    std_plugin_init,
    std_plugin_shutdown,
    std_plugin_update,
    &s_videoFuncs,
    nullptr,  // handle_command (mpv doesn't handle CLI subcommands)
    {nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr}
};

extern "C" {
const FccPluginApi* fcc_plugin_get_api(void) {
    return &s_pluginApi;
}
} // extern "C"
