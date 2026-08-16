// ============================================================================
// fcp_anim_player.cpp — FCP 动画播放器实现
// ============================================================================
#include "fcp_anim_player.h"
#include "avif_codec.h"    // avifc::AnimFrame / decodeAnimFrames
#include "fcp_format.h"
#include "image_decoder.h"  // readFileBytes
#include "log.h"
#include "platform_time.h"  // #7285: 阶段耗时打点
#include "zip_reader.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <future>
#include <memory>
#include <mutex>
#include <thread>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <sys/stat.h>
#endif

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

    // 渐进加载(#7272/#7286): 首帧已显示, 后台线程补解剩余帧
    // 独立状态块+detach线程: 纯计算不碰this, 结果由主线程poll应用
    // → unload()/析构零阻塞(wait), 切图立即中止旧图喂帧(修复交错闪烁)
    // #7285: 逐帧增量交付 — 每帧解码完成即发布(pendingFrames+mtx),
    // 主线程poll增量吸收→渐进期间update循环已就绪帧(无静止期)
    struct ProgState {
        std::string path;
        int canvasW = 0, canvasH = 0;
        double globalFps = 12.0;
        std::vector<uint8_t> framesRgba; // 平铺: frameCount * canvasW*canvasH*4
        int frameCount = 0;
        std::vector<double> durations;
        std::vector<int> interps;
        // 增量交付槽: 后台线程push, 主线程swap吸收
        std::mutex incMtx;
        std::vector<Frame> pendingFrames; // Impl::Frame定义在前, 可用
        std::atomic<bool> done{false};
        std::atomic<bool> abort{false};  // 切图/unload置位, 线程尽早退出
    };
    std::shared_ptr<ProgState> prog;  // null=非渐进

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

    // 主线程poll渐进结果: done→应用全帧替换+写缓存 (实现在文件后部, 依赖缓存put)
    void pollProgressive();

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

// ============================================================================
// AVIF序列条目解码缓存(编辑器/fcp_format共用): 内存字节 → AnimFrame[]
// 同一fcp文件内 data/anim.avif 被编辑器加载(fcc_anim_idx逐帧)与播放器反复解码,
// 判据 = 大小+内容抽样哈希(条目字节以值存储, 无悬空指针风险)
// ============================================================================
struct SeqDecodeEntry {
    std::vector<uint8_t> bytes;      // 条目字节拷贝
    uint32_t hash = 0;
    size_t size = 0;
    std::vector<avifc::AnimFrame> frames;
    uint64_t lastAccess = 0;
};
static std::mutex g_seqMtx;
static std::vector<SeqDecodeEntry> g_seqCache;
static constexpr size_t kSeqCacheMax = 6;
static uint64_t g_animCacheClock = 0; // LRU时钟(seq缓存+播放缓存共用)
static uint32_t seqHash(const uint8_t* d, size_t n) {
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; i += 97) { // 抽样哈希(大条目快速)
        h = (h ^ d[i]) * 16777619u;
        h ^= (uint32_t)(i & 0xff);
    }
    if (n > 0) h = (h ^ d[n - 1]) * 16777619u;
    return h;
}

