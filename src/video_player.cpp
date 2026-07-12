// ============================================================================
// icc VideoPlayer — persistent libmpv instance
// ============================================================================

#include "video_player.h"
#include "log.h"

#include <cstdio>
#include <cstring>
#include <cmath>
#include <chrono>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <GL/gl.h>
static PROC(APIENTRY* p_wglGetProcAddress)(LPCSTR) = nullptr;
#endif

#include "mpv/client.h"
#include "mpv/render.h"
#include "mpv/render_gl.h"

VideoPlayer::VideoPlayer() {}
VideoPlayer::~VideoPlayer() { shutdown(); }

void* VideoPlayer::s_getProcAddress(void* ctx, const char* name) {
#ifdef _WIN32
    if (!p_wglGetProcAddress) {
        HMODULE hOpenGL = GetModuleHandleW(L"opengl32.dll");
        if (hOpenGL)
            p_wglGetProcAddress = (PROC(APIENTRY*)(LPCSTR))GetProcAddress(hOpenGL, "wglGetProcAddress");
    }
    if (p_wglGetProcAddress) {
        PROC p = p_wglGetProcAddress(name);
        if (p) return (void*)p;
    }
    HMODULE hOpenGL = GetModuleHandleW(L"opengl32.dll");
    if (hOpenGL) {
        PROC p = GetProcAddress(hOpenGL, name);
        if (p) return (void*)p;
    }
    return nullptr;
#else
    return nullptr;
#endif
}

void VideoPlayer::s_updateCallback(void* ctx) {
    VideoPlayer* self = (VideoPlayer*)ctx;
    self->m_needRender.store(true);
}

bool VideoPlayer::init() {
    if (m_mpv) return true;

    m_mpv = mpv_create();
    if (!m_mpv) { dbgPrint("[视频] mpv_create 失败\n"); return false; }

    mpv_set_option_string(m_mpv, "vo", "libmpv");
#ifdef ICC_USE_DX11
    mpv_set_option_string(m_mpv, "hwdec", "auto-copy");
    mpv_set_option_string(m_mpv, "gpu-api", "auto");
    mpv_set_option_string(m_mpv, "gpu-context", "auto");
    mpv_set_option_string(m_mpv, "vd-lavc-threads", "4");
#else
    mpv_set_option_string(m_mpv, "hwdec", "auto-safe");
    mpv_set_option_string(m_mpv, "gpu-api", "opengl");
    mpv_set_option_string(m_mpv, "gpu-context", "opengl");
#endif
    mpv_set_option_string(m_mpv, "terminal", "no");
    mpv_set_option_string(m_mpv, "osc", "no");
    mpv_set_option_string(m_mpv, "osd-bar", "no");
    mpv_set_option_string(m_mpv, "input-default-bindings", "no");
    mpv_set_option_string(m_mpv, "input-builtin-bindings", "no");
    mpv_set_option_string(m_mpv, "input-vo-keyboard", "no");
    mpv_set_option_string(m_mpv, "config", "no");
    mpv_set_option_string(m_mpv, "load-scripts", "no");
    mpv_set_option_string(m_mpv, "keep-open", "yes");
    mpv_set_option_string(m_mpv, "video-sync", "audio");
    mpv_set_option_string(m_mpv, "audio-pitch-correction", "yes");
    mpv_set_option_string(m_mpv, "hr-seek", "yes");
    mpv_set_option_string(m_mpv, "video-timing-offset", "0");
    mpv_set_option_string(m_mpv, "loop-file", "inf");
    mpv_set_option_string(m_mpv, "audio-wait-open", "1");

    int err = mpv_initialize(m_mpv);
    if (err < 0) {
        dbgPrint("[视频] mpv_initialize 失败: %s\n", mpv_error_string(err));
        mpv_destroy(m_mpv);
        m_mpv = nullptr;
        return false;
    }

#ifdef ICC_USE_DX11
    {
        mpv_render_param params[] = {
            {MPV_RENDER_PARAM_API_TYPE, (void*)MPV_RENDER_API_TYPE_SW},
            {MPV_RENDER_PARAM_INVALID, nullptr}
        };
        err = mpv_render_context_create(&m_mpvGl, m_mpv, params);
    }
#else
    {
        mpv_opengl_init_params glInit = { VideoPlayer::s_getProcAddress, nullptr };
        mpv_render_param params[] = {
            {MPV_RENDER_PARAM_API_TYPE, (void*)MPV_RENDER_API_TYPE_OPENGL},
            {MPV_RENDER_PARAM_OPENGL_INIT_PARAMS, &glInit},
            {MPV_RENDER_PARAM_INVALID, nullptr}
        };
        err = mpv_render_context_create(&m_mpvGl, m_mpv, params);
    }
#endif
    if (err < 0) {
        dbgPrint("[视频] render_context_create 失败: %s\n", mpv_error_string(err));
        mpv_terminate_destroy(m_mpv);
        m_mpv = nullptr;
        return false;
    }

    mpv_render_context_set_update_callback(m_mpvGl, VideoPlayer::s_updateCallback, this);

    mpv_observe_property(m_mpv, 1, "time-pos", MPV_FORMAT_DOUBLE);
    mpv_observe_property(m_mpv, 2, "duration", MPV_FORMAT_DOUBLE);
    mpv_observe_property(m_mpv, 3, "speed", MPV_FORMAT_DOUBLE);
    mpv_observe_property(m_mpv, 4, "width", MPV_FORMAT_INT64);
    mpv_observe_property(m_mpv, 5, "height", MPV_FORMAT_INT64);
    mpv_observe_property(m_mpv, 6, "aid", MPV_FORMAT_FLAG);

    dbgPrint("[视频] 持久 mpv 已初始化\n");
    return true;
}

