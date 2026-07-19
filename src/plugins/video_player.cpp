// ============================================================================
// fcc VideoPlayer — Plugin DLL implementation (compiled into fcc_mpv_plugin.dll)
// Supports both DX11 (SW rendering) and OpenGL (FBO rendering) backends.
// ============================================================================
#include "video_player.h"
#include "../log.h"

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

bool VideoPlayer::init(bool useDx11) {
    if (m_mpv) return true;
    m_useDx11 = useDx11;

    m_mpv = mpv_create();
    if (!m_mpv) { dbgPrint("[视频] mpv_create 失败\n"); return false; }

    mpv_set_option_string(m_mpv, "vo", "libmpv");
    if (useDx11) {
        // DX11 backend: SW rendering, use hardware decoding with copy-back
        mpv_set_option_string(m_mpv, "hwdec", "auto-copy");
        mpv_set_option_string(m_mpv, "vd-lavc-threads", "4");
    } else {
        // OpenGL backend: hardware decoding via GL interop
        mpv_set_option_string(m_mpv, "hwdec", "auto-safe");
        mpv_set_option_string(m_mpv, "gpu-api", "opengl");
        mpv_set_option_string(m_mpv, "gpu-context", "opengl");
    }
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
    // 默认 loop-file=no（安全默认值）：mpv 加载新文件时将 file-local option 重置为此全局默认值。
    // 设为 no 确保：即使 FILE_LOADED 事件处理器未及时执行，新文件也不会以 inf 循环。
    // 文件循环模式通过 FILE_LOADED 事件和 setLoop() 显式设置 loop-file=inf。
    mpv_set_option_string(m_mpv, "loop-file", "no");
    mpv_set_option_string(m_mpv, "audio-wait-open", "1");

    int err = mpv_initialize(m_mpv);
    if (err < 0) {
        dbgPrint("[视频] mpv_initialize 失败: %s\n", mpv_error_string(err));
        mpv_destroy(m_mpv);
        m_mpv = nullptr;
        return false;
    }

    // Create render context based on backend
    if (useDx11) {
        // DX11: software render context
        mpv_render_param params[] = {
            {MPV_RENDER_PARAM_API_TYPE, (void*)MPV_RENDER_API_TYPE_SW},
            {MPV_RENDER_PARAM_INVALID, nullptr}
        };
        err = mpv_render_context_create(&m_mpvGl, m_mpv, params);
    } else {
        // OpenGL: GL render context
        mpv_opengl_init_params glInit = { VideoPlayer::s_getProcAddress, nullptr };
        mpv_render_param params[] = {
            {MPV_RENDER_PARAM_API_TYPE, (void*)MPV_RENDER_API_TYPE_OPENGL},
            {MPV_RENDER_PARAM_OPENGL_INIT_PARAMS, &glInit},
            {MPV_RENDER_PARAM_INVALID, nullptr}
        };
        err = mpv_render_context_create(&m_mpvGl, m_mpv, params);
    }
    if (err < 0) {
        dbgPrint("[视频] render_context_create 失败: %s (useDx11=%d)\n", mpv_error_string(err), useDx11);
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
    mpv_observe_property(m_mpv, 7, "eof-reached", MPV_FORMAT_FLAG);

    dbgPrint("[视频] 持久 mpv 已初始化 (useDx11=%d)\n", useDx11);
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
    m_frameW = 0; m_frameH = 0; m_position = 0; m_duration = 0;
    m_fileLoaded = false; m_firstFrameReady = false; m_videoReconfigured = false;
    m_paused = false; m_pendingSeek = startTime; m_pendingPause = startPaused;
    m_hasVideo = false; m_hasAudio = false; m_speed = 1.0;
    m_eofReached = false;

    int unpause = 0;
    mpv_set_property(m_mpv, "pause", MPV_FORMAT_FLAG, &unpause);
    char volStr[16]; snprintf(volStr, sizeof(volStr), "%d", m_volume);
    mpv_set_property_string(m_mpv, "volume", volStr);
    char spdStr[16]; snprintf(spdStr, sizeof(spdStr), "%.3f", m_speed);
    mpv_set_property_string(m_mpv, "speed", spdStr);

    const char* cmd[] = {"loadfile", path.c_str(), nullptr};
    int err = mpv_command(m_mpv, cmd);
    if (err < 0) { dbgPrint("[视频] loadfile 失败: %s\n", mpv_error_string(err)); return false; }

    // loop-file 是 mpv 的 file-local option：加载新文件时会重置为全局默认值(no)。
    // 此处设置的 loop-file 作用于旧文件，会被新文件的加载覆盖。
    // 真正生效的设置在 processMpvEvents 的 FILE_LOADED 事件中执行。
    const char* loopVal = m_loop ? "inf" : "no";
    mpv_set_property_string(m_mpv, "loop-file", loopVal);

    m_needRender.store(true); m_fileChanged = true;
    return true;
}

static void processMpvEvents(VideoPlayer* self, mpv_handle* mpv,
    bool& fileLoaded, bool& videoReconfigured, bool& firstFrameReady,
    bool& pendingPause, double& pendingSeek, double& duration,
    double& position, double& speed, int& frameW, int& frameH,
    bool& hasVideo, bool& hasAudio, bool& paused, bool& eofReached,
    bool loop) {

    while (mpv) {
        mpv_event* event = mpv_wait_event(mpv, 0);
        if (event->event_id == MPV_EVENT_NONE) break;
        if (event->event_id == MPV_EVENT_FILE_LOADED) {
            fileLoaded = true;
            // 清除残留的 EOF 状态（防止上一首的 eof-reached 导致误触发切换）
            eofReached = false;
            if (pendingPause) {
                paused = true; int flag=1; mpv_set_property(mpv,"pause",MPV_FORMAT_FLAG,&flag); pendingPause=false;
                dbgPrint("[视频] FILE_LOADED: 暂停播放 (pendingPause)\n");
            } else {
                // Explicitly unpause: when transitioning from keep-open EOF state,
                // mpv may inherit the paused state. Force unpause to start playback.
                paused = false; int flag=0; mpv_set_property(mpv,"pause",MPV_FORMAT_FLAG,&flag);
                dbgPrint("[视频] FILE_LOADED: 强制取消暂停（确保新文件开始播放）\n");
            }
            // 关键修复：在 FILE_LOADED 时重新应用 loop-file。
            // mpv 加载新文件时会将所有 file-local option 重置为全局默认值（init 中设为 no）。
            // loadFile() 中在 loadfile 命令后立即设置的 loop-file 作用于旧文件，会被新文件覆盖。
            // 必须在此事件中（文件已完全加载、选项已重置后）重新设置，
            // 确保文件循环模式(loop=inf)正确生效，列表循环模式(loop=no)正确触发 EOF 切歌。
            const char* loopVal = loop ? "inf" : "no";
            mpv_set_property_string(mpv, "loop-file", loopVal);
            dbgPrint("[视频] FILE_LOADED: 重新应用 loop-file=%s\n", loopVal);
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
                frameW = (int)*(int64_t*)prop->data; hasVideo = true;
            }
            else if (strcmp(prop->name, "height") == 0 && prop->format == MPV_FORMAT_INT64)
                frameH = (int)*(int64_t*)prop->data;
            else if (strcmp(prop->name, "aid") == 0 && prop->format == MPV_FORMAT_FLAG)
                hasAudio = *(int*)prop->data;
            else if (strcmp(prop->name, "eof-reached") == 0 && prop->format == MPV_FORMAT_FLAG) {
                bool newVal = *(int*)prop->data != 0;
                if (newVal != eofReached) {
                    dbgPrint("[视频] eof-reached 变化: %d -> %d (pos=%.2f, dur=%.2f)\n",
                             (int)eofReached, (int)newVal, position, duration);
                }
                eofReached = newVal;
            }
        }
    }
}

