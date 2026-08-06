// ============================================================================
// gif_player.cpp — 基于 AnimatedGIF (bitbank2) 的 GIF 动画播放器
// ============================================================================
#include "gif_player.h"
#include "image_decoder.h"  // readFileBytes
#include "log.h"
#include "AnimatedGIF.h"

#include <algorithm>
#include <cstring>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

// 前一帧区域信息（用于 disposal method 2: restore to background）
struct PrevFrameInfo {
    int x = 0, y = 0, w = 0, h = 0;
    bool valid = false;
};

// Impl 的具体定义在 cpp 内（PIMPL 模式）
// 注意：GifPlayer::Impl 在头文件中仅前向声明，这里给出完整定义
struct GifPlayer::Impl {
    AnimatedGIF gif;
    std::vector<uint8_t> fileData;
    std::vector<uint8_t> rgba;
    int canvasW = 0;
    int canvasH = 0;
    int frameCount = 0;
    bool loaded = false;
    bool firstFrameReady = false;

    int frameDelayMs = 0;
    double timeAccumMs = 0;

    PrevFrameInfo prevFrame;
    int curDisposalMethod = 0;
    int prevDisposalMethod = 0;
    int curFrameX = 0, curFrameY = 0, curFrameW = 0, curFrameH = 0;
    bool curHasTransparency = false;
    uint8_t curTransparentIndex = 0;
    uint8_t curBackgroundIndex = 0;