void VideoPlayer::shutdown() {
    if (m_mpvGl) {
        mpv_render_context_set_update_callback(m_mpvGl, nullptr, nullptr);
        mpv_render_context_free(m_mpvGl);
        m_mpvGl = nullptr;
    }
    if (m_mpv) {
        mpv_terminate_destroy(m_mpv);
        m_mpv = nullptr;
    }
}

bool VideoPlayer::loadFile(const std::string& path, double startTime, bool startPaused) {
    if (!m_mpv) return false;

    m_frameW = 0;
    m_frameH = 0;
    m_position = 0;
    m_fileLoaded = false;
    m_firstFrameReady = false;
    m_videoReconfigured = false;
    m_paused = false;
    m_pendingSeek = startTime;
    m_pendingPause = startPaused;

    int unpause = 0;
    mpv_set_property(m_mpv, "pause", MPV_FORMAT_FLAG, &unpause);

    char volStr[16]; snprintf(volStr, sizeof(volStr), "%d", m_volume);
    mpv_set_property_string(m_mpv, "volume", volStr);
    char spdStr[16]; snprintf(spdStr, sizeof(spdStr), "%.3f", m_speed);
    mpv_set_property_string(m_mpv, "speed", spdStr);

    const char* cmd[] = {"loadfile", path.c_str(), nullptr};
    int err = mpv_command(m_mpv, cmd);
    if (err < 0) {
        dbgPrint("[视频] loadfile 失败: %s\n", mpv_error_string(err));
        return false;
    }

    m_needRender.store(true);
    m_fileChanged = true;
    dbgPrint("[视频] loadFile: %s\n", path.c_str());
    return true;
}

static void processMpvEvents(VideoPlayer* self, mpv_handle* mpv,
                             int& frameW, int& frameH,
                             double& position, double& duration,
                             double& speed, bool& hasVideo, bool& hasAudio,
                             bool& fileLoaded, bool& videoReconfigured,
                             double& pendingSeek, bool& pendingPause,
                             bool& paused) {
    while (mpv) {
        mpv_event* event = mpv_wait_event(mpv, 0);
        if (event->event_id == MPV_EVENT_NONE) break;

        if (event->event_id == MPV_EVENT_FILE_LOADED) {
            fileLoaded = true;
            if (pendingPause) {
                int flag = 1;
                mpv_set_property(mpv, "pause", MPV_FORMAT_FLAG, &flag);
                paused = true;
                pendingPause = false;
            }
        }
        else if (event->event_id == MPV_EVENT_VIDEO_RECONFIG) {
            videoReconfigured = true;
        }
        else if (event->event_id == MPV_EVENT_PROPERTY_CHANGE) {
            mpv_event_property* prop = (mpv_event_property*)event->data;
            if (strcmp(prop->name, "time-pos") == 0 && prop->format == MPV_FORMAT_DOUBLE)
                position = *(double*)prop->data;
            else if (strcmp(prop->name, "duration") == 0 && prop->format == MPV_FORMAT_DOUBLE) {
                duration = *(double*)prop->data;
                if (pendingSeek >= 0 && duration > 0) {
                    if (pendingSeek < duration) {
                        char cmd[64]; snprintf(cmd, sizeof(cmd), "%.3f", pendingSeek);
                        const char* seekCmd[] = {"seek", cmd, "absolute+exact", nullptr};
                        mpv_command_async(mpv, 0, seekCmd);
                    }
                    pendingSeek = -1.0;
                }
            }
            else if (strcmp(prop->name, "speed") == 0 && prop->format == MPV_FORMAT_DOUBLE)
                speed = *(double*)prop->data;
            else if (strcmp(prop->name, "width") == 0 && prop->format == MPV_FORMAT_INT64) {
                frameW = (int)*(int64_t*)prop->data;
                hasVideo = true;
            }
            else if (strcmp(prop->name, "height") == 0 && prop->format == MPV_FORMAT_INT64)
                frameH = (int)*(int64_t*)prop->data;
            else if (strcmp(prop->name, "aid") == 0 && prop->format == MPV_FORMAT_FLAG)
                hasAudio = *(int*)prop->data;
        }
    }
}