bool VideoPlayer::renderToFBO(unsigned int fbo, int w, int h) {
    if (!m_mpvGl || !m_mpv) return false;

    processMpvEvents(this, m_mpv, m_fileLoaded, m_videoReconfigured, m_firstFrameReady,
        m_pendingPause, m_pendingSeek, m_duration, m_position, m_speed,
        m_frameW, m_frameH, m_hasVideo, m_hasAudio, m_paused, m_eofReached,
        m_loop);

    bool rendered = false;
    uint64_t flags = mpv_render_context_update(m_mpvGl);
    if ((flags & MPV_RENDER_UPDATE_FRAME) && m_fileLoaded && m_frameW > 0 && m_frameH > 0 && m_videoReconfigured) {
        mpv_opengl_fbo mpvFbo;
        mpvFbo.fbo = (int)fbo; mpvFbo.w = w; mpvFbo.h = h; mpvFbo.internal_format = 0;
        int flipY = 0;
        mpv_render_param renderParams[] = {
            {MPV_RENDER_PARAM_OPENGL_FBO, &mpvFbo},
            {MPV_RENDER_PARAM_FLIP_Y, &flipY},
            {MPV_RENDER_PARAM_INVALID, nullptr}
        };
        mpv_render_context_render(m_mpvGl, renderParams);
        rendered = true; m_firstFrameReady = true;
        m_fileChanged = false;
    }
    mpv_render_context_report_swap(m_mpvGl);
    m_needRender.store(false);
    return rendered;
}

