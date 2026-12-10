// ============================================================================
// webp_player.cpp — Animated WebP 播放器（基于 libwebp demux + decode）
// ============================================================================
#include "webp_player.h"
#include "image_decoder.h"  // readFileBytes
#include "log.h"

#include <algorithm>
#include <cstring>
#include <future>
#include <atomic>

#include "webp/decode.h"
#include "webp/demux.h"
#include "webp/mux_types.h"  // WebPMuxAnimDispose, WebPMuxAnimBlend

struct WebpPlayer::Impl {
    std::vector<uint8_t> fileData;   // 原始 WebP 文件数据（demuxer 保持指针引用）
    WebPDemuxer* demux = nullptr;
    WebPIterator iter;

    std::vector<uint8_t> rgba;       // 画布 RGBA 缓冲
    std::vector<uint8_t> frameRgba;  // 单帧 RGBA 解码缓冲
    int canvasW = 0;
    int canvasH = 0;
    int frameCount = 0;
    bool loaded = false;
    bool firstFrameReady = false;
    bool hasIterator = false;

    // 异步加载状态
    std::future<bool> loadFuture;
    std::atomic<bool> loading{false};
    // 非阻塞中止
    std::atomic<bool> abortReq{false};

    int curFrameNum = 0;             // 当前已解码的帧号 (1-based)
    int frameDelayMs = 0;
    double timeAccumMs = 0;
    // 播放控制
    bool ctlPaused = false;
    double ctlSpeed = 1.0;
    bool ctlLoop = true;

    int prevX = 0, prevY = 0, prevW = 0, prevH = 0;
    int prevDispose = 0;
    bool hasPrev = false;

    // 解码指定帧到 frameRgba，并合成到画布
    bool decodeFrame(int frameNum) {
        if (!WebPDemuxGetFrame(demux, frameNum, &iter)) {
            dbgPrint("[WebpPlayer] WebPDemuxGetFrame(%d) 失败\n", frameNum);
            return false;
        }

        // 处理前一帧的 disposal
        if (hasPrev && prevDispose == WEBP_MUX_DISPOSE_BACKGROUND) {
            uint8_t* dst = rgba.data();
            for (int y = prevY; y < prevY + prevH && y < canvasH; y++) {
                for (int x = prevX; x < prevX + prevW && x < canvasW; x++) {
                    if (x < 0 || y < 0) continue;
                    size_t off = ((size_t)y * canvasW + x) * 4;
                    dst[off + 0] = 0;
                    dst[off + 1] = 0;
                    dst[off + 2] = 0;
                    dst[off + 3] = 0;
                }
            }
        }

        // 解码当前帧
        int fw = iter.width;
        int fh = iter.height;
        if (fw <= 0 || fh <= 0 || fw > 8192 || fh > 8192) {
            dbgPrint("[WebpPlayer] 非法帧尺寸 %dx%d\n", fw, fh);
            return false;
        }

        frameRgba.resize((size_t)fw * fh * 4);
        WebPBitstreamFeatures features;
        if (WebPGetFeatures(iter.fragment.bytes, iter.fragment.size, &features) != VP8_STATUS_OK) {
            dbgPrint("[WebpPlayer] WebPGetFeatures 失败\n");
            return false;
        }

        uint8_t* decoded = WebPDecodeRGBAInto(iter.fragment.bytes, iter.fragment.size,
                                               frameRgba.data(), (int)frameRgba.size(),
                                               fw * 4);
        if (!decoded) {
            dbgPrint("[WebpPlayer] WebPDecodeRGBAInto 失败 (frame %d)\n", frameNum);
            return false;
        }

        // 合成到画布
        int xOff = iter.x_offset;
        int yOff = iter.y_offset;
        int blend = iter.blend_method;
        uint8_t* dst = rgba.data();
        const uint8_t* src = frameRgba.data();

        for (int y = 0; y < fh; y++) {
            int dstY = yOff + y;
            if (dstY < 0 || dstY >= canvasH) continue;
            for (int x = 0; x < fw; x++) {
                int dstX = xOff + x;
                if (dstX < 0 || dstX >= canvasW) continue;
                size_t srcOff = ((size_t)y * fw + x) * 4;
                size_t dstOff = ((size_t)dstY * canvasW + dstX) * 4;

                if (blend == WEBP_MUX_BLEND && src[srcOff + 3] > 0) {
                    // Alpha blend: src over dst
                    uint8_t sa = src[srcOff + 3];
                    if (sa == 255) {
                        dst[dstOff + 0] = src[srcOff + 0];
                        dst[dstOff + 1] = src[srcOff + 1];
                        dst[dstOff + 2] = src[srcOff + 2];
                        dst[dstOff + 3] = 255;
                    } else {
                        float a = sa / 255.0f;
                        float ia = 1.0f - a;
                        dst[dstOff + 0] = (uint8_t)(src[srcOff + 0] * a + dst[dstOff + 0] * ia);
                        dst[dstOff + 1] = (uint8_t)(src[srcOff + 1] * a + dst[dstOff + 1] * ia);
                        dst[dstOff + 2] = (uint8_t)(src[srcOff + 2] * a + dst[dstOff + 2] * ia);
                        dst[dstOff + 3] = (uint8_t)(sa + dst[dstOff + 3] * ia);
                    }
                } else if (blend == WEBP_MUX_BLEND && src[srcOff + 3] == 0) {
                    // 完全透明，不修改
                } else {
                    // No blend: 直接替换
                    dst[dstOff + 0] = src[srcOff + 0];
                    dst[dstOff + 1] = src[srcOff + 1];
                    dst[dstOff + 2] = src[srcOff + 2];
                    dst[dstOff + 3] = src[srcOff + 3];
                }
            }
        }

        // 保存当前帧信息用于下一帧 disposal
        prevX = xOff;
        prevY = yOff;
        prevW = fw;
        prevH = fh;
        prevDispose = iter.dispose_method;
        hasPrev = true;

        frameDelayMs = (iter.duration > 0) ? (int)iter.duration : 100;
        curFrameNum = frameNum;
        return true;
    }

