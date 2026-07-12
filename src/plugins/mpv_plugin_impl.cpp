// ============================================================================
// icc MPV Plugin Implementation — wraps VideoPlayer with C API
// This file is compiled into icc_mpv_plugin.dll
// ============================================================================
#include "mpv_plugin_api.h"
#include "video_player.h"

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
    if (h->player) {
        h->player->shutdown();
        delete h->player;
    }
    delete h;
}

bool vp_init(VideoPluginHandle* h, bool useDx11) {
    if (!h || !h->player) return false;
    return h->player->init(useDx11);
}

void vp_shutdown(VideoPluginHandle* h) {
    if (!h || !h->player) return;
    h->player->shutdown();
}

bool vp_load_file(VideoPluginHandle* h, const char* path, double startTime, bool startPaused) {
    if (!h || !h->player || !path) return false;
    return h->player->loadFile(path, startTime, startPaused);
}

bool vp_render_to_fbo(VideoPluginHandle* h, unsigned int fbo, int w, int hgt) {
    if (!h || !h->player) return false;
    return h->player->renderToFBO(fbo, w, hgt);
}

bool vp_render_to_sw(VideoPluginHandle* h, uint8_t* outPixels, int w, int hgt) {
    if (!h || !h->player) return false;
    return h->player->renderToSW(outPixels, w, hgt);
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
    if (h && h->player) h->player->setVolume(vol);
}

int vp_volume(VideoPluginHandle* h) {
    return h && h->player ? h->player->volume() : 0;
}

void vp_seek(VideoPluginHandle* h, double seconds) {
    if (h && h->player) h->player->seek(seconds);
}

void vp_seek_relative(VideoPluginHandle* h, double delta) {
    if (h && h->player) h->player->seekRelative(delta);
}

void vp_set_speed(VideoPluginHandle* h, double speed) {
    if (h && h->player) h->player->setSpeed(speed);
}

double vp_speed(VideoPluginHandle* h) {
    return h && h->player ? h->player->speed() : 1.0;
}

void vp_toggle_pause(VideoPluginHandle* h) {
    if (h && h->player) h->player->togglePause();
}

void vp_set_paused(VideoPluginHandle* h, bool paused) {
    if (h && h->player) h->player->setPaused(paused);
}

bool vp_is_paused(VideoPluginHandle* h) {
    return h && h->player ? h->player->isPaused() : false;
}

double vp_duration(VideoPluginHandle* h) {
    return h && h->player ? h->player->duration() : 0;
}

double vp_position(VideoPluginHandle* h) {
    return h && h->player ? h->player->position() : 0;
}

void vp_set_loop(VideoPluginHandle* h, bool loop) {
    if (h && h->player) h->player->setLoop(loop);
}

bool vp_loop(VideoPluginHandle* h) {
    return h && h->player ? h->player->loop() : true;
}

// ---- Track list ----
int vp_track_count(VideoPluginHandle* h) {
    if (!h || !h->player) return 0;
    // query track-list/count via mpv directly
    return h->player->trackCount();
}

bool vp_track_info(VideoPluginHandle* h, int idx,
                   char* type, int type_sz, int* id,
                   char* title, int title_sz, char* lang, int lang_sz, bool* selected) {
    if (!h || !h->player) return false;
    return h->player->trackInfo(idx, type, type_sz, id, title, title_sz, lang, lang_sz, selected);
}

void vp_set_sid(VideoPluginHandle* h, int id) {
    if (h && h->player) h->player->setSid(id);
}
int vp_get_sid(VideoPluginHandle* h) {
    return h && h->player ? h->player->getSid() : 0;
}
void vp_set_aid(VideoPluginHandle* h, int id) {
    if (h && h->player) h->player->setAid(id);
}
int vp_get_aid(VideoPluginHandle* h) {
    return h && h->player ? h->player->getAid() : 0;
}

int vp_audio_channels(VideoPluginHandle* h) {
    return h && h->player ? h->player->getAudioChannels() : 2;
}
void vp_set_audio_channels(VideoPluginHandle* h, const char* mode) {
    if (h && h->player) h->player->setAudioChannels(mode);
}
void vp_audio_channel_mode(VideoPluginHandle* h, char* buf, int buf_sz) {
    if (!h || !h->player || !buf || buf_sz <= 0) { if (buf && buf_sz>0) buf[0]=0; return; }
    auto s = h->player->getAudioChannelMode();
    strncpy(buf, s.c_str(), buf_sz-1); buf[buf_sz-1]=0;
}

} // extern "C"
