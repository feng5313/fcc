// ============================================================================
// icc VideoPlayer — 持久 libmpv 实例（每会话一个）
// ============================================================================

#include "video_player.h"
#include "log.h"

#include <cstdio>
#include <cstring>
#include <cmath>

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
    if (m_mpv) return true; // 已初始化

    m_mpv = mpv_create();
    if (!m_mpv) { dbgPrint("[视频] mpv_create 失败\n"); return false; }

    mpv_set_option_string(m_mpv, "vo", "libmpv");
    mpv_set_option_string(m_mpv, "hwdec", "no");
    mpv_set_option_string(m_mpv, "gpu-hwdec-interop", "no");
    mpv_set_option_string(m_mpv, "cuda-decode-device", "no");
#ifdef ICC_USE_DX11
    // DX11模式: 无OpenGL上下文, 使用软件渲染
    mpv_set_option_string(m_mpv, "gpu-api", "auto");
    mpv_set_option_string(m_mpv, "gpu-context", "auto");
#else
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

    // 创建渲染上下文
#ifdef ICC_USE_DX11
    // DX11模式: 软件渲染 (无OpenGL上下文)
    {
        mpv_render_param params[] = {
            {MPV_RENDER_PARAM_API_TYPE, (void*)MPV_RENDER_API_TYPE_SW},
            {MPV_RENDER_PARAM_INVALID, nullptr}
        };
        err = mpv_render_context_create(&m_mpvGl, m_mpv, params);
    }
#else
    // OpenGL模式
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

    // 观察属性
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

    // 重置尺寸 — 将由 mpv 属性事件更新
    m_frameW = 0;
    m_frameH = 0;
    m_position = 0;
    m_fileLoaded = false;
    m_firstFrameReady = false;
    m_videoReconfigured = false;
    m_paused = false;
    m_pendingSeek = startTime;  // 文件加载后应用
    m_pendingPause = startPaused;

    // 在加载新文件前明确取消暂停 — mpv 的暂停属性
    // 在 loadfile 中会持久保持，所以必须清除
    int unpause = 0;
    mpv_set_property(m_mpv, "pause", MPV_FORMAT_FLAG, &unpause);

    // 设置音量/速度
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

