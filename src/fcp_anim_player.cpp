// ============================================================================
// fcp_anim_player.cpp — FCP 动画播放器实现
// ============================================================================
#include "fcp_anim_player.h"
#include "fcp_format.h"
#include "image_decoder.h"  // readFileBytes
#include "log.h"
#include "zip_reader.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <future>

struct FcpAnimPlayer::Impl {
    // 帧序列 (按播放顺序)
    struct Frame {
        std::vector<uint8_t> rgba;   // 画布大小帧快照
        double durationSec = 0.1;   // 本帧时长
        int interp = 0;             // 与下一帧的插值: 0=none 1=linear 2=fade
    };
    std::vector<Frame> frames;
    int canvasW = 0, canvasH = 0;
    double globalFps = 12.0;
    bool loaded = false;

    // 异步加载状态
    std::atomic<bool> loading{false};
    std::future<bool> loadFuture;

    // 播放状态
    int curFrame = 0;          // 当前帧序(帧序列内)
    double timeInFrame = 0;    // 当前帧内已播放秒
    std::vector<int> subset;   // 播放子集(帧序列内索引, 空=全部)

    // 插值输出缓冲
    std::vector<uint8_t> interpBuf;
    bool interpActive = false;

    int frameCount() const { return subset.empty() ? (int)frames.size() : (int)subset.size(); }
    int mapIdx(int i) const { return subset.empty() ? i : subset[i]; }

    // 帧合成: 背景canvasRGBA + 帧层over (帧层位于画布坐标0,0, 尺寸可小于画布)
    void compositeFrame(std::vector<uint8_t>& out,
                        const uint8_t* bg, int bgW, int bgH,
                        const uint8_t* frameRGBA, int fw, int fh,
                        float opacity) const;

    const std::vector<uint8_t>& curPixels() const {
        return frames[mapIdx(curFrame)].rgba;
    }

    // 生成插值帧: cur与next按t混合 (0=cur, 1=next)
    const uint8_t* makeInterpFrame(const std::vector<uint8_t>& a,
                                   const std::vector<uint8_t>& b, double t) {
        size_t n = (size_t)canvasW * canvasH * 4;
        if (interpBuf.size() != n) interpBuf.resize(n);
        float fa = (float)(1.0 - t);
        float fb = (float)t;
        for (size_t i = 0; i < n; i += 4) {
            interpBuf[i + 0] = (uint8_t)(a[i + 0] * fa + b[i + 0] * fb + 0.5f);
            interpBuf[i + 1] = (uint8_t)(a[i + 1] * fa + b[i + 1] * fb + 0.5f);
            interpBuf[i + 2] = (uint8_t)(a[i + 2] * fa + b[i + 2] * fb + 0.5f);
            // fade: alpha也混合; linear: alpha同样线性 (跨帧像素一致处理)
            interpBuf[i + 3] = (uint8_t)(a[i + 3] * fa + b[i + 3] * fb + 0.5f);
        }
        return interpBuf.data();
    }
};

FcpAnimPlayer::FcpAnimPlayer() : m_impl(new Impl) {}
FcpAnimPlayer::~FcpAnimPlayer() { unload(); }
void FcpAnimPlayer::ImplDeleter::operator()(Impl* p) { delete p; }

// 帧层 over 背景 (与 load() 内联逻辑一致)
void FcpAnimPlayer::Impl::compositeFrame(std::vector<uint8_t>& out,
                                         const uint8_t* bg, int bgW, int bgH,
                                         const uint8_t* fr, int fw, int fh,
                                         float opacity) const {
    size_t n = (size_t)bgW * bgH * 4;
    if (bg) out.assign(bg, bg + n);
    else out.assign(n, 0);
    int sx = std::max(0, 0), ex = std::min(fw, bgW);   // 帧层位于(0,0)
    int sy = 0, ey = std::min(fh, bgH);
    for (int y = sy; y < ey; y++) {
        const uint8_t* srow = fr + (size_t)y * fw * 4;
        uint8_t* drow = out.data() + (size_t)y * bgW * 4;
        for (int x = sx; x < ex; x++) {
            const uint8_t* s = srow + (size_t)x * 4;
            uint8_t* d = drow + (size_t)x * 4;
            float sa = (s[3] / 255.f) * opacity;
            if (sa <= 0.f) continue;
            float da = d[3] / 255.f;
            float outA = sa + da * (1.f - sa);
            if (outA < 1e-6f) continue;
            float inv = 1.f / outA;
            for (int c = 0; c < 3; c++)
                d[c] = (uint8_t)std::clamp((s[c] / 255.f * sa + d[c] / 255.f * da * (1.f - sa)) * inv * 255.f, 0.f, 255.f);
            d[3] = (uint8_t)std::clamp(outA * 255.f, 0.f, 255.f);
        }
    }
}