// avifc::AnimFrame 序列解码缓存(命中返回true; out为拷贝)
// miss时调用方自行 decodeAnimFrames 后调 seqCachePut
namespace avifc {
bool seqDecodeCached(const uint8_t* data, size_t size,
                     std::vector<AnimFrame>& out) {
    if (!data || size == 0) return false;
    uint32_t h = seqHash(data, size);
    std::lock_guard<std::mutex> lk(g_seqMtx);
    for (auto& e : g_seqCache) {
        if (e.size == size && e.hash == h &&
            memcmp(e.bytes.data(), data, size) == 0) {
            e.lastAccess = ++g_animCacheClock;
            out = e.frames;
            return true;
        }
    }
    return false;
}
void seqCachePut(const uint8_t* data, size_t size,
                 const std::vector<AnimFrame>& frames) {
    if (!data || size == 0 || frames.empty()) return;
    uint32_t h = seqHash(data, size);
    std::lock_guard<std::mutex> lk(g_seqMtx);
    for (auto& e : g_seqCache) {
        if (e.size == size && e.hash == h &&
            memcmp(e.bytes.data(), data, size) == 0) {
            e.frames = frames;
            e.lastAccess = ++g_animCacheClock;
            return;
        }
    }
    while (g_seqCache.size() >= kSeqCacheMax) {
        size_t oldest = 0;
        for (size_t i = 1; i < g_seqCache.size(); i++)
            if (g_seqCache[i].lastAccess < g_seqCache[oldest].lastAccess) oldest = i;
        g_seqCache.erase(g_seqCache.begin() + oldest);
    }
    SeqDecodeEntry e;
    e.bytes.assign(data, data + size);
    e.size = size;
    e.hash = h;
    e.frames = frames;
    e.lastAccess = ++g_animCacheClock;
    g_seqCache.push_back(std::move(e));
}
} // namespace avifc
// ============================================================================
// 全局播放缓存: 路径+mtime → 帧序列快照 (看图/编辑器切换秒开)
// fcp动画AVIF序列软解全帧耗时(27帧960x720≈秒级), 切图/编辑切换需秒开
// LRU: 最多4个文件, 按最后访问淘汰
// ============================================================================
struct FcpAnimCacheFrame {
    std::vector<uint8_t> rgba;   // 画布快照帧(已含背景合成)
    double durationSec = 0.1;
    int interp = 0;
};
struct FcpAnimCacheEntry {
    std::string path;
    uint64_t mtimeMs = 0;      // 文件修改时间(失效判据)
    uint64_t lastAccess = 0;   // LRU
    std::vector<FcpAnimCacheFrame> frames;
    int canvasW = 0, canvasH = 0;
    double globalFps = 12.0;
};
static std::mutex g_animCacheMtx;
static std::vector<FcpAnimCacheEntry> g_animCache;
static constexpr size_t kAnimCacheMax = 4;

static uint64_t fcpFileMtime(const std::string& path) {
#ifdef _WIN32
    int wlen = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
    if (wlen <= 1) return 0;
    std::wstring wpath(wlen - 1, 0);
    MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, wpath.data(), wlen);
    WIN32_FILE_ATTRIBUTE_DATA fa = {};
    if (!GetFileAttributesExW(wpath.c_str(), GetFileExInfoStandard, &fa)) return 0;
    ULARGE_INTEGER ul;
    ul.LowPart = fa.ftLastWriteTime.dwLowDateTime;
    ul.HighPart = fa.ftLastWriteTime.dwHighDateTime;
    return (uint64_t)(ul.QuadPart / 10000ULL); // 100ns→ms
#else
    struct stat st = {};
    if (stat(path.c_str(), &st) != 0) return 0;
    return (uint64_t)st.st_mtime * 1000ULL;
#endif
}

// 查缓存命中(深拷贝帧, 每播放器独立播放状态)
static bool fcpAnimCacheGet(std::vector<FcpAnimCacheFrame>& outFrames,
                            int& outW, int& outH, double& outFps,
                            const std::string& path) {
    uint64_t mt = fcpFileMtime(path);
    if (mt == 0) return false;
    std::lock_guard<std::mutex> lk(g_animCacheMtx);
    for (auto& e : g_animCache) {
        if (e.path == path && e.mtimeMs == mt) {
            e.lastAccess = ++g_animCacheClock;
            outFrames = e.frames;
            outW = e.canvasW;
            outH = e.canvasH;
            outFps = e.globalFps;
            return !outFrames.empty();
        }
    }
    return false;
}