bool VideoPlayer::renderToFBO(unsigned int fbo, int w, int h) {
    if (!m_mpvGl || !m_mpv) return false;

    // 处理 mpv 事件
    while (m_mpv) {
        mpv_event* event = mpv_wait_event(m_mpv, 0);
        if (event->event_id == MPV_EVENT_NONE) break;

        if (event->event_id == MPV_EVENT_FILE_LOADED) {
            m_fileLoaded = true;
            dbgPrint("[视频] FILE_LOADED 事件已接收\n");
            if (m_pendingPause) { setPaused(true); m_pendingPause = false; }
        }
        else if (event->event_id == MPV_EVENT_VIDEO_RECONFIG) {
            // mpv 已配置视频输出 = 存在可解码的真实帧
            m_videoReconfigured = true;
            dbgPrint("[视频] VIDEO_RECONFIG — 真实帧可用\n");
        }
        else if (event->event_id == MPV_EVENT_PROPERTY_CHANGE) {
            mpv_event_property* prop = (mpv_event_property*)event->data;
            if (strcmp(prop->name, "time-pos") == 0 && prop->format == MPV_FORMAT_DOUBLE)
                m_position = *(double*)prop->data;
            else if (strcmp(prop->name, "duration") == 0 && prop->format == MPV_FORMAT_DOUBLE) {
                m_duration = *(double*)prop->data;
                // 文件已完全加载 — 应用挂起的跳转
                if (m_pendingSeek >= 0 && m_duration > 0) {
                    if (m_pendingSeek < m_duration) {
                        dbgPrint("[视频] 恢复位置: %.2f / %.2f\n", m_pendingSeek, m_duration);
                        seek(m_pendingSeek);
                    }
                    m_pendingSeek = -1.0;
                }
            }
            else if (strcmp(prop->name, "speed") == 0 && prop->format == MPV_FORMAT_DOUBLE)
                m_speed = *(double*)prop->data;
            else if (strcmp(prop->name, "width") == 0 && prop->format == MPV_FORMAT_INT64) {
                m_frameW = (int)*(int64_t*)prop->data;
                m_hasVideo = true;
            }
            else if (strcmp(prop->name, "height") == 0 && prop->format == MPV_FORMAT_INT64)
                m_frameH = (int)*(int64_t*)prop->data;
            else if (strcmp(prop->name, "aid") == 0 && prop->format == MPV_FORMAT_FLAG)
                m_hasAudio = *(int*)prop->data;
        }
    }

    // 渲染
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
        // 仅在文件已加载且拥有真实尺寸时才认为帧有效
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

// ============================================================================
// renderToSW — 软件渲染到CPU像素缓冲区 (DX11模式)
// ============================================================================
bool VideoPlayer::renderToSW(uint8_t* outPixels, int w, int h) {
    if (!m_mpvGl || !m_mpv || !outPixels || w <= 0 || h <= 0) return false;

    // 处理 mpv 事件 (与renderToFBO相同)
    while (m_mpv) {
        mpv_event* event = mpv_wait_event(m_mpv, 0);
        if (event->event_id == MPV_EVENT_NONE) break;

        if (event->event_id == MPV_EVENT_FILE_LOADED) {
            m_fileLoaded = true;
            dbgPrint("[视频] FILE_LOADED 事件已接收\n");
            if (m_pendingPause) { setPaused(true); m_pendingPause = false; }
        }
        else if (event->event_id == MPV_EVENT_VIDEO_RECONFIG) {
            m_videoReconfigured = true;
            dbgPrint("[视频] VIDEO_RECONFIG — 真实帧可用\n");
        }
        else if (event->event_id == MPV_EVENT_PROPERTY_CHANGE) {
            mpv_event_property* prop = (mpv_event_property*)event->data;
            if (strcmp(prop->name, "time-pos") == 0 && prop->format == MPV_FORMAT_DOUBLE)
                m_position = *(double*)prop->data;
            else if (strcmp(prop->name, "duration") == 0 && prop->format == MPV_FORMAT_DOUBLE) {
                m_duration = *(double*)prop->data;
                if (m_pendingSeek >= 0 && m_duration > 0) {
                    if (m_pendingSeek < m_duration) {
                        dbgPrint("[视频] 恢复位置: %.2f / %.2f\n", m_pendingSeek, m_duration);
                        seek(m_pendingSeek);
                    }
                    m_pendingSeek = -1.0;
                }
            }
            else if (strcmp(prop->name, "speed") == 0 && prop->format == MPV_FORMAT_DOUBLE)
                m_speed = *(double*)prop->data;
            else if (strcmp(prop->name, "width") == 0 && prop->format == MPV_FORMAT_INT64) {
                m_frameW = (int)*(int64_t*)prop->data;
                m_hasVideo = true;
            }
            else if (strcmp(prop->name, "height") == 0 && prop->format == MPV_FORMAT_INT64)
                m_frameH = (int)*(int64_t*)prop->data;
            else if (strcmp(prop->name, "aid") == 0 && prop->format == MPV_FORMAT_FLAG)
                m_hasAudio = *(int*)prop->data;
        }
    }

    // 软件渲染
    bool rendered = false;
    uint64_t flags = mpv_render_context_update(m_mpvGl);
    if (flags & MPV_RENDER_UPDATE_FRAME) {
        int swSize[2] = {w, h};
        const char* swFormat = "rgba";  // RGBA: alpha=255, 否则rgb0的alpha=0→透明
        int swStride = w * 4;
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
        static int s_swDbg = 0;
        if (s_swDbg++ % 30 == 0) {
            dbgPrint("[视频SW] flags=%llu UPDATE_FRAME=%d fileLoaded=%d reconfigured=%d frameW=%d frameH=%d rendered=%d\n",
                     (unsigned long long)flags, (int)(flags & MPV_RENDER_UPDATE_FRAME ? 1 : 0),
                     m_fileLoaded, m_videoReconfigured, m_frameW, m_frameH, rendered);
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

void VideoPlayer::setSpeed(double speed) {
    speed = std::max(0.1, std::min(10.0, speed));
    if (std::abs(speed - m_speed) < 0.01) return;
    m_speed = speed;
    if (!m_mpv) return;
    char spdStr[16]; snprintf(spdStr, sizeof(spdStr), "%.3f", speed);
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
    dbgPrint("[视频] %s\n", paused ? "已暂停" : "已恢复");
}