bool FcpAnimPlayer::load(const std::string& path) {
    unload();
    return loadImpl(path);
}

// 内部加载实现 (不调 unload, 由 load/loadAsync 负责前置清理 — 避免future自等待死锁)
bool FcpAnimPlayer::loadImpl(const std::string& path) {
    auto& im = *m_impl;

    fcp::FcpDocument doc;
    if (!fcp::loadFcp(path, doc) || !doc.loaded) {
        dbgPrint("[FcpAnimPlayer] 非fcp文件: %s\n", path.c_str());
        return false;
    }
    if (!doc.anim.enabled) {
        dbgPrint("[FcpAnimPlayer] 非动画fcp: %s\n", path.c_str());
        return false;
    }
    im.canvasW = doc.canvasW;
    im.canvasH = doc.canvasH;
    im.globalFps = doc.anim.fps > 0 ? doc.anim.fps : 12.0;

    // 收集动画帧图层 (bottom-up顺序 = 播放顺序), 非动画帧跳过
    // 帧画面 = 该帧图层与所有"非动画帧"可见图层(背景)的合成
    // (简化语义: fcp动画的帧图层通常占满画布; 背景层(如0号原图)合成在下)
    std::vector<const fcp::FcpLayerInfo*> bgLayers;
    for (auto& l : doc.layers)
        if (!l.isAnimationFrame) bgLayers.push_back(&l);

    fcp::FcpDocument bgDoc;
    bgDoc.loaded = true;
    bgDoc.canvasW = doc.canvasW;
    bgDoc.canvasH = doc.canvasH;
    bgDoc.layers.reserve(bgLayers.size());
    for (auto* l : bgLayers) bgDoc.layers.push_back(*l);
    std::vector<uint8_t> bg;
    bool hasBg = fcp::compositeFcp(bgDoc, bg) && !bg.empty();

    for (auto& l : doc.layers) {
        if (!l.isAnimationFrame) continue;
        if (l.w <= 0 || l.h <= 0 || l.rgba.empty()) continue;
        Impl::Frame f;
        f.durationSec = l.frameDurationSec > 0 ? l.frameDurationSec : 1.0 / im.globalFps;
        f.interp = l.frameInterp;
        im.compositeFrame(f.rgba, hasBg ? bg.data() : nullptr,
                          im.canvasW, im.canvasH,
                          l.rgba.data(), l.w, l.h, l.opacity);
        im.frames.push_back(std::move(f));
    }
    if (im.frames.empty()) {
        dbgPrint("[FcpAnimPlayer] 无动画帧: %s\n", path.c_str());
        unload();
        return false;
    }
    im.loaded = true;
    im.curFrame = 0;
    im.timeInFrame = 0;
    dbgPrint("[FcpAnimPlayer] 加载: %s %dx%d %zu帧 fps=%.2f\n",
             path.c_str(), im.canvasW, im.canvasH, im.frames.size(), im.globalFps);
    return true;
}

bool FcpAnimPlayer::loadAsync(const std::string& path) {
    auto& im = *m_impl;
    unload(); // 主线程卸载旧状态(等待并重置旧future, 此时尚未启动新任务)
    im.loading.store(true);
    im.loadFuture = std::async(std::launch::async, [this, path]() -> bool {
        // 后台线程直接loadImpl(不调load→unload, 避免等待自身future死锁)
        bool ok = this->loadImpl(path);
        m_impl->loading.store(false);
        return ok;
    });
    return true;
}

bool FcpAnimPlayer::isLoading() const { return m_impl->loading.load(); }

bool FcpAnimPlayer::loadFromSources(const uint8_t* bg, int canvasW, int canvasH,
                                    const std::vector<MemLayer>& frames) {
    auto& im = *m_impl;
    unload();
    if (canvasW <= 0 || canvasH <= 0 || frames.empty()) return false;
    im.canvasW = canvasW;
    im.canvasH = canvasH;
    for (auto& mf : frames) {
        if (!mf.rgba) continue;
        Impl::Frame f;
        f.durationSec = mf.durationSec > 0 ? mf.durationSec : 0.1;
        f.interp = mf.interp;
        im.compositeFrame(f.rgba, bg, canvasW, canvasH,
                          mf.rgba, canvasW, canvasH, 1.f);
        im.frames.push_back(std::move(f));
    }
    if (im.frames.empty()) return false;
    im.loaded = true;
    im.curFrame = 0;
    im.timeInFrame = 0;
    return true;
}

void FcpAnimPlayer::unload() {
    auto& im = *m_impl;
    // 异步加载中: 等待future结束再清理 (析构时get)
    if (im.loadFuture.valid()) im.loadFuture.get();
    im.frames.clear();
    im.subset.clear();
    im.interpBuf.clear();
    im.canvasW = im.canvasH = 0;
    im.loaded = false;
    im.curFrame = 0;
    im.timeInFrame = 0;
}

