// ============================================================================
// cursor_player.cpp — Animated Cursor (.ani) 播放器
// 基于 cursor_format 的纯 C++ 解码，逐帧 RGBA 输出。
// ============================================================================
#include "cursor_player.h"
#include "cursor_format.h"
#include "image_decoder.h"  // readFileBytes
#include "log.h"

#include <algorithm>
#include <cstring>
#include <future>
#include <atomic>

struct CursorPlayer::Impl {
    std::vector<cursor::CursorFrame> frames;  // 解码后的帧
    std::vector<uint8_t> rgba;                // 当前帧 RGBA 缓冲
    int frameW = 0;
    int frameH = 0;
    int frameCount = 0;
    int curFrame = 0;
    bool loaded = false;
    bool firstFrameReady = false;

    std::future<bool> loadFuture;
    std::atomic<bool> loading{false};
    // #1550: 非阻塞中止
    std::atomic<bool> abortReq{false};

    double timeAccum = 0;
    // #7422: 播放控制
    bool ctlPaused = false;
    double ctlSpeed = 1.0;
    bool ctlLoop = true;

    // #7422: 帧k起点时刻(秒)
    double frameStartSec(int k) const {
        double t = 0;
        for (int i = 0; i < k && i < (int)frames.size(); i++) {
            double d = frames[i].delay;
            t += (d > 0 ? d : 0.1);
        }
        return t;
    }
    double totalDurSec() const { return frameStartSec((int)frames.size()); }

    void renderFrameToRGBA(int idx) {
        if (idx < 0 || idx >= (int)frames.size()) return;
        auto& frame = frames[idx];
        if (frame.images.empty()) return;

        const auto& img = frame.images[0];
        frameW = img.width;
        frameH = img.height;
        rgba = img.rgba;
    }
};

CursorPlayer::CursorPlayer() : m_impl(std::make_unique<Impl>()) {
}

CursorPlayer::~CursorPlayer() {
    unload();
}

bool CursorPlayer::loadAsync(const std::string& path) {
    // #1550: 上一加载在飞: 非阻塞中止
    if (m_impl->loadFuture.valid()) {
        m_impl->abortReq.store(true, std::memory_order_relaxed);
        m_impl->loadFuture.wait();
    }
    m_impl->loadFuture = {};
    m_impl->abortReq.store(false, std::memory_order_relaxed);
    m_impl->loaded = false;
    m_impl->frames.clear();
    m_impl->rgba.clear();
    m_impl->loading.store(true);
    m_impl->loadFuture = std::async(std::launch::async, [this, path]() -> bool {
        return this->loadImpl(path);
    });
    return true;
}

void CursorPlayer::abortLoad() {
    if (m_impl->loadFuture.valid()) {
        m_impl->abortReq.store(true, std::memory_order_relaxed);
        return;
    }
    unload();
}

bool CursorPlayer::isLoading() const {
    return m_impl->loading.load();
}

bool CursorPlayer::isAnimatedFile(const std::string& path) {
    // 快速检查：读文件头判断是否为 ANI
    auto bytes = readFileBytes(path);
    if (bytes.size() < 12) return false;
    return cursor::isANI(bytes.data(), bytes.size());
}

bool CursorPlayer::load(const std::string& path) {
    unload();
    return loadImpl(path);
}

