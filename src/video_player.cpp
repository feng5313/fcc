// ============================================================================
// icc VideoPlayer — thin wrapper delegating to icc_mpv_plugin.dll
// ============================================================================
#include "video_player.h"
#include "log.h"
#include "plugins/plugin_host.h"

VideoPlayer::VideoPlayer() {}
VideoPlayer::~VideoPlayer() { shutdown(); }

bool VideoPlayer::init() {
    if (m_handle) return true; // already initialized

    auto* mpv = plugins().mpv();
    if (!mpv) {
        dbgPrint("[视频] MPV 插件未加载\n");
        return false;
    }

    m_handle = mpv->create();
    if (!m_handle) {
        dbgPrint("[视频] 创建视频播放器失败\n");
        return false;
    }

#ifdef ICC_USE_DX11
    if (!mpv->init(m_handle, true)) {
#else
    if (!mpv->init(m_handle, false)) {
#endif
        dbgPrint("[视频] 初始化失败\n");
        mpv->destroy(m_handle);
        m_handle = nullptr;
        return false;
    }

    dbgPrint("[视频] 视频播放器已初始化\n");
    return true;
}

void VideoPlayer::shutdown() {
    if (!m_handle) return;
    auto* mpv = plugins().mpv();
    if (mpv) {
        mpv->shutdown(m_handle);
        mpv->destroy(m_handle);
    }
    m_handle = nullptr;
}

bool VideoPlayer::loadFile(const std::string& path, double startTime, bool startPaused) {
    if (!m_handle) return false;
    return plugins().mpv()->load_file(m_handle, path.c_str(), startTime, startPaused);
}

bool VideoPlayer::renderToFBO(unsigned int fbo, int w, int h) {
    if (!m_handle) return false;
    return plugins().mpv()->render_to_fbo(m_handle, fbo, w, h);
}

bool VideoPlayer::renderToSW(uint8_t* outPixels, int w, int h) {
    if (!m_handle) return false;
    return plugins().mpv()->render_to_sw(m_handle, outPixels, w, h);
}

bool VideoPlayer::isReady() const {
    if (!m_handle) return false;
    return plugins().mpv()->is_ready(m_handle);
}

bool VideoPlayer::hasVideo() const {
    if (!m_handle) return false;
    return plugins().mpv()->has_video(m_handle);
}

bool VideoPlayer::hasAudio() const {
    if (!m_handle) return false;
    return plugins().mpv()->has_audio(m_handle);
}

bool VideoPlayer::fileChanged() const {
    if (!m_handle) return false;
    return plugins().mpv()->file_changed(m_handle);
}

bool VideoPlayer::firstFrameReady() const {
    if (!m_handle) return false;
    return plugins().mpv()->first_frame_ready(m_handle);
}

int VideoPlayer::frameW() const {
    if (!m_handle) return 0;
    return plugins().mpv()->frame_w(m_handle);
}

int VideoPlayer::frameH() const {
    if (!m_handle) return 0;
    return plugins().mpv()->frame_h(m_handle);
}

void VideoPlayer::setVolume(int vol) {
    if (m_handle) plugins().mpv()->set_volume(m_handle, vol);
}

int VideoPlayer::volume() const {
    if (!m_handle) return 0;
    return plugins().mpv()->volume(m_handle);
}

void VideoPlayer::seek(double seconds) {
    if (m_handle) plugins().mpv()->seek(m_handle, seconds);
}

void VideoPlayer::seekRelative(double delta) {
    if (m_handle) plugins().mpv()->seek_relative(m_handle, delta);
}

void VideoPlayer::setSpeed(double speed) {
    if (m_handle) plugins().mpv()->set_speed(m_handle, speed);
}

double VideoPlayer::speed() const {
    if (!m_handle) return 1.0;
    return plugins().mpv()->speed(m_handle);
}

void VideoPlayer::togglePause() {
    if (m_handle) plugins().mpv()->toggle_pause(m_handle);
}

void VideoPlayer::setPaused(bool paused) {
    if (m_handle) plugins().mpv()->set_paused(m_handle, paused);
}

bool VideoPlayer::isPaused() const {
    if (!m_handle) return false;
    return plugins().mpv()->is_paused(m_handle);
}

double VideoPlayer::duration() const {
    if (!m_handle) return 0;
    return plugins().mpv()->duration(m_handle);
}

double VideoPlayer::position() const {
    if (!m_handle) return 0;
    return plugins().mpv()->position(m_handle);
}

bool VideoPlayer::isOpen() const {
    return m_handle != nullptr;
}
