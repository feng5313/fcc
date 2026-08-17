// ============================================================================
// gif_player.cpp — 基于 AnimatedGIF (bitbank2) 的 GIF 动画播放器
// 预解码所有帧到内存，update() 零开销切换帧指针
// ============================================================================
#include "gif_player.h"
#include "image_decoder.h"  // readFileBytes
#include "log.h"
#include "AnimatedGIF.h"

#include <algorithm>
#include <cstring>
#include <future>
#include <atomic>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

struct PrevFrameInfo {
    int x = 0, y = 0, w = 0, h = 0;
    bool valid = false;
};

struct GifPlayer::Impl {
    // 预解码的所有帧（每帧 RGBA，与画布同尺寸）
    std::vector<std::vector<uint8_t>> frames;
    std::vector<int> frameDelays;  // 每帧延迟（毫秒）

    int canvasW = 0;
    int canvasH = 0;
    int frameCount = 0;
    bool loaded = false;

    // 异步加载状态
    std::future<bool> loadFuture;
    std::atomic<bool> loading{false};
    std::string loadingPath;
    // #1550: 非阻塞中止 — 主线程置位, loadImpl 解码循环检查点退出
    std::atomic<bool> abortReq{false};

    int curFrame = 0;
    double timeAccumMs = 0;
    // #7422: 播放控制
    bool ctlPaused = false;
    double ctlSpeed = 1.0;
    bool ctlLoop = true;

    // #7422: 帧k起点时刻(ms); k<0或超界返回边界值
    double frameStartMs(int k) const {
        double t = 0;
        for (int i = 0; i < k && i < frameCount; i++) {
            int d = frameDelays[i];
            t += (d > 0 ? d : 100);
        }
        return t;
    }
    double totalDurMs() const { return frameStartMs(frameCount); }

    // === 以下用于 load() 期间的逐帧解码 ===
    AnimatedGIF gif;
    std::vector<uint8_t> fileData;
    std::vector<uint8_t> rgba;  // 工作画布
    int curDisposalMethod = 0;
    int prevDisposalMethod = 0;
    int curFrameX = 0, curFrameY = 0, curFrameW = 0, curFrameH = 0;
    bool curHasTransparency = false;
    uint8_t curTransparentIndex = 0;
    uint8_t curBackgroundIndex = 0;
    PrevFrameInfo prevFrame;

    void doDisposal() {
        if (!prevFrame.valid) return;
        if (prevDisposalMethod == 2 || prevDisposalMethod == 3) {
            uint8_t* dst = rgba.data();
            for (int y = prevFrame.y; y < prevFrame.y + prevFrame.h && y < canvasH; y++) {
                for (int x = prevFrame.x; x < prevFrame.x + prevFrame.w && x < canvasW; x++) {
                    if (x < 0 || y < 0) continue;
                    size_t off = ((size_t)y * canvasW + x) * 4;
                    dst[off + 0] = 0;
                    dst[off + 1] = 0;
                    dst[off + 2] = 0;
                    dst[off + 3] = 0;
                }
            }
        }
        prevFrame.valid = false;
    }
};

static void gifDrawCallback(GIFDRAW *pDraw) {
    auto* impl = static_cast<GifPlayer::Impl*>(pDraw->pUser);
    if (!impl) return;

    int actualY = pDraw->iY + pDraw->y;
    int xOff = pDraw->iX;
    int lineW = pDraw->iWidth;
    const uint8_t* pal = pDraw->pPalette24;

    if (pDraw->y == 0) {
        impl->curDisposalMethod = pDraw->ucDisposalMethod;
        impl->curFrameX = pDraw->iX;
        impl->curFrameY = pDraw->iY;
        impl->curFrameW = pDraw->iWidth;
        impl->curFrameH = pDraw->iHeight;
        impl->curHasTransparency = pDraw->ucHasTransparency != 0;
        impl->curTransparentIndex = pDraw->ucTransparent;
        impl->curBackgroundIndex = pDraw->ucBackground;
    }

    uint8_t* dst = impl->rgba.data();
    bool hasTrans = pDraw->ucHasTransparency != 0;
    uint8_t transIdx = pDraw->ucTransparent;

    const uint8_t* src = pDraw->pPixels;
    for (int x = 0; x < lineW; x++) {
        int dstX = xOff + x;
        if (dstX < 0 || dstX >= impl->canvasW || actualY < 0 || actualY >= impl->canvasH) continue;

        uint8_t pixIdx = src[x];
        if (hasTrans && pixIdx == transIdx) continue;

        const uint8_t* pe = pal + pixIdx * 3;
        size_t off = ((size_t)actualY * impl->canvasW + dstX) * 4;
        dst[off + 0] = pe[0];
        dst[off + 1] = pe[1];
        dst[off + 2] = pe[2];
        dst[off + 3] = 255;
    }
}