bool FcpAnimPlayer::isAnimatedFile(const std::string& path) {
    // 扩展名预判
    auto dot = path.find_last_of('.');
    if (dot == std::string::npos) return false;
    std::string ext = path.substr(dot);
    for (auto& c : ext) c = (char)tolower((unsigned char)c);
    if (ext != ".fcp") return false;
    // 读stack.xml检查 fcc_anim (不解码像素)
    auto bytes = readFileBytes(path);
    if (bytes.empty()) return false;
    auto entries = zipReadEntries(bytes.data(), bytes.size());
    int sIdx = zipFindFile(entries, "stack.xml");
    if (sIdx < 0) return false;
    auto xmlBytes = zipExtractFile(bytes.data(), bytes.size(), entries[sIdx]);
    std::string xml(xmlBytes.begin(), xmlBytes.end());
    auto imgPos = xml.find("<image");
    if (imgPos == std::string::npos) return false;
    std::string head = xml.substr(imgPos, 256);
    return head.find("fcc_anim=\"1\"") != std::string::npos;
}

bool FcpAnimPlayer::isLoaded() const { return m_impl->loaded; }
bool FcpAnimPlayer::isAnimated() const { return m_impl->loaded && m_impl->frameCount() > 0; }
int FcpAnimPlayer::getFrameCount() const { return m_impl->frameCount(); }

void FcpAnimPlayer::setPlaySubset(const std::vector<int>& frameIndices) {
    auto& im = *m_impl;
    im.subset.clear();
    for (int i : frameIndices)
        if (i >= 0 && i < (int)im.frames.size())
            im.subset.push_back(i);
    if (im.curFrame >= im.frameCount()) im.curFrame = 0;
}

void FcpAnimPlayer::startFromFrame(int frameIdx) {
    auto& im = *m_impl;
    if (!im.loaded) return;
    // frameIdx为帧序列内索引; 不在subset中时取最近
    int target = frameIdx;
    if (!im.subset.empty()) {
        // 找subset内 >= frameIdx 的最小项, 否则取首项
        int best = im.subset[0];
        for (int i : im.subset) {
            if (i >= frameIdx) { best = i; break; }
        }
        // subset存的是帧序列索引, 转成subset内位置
        target = 0;
        for (size_t k = 0; k < im.subset.size(); k++)
            if (im.subset[k] == best) { target = (int)k; break; }
    }
    im.curFrame = std::clamp(target, 0, im.frameCount() - 1);
    im.timeInFrame = 0;
}

bool FcpAnimPlayer::update(double dtSeconds) {
    auto& im = *m_impl;
    if (!im.loaded || im.frameCount() <= 0) return false;
    if (dtSeconds <= 0 || dtSeconds >= 1.0) return false;

    int prevFrame = im.curFrame;
    double prevT = im.timeInFrame;
    im.timeInFrame += dtSeconds;
    bool changed = false;
    const double frameDur = im.frames[im.mapIdx(im.curFrame)].durationSec;
    if (im.timeInFrame >= frameDur) {
        im.timeInFrame -= frameDur;
        if (im.timeInFrame > frameDur) im.timeInFrame = 0; // 防大步进累积
        im.curFrame = (im.curFrame + 1) % im.frameCount();
        changed = true;
    }
    // 插值激活判定: 当前帧剩余时间 < 30% 帧时长时开始与下一帧混合
    (void)prevFrame;
    (void)prevT;
    double dur = im.frames[im.mapIdx(im.curFrame)].durationSec;
    double t = im.timeInFrame / dur; // 0..1
    int interp = im.frames[im.mapIdx(im.curFrame)].interp;
    im.interpActive = false;
    if (interp != 0 && im.frameCount() > 1 && t > 0.7) {
        im.interpActive = true;
        changed = true; // 插值期间持续刷新
    }
    return changed;
}

const uint8_t* FcpAnimPlayer::getFrameRGBA() const {
    auto& im = *m_impl;
    if (!im.loaded || im.frames.empty()) return nullptr;
    if (im.interpActive) {
        double dur = im.frames[im.mapIdx(im.curFrame)].durationSec;
        double t = std::clamp((im.timeInFrame / dur - 0.7) / 0.3, 0.0, 1.0);
        int next = (im.curFrame + 1) % im.frameCount();
        return im.makeInterpFrame(im.frames[im.mapIdx(im.curFrame)].rgba,
                                  im.frames[im.mapIdx(next)].rgba, t);
    }
    return im.frames[im.mapIdx(im.curFrame)].rgba.data();
}

int FcpAnimPlayer::getWidth() const { return m_impl->canvasW; }
int FcpAnimPlayer::getHeight() const { return m_impl->canvasH; }

void FcpAnimPlayer::reset() {
    auto& im = *m_impl;
    if (!im.loaded) return;
    im.curFrame = 0;
    im.timeInFrame = 0;
    im.interpActive = false;
}
