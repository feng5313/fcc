// ============================================================================
// webm_player.cpp — WebM(AV1) 动画播放器
//
// 使用 webmc::decodeWebMFrames 预解码所有帧到内存，按逐帧时长推进。
// 与 GifPlayer/WebpPlayer 接口一致，便于在 image_ops/main_dx11 中统一使用。
// ============================================================================
#include "webm_player.h"
#include "webm_codec.h"
#include "image_decoder.h"  // readFileBytes
#include "log.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <future>

struct WebmPlayer::Impl {
    // 预解码帧数据
    std::vector<std::vector<uint8_t>> frames;  // 每帧 RGBA
    std::vector<double> durations;             // 每帧时长(秒)
    int w = 0, h = 0;
    int frameCount = 0;
    bool loaded = false;

    // 播放状态
    int curFrame = 0;         // 当前帧索引(0-based)
    double timeAccumSec = 0;  // 当前帧内累积时间(秒)

    // #7422: 播放控制
    bool ctlPaused = false;
    double ctlSpeed = 1.0;
    bool ctlLoop = true;

    // 异步加载
    std::future<bool> loadFuture;
    std::atomic<bool> loading{false};
    std::atomic<bool> abortReq{false};

    double totalDuration() const {
        double t = 0;
        for (double d : durations) t += d;
        return t;
    }

    // 根据绝对时间 t(秒) 找到对应帧索引和帧内偏移
    void locateTime(double t, int& frame, double& inFrame) const {
        if (durations.empty()) { frame = 0; inFrame = 0; return; }
        double acc = 0;
        for (int i = 0; i < (int)durations.size(); i++) {
            if (t < acc + durations[i]) {
                frame = i;
                inFrame = t - acc;
                return;
            }
            acc += durations[i];
        }
        frame = (int)durations.size() - 1;
        inFrame = durations.back();
    }
};

WebmPlayer::WebmPlayer() : m_impl(std::make_unique<Impl>()) {}

WebmPlayer::~WebmPlayer() { unload(); }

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
    auto bytes = readFileBytes(path);
    if (bytes.empty()) return false;
    if (!webmc::isWebMData(bytes.data(), bytes.size())) return false;
    int w = 0, h = 0;
    uint32_t fc = 0;
    if (!webmc::probeSize(bytes.data(), bytes.size(), w, h, &fc)) return false;
    if (w <= 0 || h <= 0 || fc == 0) return false;
    // 有音轨 → 交给MPV(完整音视频); 无音轨 → 内置看图播放器
    return !webmc::hasAudioTrack(bytes.data(), bytes.size());
}

bool WebmPlayer::loadAsync(const std::string& path) {
    if (m_impl->loadFuture.valid()) {
        m_impl->abortReq.store(true, std::memory_order_relaxed);
        m_impl->loadFuture.wait();
    }
    m_impl->loadFuture = {};
    m_impl->abortReq.store(false, std::memory_order_relaxed);
    m_impl->loaded = false;
    m_impl->frames.clear();
    m_impl->durations.clear();
    m_impl->loading.store(true);
    m_impl->loadFuture = std::async(std::launch::async, [this, path]() -> bool {
        return this->loadImpl(path);
    });
    return true;
}

bool WebmPlayer::isLoading() const { return m_impl->loading.load(); }

bool WebmPlayer::load(const std::string& path) {
    unload();
    return loadImpl(path);
}

bool WebmPlayer::loadImpl(const std::string& path) {
    auto cleanup = [this]() {
        m_impl->loading.store(false);
        m_impl->loaded = false;
        m_impl->frames.clear();
        m_impl->durations.clear();
        m_impl->w = m_impl->h = 0;
        m_impl->frameCount = 0;
    };

    if (m_impl->abortReq.load(std::memory_order_relaxed)) { cleanup(); return false; }

    auto bytes = readFileBytes(path);
    if (bytes.empty()) {
        dbgPrint("[WebmPlayer] 无法读取文件: %s\n", path.c_str());
        cleanup(); return false;
    }

    if (m_impl->abortReq.load(std::memory_order_relaxed)) { cleanup(); return false; }

    std::vector<webmc::WebMFrame> decoded;
    std::string err;
    if (!webmc::decodeWebMFrames(bytes.data(), bytes.size(), decoded, &err)) {
        dbgPrint("[WebmPlayer] 解码失败: %s (%s)\n", err.c_str(), path.c_str());
        cleanup(); return false;
    }

    if (m_impl->abortReq.load(std::memory_order_relaxed)) { cleanup(); return false; }

    if (decoded.empty()) { cleanup(); return false; }

    m_impl->w = decoded[0].w;
    m_impl->h = decoded[0].h;
    m_impl->frameCount = (int)decoded.size();
    m_impl->frames.reserve(decoded.size());
    m_impl->durations.reserve(decoded.size());

    for (auto& f : decoded) {
        m_impl->frames.push_back(std::move(f.rgba));
        m_impl->durations.push_back(f.durationSec > 0 ? f.durationSec : 0.1);
    }

    m_impl->curFrame = 0;
    m_impl->timeAccumSec = 0;
    m_impl->ctlPaused = false;
    m_impl->ctlSpeed = 1.0;
    m_impl->ctlLoop = true;
    m_impl->loaded = true;

    dbgPrint("[WebmPlayer] 加载成功: %s %dx%d %d帧\n",
             path.c_str(), m_impl->w, m_impl->h, m_impl->frameCount);
    m_impl->loading.store(false);
    return true;
}