GifPlayer::GifPlayer() : m_impl(std::make_unique<Impl>()) {}
GifPlayer::~GifPlayer() { unload(); }

bool GifPlayer::loadAsync(const std::string& path) {
    // 上一加载仍在飞: 非阻塞中止(工作线程在检查点退出, 未来得及发布的
    // 结果被丢弃 — loadingPath 比对兜底), 不阻塞主线程
    if (m_impl->loadFuture.valid())
        m_impl->abortReq.store(true, std::memory_order_relaxed);
    if (m_impl->loadFuture.valid()) m_impl->loadFuture.wait(); // abort后工作线程ms级退出
    m_impl->loadFuture = {};
    m_impl->abortReq.store(false, std::memory_order_relaxed);
    m_impl->loaded = false;      // 新加载开始: 旧帧立即失效
    m_impl->frames.clear();
    m_impl->frameDelays.clear();
    m_impl->loading.store(true);
    m_impl->loadingPath = path;

    // 在后台线程执行 loadImpl（不含 unload，避免自死锁）
    m_impl->loadFuture = std::async(std::launch::async, [this, path]() -> bool {
        return this->loadImpl(path);
    });
    return true;
}

void GifPlayer::abortLoad() {
    if (m_impl->loadFuture.valid()) {
        // 在飞: 置中止标志立即返回; 工作线程在下一检查点退出并自清理状态
        m_impl->abortReq.store(true, std::memory_order_relaxed);
        return;
    }
    unload();
}

bool GifPlayer::isLoading() const {
    return m_impl->loading.load();
}

bool GifPlayer::load(const std::string& path) {
    unload();  // 主线程调用时安全卸载旧状态
    return loadImpl(path);
}

