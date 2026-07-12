// ============================================================================
// icc VideoPlayer — thin wrapper around icc_mpv_plugin.dll
// Forwards all calls to the plugin via MpvPluginFuncs function pointers.
// No direct libmpv dependency in the main executable.
// ============================================================================

#include "video_player.h"
#include "plugins/plugin_host.h"
#include "plugins/mpv_plugin_api.h"
#include "log.h"

VideoPlayer::~VideoPlayer() { shutdown(); }

bool VideoPlayer::init() {
    if (m_handle) return true;

    // Wait for async MPV plugin loading to finish (needed when showing video)
    if (!plugins().mpvAvailable()) {
        dbgPrint("[视频] 等待MPV插件加载...\n");
        if (!plugins().waitForMPV()) {
            dbgPrint("[视频] MPV插件加载超时或失败\n");
            return false;
        }
    }

    auto* mpv = plugins().mpv();
    if (!mpv) {
        dbgPrint("[视频] MPV插件未加载\n");
        return false;
    }

    m_handle = mpv->create();
    if (!m_handle) {
        dbgPrint("[视频] 插件 create 失败\n");
        return false;
    }

    // Use DX11/SW rendering if compiled with ICC_USE_DX11, OpenGL otherwise
#ifdef ICC_USE_DX11
    if (!mpv->init(m_handle, true)) {
#else
    if (!mpv->init(m_handle, false)) {
#endif
        dbgPrint("[视频] 插件 init 失败\n");
        mpv->destroy(m_handle);
        m_handle = nullptr;
        return false;
    }

    // Apply cached volume
    mpv->set_volume(m_handle, m_volume);
    dbgPrint("[视频] MPV插件播放器已初始化\n");
    return true;
}

void VideoPlayer::shutdown() {
    if (m_handle) {
        auto* mpv = plugins().mpv();
        if (mpv) {
            mpv->shutdown(m_handle);
            mpv->destroy(m_handle);
        }
        m_handle = nullptr;
    }
}

bool VideoPlayer::loadFile(const std::string& path, double startTime, bool startPaused) {
    if (!m_handle) return false;
    auto* mpv = plugins().mpv();
    if (!mpv) return false;
    bool ok = mpv->load_file(m_handle, path.c_str(), startTime, startPaused);
    if (ok) dbgPrint("[视频] loadFile: %s\n", path.c_str());
    return ok;
}

bool VideoPlayer::renderToFBO(unsigned int fbo, int w, int h) {
    if (!m_handle) return false;
    auto* mpv = plugins().mpv();
    if (!mpv) return false;
    return mpv->render_to_fbo(m_handle, fbo, w, h);
}

bool VideoPlayer::renderToSW(uint8_t* outPixels, int w, int h) {
    if (!m_handle) return false;
    auto* mpv = plugins().mpv();
    if (!mpv) return false;
    return mpv->render_to_sw(m_handle, outPixels, w, h);
}

bool VideoPlayer::isReady() const {
    if (!m_handle) return false;
    auto* mpv = plugins().mpv();
    return mpv ? mpv->is_ready(m_handle) : false;
}

bool VideoPlayer::hasVideo() const {
    if (!m_handle) return false;
    auto* mpv = plugins().mpv();
    return mpv ? mpv->has_video(m_handle) : false;
}

bool VideoPlayer::hasAudio() const {
    if (!m_handle) return false;
    auto* mpv = plugins().mpv();
    return mpv ? mpv->has_audio(m_handle) : false;
}

bool VideoPlayer::fileChanged() const {
    if (!m_handle) return false;
    auto* mpv = plugins().mpv();
    return mpv ? mpv->file_changed(m_handle) : false;
}

bool VideoPlayer::firstFrameReady() const {
    if (!m_handle) return false;
    auto* mpv = plugins().mpv();
    return mpv ? mpv->first_frame_ready(m_handle) : false;
}

int VideoPlayer::frameW() const {
    if (!m_handle) return 0;
    auto* mpv = plugins().mpv();
    return mpv ? mpv->frame_w(m_handle) : 0;
}

int VideoPlayer::frameH() const {
    if (!m_handle) return 0;
    auto* mpv = plugins().mpv();
    return mpv ? mpv->frame_h(m_handle) : 0;
}

void VideoPlayer::setVolume(int vol) {
    m_volume = (vol < 0) ? 0 : (vol > 100 ? 100 : vol);
    if (!m_handle) return;
    auto* mpv = plugins().mpv();
    if (mpv) mpv->set_volume(m_handle, m_volume);
}

void VideoPlayer::seek(double seconds) {
    if (!m_handle) return;
    auto* mpv = plugins().mpv();
    if (mpv) mpv->seek(m_handle, seconds);
}

void VideoPlayer::seekRelative(double delta) {
    if (!m_handle) return;
    auto* mpv = plugins().mpv();
    if (mpv) mpv->seek_relative(m_handle, delta);
}

void VideoPlayer::setSpeed(double speed) {
    if (!m_handle) return;
    auto* mpv = plugins().mpv();
    if (mpv) mpv->set_speed(m_handle, speed);
}

double VideoPlayer::speed() const {
    if (!m_handle) return 1.0;
    auto* mpv = plugins().mpv();
    return mpv ? mpv->speed(m_handle) : 1.0;
}

void VideoPlayer::togglePause() {
    if (!m_handle) return;
    auto* mpv = plugins().mpv();
    if (mpv) mpv->toggle_pause(m_handle);
}

void VideoPlayer::setPaused(bool paused) {
    if (!m_handle) return;
    auto* mpv = plugins().mpv();
    if (mpv) mpv->set_paused(m_handle, paused);
}

bool VideoPlayer::isPaused() const {
    if (!m_handle) return false;
    auto* mpv = plugins().mpv();
    return mpv ? mpv->is_paused(m_handle) : false;
}

double VideoPlayer::duration() const {
    if (!m_handle) return 0;
    auto* mpv = plugins().mpv();
    return mpv ? mpv->duration(m_handle) : 0;
}

double VideoPlayer::position() const {
    if (!m_handle) return 0;
    auto* mpv = plugins().mpv();
    return mpv ? mpv->position(m_handle) : 0;
}
