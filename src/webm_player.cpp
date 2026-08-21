// ============================================================================
// webm_player.cpp — WebM(AV1) 动画播放器 (插件门面版, 事务#1624)
//
// 实现已剥离至 plugins/fcc_webm_plugin.dll; 本类持有插件播放器句柄转发。
// 与 GifPlayer/WebpPlayer 接口一致，便于在 image_ops/main_dx11 中统一使用。
// 插件缺失时 isLoaded() 恒 false → 调用方(智能路由)回落 MPV。
// ============================================================================
#include "webm_player.h"
#include "webm_facade.h"
#include "plugins/fcc_webm_api.h"
#include "image_decoder.h"  // readFileBytes (isAv1WebMFile 静态探测)
#include "log.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <future>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>  // Sleep(同步load轮询)
#endif

// Facade 内部: 取已加载的插件 API(懒加载一次)
const FccWebmApi* webmPluginApi();

struct WebmPlayer::Impl {
    WvPlayer handle = nullptr; // 插件播放器句柄

    WvPlayer h() {
        if (!handle) {
            const FccWebmApi* a = webmPluginApi();
            if (a && a->player_create) handle = a->player_create();
        }
        return handle;
    }
    ~Impl() {
        if (handle) {
            const FccWebmApi* a = webmPluginApi();
            if (a && a->player_destroy) a->player_destroy(handle);
            handle = nullptr;
        }
    }
};

WebmPlayer::WebmPlayer() : m_impl(std::make_unique<Impl>()) {}
WebmPlayer::~WebmPlayer() = default;

bool WebmPlayer::isAv1WebMFile(const std::string& path) {
    auto bytes = readFileBytes(path);
    if (bytes.empty()) return false;
    if (!webmc::isWebMData(bytes.data(), bytes.size())) return false;
    int w = 0, h = 0;
    uint32_t fc = 0;
    if (!webmc::probeSize(bytes.data(), bytes.size(), w, h, &fc)) return false;
    return w > 0 && h > 0 && fc > 0;
}

bool WebmPlayer::isAv1WebMNoAudio(const std::string& path) {
    const FccWebmApi* a = webmPluginApi();
    if (!a || !a->is_av1_no_audio_file) return false;
    return a->is_av1_no_audio_file(path.c_str()) != 0;
}

bool WebmPlayer::loadAsync(const std::string& path) {
    WvPlayer h = m_impl->h();
    const FccWebmApi* a = webmPluginApi();
    if (!h || !a || !a->player_load_async) return false;
    return a->player_load_async(h, path.c_str()) != 0;
}

bool WebmPlayer::isLoading() const {
    const FccWebmApi* a = webmPluginApi();
    if (!m_impl->handle || !a || !a->player_is_loading) return false;
    return a->player_is_loading(m_impl->handle) != 0;
}

bool WebmPlayer::load(const std::string& path) {
    // 同步语义: 异步加载 + 轮询等待(仅 selftest/CLI 场景使用)
    if (!loadAsync(path)) return false;
    const FccWebmApi* a = webmPluginApi();
    while (a && a->player_is_loading(m_impl->handle))
        Sleep(10);
    return isLoaded();
}

bool WebmPlayer::loadImpl(const std::string& path) {
    return load(path);
}

void WebmPlayer::unload() {
    const FccWebmApi* a = webmPluginApi();
    if (m_impl->handle && a && a->player_unload)
        a->player_unload(m_impl->handle);
}

void WebmPlayer::abortLoad() {
    const FccWebmApi* a = webmPluginApi();
    if (m_impl->handle && a && a->player_abort_load)
        a->player_abort_load(m_impl->handle);
}

bool WebmPlayer::update(double dtSeconds) {
    const FccWebmApi* a = webmPluginApi();
    if (!m_impl->handle || !a || !a->player_update) return false;
    return a->player_update(m_impl->handle, dtSeconds) != 0;
}