bool CursorPlayer::loadImpl(const std::string& path) {
    // #1550: 自清理协议 — 失败清数据+loading; 中止检查点
    auto cleanup = [this]() {
        m_impl->loading.store(false);
        m_impl->frames.clear();
        m_impl->rgba.clear();
        m_impl->loaded = false;
    };
    if (m_impl->abortReq.load(std::memory_order_relaxed)) {
        cleanup();
        return false;
    }
    auto bytes = readFileBytes(path);
    if (bytes.empty()) {
        dbgPrint("[CursorPlayer] 无法读取文件: %s\n", path.c_str());
        cleanup();
        return false;
    }

    const uint8_t* data = bytes.data();
    size_t size = bytes.size();

    // 根据 magic 选择解码器
    if (cursor::isANI(data, size)) {
        if (!cursor::decodeANI(data, size, m_impl->frames)) {
            dbgPrint("[CursorPlayer] ANI 解码失败: %s\n", path.c_str());
            cleanup();
            return false;
        }
    } else if (cursor::isCUR(data, size)) {
        // 静态 CUR — 单帧
        if (!cursor::decodeCUR(data, size, m_impl->frames)) {
            dbgPrint("[CursorPlayer] CUR 解码失败: %s\n", path.c_str());
            cleanup();
            return false;
        }
    } else if (cursor::isXCursor(data, size)) {
        if (!cursor::decodeXCursor(data, size, m_impl->frames)) {
            dbgPrint("[CursorPlayer] XCursor 解码失败: %s\n", path.c_str());
            cleanup();
            return false;
        }
    } else {
        dbgPrint("[CursorPlayer] 无法识别的光标格式: %s\n", path.c_str());
        cleanup();
        return false;
    }

    // #1550: 解码后再次检查中止（decodeANI 可能较慢）
    if (m_impl->abortReq.load(std::memory_order_relaxed)) {
        cleanup();
        return false;
    }

    m_impl->frameCount = (int)m_impl->frames.size();
    if (m_impl->frameCount == 0) {
        dbgPrint("[CursorPlayer] 无帧: %s\n", path.c_str());
        cleanup();
        return false;
    }

    // 解码第一帧到 RGBA
    m_impl->renderFrameToRGBA(0);
    if (m_impl->rgba.empty()) {
        dbgPrint("[CursorPlayer] 首帧渲染失败: %s\n", path.c_str());
        cleanup();
        return false;
    }

    m_impl->curFrame = 0;
    m_impl->timeAccum = 0;
    m_impl->firstFrameReady = true;
    m_impl->loaded = true;
    // #7422: 新加载重置播放控制
    m_impl->ctlPaused = false;
    m_impl->ctlSpeed = 1.0;
    m_impl->ctlLoop = true;

    dbgPrint("[CursorPlayer] 加载成功: %s %dx%d %d帧\n",
             path.c_str(), m_impl->frameW, m_impl->frameH, m_impl->frameCount);
    m_impl->loading.store(false);
    return true;
}

void CursorPlayer::unload() {
    if (m_impl->loadFuture.valid()) {
        m_impl->abortReq.store(true, std::memory_order_relaxed);
        m_impl->loadFuture.wait();
    }
    m_impl->loadFuture = {};
    m_impl->abortReq.store(false, std::memory_order_relaxed);
    m_impl->loading.store(false);
    m_impl->loaded = false;
    m_impl->firstFrameReady = false;
    m_impl->frames.clear();
    m_impl->rgba.clear();
    m_impl->frameW = 0;
    m_impl->frameH = 0;
    // #7422: 卸载重置播放控制
    m_impl->ctlPaused = false;
    m_impl->ctlSpeed = 1.0;
    m_impl->ctlLoop = true;
    m_impl->frameCount = 0;
    m_impl->curFrame = 0;
    m_impl->timeAccum = 0;
}

bool CursorPlayer::update(double dtSeconds) {
    if (!m_impl->loaded || m_impl->frameCount <= 1) return false;
    // #7422: 暂停不推进
    if (m_impl->ctlPaused) return false;

    m_impl->timeAccum += dtSeconds * m_impl->ctlSpeed;
    double delay = m_impl->frames[m_impl->curFrame].delay;
    if (delay <= 0) delay = 0.1; // 默认 100ms

    if (m_impl->timeAccum < delay) return false;

    // 防止大 dt 跳帧
    if (m_impl->timeAccum > delay * 10) {
        m_impl->timeAccum = delay;
    }
    m_impl->timeAccum -= delay;

    int next = m_impl->curFrame + 1;
    if (next >= m_impl->frameCount) {
        if (m_impl->ctlLoop) {
            next = 0;
        } else {
            // #7422: 非循环末尾 — 停在末帧并暂停
            m_impl->ctlPaused = true;
            return false;
        }
    }

    m_impl->renderFrameToRGBA(next);
    m_impl->curFrame = next;
    return true;
}