static void fcpAnimCachePut(const std::string& path,
                            std::vector<FcpAnimCacheFrame>&& frames,
                            int canvasW, int canvasH, double fps) {
    if (frames.empty()) return;
    std::lock_guard<std::mutex> lk(g_animCacheMtx);
    for (auto& e : g_animCache) {
        if (e.path == path) { // 同路径覆盖
            e.mtimeMs = fcpFileMtime(path);
            e.lastAccess = ++g_animCacheClock;
            e.frames = std::move(frames);
            e.canvasW = canvasW;
            e.canvasH = canvasH;
            e.globalFps = fps;
            return;
        }
    }
    // LRU淘汰
    while (g_animCache.size() >= kAnimCacheMax) {
        size_t oldest = 0;
        for (size_t i = 1; i < g_animCache.size(); i++)
            if (g_animCache[i].lastAccess < g_animCache[oldest].lastAccess) oldest = i;
        g_animCache.erase(g_animCache.begin() + oldest);
    }
    FcpAnimCacheEntry e;
    e.path = path;
    e.mtimeMs = fcpFileMtime(path);
    e.lastAccess = ++g_animCacheClock;
    e.frames = std::move(frames);
    e.canvasW = canvasW;
    e.canvasH = canvasH;
    e.globalFps = fps;
    g_animCache.push_back(std::move(e));
}

// 主线程poll渐进结果(#7272/#7286/#7285):
// 增量模式 — 每帧吸收pendingFrames(播放无静止期); done时收尾+写缓存
void FcpAnimPlayer::Impl::pollProgressive() {
    if (!prog) return;
    // ① 增量吸收: 后台已完成的帧即时入列(播放循环逐步展开)
    {
        std::vector<Frame> inc;
        {
            std::lock_guard<std::mutex> lk(prog->incMtx);
            inc.swap(prog->pendingFrames);
        }
        for (auto& f : inc) frames.push_back(std::move(f));
    }
    // ② 全部完成: 收尾(校验总数一致)+写缓存+释放渐进状态
    if (!prog->done.load()) return;
    if (prog->frameCount > 0) {
        // 增量吸收后 frames 应含全部帧(首帧+增量); 不一致则以归档数据重建
        if ((int)frames.size() != prog->frameCount) {
            size_t n = (size_t)prog->canvasW * prog->canvasH * 4;
            frames.resize(prog->frameCount);
            for (int i = 0; i < prog->frameCount; i++) {
                frames[i].rgba.assign(prog->framesRgba.data() + (size_t)i * n,
                                      prog->framesRgba.data() + (size_t)(i + 1) * n);
                frames[i].durationSec = prog->durations[i];
                frames[i].interp = prog->interps[i];
            }
        }
        if (curFrame >= (int)frames.size()) curFrame = 0;
        // 写全局缓存(下次秒开)
        std::vector<FcpAnimCacheFrame> cacheFrames;
        cacheFrames.reserve(frames.size());
        for (auto& f : frames) {
            FcpAnimCacheFrame cf;
            cf.rgba = f.rgba;
            cf.durationSec = f.durationSec;
            cf.interp = f.interp;
            cacheFrames.push_back(std::move(cf));
        }
        fcpAnimCachePut(prog->path, std::move(cacheFrames),
                        prog->canvasW, prog->canvasH, prog->globalFps);
        dbgPrint("[FcpAnimPlayer] 渐进加载完成: %s %d帧 (已写缓存)\n",
                 prog->path.c_str(), prog->frameCount);
    }
    prog.reset(); // 渐进结束
}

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
    bool ok = loadImpl(path);
    // 同步load语义: 等渐进解码完成(阻塞轮询poll; 测试/编辑器路径)
    auto& im = *m_impl;
    while (ok && im.prog) {
        im.pollProgressive();
        if (im.prog) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return ok && im.loaded;
}