    // 帧间 blend/dispose 增量叠加语义: 画布状态仅对 curFrameNum+1 连续解码有效,
    // 跳帧/回退必须从帧1顺序重解码重建画布(直接叠加=花屏 #3296/refine3 项7)
    bool decodeToFrame(int frameNum) {
        if (frameNum < 1 || frameNum > frameCount) return false;
        if (frameNum != curFrameNum + 1 || curFrameNum < 1) {
            std::fill(rgba.begin(), rgba.end(), 0);
            hasPrev = false;
            for (int f = 1; f < frameNum; f++) {
                if (!decodeFrame(f)) return false;
            }
        }
        return decodeFrame(frameNum);
    }
};

WebpPlayer::WebpPlayer() : m_impl(std::make_unique<Impl>()) {
}

WebpPlayer::~WebpPlayer() {
    unload();
}

bool WebpPlayer::loadAsync(const std::string& path) {
    // 上一加载在飞: 非阻塞中止(工作线程检查点退出, ms级)
    if (m_impl->loadFuture.valid()) {
        m_impl->abortReq.store(true, std::memory_order_relaxed);
        m_impl->loadFuture.wait();
    }
    m_impl->loadFuture = {};
    m_impl->abortReq.store(false, std::memory_order_relaxed);
    m_impl->loaded = false;
    m_impl->rgba.clear();
    m_impl->frameRgba.clear();
    m_impl->loading.store(true);
    m_impl->loadFuture = std::async(std::launch::async, [this, path]() -> bool {
        return this->loadImpl(path);
    });
    return true;
}

bool WebpPlayer::isLoading() const {
    return m_impl->loading.load();
}

bool WebpPlayer::isAnimatedFile(const std::string& path) {
    // 只读取文件头，用 WebPGetFeatures 检测 has_animation 标志
    // 无需完整解码，快速判断
    auto bytes = readFileBytes(path);
    if (bytes.empty()) return false;

    WebPBitstreamFeatures features;
    VP8StatusCode rc = WebPGetFeatures(bytes.data(), bytes.size(), &features);
    if (rc != VP8_STATUS_OK) {
        // 无法解析为 WebP 位流（可能是 VP8X 容器格式），尝试用 demux 判断
        WebPData wd;
        wd.bytes = bytes.data();
        wd.size = bytes.size();
        WebPDemuxer* demux = WebPDemux(&wd);
        if (!demux) return false;
        int frameCount = (int)WebPDemuxGetI(demux, WEBP_FF_FRAME_COUNT);
        WebPDemuxDelete(demux);
        return frameCount > 1;
    }

    return features.has_animation != 0;
}


bool WebpPlayer::load(const std::string& path) {
    unload();
    return loadImpl(path);
}