const uint8_t* WebmPlayer::getFrameRGBA() const {
    const FccWebmApi* a = webmPluginApi();
    if (!m_impl->handle || !a || !a->player_frame_rgba) return nullptr;
    return a->player_frame_rgba(m_impl->handle);
}

int WebmPlayer::getWidth() const {
    const FccWebmApi* a = webmPluginApi();
    return (m_impl->handle && a && a->player_width)
               ? a->player_width(m_impl->handle) : 0;
}

int WebmPlayer::getHeight() const {
    const FccWebmApi* a = webmPluginApi();
    return (m_impl->handle && a && a->player_height)
               ? a->player_height(m_impl->handle) : 0;
}

bool WebmPlayer::isAnimated() const {
    const FccWebmApi* a = webmPluginApi();
    return m_impl->handle && a && a->player_is_animated &&
           a->player_is_animated(m_impl->handle) != 0;
}

bool WebmPlayer::isLoaded() const {
    const FccWebmApi* a = webmPluginApi();
    return m_impl->handle && a && a->player_is_loaded &&
           a->player_is_loaded(m_impl->handle) != 0;
}

void WebmPlayer::reset() {
    const FccWebmApi* a = webmPluginApi();
    if (m_impl->handle && a && a->player_reset) a->player_reset(m_impl->handle);
}

void WebmPlayer::setPaused(bool p) {
    const FccWebmApi* a = webmPluginApi();
    if (m_impl->handle && a && a->player_set_paused)
        a->player_set_paused(m_impl->handle, p ? 1 : 0);
}
bool WebmPlayer::isPaused() const {
    const FccWebmApi* a = webmPluginApi();
    return m_impl->handle && a && a->player_is_paused &&
           a->player_is_paused(m_impl->handle) != 0;
}

void WebmPlayer::setSpeed(double s) {
    const FccWebmApi* a = webmPluginApi();
    if (m_impl->handle && a && a->player_set_speed)
        a->player_set_speed(m_impl->handle, s);
}
double WebmPlayer::getSpeed() const {
    const FccWebmApi* a = webmPluginApi();
    return (m_impl->handle && a && a->player_get_speed)
               ? a->player_get_speed(m_impl->handle) : 1.0;
}

void WebmPlayer::setLoop(bool on) {
    const FccWebmApi* a = webmPluginApi();
    if (m_impl->handle && a && a->player_set_loop)
        a->player_set_loop(m_impl->handle, on ? 1 : 0);
}
bool WebmPlayer::isLooped() const {
    const FccWebmApi* a = webmPluginApi();
    return !m_impl->handle || !a || !a->player_is_looped
               ? true
               : a->player_is_looped(m_impl->handle) != 0;
}

double WebmPlayer::duration() const {
    const FccWebmApi* a = webmPluginApi();
    return (m_impl->handle && a && a->player_duration)
               ? a->player_duration(m_impl->handle) : 0;
}

double WebmPlayer::position() const {
    const FccWebmApi* a = webmPluginApi();
    return (m_impl->handle && a && a->player_position)
               ? a->player_position(m_impl->handle) : 0;
}

void WebmPlayer::seek(double tSeconds) {
    const FccWebmApi* a = webmPluginApi();
    if (m_impl->handle && a && a->player_seek)
        a->player_seek(m_impl->handle, tSeconds);
}

void WebmPlayer::stepFrame(int dir) {
    const FccWebmApi* a = webmPluginApi();
    if (m_impl->handle && a && a->player_step_frame)
        a->player_step_frame(m_impl->handle, dir);
}

int WebmPlayer::currentFrame() const {
    const FccWebmApi* a = webmPluginApi();
    return (m_impl->handle && a && a->player_current_frame)
               ? a->player_current_frame(m_impl->handle) : 0;
}
int WebmPlayer::totalFrames() const {
    const FccWebmApi* a = webmPluginApi();
    return (m_impl->handle && a && a->player_total_frames)
               ? a->player_total_frames(m_impl->handle) : 0;
}