// 内部加载实现 (不调 unload, 由 load/loadAsync 负责前置清理 — 避免future自等待死锁)
// 渐进式加载(#7272不论动画多长都秒开):
//   阶段1: parseFcp(onlyFirstAnimFrame=true) 只解首帧 → 立即loaded可显示
//   阶段2: 后台继续全帧解码(parseFcp(false)) → 替换帧序列+写缓存
//   update()在渐进期间只循环已就绪帧(不到1帧时长则停走), 全解完无缝接管
bool FcpAnimPlayer::loadImpl(const std::string& path) {
    auto& im = *m_impl;

    // 全局LRU缓存命中: 免重复解码(27帧AVIF软解秒级, 切图/编辑切换需秒开)
    {
        std::vector<FcpAnimCacheFrame> cached;
        if (fcpAnimCacheGet(cached, im.canvasW, im.canvasH, im.globalFps, path)) {
            im.frames.resize(cached.size());
            for (size_t i = 0; i < cached.size(); i++) {
                im.frames[i].rgba = std::move(cached[i].rgba);
                im.frames[i].durationSec = cached[i].durationSec;
                im.frames[i].interp = cached[i].interp;
            }
            im.loaded = true;
            im.curFrame = 0;
            im.timeInFrame = 0;
            dbgPrint("[FcpAnimPlayer] 缓存命中: %s %dx%d %zu帧\n",
                     path.c_str(), im.canvasW, im.canvasH, im.frames.size());
            return true;
        }
    }

    // ── 阶段1: 首帧快路径(秒显) ──
    double t1 = platformGetTime();
    fcp::FcpDocument firstDoc;
    if (!fcp::loadFcp(path, firstDoc, true) || !firstDoc.loaded) {
        dbgPrint("[FcpAnimPlayer] 非fcp文件: %s\n", path.c_str());
        return false;
    }
    if (!firstDoc.anim.enabled) {
        dbgPrint("[FcpAnimPlayer] 非动画fcp: %s\n", path.c_str());
        return false;
    }
    dbgPrint("[FcpAnimPlayer] 阶段1-loadFcp(首帧): %.0fms\n",
             (platformGetTime() - t1) * 1000.0);
    im.canvasW = firstDoc.canvasW;
    im.canvasH = firstDoc.canvasH;
    im.globalFps = firstDoc.anim.fps > 0 ? firstDoc.anim.fps : 12.0;

    // 背景合成 (非动画帧可见图层)
    std::vector<uint8_t> bg;
    bool hasBg = false;
    {
        std::vector<const fcp::FcpLayerInfo*> bgLayers;
        for (auto& l : firstDoc.layers)
            if (!l.isAnimationFrame) bgLayers.push_back(&l);
        fcp::FcpDocument bgDoc;
        bgDoc.loaded = true;
        bgDoc.canvasW = firstDoc.canvasW;
        bgDoc.canvasH = firstDoc.canvasH;
        bgDoc.layers.reserve(bgLayers.size());
        for (auto* l : bgLayers) bgDoc.layers.push_back(*l);
        hasBg = fcp::compositeFcp(bgDoc, bg) && !bg.empty();
    }

    // 收集首帧(阶段1只解了首帧动画图层)
    for (auto& l : firstDoc.layers) {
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
    dbgPrint("[FcpAnimPlayer] 渐进加载: 首帧就绪 %s %dx%d fps=%.2f (后台续解中)\n",
             path.c_str(), im.canvasW, im.canvasH, im.globalFps);

    // ── 阶段2: 后台全帧解码(纯计算, 不碰this) → 主线程poll应用 ──
    // detach线程持有ProgState共享块: unload()/析构abort+零等待, 修复切图交错闪烁(#7286)
    im.prog = std::make_shared<Impl::ProgState>();
    im.prog->path = path;
    im.prog->canvasW = im.canvasW;
    im.prog->canvasH = im.canvasH;
    im.prog->globalFps = im.globalFps;
    auto st = im.prog;
    std::thread([st]() {
        // #7310: 后台渐进解码降优先级 — 满核解码会饿死主线程驱动调用
#ifdef _WIN32
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
#endif
        if (st->abort.load()) return;
        fcp::FcpDocument doc;
        // #7314: 背景层单独加载(onlyFirst=true不触发动画序列全解码)
        // 背景合成(非动画帧可见图层)
        if (!fcp::loadFcp(st->path, doc, true) || !doc.loaded) { st->done.store(true); return; }
        if (st->abort.load()) { st->done.store(true); return; }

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

        // #7315核心修复: 帧元数据用纯stack.xml文本解析(零像素解码, ~ms级);
        // 旧版从doc.layers收集但onlyFirst=true只保留首帧层→只compose 1帧!
        std::vector<fcp::FcpFrameMeta> frameMetas;
        std::string seqEntry;
        fcp::loadFcpFrameMetas(st->path, frameMetas, seqEntry);
        // 按时间序号排序(保证播放顺序正确, 不依赖stack.xml文档序)
        std::stable_sort(frameMetas.begin(), frameMetas.end(),
                         [](const fcp::FcpFrameMeta& a, const fcp::FcpFrameMeta& b) {
                             return a.frameIdx < b.frameIdx; });
        if (frameMetas.empty()) { st->done.store(true); return; }
        dbgPrint("[FcpAnimPlayer] 阶段2启动: %s (%zu帧元数据%s)\n",
                 st->path.c_str(), frameMetas.size(),
                 seqEntry.empty() ? ", 独立文件" : ", 序列条目");

        // 帧合成lambda(bg+帧 over → 画布快照)
        auto composeFrame = [&](const uint8_t* fr, int fw, int fh,
                                double dur, int interp, float opacity) {
            size_t n = (size_t)st->canvasW * st->canvasH * 4;
            std::vector<uint8_t> snap(n);
            if (hasBg) memcpy(snap.data(), bg.data(), n);
            int ex = std::min(fw, st->canvasW), ey = std::min(fh, st->canvasH);
            for (int y = 0; y < ey; y++) {
                const uint8_t* srow = fr + (size_t)y * fw * 4;
                uint8_t* drow = snap.data() + (size_t)y * st->canvasW * 4;
                for (int x = 0; x < ex; x++) {
                    const uint8_t* s = srow + (size_t)x * 4;
                    uint8_t* d = drow + (size_t)x * 4;
                    float sa = (s[3] / 255.f) * opacity;
                    if (sa <= 0.f) continue;
                    float da = d[3] / 255.f;
                    float outA = sa + da * (1.f - sa);
                    if (outA < 1e-6f) continue;
                    float inv = 1.f / outA;
                    for (int c = 0; c < 3; c++)
                        d[c] = (uint8_t)std::clamp((s[c] / 255.f * sa +
                             d[c] / 255.f * da * (1.f - sa)) * inv * 255.f, 0.f, 255.f);
                    d[3] = (uint8_t)std::clamp(outA * 255.f, 0.f, 255.f);
                }
            }
            st->framesRgba.insert(st->framesRgba.end(), snap.begin(), snap.end());
            st->durations.push_back(dur);
            st->interps.push_back(interp);
            st->frameCount++;
            // #7285增量交付: 跳过首帧(阶段1已有), 其余帧即时发布供播放
            if (st->frameCount > 1) {
                Impl::Frame pf;
                pf.rgba = std::move(snap); // snap归档到framesRgba, 增量槽接管
                pf.durationSec = st->durations.back();
                pf.interp = st->interps.back();
                std::lock_guard<std::mutex> lk(st->incMtx);
                st->pendingFrames.push_back(std::move(pf));
            }
        };

        // ── 序列条目(data/anim.avif): 流式逐帧交付(#7314/#7315核心修复) ──
        // 缓存命中→即时全帧推送; 未命中→AnimFrameStream软解驻留逐帧NextImage,
        // 每帧解码完即compose+push pendingFrames → 主线程poll即时吸收 → 播放秒开!
        if (!seqEntry.empty()) {
            auto bytes = readFileBytes(st->path);
            bool deliveredAny = false;
            if (!bytes.empty()) {
                auto entries = zipReadEntries(bytes.data(), bytes.size());
                int ai = zipFindFile(entries, seqEntry);
                if (ai >= 0) {
                    auto ab = zipExtractFile(bytes.data(), bytes.size(), entries[ai]);
                    if (!ab.empty()) {
                        // 路径A: 序列解码缓存命中(编辑器/上次看图已解→秒级全帧推送)
                        std::vector<avifc::AnimFrame> cachedSeq;
                        if (avifc::seqDecodeCached(ab.data(), ab.size(), cachedSeq)) {
                            dbgPrint("[FcpAnimPlayer] 序列缓存命中: %zu帧\n", cachedSeq.size());
                            for (size_t mi = 0; mi < cachedSeq.size() && mi < frameMetas.size(); mi++) {
                                if (st->abort.load()) break;
                                composeFrame(cachedSeq[mi].rgba.data(), cachedSeq[mi].w, cachedSeq[mi].h,
                                             frameMetas[mi].durSec > 0 ? frameMetas[mi].durSec : cachedSeq[mi].durationSec,
                                             frameMetas[mi].interp, frameMetas[mi].opacity);
                            }
                            deliveredAny = true;
                        } else if (avifc::hwDecodeAvail() != avifc::HwAvail::Yes) {
                            // 路径B: AnimFrameStream软解驻留逐帧交付(播放即刻开始)
                            // ⚠️仅软解可用时走此路径 — dav1d MFT硬解流式DRAIN终结会话不可行
                            avifc::AnimFrameStream stream;
                            std::string serr;
                            size_t mi = 0;
                            if (stream.open(ab.data(), ab.size(), &serr)) {
                                avifc::AnimFrame af;
                                while (!st->abort.load() && stream.next(af)) {
                                    double dur = (mi < frameMetas.size() && frameMetas[mi].durSec > 0) ?
                                                 frameMetas[mi].durSec : af.durationSec;
                                    int interp = mi < frameMetas.size() ? frameMetas[mi].interp : 0;
                                    float opac   = mi < frameMetas.size() ? frameMetas[mi].opacity : 1.f;
                                    composeFrame(af.rgba.data(), af.w, af.h, dur, interp, opac);
                                    mi++;
                                }
                                deliveredAny = (mi > 0);
                                dbgPrint("[FcpAnimPlayer] 流式交付: %zu/%zu帧\n", mi, frameMetas.size());

                                // 写序列缓存(下次秒开) — 收集已解帧到缓存不可行(stream不保留), 
                                // 改由编辑器加载路径负责写缓存(已有逻辑)

                            } 
                        } 
                        // 路径C通用回退: HW可用时直接走此(批量hw解码DRAIN正确); 
                        // SW流式失败/未走流式时也走此 — 保证全帧交付
                        if (!deliveredAny && !st->abort.load()) { 
                            std::vector<avifc::AnimFrame> batchSeq; std::string aerr; 
                            if (avifc::decodeAnimFrames(ab.data(), ab.size(), batchSeq, &aerr)) { 
                                avifc::seqCachePut(ab.data(), ab.size(), batchSeq); 
                                dbgPrint("[FcpAnimPlayer] 批量解码: %zu帧\n", batchSeq.size()); 
                                for (size_t bi = 0; bi < batchSeq.size() && bi < frameMetas.size(); bi++) { 
                                    if (st->abort.load()) break; 
                                    composeFrame(batchSeq[bi].rgba.data(), batchSeq[bi].w, batchSeq[bi].h, 
                                                 frameMetas[bi].durSec > 0 ? frameMetas[bi].durSec : batchSeq[bi].durationSec, 
                                                 frameMetas[bi].interp, frameMetas[bi].opacity); 
                                } 
                                deliveredAny = true; 
                            } else { 
                                dbgPrint("[FcpAnimPlayer] 批量解码失败(%s)\n", aerr.c_str()); 
                            } 
                        }
                    } 
                } 
            } 
            if (deliveredAny || st->abort.load()) { st->done.store(true); return; } 
        } 

        // ── 独立文件动画帧层 / 序列路径失败回退 ── 
        if (!st->abort.load()) { 
            auto bytes = readFileBytes(st->path); 
            if (!bytes.empty()) { 
                auto entries = zipReadEntries(bytes.data(), bytes.size()); 
                for (auto& fm : frameMetas) { 
                    if (st->abort.load()) break; 
                    if (fm.src.empty() || fm.src == fcp::kAnimSeqEntry) continue; // 序列引用已在上面处理 
                    int li = zipFindFile(entries, fm.src); 
                    if (li < 0) continue; 
                    auto lb = zipExtractFile(bytes.data(), bytes.size(), entries[li]); 
                    int lw=0,lh=0,lch=0; std::vector<uint8_t> lrgba; 
                    if (!lb.empty() && fcp::decodeLayerRGBA(lb.data(), lb.size(), lw, lh, lrgba, &lch)) { 
                        double dur = fm.durSec > 0 ? fm.durSec : 1.0/st->globalFps; 
                        composeFrame(lrgba.data(), lw, lh, dur, fm.interp, fm.opacity); 
                    } else { dbgPrint("[FcpAnimPlayer] 独立帧层解码失败: %s\n", fm.src.c_str()); } 
                } 
            } else { dbgPrint("[FcpAnimPlayer] 独立帧层路径: readFileBytes失败\n"); } 
        } else { dbgPrint("[FcpAnimPlayer] abort during indep-frame path\n"); } 

        st->done.store(true);
    }).detach();
    return true;
}

bool FcpAnimPlayer::loadAsync(const std::string& path) {
    auto& im = *m_impl;
    unload(); // 主线程卸载旧状态(等待并重置旧future, 此时尚未启动新任务)
    // #7285: 阶段1(首帧, ~200ms)主线程同步执行 — 启动风暴期后台线程
    // 排队2s+才是首帧慢的真因; 同步跑完立即isLoaded显示, 全帧仍后台渐进
    bool ok = loadImpl(path);
    if (!ok) {
        im.loading.store(false);
        return false;
    }
    // loadImpl已含渐进阶段2(detach线程); loading只覆盖阶段1(已完成)
    im.loading.store(false);
    return true;
}

bool FcpAnimPlayer::isLoading() const {
    // loadAsync阶段1(首帧)已改为主线程同步执行, 返回即完成 → 恒false.
    // 渐进后台解码不算loading: 首帧已可显示(#7285), 消费端按isLoaded()建纹理,
    // 后续帧由pollProgressive()增量吸收(update循环已就绪帧, 播放无静止期).
    // 若含渐进期会导致消费端等全帧解码完才建纹理 — 首帧显示被推迟数秒.
    return m_impl->loading.load();
}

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
    // 渐进后台线程: abort置位+释放状态块(detach线程零等待, 切图秒切#7286)
    if (im.prog) {
        im.prog->abort.store(true);
        im.prog.reset();
    }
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
bool FcpAnimPlayer::isProgressiveLoading() const { return (bool)m_impl->prog; }

// 主线程每帧调用: 应用渐进解码结果(全帧替换+写缓存)
void FcpAnimPlayer::pollProgressive() { m_impl->pollProgressive(); }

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
    // 渐进期间: 增量帧已吸收(frames逐步增长) → 循环已就绪帧(#7285无静止期);
    // 只有首帧时不动(1帧循环无意义)
    if (im.prog && im.frames.size() <= 1) return false;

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