bool VideoPlayer::renderToSW(uint8_t* outPixels, int w, int h) {
    if (!m_mpvGl || !m_mpv || !outPixels || w <= 0 || h <= 0) return false;

    processMpvEvents(this, m_mpv, m_fileLoaded, m_videoReconfigured, m_firstFrameReady,
        m_pendingPause, m_pendingSeek, m_duration, m_position, m_speed,
        m_frameW, m_frameH, m_hasVideo, m_hasAudio, m_paused, m_eofReached,
        m_loop);

    bool rendered = false;
    uint64_t flags = mpv_render_context_update(m_mpvGl);
    if ((flags & MPV_RENDER_UPDATE_FRAME) && m_fileLoaded && m_frameW > 0 && m_frameH > 0 && m_videoReconfigured) {
        int swSize[2] = {w, h};
        const char* swFormat = "rgba";
        size_t swStride = (size_t)w * 4;  // FIX: must be size_t for 64-bit
        mpv_render_param renderParams[] = {
            {MPV_RENDER_PARAM_SW_SIZE, swSize},
            {MPV_RENDER_PARAM_SW_FORMAT, (void*)swFormat},
            {MPV_RENDER_PARAM_SW_STRIDE, &swStride},
            {MPV_RENDER_PARAM_SW_POINTER, outPixels},
            {MPV_RENDER_PARAM_INVALID, nullptr}
        };
        mpv_render_context_render(m_mpvGl, renderParams);
        rendered = true; m_firstFrameReady = true;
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

void VideoPlayer::setLoop(bool loop) {
    m_loop = loop;
    if (!m_mpv) return;
    // 运行时设置 loop-file（mpv_initialize后不能用set_option_string）
    // 用 set_property_string 设置 "loop-file" 属性
    const char* val = loop ? "inf" : "no";
    int err = mpv_set_property_string(m_mpv, "loop-file", val);
    if (err < 0) {
        dbgPrint("[视频] setLoop(%s) 失败: %s\n", val, mpv_error_string(err));
    }
}

void VideoPlayer::togglePause() { setPaused(!m_paused); }

void VideoPlayer::setPaused(bool paused) {
    m_paused = paused;
    if (!m_mpv) return;
    int flag = paused ? 1 : 0;
    mpv_set_property(m_mpv, "pause", MPV_FORMAT_FLAG, &flag);
}

// ---- Track list ----
int VideoPlayer::trackCount() {
    if (!m_mpv) return 0;
    int64_t cnt = 0;
    if (mpv_get_property(m_mpv, "track-list/count", MPV_FORMAT_INT64, &cnt) < 0) return 0;
    return (int)cnt;
}

bool VideoPlayer::trackInfo(int idx, char* type, int type_sz, int* id,
                            char* title, int title_sz, char* lang, int lang_sz, bool* selected) {
    if (!m_mpv) return false;
    char prop[64];
    // type
    snprintf(prop, sizeof(prop), "track-list/%d/type", idx);
    char* tv = mpv_get_property_string(m_mpv, prop);
    if (tv) { snprintf(type, type_sz, "%s", tv); mpv_free(tv); }
    else type[0] = 0;
    // id
    snprintf(prop, sizeof(prop), "track-list/%d/id", idx);
    int64_t trackId = 0;
    mpv_get_property(m_mpv, prop, MPV_FORMAT_INT64, &trackId);
    if (id) *id = (int)trackId;
    // title
    snprintf(prop, sizeof(prop), "track-list/%d/title", idx);
    char* tval = mpv_get_property_string(m_mpv, prop);
    if (tval) { snprintf(title, title_sz, "%s", tval); mpv_free(tval); }
    else title[0] = 0;
    // lang
    snprintf(prop, sizeof(prop), "track-list/%d/lang", idx);
    char* lval = mpv_get_property_string(m_mpv, prop);
    if (lval) { snprintf(lang, lang_sz, "%s", lval); mpv_free(lval); }
    else lang[0] = 0;
    // selected
    snprintf(prop, sizeof(prop), "track-list/%d/selected", idx);
    int selFlag = 0;
    mpv_get_property(m_mpv, prop, MPV_FORMAT_FLAG, &selFlag);
    *selected = selFlag != 0;
    return true;
}

void VideoPlayer::setSid(int id) {
    if (!m_mpv) return;
    if (id <= 0) mpv_set_property_string(m_mpv, "sid", "no");
    else { char buf[16]; snprintf(buf, sizeof(buf), "%d", id); mpv_set_property_string(m_mpv, "sid", buf); }
}

int VideoPlayer::getSid() {
    if (!m_mpv) return 0;
    int64_t val = 0;
    if (mpv_get_property(m_mpv, "sid", MPV_FORMAT_INT64, &val) < 0) return 0;
    return (int)val;
}

void VideoPlayer::setAid(int id) {
    if (!m_mpv) return;
    if (id <= 0) mpv_set_property_string(m_mpv, "aid", "no");
    else { char buf[16]; snprintf(buf, sizeof(buf), "%d", id); mpv_set_property_string(m_mpv, "aid", buf); }
}

int VideoPlayer::getAid() {
    if (!m_mpv) return 0;
    int64_t val = 0;
    if (mpv_get_property(m_mpv, "aid", MPV_FORMAT_INT64, &val) < 0) return 0;
    return (int)val;
}

// ── 声道 ──
// 获取音频声道数（用于判断是否多声道）
int VideoPlayer::getAudioChannels() {
    if (!m_mpv) return 2;
    char* s = mpv_get_property_string(m_mpv, "audio-params");
    if (!s) return 2;
    // audio-params 是一个 mpv_node map，但我们用更简单的方法：
    // 直接用 audio-channels 属性获取当前声道模式
    mpv_free(s);
    // 尝试获取 channel-count
    int64_t ch = 2;
    if (mpv_get_property(m_mpv, "audio-params/channel-count", MPV_FORMAT_INT64, &ch) >= 0) {
        return (int)ch;
    }
    return 2;
}

// 设置声道模式："stereo" 或 "5.1" 等
void VideoPlayer::setAudioChannels(const char* mode) {
    if (!m_mpv) return;
    mpv_set_property_string(m_mpv, "audio-channels", mode);
}

// 获取当前声道模式
std::string VideoPlayer::getAudioChannelMode() {
    if (!m_mpv) return "stereo";
    char* s = mpv_get_property_string(m_mpv, "audio-channels");
    if (!s) return "stereo";
    std::string r(s);
    mpv_free(s);
    return r;
}

// 获取内嵌歌词（从mpv metadata中查找含"lyric"的键值）
std::string VideoPlayer::getLyricsMetadata() {
    if (!m_mpv) return "";
    mpv_node node;
    std::string result;
    if (mpv_get_property(m_mpv, "metadata", MPV_FORMAT_NODE, &node) >= 0) {
        if (node.format == MPV_FORMAT_NODE_MAP && node.u.list) {
            for (int i = 0; i < node.u.list->num; i++) {
                const char* key = node.u.list->keys[i];
                if (!key) continue;
                // 检查键名是否包含 "lyric"（大小写不敏感）
                std::string upperKey;
                for (const char* p = key; *p; p++)
                    upperKey.push_back((char)toupper((unsigned char)*p));
                if (upperKey.find("LYRIC") != std::string::npos) {
                    mpv_node& val = node.u.list->values[i];
                    if (val.format == MPV_FORMAT_STRING && val.u.string && val.u.string[0]) {
                        result = val.u.string;
                        break;
                    }
                }
            }
        }
        mpv_free_node_contents(&node);
    }
    return result;
}