    // 在播放下一帧之前，处理前一帧的 disposal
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

// 全局 Impl 指针注册（用于 draw callback — AnimatedGIF 的 pUser 机制）
// 每次调用 playFrame 时传入 pUser，draw callback 通过 GIFDRAW.pUser 获取

// GIF draw callback — RAW 模式下逐行调用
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

GifPlayer::GifPlayer() : m_impl(std::make_unique<Impl>()) {
}

GifPlayer::~GifPlayer() {
    unload();
}

bool GifPlayer::load(const std::string& path) {
    unload();

    // 读取文件字节（使用共享的 Unicode 安全文件读取函数）
    auto bytes = readFileBytes(path);
    dbgPrint("[GIFPlayer] readFileBytes: %s → %zu bytes\n", path.c_str(), bytes.size());
    if (bytes.empty()) {
        dbgPrint("[GIFPlayer] 无法读取文件: %s\n", path.c_str());
        return false;
    }
    m_impl->fileData.assign(bytes.begin(), bytes.end());
    dbgPrint("[GIFPlayer] fileData assigned: %zu bytes, data=%p\n",
             m_impl->fileData.size(), (void*)m_impl->fileData.data());

    m_impl->gif.begin(GIF_PALETTE_RGB888);
    m_impl->gif.setDrawType(GIF_DRAW_RAW);

    // 使用内存模式打开（AnimatedGIF 内置 readMem/seekMem 回调）
    uint8_t* pGifData = m_impl->fileData.data();
    int gifDataSize = (int)m_impl->fileData.size();

    int rc = m_impl->gif.open(pGifData, gifDataSize, gifDrawCallback);
    if (rc == 0) {
        dbgPrint("[GIFPlayer] 打开失败: %s (error=%d)\n", path.c_str(),
                 m_impl->gif.getLastError());
        m_impl->fileData.clear();
        return false;
    }

    m_impl->canvasW = m_impl->gif.getCanvasWidth();
    m_impl->canvasH = m_impl->gif.getCanvasHeight();
    if (m_impl->canvasW <= 0 || m_impl->canvasH <= 0 ||
        m_impl->canvasW > 8192 || m_impl->canvasH > 8192) {
        dbgPrint("[GIFPlayer] 非法尺寸 %dx%d: %s\n",
                 m_impl->canvasW, m_impl->canvasH, path.c_str());
        m_impl->gif.close();
        m_impl->fileData.clear();
        return false;
    }

    m_impl->rgba.assign((size_t)m_impl->canvasW * m_impl->canvasH * 4, 0);

    GIFINFO info;
    if (m_impl->gif.getInfo(&info) && info.iFrameCount > 0) {
        m_impl->frameCount = info.iFrameCount;
    } else {
        // getInfo 可能因不规范 GIF（如缺少 GCE 终止符）返回 0
        // 至少有 1 帧（首帧已成功 open）
        m_impl->frameCount = 1;
    }

    m_impl->gif.reset();
    int delay = 0;
    rc = m_impl->gif.playFrame(false, &delay, m_impl.get());
    if (rc < 0) {
        dbgPrint("[GIFPlayer] 首帧解码失败: %s (error=%d)\n",
                 path.c_str(), m_impl->gif.getLastError());
        m_impl->gif.close();
        m_impl->fileData.clear();
        m_impl->rgba.clear();
        return false;
    }

    m_impl->prevDisposalMethod = m_impl->curDisposalMethod;
    m_impl->prevFrame.x = m_impl->curFrameX;
    m_impl->prevFrame.y = m_impl->curFrameY;
    m_impl->prevFrame.w = m_impl->curFrameW;
    m_impl->prevFrame.h = m_impl->curFrameH;
    m_impl->prevFrame.valid = true;

    m_impl->frameDelayMs = (delay > 0) ? delay : 100;
    m_impl->firstFrameReady = true;
    m_impl->loaded = true;
    m_impl->timeAccumMs = 0;

    dbgPrint("[GIFPlayer] 加载成功: %s %dx%d %d帧 delay=%dms\n",
             path.c_str(), m_impl->canvasW, m_impl->canvasH, m_impl->frameCount,
             m_impl->frameDelayMs);
    return true;
}

void GifPlayer::unload() {
    if (m_impl->loaded) {
        m_impl->gif.close();
    }
    m_impl->loaded = false;
    m_impl->firstFrameReady = false;
    m_impl->fileData.clear();
    m_impl->rgba.clear();
    m_impl->canvasW = 0;
    m_impl->canvasH = 0;
    m_impl->frameCount = 0;
    m_impl->timeAccumMs = 0;
    m_impl->frameDelayMs = 0;
    m_impl->prevFrame.valid = false;
}

bool GifPlayer::update(double dtSeconds) {
    if (!m_impl->loaded || m_impl->frameCount <= 1) return false;

    m_impl->timeAccumMs += dtSeconds * 1000.0;

    if (m_impl->timeAccumMs < m_impl->frameDelayMs) return false;

    if (m_impl->timeAccumMs > m_impl->frameDelayMs * 10) {
        m_impl->timeAccumMs = m_impl->frameDelayMs;
    }
    m_impl->timeAccumMs -= m_impl->frameDelayMs;

    m_impl->doDisposal();

    int delay = 0;
    int rc = m_impl->gif.playFrame(false, &delay, m_impl.get());
    if (rc < 0) {
        // playFrame 在最后一帧之后返回 -1（GIFParseInfo 遇到 trailer/EOF）
        // 重置到第一帧继续循环播放
        m_impl->gif.reset();
        std::fill(m_impl->rgba.begin(), m_impl->rgba.end(), 0);
        m_impl->prevFrame.valid = false;
        delay = 0;
        rc = m_impl->gif.playFrame(false, &delay, m_impl.get());
        if (rc < 0) {
            dbgPrint("[GIFPlayer] 帧解码错误(含重置): %d\n", m_impl->gif.getLastError());
            return false;
        }
    }

    m_impl->prevDisposalMethod = m_impl->curDisposalMethod;
    m_impl->prevFrame.x = m_impl->curFrameX;
    m_impl->prevFrame.y = m_impl->curFrameY;
    m_impl->prevFrame.w = m_impl->curFrameW;
    m_impl->prevFrame.h = m_impl->curFrameH;
    m_impl->prevFrame.valid = true;

    m_impl->frameDelayMs = (delay > 0) ? delay : 100;
    return true;
}

const uint8_t* GifPlayer::getFrameRGBA() const {
    if (!m_impl->firstFrameReady) return nullptr;
    return m_impl->rgba.data();
}

int GifPlayer::getWidth() const {
    return m_impl->canvasW;
}

int GifPlayer::getHeight() const {
    return m_impl->canvasH;
}

bool GifPlayer::isAnimated() const {
    return m_impl->loaded && m_impl->frameCount > 1;
}

bool GifPlayer::isLoaded() const {
    return m_impl->loaded;
}

void GifPlayer::reset() {
    if (!m_impl->loaded) return;
    m_impl->gif.reset();
    std::fill(m_impl->rgba.begin(), m_impl->rgba.end(), 0);
    m_impl->prevFrame.valid = false;
    int delay = 0;
    m_impl->gif.playFrame(false, &delay, m_impl.get());
    m_impl->prevDisposalMethod = m_impl->curDisposalMethod;
    m_impl->prevFrame.x = m_impl->curFrameX;
    m_impl->prevFrame.y = m_impl->curFrameY;
    m_impl->prevFrame.w = m_impl->curFrameW;
    m_impl->prevFrame.h = m_impl->curFrameH;
    m_impl->prevFrame.valid = true;
    m_impl->frameDelayMs = (delay > 0) ? delay : 100;
    m_impl->timeAccumMs = 0;
}