const uint8_t* CursorPlayer::getFrameRGBA() const {
    if (!m_impl->firstFrameReady) return nullptr;
    return m_impl->rgba.data();
}

int CursorPlayer::getWidth() const { return m_impl->frameW; }
int CursorPlayer::getHeight() const { return m_impl->frameH; }

bool CursorPlayer::isAnimated() const {
    return m_impl->loaded && m_impl->frameCount > 1;
}

bool CursorPlayer::isLoaded() const { return m_impl->loaded; }

void CursorPlayer::reset() {
    if (!m_impl->loaded) return;
    m_impl->renderFrameToRGBA(0);
    m_impl->curFrame = 0;
    m_impl->timeAccum = 0;
}

// ============================================================================
// #7422: 播放控制(看图模式视频面板接管)
// ============================================================================
void CursorPlayer::setPaused(bool p) { m_impl->ctlPaused = p; }
bool CursorPlayer::isPaused() const { return m_impl->ctlPaused; }
void CursorPlayer::setSpeed(double s) {
    if (s < 0.25) s = 0.25;
    if (s > 4.0) s = 4.0;
    m_impl->ctlSpeed = s;
}
double CursorPlayer::getSpeed() const { return m_impl->ctlSpeed; }
void CursorPlayer::setLoop(bool on) { m_impl->ctlLoop = on; }
bool CursorPlayer::isLooped() const { return m_impl->ctlLoop; }
double CursorPlayer::duration() const {
    if (!m_impl->loaded) return 0;
    return m_impl->totalDurSec();
}
double CursorPlayer::position() const {
    if (!m_impl->loaded || m_impl->frameCount <= 0) return 0;
    return m_impl->frameStartSec(m_impl->curFrame) + m_impl->timeAccum;
}
void CursorPlayer::seek(double tSeconds) {
    if (!m_impl->loaded || m_impl->frameCount <= 0) return;
    double total = m_impl->totalDurSec();
    if (total <= 0) return;
    double t = tSeconds;
    if (m_impl->ctlLoop) {
        if (t < 0) t += total * std::ceil(-t / total);
        t = std::fmod(t, total);
    } else {
        t = std::clamp(t, 0.0, total - 1e-4);
    }
    int k = 0;
    for (int i = 0; i < m_impl->frameCount; i++) {
        if (m_impl->frameStartSec(i) <= t) k = i;
        else break;
    }
    m_impl->renderFrameToRGBA(k);
    m_impl->curFrame = k;
    m_impl->timeAccum = t - m_impl->frameStartSec(k);
}
void CursorPlayer::stepFrame(int dir) {
    if (!m_impl->loaded || m_impl->frameCount <= 0) return;
    if (dir > 0) {
        int next = m_impl->curFrame + 1;
        if (next >= m_impl->frameCount) {
            if (m_impl->ctlLoop) next = 0;
            else next = m_impl->frameCount - 1;
        }
        m_impl->renderFrameToRGBA(next);
        m_impl->curFrame = next;
        m_impl->timeAccum = 0;
    } else {
        if (m_impl->timeAccum > 0.03 || m_impl->curFrame <= 0) {
            m_impl->timeAccum = 0;
        } else {
            m_impl->curFrame--;
            m_impl->renderFrameToRGBA(m_impl->curFrame);
            m_impl->timeAccum = 0;
        }
    }
}
int CursorPlayer::currentFrame() const { return m_impl ? m_impl->curFrame : 0; }
int CursorPlayer::totalFrames() const { return m_impl ? m_impl->frameCount : 0; }