bool WebpPlayer::loadImpl(const std::string& path) {
    // 注意：不调用 unload()，由调用者负责
    // 自清理协议 — 返回前(任何路径)清 loading; 失败清数据
    auto cleanup = [this]() {
        m_impl->loading.store(false);
        if (m_impl->hasIterator) {
            WebPDemuxReleaseIterator(&m_impl->iter);
            m_impl->hasIterator = false;
        }
        if (m_impl->demux) {
            WebPDemuxDelete(m_impl->demux);
            m_impl->demux = nullptr;
        }
        m_impl->loaded = false;
        m_impl->firstFrameReady = false;
        m_impl->fileData.clear();
        m_impl->rgba.clear();
        m_impl->frameRgba.clear();
    };

    // 中止检查点（进入即查）
    if (m_impl->abortReq.load(std::memory_order_relaxed)) {
        cleanup();
        return false;
    }
    auto bytes = readFileBytes(path);
    if (bytes.empty()) {
        dbgPrint("[WebpPlayer] 无法读取文件: %s\n", path.c_str());
        cleanup();
        return false;
    }
    m_impl->fileData = std::move(bytes);

    WebPData wd;
    wd.bytes = m_impl->fileData.data();
    wd.size = m_impl->fileData.size();

    m_impl->demux = WebPDemux(&wd);
    if (!m_impl->demux) {
        dbgPrint("[WebpPlayer] WebPDemux 失败: %s\n", path.c_str());
        cleanup();
        return false;
    }

    m_impl->canvasW = (int)WebPDemuxGetI(m_impl->demux, WEBP_FF_CANVAS_WIDTH);
    m_impl->canvasH = (int)WebPDemuxGetI(m_impl->demux, WEBP_FF_CANVAS_HEIGHT);
    m_impl->frameCount = (int)WebPDemuxGetI(m_impl->demux, WEBP_FF_FRAME_COUNT);

    if (m_impl->canvasW <= 0 || m_impl->canvasH <= 0 ||
        m_impl->canvasW > 8192 || m_impl->canvasH > 8192) {
        dbgPrint("[WebpPlayer] 非法画布尺寸 %dx%d: %s\n",
                 m_impl->canvasW, m_impl->canvasH, path.c_str());
        cleanup();
        return false;
    }

    m_impl->rgba.assign((size_t)m_impl->canvasW * m_impl->canvasH * 4, 0);

    // 解码第一帧
    if (!m_impl->decodeFrame(1)) {
        dbgPrint("[WebpPlayer] 首帧解码失败: %s\n", path.c_str());
        cleanup();
        return false;
    }
    m_impl->hasIterator = true;

    m_impl->firstFrameReady = true;
    m_impl->loaded = true;
    m_impl->timeAccumMs = 0;
    // 新加载重置播放控制
    m_impl->ctlPaused = false;
    m_impl->ctlSpeed = 1.0;
    m_impl->ctlLoop = true;

    dbgPrint("[WebpPlayer] 加载成功: %s %dx%d %d帧 delay=%dms\n",
             path.c_str(), m_impl->canvasW, m_impl->canvasH,
             m_impl->frameCount, m_impl->frameDelayMs);
    m_impl->loading.store(false);
    return true;
}

void WebpPlayer::unload() {
    // 等待异步加载完成（abortLoad 可先非阻塞置位中止）
    if (m_impl->loadFuture.valid()) {
        m_impl->abortReq.store(true, std::memory_order_relaxed);
        m_impl->loadFuture.wait();
    }
    m_impl->loadFuture = {};
    m_impl->abortReq.store(false, std::memory_order_relaxed);
    m_impl->loading.store(false);
    if (m_impl->hasIterator) {
        WebPDemuxReleaseIterator(&m_impl->iter);
        m_impl->hasIterator = false;
    }
    if (m_impl->demux) {
        WebPDemuxDelete(m_impl->demux);
        m_impl->demux = nullptr;
    }
    m_impl->loaded = false;
    m_impl->firstFrameReady = false;
    m_impl->fileData.clear();
    m_impl->rgba.clear();
    m_impl->frameRgba.clear();
    m_impl->canvasW = 0;
    m_impl->canvasH = 0;
    m_impl->frameCount = 0;
    m_impl->timeAccumMs = 0;
    m_impl->frameDelayMs = 0;
    m_impl->curFrameNum = 0;
    m_impl->hasPrev = false;
    // 卸载重置播放控制
    m_impl->ctlPaused = false;
    m_impl->ctlSpeed = 1.0;
    m_impl->ctlLoop = true;
}

void WebpPlayer::abortLoad() {
    if (m_impl->loadFuture.valid()) {
        // 在飞: 置中止标志立即返回; 工作线程在检查点退出并自清理
        m_impl->abortReq.store(true, std::memory_order_relaxed);
        return;
    }
    unload();
}

bool WebpPlayer::update(double dtSeconds) {
    if (!m_impl->loaded || m_impl->frameCount <= 1) return false;
    // 暂停不推进
    if (m_impl->ctlPaused) return false;

    m_impl->timeAccumMs += dtSeconds * 1000.0 * m_impl->ctlSpeed;
    if (m_impl->timeAccumMs < m_impl->frameDelayMs) return false;

    if (m_impl->timeAccumMs > m_impl->frameDelayMs * 10) {
        m_impl->timeAccumMs = m_impl->frameDelayMs;
    }
    m_impl->timeAccumMs -= m_impl->frameDelayMs;

    int nextFrame = m_impl->curFrameNum + 1;
    if (nextFrame > m_impl->frameCount) {
        if (m_impl->ctlLoop) {
            // 循环：重置画布并从头开始
            std::fill(m_impl->rgba.begin(), m_impl->rgba.end(), 0);
            m_impl->hasPrev = false;
            nextFrame = 1;
        } else {
            // 非循环末尾 — 停在末帧并暂停
            m_impl->ctlPaused = true;
            return false;
        }
    }

    if (!m_impl->decodeFrame(nextFrame)) {
        dbgPrint("[WebpPlayer] 帧 %d 解码失败\n", nextFrame);
        return false;
    }
    return true;
}