void WebmPlayer::unload() {
    if (m_impl->loadFuture.valid()) {
        m_impl->abortReq.store(true, std::memory_order_relaxed);
        m_impl->loadFuture.wait();
    }
    m_impl->loadFuture = {};
    m_impl->abortReq.store(false, std::memory_order_relaxed);
    m_impl->loading.store(false);
    m_impl->loaded = false;
    m_impl->frames.clear();
    m_impl->durations.clear();
    m_impl->w = m_impl->h = 0;
    m_impl->frameCount = 0;
    m_impl->curFrame = 0;
    m_impl->timeAccumSec = 0;
    m_impl->ctlPaused = false;
    m_impl->ctlSpeed = 1.0;
    m_impl->ctlLoop = true;
}

void WebmPlayer::abortLoad() {
    if (m_impl->loadFuture.valid()) {
        m_impl->abortReq.store(true, std::memory_order_relaxed);
        return;
    }
    unload();
}

bool WebmPlayer::update(double dtSeconds) {
    if (!m_impl->loaded || m_impl->frameCount <= 1) return false;
    if (m_impl->ctlPaused) return false;

    int wasFrame = m_impl->curFrame;

    // 累积时间（乘以速度）；限制最大累积防止卡顿后跳帧过多(最多累积2帧时长)
    double maxAccum = m_impl->durations[m_impl->curFrame] * 2.0;
    m_impl->timeAccumSec += dtSeconds * m_impl->ctlSpeed;
    if (m_impl->timeAccumSec > maxAccum)
        m_impl->timeAccumSec = maxAccum;

    // 推进帧
    if (m_impl->timeAccumSec >= m_impl->durations[m_impl->curFrame]) {
        m_impl->timeAccumSec -= m_impl->durations[m_impl->curFrame];
        int next = m_impl->curFrame + 1;
        if (next >= m_impl->frameCount) {
            if (m_impl->ctlLoop) {
                m_impl->curFrame = 0;
                m_impl->timeAccumSec = 0;
            } else {
                m_impl->curFrame = m_impl->frameCount - 1;
                m_impl->timeAccumSec = 0;
                m_impl->ctlPaused = true;
            }
        } else {
            m_impl->curFrame = next;
        }
    }

    return (m_impl->curFrame != wasFrame);
}

const uint8_t* WebmPlayer::getFrameRGBA() const {
    if (!m_impl->loaded || m_impl->frames.empty()) return nullptr;
    int idx = std::clamp(m_impl->curFrame, 0, (int)m_impl->frames.size() - 1);
    return m_impl->frames[idx].data();
}

int WebmPlayer::getWidth() const { return m_impl->w; }
int WebmPlayer::getHeight() const { return m_impl->h; }

bool WebmPlayer::isAnimated() const { return m_impl->loaded && m_impl->frameCount > 1; }
bool WebmPlayer::isLoaded() const { return m_impl->loaded; }

void WebmPlayer::reset() {
    if (!m_impl->loaded) return;
    m_impl->curFrame = 0;
    m_impl->timeAccumSec = 0;
}

void WebmPlayer::setPaused(bool p) { m_impl->ctlPaused = p; }
bool WebmPlayer::isPaused() const { return m_impl->ctlPaused; }

void WebmPlayer::setSpeed(double s) {
    if (s < 0.25) s = 0.25;
    if (s > 4.0) s = 4.0;
    m_impl->ctlSpeed = s;
}

double WebmPlayer::getSpeed() const { return m_impl->ctlSpeed; }

void WebmPlayer::setLoop(bool on) { m_impl->ctlLoop = on; }
bool WebmPlayer::isLooped() const { return m_impl->ctlLoop; }

double WebmPlayer::duration() const {
    if (!m_impl->loaded) return 0;
    return m_impl->totalDuration();
}

double WebmPlayer::position() const {
    if (!m_impl->loaded || m_impl->durations.empty()) return 0;
    double acc = 0;
    for (int i = 0; i < m_impl->curFrame && i < (int)m_impl->durations.size(); i++)
        acc += m_impl->durations[i];
    return acc + m_impl->timeAccumSec;
}

void WebmPlayer::seek(double tSeconds) {
    if (!m_impl->loaded || m_impl->durations.empty()) return;
    double total = m_impl->totalDuration();
    if (total <= 0) return;

    double t = tSeconds;
    if (m_impl->ctlLoop) {
        if (t < 0) t += total * (int)std::ceil(-t / total);
        t = std::fmod(t, total);
    } else {
        t = std::clamp(t, 0.0, total - 0.001);
    }

    int frame = 0; double inFrame = 0;
    m_impl->locateTime(t, frame, inFrame);
    m_impl->curFrame = frame;
    m_impl->timeAccumSec = inFrame;
}

void WebmPlayer::stepFrame(int dir) {
    if (!m_impl->loaded || m_impl->frameCount <= 0) return;

    if (dir > 0) {
        int next = m_impl->curFrame + 1;
        if (next >= m_impl->frameCount) {
            if (m_impl->ctlLoop) next = 0;
            else next = m_impl->frameCount - 1; // 末帧不前进
        }
        m_impl->curFrame = next;
        m_impl->timeAccumSec = 0;
    } else {
        if (m_impl->timeAccumSec > 0.03 || m_impl->curFrame <= 0) {
            m_impl->timeAccumSec = 0;
        } else {
            int prev = m_impl->curFrame - 1;
            if (prev < 0) {
                if (m_impl->ctlLoop) prev = m_impl->frameCount - 1;
                else prev = 0;
            }
            m_impl->curFrame = prev;
            m_impl->timeAccumSec = 0;
        }
    }
}

int WebmPlayer::currentFrame() const { return m_impl ? m_impl->curFrame : 0; }
int WebmPlayer::totalFrames() const { return m_impl ? m_impl->frameCount : 0; }