bool GifPlayer::loadImpl(const std::string& path) {
    // 注意：不调用 unload()！由调用者（load/loadAsync）负责。
    // #1550: 自清理协议 — 返回前(任何路径)必须清 loading; 失败时清空数据,
    // 保证 abort/失败后 isLoaded()==false 且无残留半解码状态。
    auto cleanup = [this]() {
        m_impl->loading.store(false);
        m_impl->frames.clear();
        m_impl->frameDelays.clear();
        m_impl->fileData.clear();
        m_impl->rgba.clear();
        m_impl->loaded = false;
    };

    auto bytes = readFileBytes(path);
    if (bytes.empty()) { cleanup(); return false; }
    m_impl->fileData = std::move(bytes);

    m_impl->gif.begin(GIF_PALETTE_RGB888);
    m_impl->gif.setDrawType(GIF_DRAW_RAW);

    uint8_t* pGifData = m_impl->fileData.data();
    int gifDataSize = (int)m_impl->fileData.size();
    int rc = m_impl->gif.open(pGifData, gifDataSize, gifDrawCallback);
    if (rc == 0) {
        dbgPrint("[GIFPlayer] 打开失败: %s (error=%d)\n", path.c_str(),
                 m_impl->gif.getLastError());
        cleanup();
        return false;
    }

    m_impl->canvasW = m_impl->gif.getCanvasWidth();
    m_impl->canvasH = m_impl->gif.getCanvasHeight();
    if (m_impl->canvasW <= 0 || m_impl->canvasH <= 0 ||
        m_impl->canvasW > 8192 || m_impl->canvasH > 8192) {
        m_impl->gif.close();
        cleanup();
        return false;
    }

    m_impl->rgba.assign((size_t)m_impl->canvasW * m_impl->canvasH * 4, 0);

    // 获取帧数
    GIFINFO info;
    int reportedFrames = 0;
    if (m_impl->gif.getInfo(&info) && info.iFrameCount > 0) {
        reportedFrames = info.iFrameCount;
    }

    // 预解码所有帧
    m_impl->gif.reset();
    m_impl->prevFrame.valid = false;
    m_impl->frames.clear();
    m_impl->frameDelays.clear();

    // 限制预解码帧数（防止超大 GIF 消耗过多内存）
    // 960x720x4 = 2.6MB/帧, 100帧 = 260MB 上限
    const size_t MAX_TOTAL_BYTES = 300 * 1024 * 1024;
    size_t frameBytes = (size_t)m_impl->canvasW * m_impl->canvasH * 4;
    int maxFrames = (int)(MAX_TOTAL_BYTES / frameBytes);
    if (maxFrames < 1) maxFrames = 1;

    int decodeCount = 0;
    for (int i = 0; i < maxFrames * 2 + 10; i++) {  // 多迭代一些以防帧数估计不准
        // #1550: 中止检查点 — 每帧解码前检查, 切走时ms级退出
        if (m_impl->abortReq.load(std::memory_order_relaxed)) {
            m_impl->gif.close();
            dbgPrint("[GIFPlayer] 加载已中止: %s\n", path.c_str());
            cleanup();
            return false;
        }
        m_impl->doDisposal();

        int delay = 0;
        rc = m_impl->gif.playFrame(false, &delay, m_impl.get());
        if (rc < 0) {
            // 重置并继续（循环播放时最后一帧后可能返回 -1）
            break;
        }

        // 保存帧
        m_impl->frames.push_back(m_impl->rgba);
        m_impl->frameDelays.push_back(delay > 0 ? delay : 100);
        decodeCount++;

        // 更新 disposal 信息
        m_impl->prevDisposalMethod = m_impl->curDisposalMethod;
        m_impl->prevFrame.x = m_impl->curFrameX;
        m_impl->prevFrame.y = m_impl->curFrameY;
        m_impl->prevFrame.w = m_impl->curFrameW;
        m_impl->prevFrame.h = m_impl->curFrameH;
        m_impl->prevFrame.valid = true;

        if (rc == 0) break;  // 最后一帧
        if (decodeCount >= maxFrames) break;
    }

    if (decodeCount == 0) {
        // 预解码失败，尝试解码至少第一帧
        m_impl->gif.reset();
        std::fill(m_impl->rgba.begin(), m_impl->rgba.end(), 0);
        m_impl->prevFrame.valid = false;
        int delay = 0;
        rc = m_impl->gif.playFrame(false, &delay, m_impl.get());
        if (rc < 0) {
            m_impl->gif.close();
            cleanup();
            return false;
        }
        m_impl->frames.push_back(m_impl->rgba);
        m_impl->frameDelays.push_back(delay > 0 ? delay : 100);
        decodeCount = 1;
    }

    m_impl->frameCount = decodeCount;
    m_impl->curFrame = 0;
    m_impl->loaded = true;
    m_impl->timeAccumMs = 0;

    // 释放 AnimatedGIF 和原始文件数据（帧已预解码到内存）
    m_impl->gif.close();
    m_impl->fileData.clear();
    m_impl->rgba.clear();

    dbgPrint("[GIFPlayer] 加载成功: %s %dx%d %d帧 delay=%dms (预解码)\n",
             path.c_str(), m_impl->canvasW, m_impl->canvasH,
             m_impl->frameCount, m_impl->frameDelays[0]);
    m_impl->loading.store(false);
    // #7422: 新加载重置播放控制
    m_impl->ctlPaused = false;
    m_impl->ctlSpeed = 1.0;
    m_impl->ctlLoop = true;
    return true;
}

void GifPlayer::unload() {
    // 等待异步加载完成（abortLoad 可先非阻塞置位中止，ms级退出）
    if (m_impl->loadFuture.valid()) {
        m_impl->abortReq.store(true, std::memory_order_relaxed);
        m_impl->loadFuture.wait();
    }
    m_impl->loadFuture = {};
    m_impl->abortReq.store(false, std::memory_order_relaxed);
    m_impl->loading.store(false);
    m_impl->loaded = false;
    m_impl->frames.clear();
    m_impl->frameDelays.clear();
    m_impl->canvasW = 0;
    m_impl->canvasH = 0;
    m_impl->frameCount = 0;
    m_impl->curFrame = 0;
    m_impl->timeAccumMs = 0;
    // #7422: 卸载重置播放控制
    m_impl->ctlPaused = false;
    m_impl->ctlSpeed = 1.0;
    m_impl->ctlLoop = true;
}

bool GifPlayer::update(double dtSeconds) {
    if (!m_impl->loaded || m_impl->frameCount <= 1) return false;
    // #7422: 暂停不推进
    if (m_impl->ctlPaused) return false;
    m_impl->timeAccumMs += dtSeconds * 1000.0 * m_impl->ctlSpeed;

    int delay = m_impl->frameDelays[m_impl->curFrame];
    if (delay <= 0) delay = 100;

    if (m_impl->timeAccumMs < delay) return false;

    if (m_impl->timeAccumMs > delay * 10) {
        m_impl->timeAccumMs = delay;
    }
    m_impl->timeAccumMs -= delay;

    m_impl->curFrame++;
    if (m_impl->curFrame >= m_impl->frameCount) {
        if (m_impl->ctlLoop) {
            m_impl->curFrame = 0;
        } else {
            // #7422: 非循环末尾 — 停在末帧并暂停
            m_impl->curFrame = m_impl->frameCount - 1;
            m_impl->ctlPaused = true;
            return true;   // 末帧刷新一次
        }
    }
    return true;
}