const uint8_t* WebpPlayer::getFrameRGBA() const {
    if (!m_impl->firstFrameReady) return nullptr;
    return m_impl->rgba.data();
}

int WebpPlayer::getWidth() const { return m_impl->canvasW; }
int WebpPlayer::getHeight() const { return m_impl->canvasH; }

bool WebpPlayer::isAnimated() const {
    return m_impl->loaded && m_impl->frameCount > 1;
}

bool WebpPlayer::isLoaded() const { return m_impl->loaded; }

void WebpPlayer::reset() {
    if (!m_impl->loaded) return;
    std::fill(m_impl->rgba.begin(), m_impl->rgba.end(), 0);
    m_impl->hasPrev = false;
    m_impl->decodeFrame(1);
    m_impl->timeAccumMs = 0;
}

// ============================================================================
// 播放控制(看图模式视频面板接管) — 帧时长统一(frameDelayMs)
// ============================================================================
void WebpPlayer::setPaused(bool p) { m_impl->ctlPaused = p; }
bool WebpPlayer::isPaused() const { return m_impl->ctlPaused; }
void WebpPlayer::setSpeed(double s) {
    if (s < 0.25) s = 0.25;
    if (s > 4.0) s = 4.0;
    m_impl->ctlSpeed = s;
}
double WebpPlayer::getSpeed() const { return m_impl->ctlSpeed; }
void WebpPlayer::setLoop(bool on) { m_impl->ctlLoop = on; }
bool WebpPlayer::isLooped() const { return m_impl->ctlLoop; }
double WebpPlayer::duration() const {
    if (!m_impl->loaded || m_impl->frameCount <= 0) return 0;
    return (double)m_impl->frameCount * m_impl->frameDelayMs / 1000.0;
}
double WebpPlayer::position() const {
    if (!m_impl->loaded || m_impl->frameCount <= 0) return 0;
    // curFrameNum 1-based → 0基帧序
    return ((m_impl->curFrameNum - 1) * m_impl->frameDelayMs + m_impl->timeAccumMs) / 1000.0;
}
void WebpPlayer::seek(double tSeconds) {
    if (!m_impl->loaded || m_impl->frameCount <= 0) return;
    double total = duration() * 1000.0;
    if (total <= 0) return;
    double t = tSeconds * 1000.0;
    if (m_impl->ctlLoop) {
        if (t < 0) t += total * std::ceil(-t / total);
        t = std::fmod(t, total);
    } else {
        t = std::clamp(t, 0.0, total - 1.0);
    }
    int frame = (int)(t / m_impl->frameDelayMs) + 1;   // 1-based
    if (frame < 1) frame = 1;
    if (frame > m_impl->frameCount) frame = m_impl->frameCount;
    // 重解码重建增量画布(frame==curFrameNum+1 时零开销直通)
    if (m_impl->decodeToFrame(frame)) {
        m_impl->timeAccumMs = t - (frame - 1) * m_impl->frameDelayMs;
    }
}
void WebpPlayer::stepFrame(int dir) {
    if (!m_impl->loaded || m_impl->frameCount <= 0) return;
    if (dir > 0) {
        int next = m_impl->curFrameNum + 1;
        if (next > m_impl->frameCount) {
            if (m_impl->ctlLoop) {
                std::fill(m_impl->rgba.begin(), m_impl->rgba.end(), 0);
                m_impl->hasPrev = false;
                next = 1;
            } else next = m_impl->frameCount;
        }
        if (m_impl->decodeFrame(next)) m_impl->curFrameNum = next;
        m_impl->timeAccumMs = 0;
    } else {
        if (m_impl->timeAccumMs > 30.0 || m_impl->curFrameNum <= 1) {
            m_impl->timeAccumMs = 0;
        } else {
            // 回退同样需重解码重建画布(与 seek 同根 #3296)
            int prev = m_impl->curFrameNum - 1;
            if (m_impl->decodeToFrame(prev)) m_impl->curFrameNum = prev;
            m_impl->timeAccumMs = 0;
        }
    }
}
int WebpPlayer::currentFrame() const { return m_impl ? (m_impl->curFrameNum - 1) : 0; }
int WebpPlayer::totalFrames() const { return m_impl ? m_impl->frameCount : 0; }