bool VideoPlayer::renderToFBO(unsigned int fbo, int w, int h) {
    if (!m_mpvGl || !m_mpv) return false;

    processMpvEvents(this, m_mpv, m_frameW, m_frameH, m_position, m_duration,
                     m_speed, m_hasVideo, m_hasAudio, m_fileLoaded, m_videoReconfigured,
                     m_pendingSeek, m_pendingPause, m_paused);

    bool rendered = false;
    uint64_t flags = mpv_render_context_update(m_mpvGl);
    if (flags & MPV_RENDER_UPDATE_FRAME) {
        mpv_opengl_fbo mpvFbo;
        mpvFbo.fbo = (int)fbo;
        mpvFbo.w = w;
        mpvFbo.h = h;
        mpvFbo.internal_format = 0;
        int flipY = 0;
        mpv_render_param renderParams[] = {
            {MPV_RENDER_PARAM_OPENGL_FBO, &mpvFbo},
            {MPV_RENDER_PARAM_FLIP_Y, &flipY},
            {MPV_RENDER_PARAM_INVALID, nullptr}
        };
        mpv_render_context_render(m_mpvGl, renderParams);
        if (m_fileLoaded && m_frameW > 0 && m_frameH > 0 && m_videoReconfigured) {
            rendered = true;
            m_firstFrameReady = true;
        }
        m_fileChanged = false;
    }
    mpv_render_context_report_swap(m_mpvGl);
    m_needRender.store(false);
    return rendered;
}

bool VideoPlayer::renderToSW(uint8_t* outPixels, int w, int h) {
    if (!m_mpvGl || !m_mpv || !outPixels || w <= 0 || h <= 0) return false;

    processMpvEvents(this, m_mpv, m_frameW, m_frameH, m_position, m_duration,
                     m_speed, m_hasVideo, m_hasAudio, m_fileLoaded, m_videoReconfigured,
                     m_pendingSeek, m_pendingPause, m_paused);

    bool rendered = false;
    uint64_t flags = mpv_render_context_update(m_mpvGl);
    if (flags & MPV_RENDER_UPDATE_FRAME) {
        int swSize[2] = {w, h};
        const char* swFormat = "rgba";
        size_t swStride = (size_t)w * 4;
        mpv_render_param renderParams[] = {
            {MPV_RENDER_PARAM_SW_SIZE, swSize},
            {MPV_RENDER_PARAM_SW_FORMAT, (void*)swFormat},
            {MPV_RENDER_PARAM_SW_STRIDE, &swStride},
            {MPV_RENDER_PARAM_SW_POINTER, outPixels},
            {MPV_RENDER_PARAM_INVALID, nullptr}
        };
        mpv_render_context_render(m_mpvGl, renderParams);
        if (m_fileLoaded && m_frameW > 0 && m_frameH > 0 && m_videoReconfigured) {
            rendered = true;
            m_firstFrameReady = true;
        }
        m_fileChanged = false;
    }
    mpv_render_context_report_swap(m_mpvGl);
    m_needRender.store(false);
    return rendered;
}

void VideoPlayer::setVolume(int vol) {
    vol = std::max(0, std::min(100, vol));
    if (vol == m_volume) return;
    m_volume = vol;
    if (!m_mpv) return;
    char volStr[16]; snprintf(volStr, sizeof(volStr), "%d", vol);
    mpv_set_property_string(m_mpv, "volume", volStr);
}

void VideoPlayer::seek(double seconds) {
    if (!m_mpv) return;
    if (seconds < 0) seconds = 0;
    char cmd[64]; snprintf(cmd, sizeof(cmd), "%.3f", seconds);
    const char* seekCmd[] = {"seek", cmd, "absolute+exact", nullptr};
    mpv_command_async(m_mpv, 0, seekCmd);
}

void VideoPlayer::seekRelative(double delta) {
    if (!m_mpv) return;
    char cmd[64]; snprintf(cmd, sizeof(cmd), "%.3f", delta);
    const char* seekCmd[] = {"seek", cmd, "relative+exact", nullptr};
    mpv_command_async(m_mpv, 0, seekCmd);
}

void VideoPlayer::setSpeed(double spd) {
    spd = std::max(0.1, std::min(10.0, spd));
    if (std::abs(spd - m_speed) < 0.01) return;
    m_speed = spd;
    if (!m_mpv) return;
    char spdStr[16]; snprintf(spdStr, sizeof(spdStr), "%.3f", spd);
    mpv_set_property_string(m_mpv, "speed", spdStr);
}

double VideoPlayer::position() const { return m_position; }

void VideoPlayer::togglePause() {
    setPaused(!m_paused);
}

void VideoPlayer::setPaused(bool paused) {
    m_paused = paused;
    if (!m_mpv) return;
    int flag = paused ? 1 : 0;
    mpv_set_property(m_mpv, "pause", MPV_FORMAT_FLAG, &flag);
}