const uint8_t* GifPlayer::getFrameRGBA() const {
    if (!m_impl->loaded || m_impl->frames.empty()) return nullptr;
    return m_impl->frames[m_impl->curFrame].data();
}

int GifPlayer::getWidth() const { return m_impl->canvasW; }
int GifPlayer::getHeight() const { return m_impl->canvasH; }
bool GifPlayer::isAnimated() const { return m_impl->loaded && m_impl->frameCount > 1; }
bool GifPlayer::isLoaded() const { return m_impl->loaded; }

void GifPlayer::reset() {
    if (!m_impl->loaded) return;
    m_impl->curFrame = 0;
    m_impl->timeAccumMs = 0;
}

// ============================================================================
// #7422: 播放控制(看图模式视频面板接管)
// ============================================================================
void GifPlayer::setPaused(bool p) { m_impl->ctlPaused = p; }
bool GifPlayer::isPaused() const { return m_impl->ctlPaused; }
void GifPlayer::setSpeed(double s) {
    if (s < 0.25) s = 0.25;
    if (s > 4.0) s = 4.0;
    m_impl->ctlSpeed = s;
}
double GifPlayer::getSpeed() const { return m_impl->ctlSpeed; }
void GifPlayer::setLoop(bool on) { m_impl->ctlLoop = on; }
bool GifPlayer::isLooped() const { return m_impl->ctlLoop; }
double GifPlayer::duration() const {
    if (!m_impl->loaded) return 0;
    return m_impl->totalDurMs() / 1000.0;
}
double GifPlayer::position() const {
    if (!m_impl->loaded || m_impl->frameCount <= 0) return 0;
    return (m_impl->frameStartMs(m_impl->curFrame) + m_impl->timeAccumMs) / 1000.0;
}
void GifPlayer::seek(double tSeconds) {
    if (!m_impl->loaded || m_impl->frameCount <= 0) return;
    double total = m_impl->totalDurMs();
    if (total <= 0) return;
    double t = tSeconds * 1000.0;
    if (m_impl->ctlLoop) {
        if (t < 0) t += total * std::ceil(-t / total);
        t = std::fmod(t, total);
    } else {
        t = std::clamp(t, 0.0, total - 1.0);
    }
    // 定位帧: 最后一个 frameStartMs(k) <= t
    int k = 0;
    for (int i = 0; i < m_impl->frameCount; i++) {
        if (m_impl->frameStartMs(i) <= t) k = i;
        else break;
    }
    m_impl->curFrame = k;
    m_impl->timeAccumMs = t - m_impl->frameStartMs(k);
}
void GifPlayer::stepFrame(int dir) {
    if (!m_impl->loaded || m_impl->frameCount <= 0) return;
    if (dir > 0) {
        int next = m_impl->curFrame + 1;
        if (next >= m_impl->frameCount) {
            if (m_impl->ctlLoop) next = 0;
            else next = m_impl->frameCount - 1;
        }
        m_impl->curFrame = next;
        m_impl->timeAccumMs = 0;
    } else {
        if (m_impl->timeAccumMs > 30.0) {
            m_impl->timeAccumMs = 0;   // 帧内过半回本帧起点
        } else if (m_impl->curFrame > 0) {
            m_impl->curFrame--;
            m_impl->timeAccumMs = 0;
        } else {
            m_impl->timeAccumMs = 0;   // 首帧开头
        }
    }
}
int GifPlayer::currentFrame() const { return m_impl ? m_impl->curFrame : 0; }
int GifPlayer::totalFrames() const { return m_impl ? m_impl->frameCount : 0; }

int GifPlayer::getAllFrames(std::vector<const uint8_t*>& outFrames,
                            std::vector<int>& outDelays) const {
    if (!m_impl->loaded) return 0;
    outFrames.clear();
    outDelays.clear();
    outFrames.reserve(m_impl->frames.size());
    outDelays.reserve(m_impl->frameDelays.size());
    for (auto& f : m_impl->frames) {
        outFrames.push_back(f.data());
    }
    outDelays = m_impl->frameDelays;
    return (int)m_impl->frames.size();
}
