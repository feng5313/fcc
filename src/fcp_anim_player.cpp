// ============================================================================
// fcp_anim_player.cpp — FCP 动画播放器实现
// ============================================================================
#include "fcp_anim_player.h"
#include "avif_codec.h"    // avifc::AnimFrame / decodeAnimFrames
#include "fcp_format.h"
#include "image_decoder.h"  // readFileBytes
#include "log.h"
#include "worker_pool.h"   // #3115 命名线程生命周期（渐进解析线程入注册表，退出屏障有界回收）
#include "mmap_file.h"     // MappedFile 20G大文件零拷贝
#include "platform_time.h"  // 阶段耗时打点
#include "svg_anim.h"      // (#3067 F5) svganim::bezierEase(样条像素插值时间重整)
#include "zip_reader.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <set>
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
    // 帧序列 (按时间轴顺序, fcc_anim_idx排序; 渐进期间部分就绪)
    struct Frame {
        std::vector<uint8_t> rgba;   // 画布大小帧快照(空=未就绪)
        double durationSec = 0.1;   // 本帧时长(时间轴权威值)
        int interp = 0;             // 与下一帧的插值: 0=离散 1=linear 2=fade 3=spline 4=paced
                                    // (#3067 F5 SMIL参数集; 像素路径: 0=硬切换,
                                    // 1/2/4=混合(等速两点=线性, fade=保留), 3=样条时间重整)
        float spline[4] = { 0.f, 0.f, 1.f, 1.f };   // 样条keySplines(interp==3, 帧i控制i→i+1段)
        bool ready = false;         // 像素已就绪(未就绪→显示最近就绪前驱)
    };
    std::vector<Frame> frames;
    int canvasW = 0, canvasH = 0;
    double globalFps = 12.0;
    bool loaded = false;

    std::vector<double> prefix;    // prefix[i]=帧i起始时间; prefix[N]=总时长
    double totalDur = 0.0;
    bool timelineProvisional = false; // 有帧时长未知: 容器时长到达后回填修正

    // 渐进加载: 首帧已显示, 后台线程按时间轴序补解,
    // 每帧就绪即发布(带序号)→主线程按槽位吸收(时间轴长度不变→零抖动)
    struct ProgState {
        std::string path;
        int canvasW = 0, canvasH = 0;
        double globalFps = 12.0;
        int totalN = 0;             // 时间轴帧数(metas)
        int repeat = -1;            // (#3067 F5) 文档级循环次数(loadImpl解析, 写缓存用)
        // 大文件(20G)内存映射 — 零拷贝零读入, 条目按窗口按需解码
        // 生命周期: 后台线程持引用解码, unload时abort后释放(视图指针失效
        // 前线程必已退出 — abort检查点在每个feed回调)
        std::shared_ptr<MappedFile> mapped; // null=文件打开失败
        // 增量交付槽: 后台线程push(带帧序号), 主线程swap吸收
        std::mutex incMtx;
        struct Pending { int idx; Frame frame; };
        std::vector<Pending> pendingFrames;
        // 容器内原始帧时长回填(时间轴provisional时, stack.xml无fcc_frame_dur的外部文件)
        std::mutex durMtx;
        std::vector<double> containerDurs; // 解码侧发现的原始时长(-1=未知)
        std::atomic<int> readyCount{0};
        std::atomic<bool> done{false};
        std::atomic<bool> abort{false};  // 切图/unload置位, 线程尽早退出
    };
    std::shared_ptr<ProgState> prog;  // null=非渐进

    // 异步加载状态
    std::atomic<bool> loading{false};
    std::future<bool> loadFuture;

    // 播放状态(绝对时间轴)
    double absTime = 0.0;       // 播放头时间(s); t = absTime mod totalDur
    bool playStarted = false;   // 渐进期全帧就绪前不开播(首帧画面等待)
    int curFrame = 0;           // 时间轴当前帧序(由absTime定位, 与就绪无关)
    int curDisplay = 0;         // 实际显示帧序(=最近就绪前驱; 全就绪时=curFrame)
    double timeInFrame = 0.0;   // 当前帧内时间(显示/插值用)
    std::vector<int> subset;    // 播放子集(时间轴索引, 空=全部)
    std::vector<double> subsetPrefix; // 子集时间轴前缀(subset非空时有效)
    double subsetTotalDur = 0.0;
    // 播放控制(视频面板接管动画+内嵌音频)
    bool ctlPaused = false;     // 暂停(update不推进)
    double ctlSpeed = 1.0;      // 倍率(update按倍率推进)
    bool ctlLoop = true;        // 循环(默认循环, fcp图片语义)
    int ctlRepeat = -1;         // (#3067 F5) 有限循环次数: -1=无限; >0=播满n轮自动暂停回基态

    // 插值输出缓冲
    std::vector<uint8_t> interpBuf;
    bool interpActive = false;

    // 帧级元数据(frameIdx → 条目列表; 播放到该帧时audio播/text歌词)
    // loadImpl阶段1读取(manifest零像素解码), 独立于像素渐进
    std::vector<std::vector<fcp::FcpMetadataItem>> frameMetas; // 下标=时间轴帧序
    int lastAudioFramePlayed = -1;   // 已触发音频的帧(防重复; 切帧时换曲)
    std::string currentLyrics;       // 当前歌词文本(帧text条目; 空=无)
    fcp::FcpMetadataItem pendingFrameAudio;  // 待主循环播放的帧音频(update置入)
    bool hasPendingFrameAudio = false;

    // 取指定时间轴帧的帧级条目中第一个指定类型条目; 无→nullptr
    const fcp::FcpMetadataItem* frameMetaAt(int frameIdx, const char* type) const {
        if (frameIdx < 0 || frameIdx >= (int)frameMetas.size()) return nullptr;
        for (auto& m : frameMetas[frameIdx])
            if (m.type == type) return &m;
        return nullptr;
    }

    int frameCount() const {
        return subset.empty() ? (int)frames.size() : (int)subset.size();
    }
    int mapIdx(int i) const { return subset.empty() ? i : subset[i]; }

    void rebuildTimeline() {
        prefix.assign(frames.size() + 1, 0.0);
        double t = 0;
        for (size_t i = 0; i < frames.size(); i++) {
            prefix[i] = t;
            double d = frames[i].durationSec;
            if (d <= 0) d = 0.1;
            t += d;
        }
        prefix[frames.size()] = t;
        totalDur = t > 0 ? t : 0.1;
    }
    void rebuildSubsetTimeline() {
        subsetPrefix.assign(subset.size() + 1, 0.0);
        double t = 0;
        for (size_t k = 0; k < subset.size(); k++) {
            subsetPrefix[k] = t;
            double d = frames[subset[k]].durationSec;
            if (d <= 0) d = 0.1;
            t += d;
        }
        subsetPrefix[subset.size()] = t;
        subsetTotalDur = t > 0 ? t : 0.1;
    }

    // 绝对时间→时间轴帧定位(线性扫描足够; N小且每帧update只走一步)
    // 返回帧序k; tOut=帧内时间. subset非空时在子集时间轴内定位
    int locateFromAbs(double t, double& tOut) const {
        const std::vector<double>& pf = subset.empty() ? prefix : subsetPrefix;
        double total = subset.empty() ? totalDur : subsetTotalDur;
        int n = (int)pf.size() - 1;
        if (n <= 0) { tOut = 0; return 0; }
        if (total <= 0) total = 0.1;
        double tt = std::fmod(std::max(0.0, t), total);
        // 定位最后一个 pf[k] <= tt 的k
        int lo = 0, hi = n - 1, k = 0;
        while (lo <= hi) {
            int mid = (lo + hi) / 2;
            if (pf[mid] <= tt) { k = mid; lo = mid + 1; }
            else hi = mid - 1;
        }
        double dur = pf[k + 1] - pf[k];
        tOut = std::clamp(tt - pf[k], 0.0, dur);
        return k;
    }

    // 主线程poll渐进结果(按槽位吸收+时长回填+写缓存; 实现在文件后部)
    void pollProgressive();

    // 帧合成: 背景canvasRGBA + 帧层over (帧层位于画布坐标0,0, 尺寸可小于画布)
    void compositeFrame(std::vector<uint8_t>& out,
                        const uint8_t* bg, int bgW, int bgH,
                        const uint8_t* frameRGBA, int fw, int fh,
                        float opacity) const;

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
    float spline[4] = { 0.f, 0.f, 1.f, 1.f };   // (#3067 F5) 帧层keySplines
};
struct FcpAnimCacheEntry {
    std::string path;
    uint64_t mtimeMs = 0;      // 文件修改时间(失效判据)
    uint64_t lastAccess = 0;   // LRU
    std::vector<FcpAnimCacheFrame> frames;
    int canvasW = 0, canvasH = 0;
    double globalFps = 12.0;
    int repeat = -1;           // (#3067 F5) 文档级循环次数(首帧层口径)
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
                            int& outW, int& outH, double& outFps, int& outRepeat,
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
            outRepeat = e.repeat;
            return !outFrames.empty();
        }
    }
    return false;
}

static void fcpAnimCachePut(const std::string& path,
                            std::vector<FcpAnimCacheFrame>&& frames,
                            int canvasW, int canvasH, double fps, int repeat) {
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
            e.repeat = repeat;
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
    e.repeat = repeat;
    g_animCache.push_back(std::move(e));
}

// 主线程poll渐进结果:
// 按槽位吸收带序号帧 → 时间轴帧数恒定(零抖动); 帧时长未知时容器时长回填;
// done时校验+写缓存+释放渐进状态
void FcpAnimPlayer::Impl::pollProgressive() {
    if (!prog) return;
    bool timelineFixed = false;
    // ① 增量吸收: 帧按idx填入预分配槽位(时间轴长度不变)
    {
        std::vector<ProgState::Pending> inc;
        {
            std::lock_guard<std::mutex> lk(prog->incMtx);
            inc.swap(prog->pendingFrames);
        }
        for (auto& p : inc) {
            if (p.idx < 0 || p.idx >= (int)frames.size()) continue;
            if (frames[p.idx].ready) continue; // 防重复覆盖
            frames[p.idx].rgba = std::move(p.frame.rgba);
            frames[p.idx].interp = p.frame.interp;
            memcpy(frames[p.idx].spline, p.frame.spline, sizeof frames[p.idx].spline);   // (#3067 F5)
            frames[p.idx].ready = !frames[p.idx].rgba.empty(); // ←就绪标记
            if (p.frame.durationSec > 0 && frames[p.idx].durationSec <= 0) {
                frames[p.idx].durationSec = p.frame.durationSec;
                timelineFixed = true;
            }
        }
    }
    // ② 容器原始时长回填(provisional时间轴): stack.xml无fcc_frame_dur时帧时长
    //    未知(-1占位), 解码侧发现容器内真实时长后回填 → 时间轴被权威数据修正
    {
        std::vector<double> cd;
        bool apply = false;
        {
            std::lock_guard<std::mutex> lk(prog->durMtx);
            if (!prog->containerDurs.empty()) { cd = prog->containerDurs; apply = true; }
        }
        if (apply) {
            for (size_t i = 0; i < frames.size() && i < cd.size(); i++)
                if (cd[i] > 0 && frames[i].durationSec <= 0) {
                    frames[i].durationSec = cd[i];
                    timelineFixed = true;
                }
            std::lock_guard<std::mutex> lk(prog->durMtx);
            prog->containerDurs.clear();
        }
    }
    if (timelineFixed) {
        rebuildTimeline();
        if (!subset.empty()) rebuildSubsetTimeline();
    }
    // ③ 全部完成: 写缓存+释放渐进状态
    if (!prog->done.load()) return;
    // 未就绪帧兜底(解码失败等): 显示留空则退化为前驱显示, 不影响播放节奏
    int ready = 0;
    for (auto& f : frames) if (f.ready && !f.rgba.empty()) ready++;
    if (ready > 0) {
        // 写全局缓存(下次秒开; 只写全部就绪的完整数据, 避免污染缓存)
        if (ready == (int)frames.size()) {
            std::vector<FcpAnimCacheFrame> cacheFrames;
            cacheFrames.reserve(frames.size());
            for (auto& f : frames) {
                FcpAnimCacheFrame cf;
                cf.rgba = f.rgba;
                cf.durationSec = f.durationSec;
                cf.interp = f.interp;
                memcpy(cf.spline, f.spline, sizeof cf.spline);   // (#3067 F5)
                cacheFrames.push_back(std::move(cf));
            }
            fcpAnimCachePut(prog->path, std::move(cacheFrames),
                            prog->canvasW, prog->canvasH, prog->globalFps,
                            prog->repeat);
        }
        dbgPrint("[FcpAnimPlayer] 渐进加载完成: %s %d/%d帧就绪\n",
                 prog->path.c_str(), ready, (int)frames.size());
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
// 渐进式加载(不论动画多长都秒开; 固定时间轴零抖动):
//   阶段1: loadFcpFrameMetas纯文本解析全部帧元数据(零像素解码)建完整时间轴
//          + loadFcp(onlyFirst)首帧像素 → 立即loaded可显示, 播放节奏已固定
//   阶段2: 后台按时间轴序补解剩余帧, 每帧就绪即发布(带序号) → 主线程填槽
//   update(): 绝对时间轴定位; 未就绪帧显示最近就绪前驱(冻结) → 无来回跳变
bool FcpAnimPlayer::loadImpl(const std::string& path) {
    auto& im = *m_impl;

    // 全局LRU缓存命中: 免重复解码(27帧AVIF软解秒级, 切图/编辑切换需秒开)
    {
        std::vector<FcpAnimCacheFrame> cached;
        int cachedRepeat = -1;
        if (fcpAnimCacheGet(cached, im.canvasW, im.canvasH, im.globalFps,
                            cachedRepeat, path)) {
            im.frames.resize(cached.size());
            for (size_t i = 0; i < cached.size(); i++) {
                im.frames[i].rgba = std::move(cached[i].rgba);
                im.frames[i].durationSec = cached[i].durationSec;
                im.frames[i].interp = cached[i].interp;
                memcpy(im.frames[i].spline, cached[i].spline, sizeof im.frames[i].spline);   // (#3067 F5)
                im.frames[i].ready = !im.frames[i].rgba.empty();
            }
            im.ctlRepeat = cachedRepeat;   // (#3067 F5) 文档级循环随缓存恢复
            im.rebuildTimeline();
            im.loaded = true;
            im.curFrame = 0;
            im.curDisplay = 0;
            im.absTime = 0.0;
            im.timeInFrame = 0;
            // 帧级元数据: 缓存只存像素, 帧级元数据轻量重读(零像素解码)
            im.frameMetas.assign(im.frames.size(), {});
            {
                std::vector<fcp::FcpMetadataItem> items;
                if (fcp::loadFcpMetadataItems(path, items)) {
                    for (auto& it : items) {
                        if (it.frame < 0) continue;
                        if (it.frame >= (int)im.frameMetas.size()) continue;
                        im.frameMetas[it.frame].push_back(std::move(it));
                    }
                }
            }
            im.lastAudioFramePlayed = -1;
            im.currentLyrics.clear();
            dbgPrint("[FcpAnimPlayer] 缓存命中: %s %dx%d %zu帧\n",
                     path.c_str(), im.canvasW, im.canvasH, im.frames.size());
            return true;
        }
    }

    // ── 阶段1a: 帧元数据(纯stack.xml文本解析, ~ms级) → 完整时间轴(零抖动关键) ──
    std::vector<fcp::FcpFrameMeta> metas;
    std::string seqEntry;
    if (!fcp::loadFcpFrameMetas(path, metas, seqEntry) || metas.empty()) {
        dbgPrint("[FcpAnimPlayer] 无动画帧元数据: %s\n", path.c_str());
        return false;
    }
    // 严格按fcc_anim_idx时间轴序(stable保持同idx的文档序)
    std::stable_sort(metas.begin(), metas.end(),
                     [](const fcp::FcpFrameMeta& a, const fcp::FcpFrameMeta& b) {
                         return a.frameIdx < b.frameIdx;
                     });
    // (#2974) 帧图层组表: 时间轴每帧=帧组(fcc_anim_idx相同的层集合, 帧画面=组内
    // 层栈序合成), 帧级属性(dur/interp)=组首层。旧格式每帧1层=组恰1层(行为一致);
    // 稀疏/乱序帧号(手工文件)自动连续化为时间轴序。
    std::vector<std::vector<int>> groups;   // 时间轴idx→组内层下标(栈序)
    std::map<int, int> frameIdxToTl;        // 帧号→时间轴idx(帧级元数据分发)
    {
        int curFrame = INT_MIN;
        for (int i = 0; i < (int)metas.size(); i++) {
            if (metas[i].frameIdx != curFrame) {
                curFrame = metas[i].frameIdx;
                groups.push_back({});
                frameIdxToTl[curFrame] = (int)groups.size() - 1;
            }
            groups.back().push_back(i);
        }
    }
    const int N = (int)groups.size();

    // ── 阶段1b: 首帧像素(loadFcp onlyFirst=true) ──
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

    // 预分配N槽时间轴(时长权威值=stack.xml fcc_frame_dur; 未知用容器时长占位)
    // fcc_frame_dur缺省时(外部导入动画未显式存时长), 先用fps倒数占位,
    // 阶段2容器时长到达后回填修正(原始帧时长严格还原)
    im.frames.assign(N, Impl::Frame());
    im.timelineProvisional = false;
    for (int i = 0; i < N; i++) {
        const fcp::FcpFrameMeta& gfm = metas[groups[i].front()];   // 组首层(属性权威)
        im.frames[i].durationSec = gfm.durSec;
        im.frames[i].interp = gfm.interp;
        memcpy(im.frames[i].spline, gfm.spline, sizeof im.frames[i].spline);   // (#3067 F5)
        if (im.frames[i].durationSec <= 0) {
            im.frames[i].durationSec = 1.0 / im.globalFps; // 占位
            im.timelineProvisional = true; // 待容器时长回填
        }
    }
    // (#3067 F5) 文档级循环次数: 首帧层(组首层)口径 — 帧组内同值, 不一致取首帧层
    // (与SVG导出/svgFrameDiffTracks一致); <=0按无限处理
    im.ctlRepeat = -1;
    {
        const fcp::FcpFrameMeta& rfm = metas[groups[0].front()];
        if (rfm.repeat > 0) im.ctlRepeat = rfm.repeat;
    }

    // 帧级元数据收集(loadFcpMetadataItems已分发: 首帧层→layers[].frameMetadata,
    // 其余帧层(onlyFirst模式被跳过)→metadataItems带frame标记) → 按时间轴序合并到im.frameMetas
    // 播放时: 帧audio条目换播, 帧text条目更新歌词(直到下一帧文本代替)
    // (#2974) 组首层去重(帧级元数据组内同值冗余, 多层只取首个遇到)
    im.frameMetas.assign(N, {});
    {
        std::set<int> frameMetaDone;
        for (auto& l : firstDoc.layers) {
            if (!l.isAnimationFrame) continue;
            auto mi = frameIdxToTl.find(l.animFrameIdx);
            if (mi == frameIdxToTl.end()) continue;          // 坏数据容错
            if (!frameMetaDone.insert(l.animFrameIdx).second) continue;
            int tl = mi->second;   // 时间轴序
            for (auto& fm : l.frameMetadata)
                im.frameMetas[tl].push_back(std::move(fm));
        }
    }
    for (auto& it : firstDoc.metadataItems) {
        if (it.frame < 0) continue;                 // 文件级: 不参与帧触发
        auto mi = frameIdxToTl.find(it.frame);
        if (mi == frameIdxToTl.end()) continue;     // 越界容错
        im.frameMetas[mi->second].push_back(std::move(it));
    }
    im.lastAudioFramePlayed = -1;
    im.currentLyrics.clear();

    // 背景合成 (非动画帧可见图层)
    // (#15159-3风主令) 动画标记关闭的帧组层(animFrameIdx>=0)不参与任何渲染
    // (含背景) — 是否渲染到动画帧由动画标记决定
    std::vector<uint8_t> bg;
    bool hasBg = false;
    {
        std::vector<const fcp::FcpLayerInfo*> bgLayers;
        for (auto& l : firstDoc.layers)
            if (!l.isAnimationFrame && l.animFrameIdx < 0) bgLayers.push_back(&l);
        fcp::FcpDocument bgDoc;
        bgDoc.loaded = true;
        bgDoc.canvasW = firstDoc.canvasW;
        bgDoc.canvasH = firstDoc.canvasH;
        bgDoc.layers.reserve(bgLayers.size());
        for (auto* l : bgLayers) bgDoc.layers.push_back(*l);
        hasBg = fcp::compositeFcp(bgDoc, bg) && !bg.empty();
    }

    // 首帧像素就绪(时间轴idx=0; onlyFirst模式下loadFcp给首帧组全部层)
    {
        bool firstFilled = false;
        // (#2974) 首帧画面=首帧组(帧号=组表首组的层集合)全部层栈序合成:
        // 首层以bg起底, 后续层以前次结果为底(级联over, 透明底首层由compositeFrame
        // 处理bg=null)。旧格式组恰1层=原行为。
        const int firstFrameIdx = metas[groups[0].front()].frameIdx;
        for (auto& l : firstDoc.layers) {
            if (!l.isAnimationFrame || l.animFrameIdx != firstFrameIdx) continue;
            if (l.w <= 0 || l.h <= 0 || l.rgba.empty()) continue;
            if (!firstFilled) {
                im.compositeFrame(im.frames[0].rgba, hasBg ? bg.data() : nullptr,
                                  im.canvasW, im.canvasH,
                                  l.rgba.data(), l.w, l.h, l.opacity);
            } else {
                std::vector<uint8_t> prev = std::move(im.frames[0].rgba);
                im.compositeFrame(im.frames[0].rgba, prev.data(),
                                  im.canvasW, im.canvasH,
                                  l.rgba.data(), l.w, l.h, l.opacity);
            }
            im.frames[0].ready = true;
            firstFilled = true;
        }
        if (!firstFilled) {
            dbgPrint("[FcpAnimPlayer] 无动画帧: %s\n", path.c_str());
            unload();
            return false;
        }
    }
    im.rebuildTimeline();
    im.loaded = true;
    im.curFrame = 0;
    im.curDisplay = 0;
    im.absTime = 0.0;
    im.timeInFrame = 0;

    dbgPrint("[FcpAnimPlayer] 渐进加载: 首帧就绪 %s %dx%d fps=%.2f (后台续解中)\n",
             path.c_str(), im.canvasW, im.canvasH, im.globalFps);

    // ── 阶段2: 后台按时间轴序补解(纯计算, 不碰this) → 主线程poll填槽 ──
    // detach线程持有ProgState共享块: unload()/析构abort+零等待, 避免切图交错闪烁
    im.prog = std::make_shared<Impl::ProgState>();
    im.prog->path = path;
    im.prog->canvasW = im.canvasW;
    im.prog->canvasH = im.canvasH;
    im.prog->globalFps = im.globalFps;
    im.prog->totalN = N;
    im.prog->repeat = im.ctlRepeat;   // (#3067 F5) 缓存写入用(文档级循环)
    auto st = im.prog;
    // metas拷贝进lambda(线程生命周期独立于this)
    auto metasCopy = std::make_shared<std::vector<fcp::FcpFrameMeta>>(std::move(metas));
    // (#2974) 帧组表同传(时间轴idx→组内层下标; 独立条目路径按组级联合成)
    auto groupsCopy = std::make_shared<std::vector<std::vector<int>>>(std::move(groups));
    auto bgCopy = std::make_shared<std::vector<uint8_t>>(std::move(bg));
    bool hasBgCopy = hasBg;
    std::string seqEntryCopy = seqEntry;
    // 大文件内存映射(20G零拷贝) — 后台线程解码期间持有
    // 失败(占用/权限)则线程内回退readFileBytes
    fcc::threads::spawn("media/fcp-progressive", [st, metasCopy, groupsCopy, bgCopy, hasBgCopy, seqEntryCopy]() {
        // 后台渐进解码降优先级 — 满核解码会饿死主线程驱动调用
#ifdef _WIN32
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
#endif
        const auto& frameMetas = *metasCopy;
        const auto& frameGroups = *groupsCopy;
        const int N = st->totalN > 0 ? st->totalN : (int)frameMetas.size();
        const std::vector<uint8_t>& bg = *bgCopy;
        const bool hasBg = hasBgCopy;
        if (st->abort.load()) { st->done.store(true); return; }

        // ── 数据源: mmap零拷贝优先, readFileBytes回退 ──
        MappedFile mapped;
        std::vector<uint8_t> fileBytes; // 回退路径持有
        const uint8_t* zipData = nullptr;
        size_t zipSize = 0;
        if (mapped.open(st->path) && mapped.ok() && mapped.size() > 0) {
            zipData = mapped.data();
            zipSize = mapped.size();
            dbgPrint("[FcpAnimPlayer] mmap数据源: %.1fMB %s\n",
                     zipSize / 1048576.0, st->path.c_str());
        } else {
            fileBytes = readFileBytes(st->path); // 大文件会慢/OOM, 兜底
            zipData = fileBytes.data();
            zipSize = fileBytes.size();
        }
        if (!zipData || zipSize == 0) { st->done.store(true); return; }
        auto entries = zipReadEntries(zipData, zipSize);
        if (entries.empty()) { st->done.store(true); return; }
        dbgPrint("[FcpAnimPlayer] 阶段2启动: %s (%d帧%s)\n",
                 st->path.c_str(), N,
                 seqEntryCopy.empty() ? ", 独立文件" : ", 序列条目");

        // (#2974) 时间轴idx→帧组首层meta(帧级属性权威; 越界容错=默认meta)
        static const fcp::FcpFrameMeta s_nilMeta{};
        auto tlGm = [&](int tl) -> const fcp::FcpFrameMeta& {
            if (tl >= 0 && tl < (int)frameGroups.size() && !frameGroups[tl].empty())
                return frameMetas[frameGroups[tl].front()];
            return s_nilMeta;
        };
        // 帧交付: 按时间轴序号idx发布(帧0已由阶段1填充, 跳过);
        // (#3067 F5) gm=帧组首层meta(interp/spline权威)
        auto deliver = [&](int idx, std::vector<uint8_t> rgba,
                           double containerDur, const fcp::FcpFrameMeta& gm) {
            if (st->abort.load()) return;
            if (idx <= 0 || idx >= N) return; // 帧0阶段1已有
            Impl::ProgState::Pending p;
            p.idx = idx;
            p.frame.rgba = std::move(rgba);
            p.frame.durationSec = containerDur; // 容器原始时长(<=0=未知不回填)
            p.frame.interp = gm.interp;
            memcpy(p.frame.spline, gm.spline, sizeof p.frame.spline);
            std::lock_guard<std::mutex> lk(st->incMtx);
            st->pendingFrames.push_back(std::move(p));
        };
        // 容器时长批量上报(provisional时间轴回填; 只在已有占位时长时生效)
        auto reportDurs = [&](const std::vector<double>& durs) {
            if (durs.empty()) return;
            std::lock_guard<std::mutex> lk(st->durMtx);
            st->containerDurs = durs;
        };

        // 帧合成: bg+帧层over → 画布快照
        // 行级多线程(2K帧alpha-over 421ms→~60ms, 16核/2=8线程)
        // (#2974) bgOverride=级联合成底(帧内多层逐层递进: 前次结果为底), 空=闭包
        // bg; offX/offY=层摆放(独立条目帧层, 与序列打包staging同语义)
        auto composeFrame = [&](const uint8_t* fr, int fw, int fh,
                                float opacity,
                                const uint8_t* bgOverride = nullptr,
                                int offX = 0, int offY = 0) -> std::vector<uint8_t> {
            size_t n = (size_t)st->canvasW * st->canvasH * 4;
            std::vector<uint8_t> snap(n);
            if (bgOverride) memcpy(snap.data(), bgOverride, n);
            else if (hasBg) memcpy(snap.data(), bg.data(), n);
            // 层与画布的有效交区(offX/offY偏移)
            const int sx0 = std::max(0, offX), sy0 = std::max(0, offY);
            const int sx1 = std::min(st->canvasW, offX + fw);
            const int sy1 = std::min(st->canvasH, offY + fh);
            const int ex = std::max(0, sx1 - sx0), ey = std::max(0, sy1 - sy0);
            auto blendRows = [&](int yBegin, int yEnd) {
                for (int y = sy0 + yBegin; y < sy0 + yEnd; y++) {
                    const uint8_t* srow = fr + (size_t)(y - offY) * fw * 4 + (size_t)sx0 * 4;
                    uint8_t* drow = snap.data() + ((size_t)y * st->canvasW + (size_t)sx0) * 4;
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
            };
            int nThreads = std::max(1u, std::thread::hardware_concurrency() / 2);
            if (ey < 512) nThreads = 1; // 小图不值得开线程
            if (nThreads <= 1) {
                blendRows(0, ey);
            } else {
                std::vector<std::thread> pool;
                int chunk = (ey + nThreads - 1) / nThreads;
                for (int t = 0; t < nThreads; t++) {
                    int y0 = t * chunk, y1 = std::min(ey, (t + 1) * chunk);
                    if (y0 >= y1) break;
                    pool.emplace_back(blendRows, y0, y1);
                }
                for (auto& th : pool) th.join();
            }
            return snap;
        };


        // ── 序列条目(data/anim.avif): 按时间轴序解码交付 ──
        // 数据源=mmap视图(zipData/zipSize, 20G零拷贝); STORED条目
        // 数据即文件内偏移, 直接以(pointer,len)喂解码器(避免整条目拷贝)
        if (!seqEntryCopy.empty()) {
            bool deliveredAny = false;
            int ai = zipFindFile(entries, seqEntryCopy);
            if (ai >= 0) {
                // STORED条目零拷贝视图(计算数据偏移, 不拷贝字节)
                const ZipFileEntry& ae = entries[ai];
                size_t lho = ae.localHeaderOffset;
                const uint8_t* ab = nullptr;
                size_t abSize = 0;
                if (lho + 30 <= zipSize &&
                    zipData[lho] == 0x50 && zipData[lho+1] == 0x4b &&
                    zipData[lho+2] == 0x03 && zipData[lho+3] == 0x04 &&
                    ae.compressionMethod == 0) {
                    auto rd16 = [](const uint8_t* p) -> uint16_t {
                        return (uint16_t)(p[0] | (p[1] << 8));
                    };
                    size_t off = lho + 30 + rd16(zipData + lho + 26) + rd16(zipData + lho + 28);
                    if (off + ae.compressedSize <= zipSize) {
                        ab = zipData + off;
                        abSize = ae.compressedSize;
                    }
                }
                std::vector<uint8_t> abCopy; // DEFLATE回退(解压需拷贝)
                if (!ab && ae.compressionMethod == 8) {
                    abCopy = zipExtractFile(zipData, zipSize, ae);
                    ab = abCopy.data();
                    abSize = abCopy.size();
                }
                if (ab && abSize > 0) {
                        // anim.webp 序列 → WebPAnimDecoder 批量交付
                        // (webp无跨帧参考, 全帧独立合成快照; avif专用路径不适用)
                        if (seqEntryCopy == fcp::kAnimSeqEntry) {
                            std::vector<fcp::WebpAnimFrameLocal> wf;
                            // 首查avif缓存(avif误存场景容错), miss走webp解码
                            std::vector<avifc::AnimFrame> probe;
                            if (!avifc::seqDecodeCached(ab, abSize, probe) &&
                                fcp::decodeWebpAnimSequenceLocal(ab, abSize, wf)) {
                                std::vector<double> durs(wf.size());
                                for (size_t i = 0; i < wf.size(); i++)
                                    durs[i] = wf[i].durationSec;
                                reportDurs(durs);
                                for (size_t mi = 0; mi < wf.size(); mi++) {
                                    if (st->abort.load()) break;
                                    if (mi >= (size_t)N) break;
                                    deliver((int)mi,
                                            composeFrame(wf[mi].rgba.data(),
                                                         wf[mi].w, wf[mi].h,
                                                         mi < (int)frameMetas.size() ? tlGm((int)mi).opacity : 1.f),
                                            wf[mi].durationSec,
                                            tlGm((int)mi));
                                }
                                st->done.store(true);
                                return;
                            }
                            if (!probe.empty()) {
                                // avif缓存命中(兼容误存anim.avif为kAnimSeqEntry名的文件)
                                std::vector<double> durs(probe.size());
                                for (size_t i = 0; i < probe.size(); i++)
                                    durs[i] = probe[i].durationSec;
                                reportDurs(durs);
                                for (size_t mi = 0; mi < probe.size(); mi++) {
                                    if (st->abort.load()) break;
                                    if (mi >= (size_t)N) break;
                                    deliver((int)mi,
                                            composeFrame(probe[mi].rgba.data(),
                                                         probe[mi].w, probe[mi].h,
                                                         mi < (int)frameMetas.size() ? tlGm((int)mi).opacity : 1.f),
                                            probe[mi].durationSec,
                                            tlGm((int)mi));
                                }
                                st->done.store(true);
                                return;
                            }
                            dbgPrint("[FcpAnimPlayer] webp序列解码失败: %s\n",
                                     seqEntryCopy.c_str());
                            // 落入下方独立文件回退(frameMetas.src独立文件路径)
                        }
                        // 路径A: 序列解码缓存命中(编辑器/上次看图已解→秒级全帧推送)
                        std::vector<avifc::AnimFrame> cachedSeq;
                        if (avifc::seqDecodeCached(ab, abSize, cachedSeq)) {
                            dbgPrint("[FcpAnimPlayer] 序列缓存命中: %zu帧\n", cachedSeq.size());
                            // 容器时长上报(回填provisional)
                            {
                                std::vector<double> durs(cachedSeq.size());
                                for (size_t i = 0; i < cachedSeq.size(); i++)
                                    durs[i] = cachedSeq[i].durationSec;
                                reportDurs(durs);
                            }
                            for (size_t mi = 0; mi < cachedSeq.size(); mi++) {
                                if (st->abort.load()) break;
                                if (mi >= (size_t)N) break;
                                deliver((int)mi,
                                        composeFrame(cachedSeq[mi].rgba.data(),
                                                     cachedSeq[mi].w, cachedSeq[mi].h,
                                                     mi < (int)frameMetas.size() ? tlGm((int)mi).opacity : 1.f),
                                        cachedSeq[mi].durationSec,
                                        tlGm((int)mi));
                            }
                            deliveredAny = true;
                        } // 路径A结束
                        // 路径B: HW逐帧回调交付(播放即刻开始, 帧序严格)
                        // decodeAnimFramesLimited透传onFrame → 硬解MFT每帧
                        // DRAIN取帧即回调 → compose+deliver即时发布
                        if (!deliveredAny && !st->abort.load() &&
                            avifc::hwDecodeAvail() == avifc::HwAvail::Yes) {
                            std::vector<double> durs;
                            std::function<bool(int, const avifc::AnimFrame&)> onHwFrame =
                                [&](int idx, const avifc::AnimFrame& af) -> bool {
                                if (st->abort.load()) return false;
                                double dur = af.durationSec > 0 ? af.durationSec : -1.0;
                                while ((int)durs.size() < idx) durs.push_back(-1.0);
                                if ((int)durs.size() == idx) durs.push_back(dur);
                                if (idx <= 0) return true; // 帧0阶段1已有
                                if (idx >= N) return false;
                                deliver(idx,
                                        composeFrame(af.rgba.data(), af.w, af.h,
                                                     idx < (int)frameMetas.size() ? tlGm(idx).opacity : 1.f),
                                        af.durationSec,
                                        tlGm(idx));
                                return true;
                            };
                            // 静态桥(裸函数指针无法捕获 → void*转发)
                            auto* bridge = &onHwFrame;
                            bool (*cb)(int, const avifc::AnimFrame&, void*) =
                                [](int idx, const avifc::AnimFrame& af, void* p) -> bool {
                                return (*((std::function<bool(int, const avifc::AnimFrame&)>*)p))(idx, af);
                            };
                            std::vector<avifc::AnimFrame> batchSeq;
                            std::string aerr;
                            bool ok = avifc::decodeAnimFramesLimited(
                                ab, abSize, 0, batchSeq, &aerr, cb, bridge);
                            if (ok && !batchSeq.empty()) {
                                avifc::seqCachePut(ab, abSize, batchSeq);
                                reportDurs(durs);
                                deliveredAny = true;
                                dbgPrint("[FcpAnimPlayer] HW逐帧交付: %zu帧\n",
                                         batchSeq.size());
                            } else {
                                dbgPrint("[FcpAnimPlayer] HW解码失败(%s)\n", aerr.c_str());
                            }
                        }
                        // 路径C: SW流式驻留(硬解不可用/失败时)
                        if (!deliveredAny && !st->abort.load() &&
                            avifc::hwDecodeAvail() != avifc::HwAvail::Yes) {
                            avifc::AnimFrameStream stream;
                            std::string serr;
                            int mi = 0;
                            std::vector<double> durs;
                            if (stream.open(ab, abSize, &serr, true)) {
                                avifc::AnimFrame af;
                                while (!st->abort.load() && stream.next(af)) {
                                    if (mi >= N) break;
                                    deliver(mi,
                                            composeFrame(af.rgba.data(), af.w, af.h,
                                                         mi < (int)frameMetas.size() ? tlGm((int)mi).opacity : 1.f),
                                            af.durationSec,
                                            tlGm(mi));
                                    durs.push_back(af.durationSec);
                                    mi++;
                                }
                                reportDurs(durs);
                                deliveredAny = (mi > 0);
                                dbgPrint("[FcpAnimPlayer] 流式交付: %d/%d帧\n", mi, N);
                            } else {
                                dbgPrint("[FcpAnimPlayer] 流式打开失败(%s)\n", serr.c_str());
                            }
                        }
                        // 路径D终极回退: 批量解码后一次性交付(保证全帧)
                        if (!deliveredAny && !st->abort.load()) {
                            std::vector<avifc::AnimFrame> batchSeq; std::string aerr;
                            if (avifc::decodeAnimFrames(ab, abSize, batchSeq, &aerr)) {
                                avifc::seqCachePut(ab, abSize, batchSeq);
                                dbgPrint("[FcpAnimPlayer] 批量解码: %zu帧\n", batchSeq.size());
                                {
                                    std::vector<double> durs(batchSeq.size());
                                    for (size_t i = 0; i < batchSeq.size(); i++)
                                        durs[i] = batchSeq[i].durationSec;
                                    reportDurs(durs);
                                }
                                for (size_t bi = 0; bi < batchSeq.size(); bi++) {
                                    if (st->abort.load()) break;
                                    if (bi >= (size_t)N) break;
                                    deliver((int)bi,
                                            composeFrame(batchSeq[bi].rgba.data(),
                                                         batchSeq[bi].w, batchSeq[bi].h,
                                                         bi < frameMetas.size() ? tlGm((int)bi).opacity : 1.f),
                                            batchSeq[bi].durationSec,
                                            tlGm((int)bi));
                                }
                                deliveredAny = true;
                            } else {
                                dbgPrint("[FcpAnimPlayer] 批量解码失败(%s)\n", aerr.c_str());
                            }
                        } // 路径D结束
                    } // if(ab && abSize>0)
                } // if(ai>=0)
            if (deliveredAny || st->abort.load()) { st->done.store(true); return; }
        } // if(seqEntry)





        // ── 独立文件动画帧层 / 序列路径失败回退 ──
        // 复用mmap数据源(zipData/zipSize)
        // (#2974) 按帧组交付: 组内多层逐层解码栈序级联合成(层offX/offY摆放,
        // 前层结果为底), 组rgba再叠bg交付。旧格式组恰1层=原行为(单层直贴)。
        if (!st->abort.load()) {
            for (int gi = 0; gi < N && gi < (int)frameGroups.size(); gi++) {
                if (st->abort.load()) break;
                const auto& grp = frameGroups[gi];
                std::vector<uint8_t> acc;   // 帧组累积画布(透明底, 级联over)
                double dur = -1.0;          // 独立文件无容器时长
                const fcp::FcpFrameMeta* gm = &s_nilMeta;   // (#3067 F5) 组首层meta权威
                bool any = false;
                for (int mi : grp) {
                    const auto& fm = frameMetas[mi];
                    if (fm.src.empty() || fm.src == fcp::kAnimSeqEntry) continue;
                    int li = zipFindFile(entries, fm.src);
                    if (li < 0) continue;
                    auto lb = zipExtractFile(zipData, zipSize, entries[li]);
                    int lw = 0, lh = 0, lch = 0;
                    std::vector<uint8_t> lrgba;
                    if (lb.empty() || !fcp::decodeLayerRGBA(lb.data(), lb.size(), lw, lh, lrgba, &lch)) {
                        dbgPrint("[FcpAnimPlayer] 独立帧层解码失败: %s\n", fm.src.c_str());
                        continue;
                    }
                    acc = composeFrame(lrgba.data(), lw, lh, fm.opacity,
                                       acc.empty() ? nullptr : acc.data(),
                                       fm.offX, fm.offY);
                    any = true;
                    if (grp.front() == mi) {   // 组首层属性权威
                        dur = -1.0;
                        gm = &fm;
                    }
                }
                if (any) deliver(gi, std::move(acc), dur, *gm);
            }
        }

        st->done.store(true);
    });   // #3115: 命名注册（ProgState shared_ptr 自持 + abort 旗，退出屏障兜底回收）
    return true;
}


bool FcpAnimPlayer::loadAsync(const std::string& path) {
    auto& im = *m_impl;
    unload(); // 主线程卸载旧状态(等待并重置旧future, 此时尚未启动新任务)
    // 阶段1(首帧, ~200ms)主线程同步执行 — 启动风暴期后台线程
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
    // 渐进后台解码不算loading: 首帧已可显示, 消费端按isLoaded()建纹理,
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
        memcpy(f.spline, mf.spline, sizeof f.spline);   // (#3067 F5)
        f.ready = true;
        im.compositeFrame(f.rgba, bg, canvasW, canvasH,
                          mf.rgba, canvasW, canvasH, 1.f);
        im.frames.push_back(std::move(f));
    }
    if (im.frames.empty()) return false;
    im.rebuildTimeline();
    im.loaded = true;
    im.curFrame = 0;
    im.curDisplay = 0;
    im.absTime = 0.0;
    im.timeInFrame = 0;
    // 新加载重置播放控制(暂停解除/1x/循环)
    im.ctlPaused = false;
    im.ctlSpeed = 1.0;
    im.ctlLoop = true;
    im.ctlRepeat = -1;   // (#3067 F5) 循环次数默认无限(调用方可注入)
    return true;
}

void FcpAnimPlayer::unload() {
    auto& im = *m_impl;
    // 异步加载中: 等待future结束再清理 (析构时get)
    if (im.loadFuture.valid()) im.loadFuture.get();
    // 渐进后台线程: abort置位+释放状态块(detach线程零等待, 切图秒切)
    if (im.prog) {
        im.prog->abort.store(true);
        im.prog.reset();
    }
    im.frames.clear();
    im.subset.clear();
    im.subsetPrefix.clear();
    im.prefix.clear();
    im.totalDur = 0;
    im.subsetTotalDur = 0;
    im.timelineProvisional = false;
    im.interpBuf.clear();
    im.canvasW = im.canvasH = 0;
    im.loaded = false;
    im.curFrame = 0;
    im.curDisplay = 0;
    im.absTime = 0.0;
    // 卸载重置播放控制
    im.ctlPaused = false;
    im.ctlSpeed = 1.0;
    im.ctlLoop = true;
    im.ctlRepeat = -1;   // (#3067 F5)
    im.timeInFrame = 0;
}

bool FcpAnimPlayer::isAnimatedFile(const std::string& path) {
    // 扩展名预判
    auto dot = path.find_last_of('.');
    if (dot == std::string::npos) return false;
    std::string ext = path.substr(dot);
    for (auto& c : ext) c = (char)tolower((unsigned char)c);
    if (ext != ".fcc") return false;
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

bool FcpAnimPlayer::isVectorFrameAnimFile(const std::string& path) {
    // (#3085 F11 统一链) 矢量帧动画判定(不解码像素): fcc_anim=1 且全部动画帧层
    // = curve/curve-text + fcc_vector=1 + 带 fcc_curves → 看图渲染走统一链
    // (编辑装载轨道求值复用), 位图播放器不接管(像素 lerp 双影旧路)。
    auto dot = path.find_last_of('.');
    if (dot == std::string::npos) return false;
    std::string ext = path.substr(dot);
    for (auto& c : ext) c = (char)tolower((unsigned char)c);
    if (ext != ".fcc") return false;
    auto bytes = readFileBytes(path);
    if (bytes.empty()) return false;
    auto entries = zipReadEntries(bytes.data(), bytes.size());
    int sIdx = zipFindFile(entries, "stack.xml");
    if (sIdx < 0) return false;
    auto xmlBytes = zipExtractFile(bytes.data(), bytes.size(), entries[sIdx]);
    std::string xml(xmlBytes.begin(), xmlBytes.end());
    auto imgPos = xml.find("<image");
    if (imgPos == std::string::npos) return false;
    if (xml.substr(imgPos, 256).find("fcc_anim=\"1\"") == std::string::npos) return false;
    bool sawFrame = false, allVector = true;
    size_t pos = 0;
    while (true) {
        pos = xml.find("<layer", pos);
        if (pos == std::string::npos) break;
        size_t end = xml.find('>', pos);
        if (end == std::string::npos) end = xml.size();
        std::string tag = xml.substr(pos, end - pos);
        pos = end;
        if (tag.find("fcc_anim_frame=\"1\"") == std::string::npos) continue;
        sawFrame = true;
        const bool isCurveL = tag.find("fcc_type=\"curve\"") != std::string::npos ||
                              tag.find("fcc_type=\"curve-text\"") != std::string::npos;
        if (!(isCurveL && tag.find("fcc_vector=\"1\"") != std::string::npos &&
              tag.find("fcc_curves=\"") != std::string::npos)) { allVector = false; break; }
    }
    return sawFrame && allVector;
}

bool FcpAnimPlayer::isLoaded() const { return m_impl->loaded; }
bool FcpAnimPlayer::isAnimated() const { return m_impl->loaded && m_impl->frameCount() > 0; }
int FcpAnimPlayer::getFrameCount() const { return m_impl->frameCount(); }
bool FcpAnimPlayer::isProgressiveLoading() const { return (bool)m_impl->prog; }

// 主线程每帧调用: 应用渐进解码结果(按槽位吸收+时长回填+写缓存)
void FcpAnimPlayer::pollProgressive() { m_impl->pollProgressive(); }

void FcpAnimPlayer::setPlaySubset(const std::vector<int>& frameIndices) {
    auto& im = *m_impl;
    im.subset.clear();
    for (int i : frameIndices)
        if (i >= 0 && i < (int)im.frames.size())
            im.subset.push_back(i);
    im.rebuildSubsetTimeline();
    im.absTime = 0.0;
    im.timeInFrame = 0;
}

// 帧级元数据访问接口 — 主循环消费(音频播放/歌词渲染)
bool FcpAnimPlayer::takeFrameAudio(fcp::FcpMetadataItem& outAudio) {
    auto& im = *m_impl;
    if (!im.hasPendingFrameAudio) return false;
    outAudio = im.pendingFrameAudio;
    im.hasPendingFrameAudio = false;
    return true;
}
std::string FcpAnimPlayer::frameLyrics() const {
    return m_impl->currentLyrics;
}
bool FcpAnimPlayer::hasFrameMetadata() const {
    auto& im = *m_impl;
    if (im.hasPendingFrameAudio) return true;
    for (auto& v : im.frameMetas) if (!v.empty()) return true;
    return false;
}
void FcpAnimPlayer::setFrameMetas(std::vector<std::vector<fcp::FcpMetadataItem>> metas) {
    auto& im = *m_impl;
    im.frameMetas = std::move(metas);
    im.lastAudioFramePlayed = -1;
    im.currentLyrics.clear();
    im.hasPendingFrameAudio = false;
}
void FcpAnimPlayer::startFromFrame(int frameIdx) {
    auto& im = *m_impl;
    if (!im.loaded) return;
    // frameIdx为时间轴索引; subset非空时取subset内>=frameIdx的最小项(旧语义),
    // 起始时间=该帧在(子集)时间轴上的前缀时刻
    int target = frameIdx;
    if (!im.subset.empty()) {
        int best = im.subset[0];
        for (int i : im.subset) {
            if (i >= frameIdx) { best = i; break; }
        }
        target = 0;
        for (size_t k = 0; k < im.subset.size(); k++)
            if (im.subset[k] == best) { target = (int)k; break; }
    }
    target = std::clamp(target, 0, im.frameCount() - 1);
    im.absTime = im.subset.empty() ? im.prefix[target]
                                   : im.subsetPrefix[target];
    im.timeInFrame = 0;
    // 立即定位显示帧(不等下次update; 时间轴帧未就绪→最近就绪前驱)
    im.curFrame = target;
    int disp = im.mapIdx(target);
    while (disp > 0 && !(im.frames[disp].ready && !im.frames[disp].rgba.empty()))
        disp--;
    im.curDisplay = disp;
    im.interpActive = false;
}

bool FcpAnimPlayer::update(double dtSeconds) {
    auto& im = *m_impl;
    if (!im.loaded || im.frameCount() <= 0) return false;
    if (dtSeconds <= 0 || dtSeconds >= 1.0) return false;
    // 暂停时不推进(画面/歌词/帧音频保持)
    if (im.ctlPaused) return false;
    // 倍率推进(0.25x~4x)
    dtSeconds *= im.ctlSpeed;
    // 渐进且首帧未就绪: 无画面可播
    if (im.prog && (im.frames.empty() || !im.frames[0].ready)) return false;

    int prevDisplay = im.curDisplay;
    bool prevInterp = im.interpActive;
    im.absTime += dtSeconds;

    // 播放铁律: 帧序严格+时长精确+未解码完整不循环!
    // 边解码边播放(长动画不能等全帧就绪 — 万帧动画等几小时不可行):
    // 播放头按原始时间轴推进; 解码跟不上时钳制在就绪前沿(画面冻结在前沿帧
    // 等待, 新帧就绪立即继续) — 不跳帧/不倒退/不慢放/不循环未完整段
    if (im.prog && im.subset.empty()) {
        int n = (int)im.frames.size();
        int front = 0; // 就绪前沿=最大连续就绪帧序(帧序严格的等待点)
        for (int i = 0; i < n; i++) {
            if (im.frames[i].ready && !im.frames[i].rgba.empty()) front = i;
            else break;
        }
        bool allReady = (front == n - 1);
        if (!allReady) {
            // 未全部就绪: 播放头只允许[0, frontEnd](第一循环内, 不回绕!)
            double frontEnd = im.prefix[front + 1];
            if (im.absTime >= frontEnd) {
                im.absTime = frontEnd - 1e-9; // 钳制在前沿帧末尾(等待解码)
                im.curFrame = front;
                im.timeInFrame = im.prefix[front + 1] - im.prefix[front];
                im.curDisplay = front;
                im.interpActive = false;
                return false; // 画面冻结在前沿帧, 无变化
            }
        } else if (!im.playStarted) {
            im.playStarted = true; // 全就绪→可自由循环
        }
    }
    // 渐进期全就绪前的回绕保护: 未playStarted时absTime不应超totalDur
    // (上方钳制已保证; playStarted后mod totalDur正常循环)

    // 非循环模式 — 播放到时间轴末尾时钳制+自动暂停(末帧静止)
    if (!im.ctlLoop) {
        // 当前时间轴(全轴/subset)总长; locateFromAbs内部按对应时间轴取模,
        // 此处统一钳制在总长末尾并自动暂停(面板播放键恢复)
        double total = im.subset.empty() ? im.totalDur : im.subsetTotalDur;
        if (im.absTime >= total) {
            im.absTime = total - 1e-9;
            im.ctlPaused = true;   // 末尾自动暂停(面板播放键恢复)
        }
    }

    // (#3067 F5) 有限循环: 播满n轮→自动暂停并回基态(帧0) — 与编辑装载链/
    // SMIL fill=remove(播完动画效果移除回底层值)口径一致。渐进期播放头被
    // 前沿钳制在前轮内, 不会提前触发。
    if (im.ctlRepeat > 0) {
        double total = im.subset.empty() ? im.totalDur : im.subsetTotalDur;
        if (im.absTime >= total * im.ctlRepeat) {
            im.absTime = 0.0;      // 回基态=首帧
            im.ctlPaused = true;   // 播完自动暂停(播放键恢复)
        }
    }

    // 绝对时间→时间轴定位(节奏由加载即固定的时间轴决定, 与解码进度无关)
    double tIn;
    int k = im.locateFromAbs(im.absTime, tIn);
    int prevFrame = im.curFrame;
    im.curFrame = k;
    im.timeInFrame = tIn;

    // 显示帧=时间轴帧k未就绪时最近的已就绪前驱(冻结画面, 不回跳)
    int disp = im.mapIdx(k);
    while (disp > 0 && !(im.frames[disp].ready && !im.frames[disp].rgba.empty()))
        disp--;
    im.curDisplay = disp;

    // 帧级元数据触发(时间轴帧k进入即触发, 与显示就绪无关 —
    // 音频/歌词按时间轴节奏走, 不等像素解码):
    //   audio条目: 换播该帧音频(经curFrameAudio由主循环media播放)
    //   text条目: 更新歌词(保持到下一帧文本代替; 无text帧不改词)
    if (k != prevFrame && !im.frameMetas.empty()) {
        if (auto* a = im.frameMetaAt(k, "audio")) {
            if (im.lastAudioFramePlayed != k) {
                im.lastAudioFramePlayed = k;
                im.pendingFrameAudio = *a;      // 主循环取走(media::loadFile临时文件)
                im.hasPendingFrameAudio = true;
            }
        }
        if (auto* t = im.frameMetaAt(k, "text")) {
            im.currentLyrics = t->text();       // 新文本代替旧词
        }
    }

    // 插值: 当前帧后30%窗口与下一帧混合(仅当两帧都就绪, 避免与未就绪帧跳变)
    im.interpActive = false;
    {
        int cur = im.mapIdx(k);
        double dur = im.frames[cur].durationSec > 0 ? im.frames[cur].durationSec : 0.1;
        double t = tIn / dur;
        int n = im.frameCount();
        int nextPos = im.subset.empty() ? (k + 1) % n
                                        : (k + 1) % (int)im.subset.size();
        int next = im.mapIdx(nextPos);
        if (im.frames[cur].interp != 0 && n > 1 && t > 0.7 &&
            im.frames[next].ready && !im.frames[next].rgba.empty()) {
            im.interpActive = true;
        }
    }
    return (im.curDisplay != prevDisplay) || (im.interpActive != prevInterp) || im.interpActive;
}

const uint8_t* FcpAnimPlayer::getFrameRGBA() const {
    auto& im = *m_impl;
    if (!im.loaded || im.frames.empty()) return nullptr;
    const auto& disp = im.frames[im.curDisplay];
    if (im.interpActive) {
        // 与时间轴上curDisplay之后的最近就绪帧混合(渐进期间可能≠严格next)
        int n = (int)im.frames.size();
        int nb = -1;
        for (int s = 1; s < n; s++) {
            int j = (im.curDisplay + s) % n;
            if (im.frames[j].ready && !im.frames[j].rgba.empty()) { nb = j; break; }
        }
        if (nb >= 0 && !disp.rgba.empty()) {
            double dur = disp.durationSec > 0 ? disp.durationSec : 0.1;
            double t = std::clamp((im.timeInFrame / dur - 0.7) / 0.3, 0.0, 1.0);
            // (#3067 F5) 样条: 混合进度经cubic-bezier时间重整(与轨道求值器共用
            // bezierEase; 等速两点=线性, 淡入=保留原混合)
            if (disp.interp == 3)
                t = svganim::bezierEase(disp.spline, (float)t);
            return im.makeInterpFrame(disp.rgba, im.frames[nb].rgba, t);
        }
    }
    if (disp.rgba.empty()) return nullptr;
    return disp.rgba.data();
}

int FcpAnimPlayer::getWidth() const { return m_impl->canvasW; }
int FcpAnimPlayer::getHeight() const { return m_impl->canvasH; }
int FcpAnimPlayer::currentFrame() const { return m_impl->curDisplay; }

void FcpAnimPlayer::reset() {
    auto& im = *m_impl;
    if (!im.loaded) return;
    im.absTime = 0.0;
    im.curFrame = 0;
    im.curDisplay = 0;
    im.timeInFrame = 0;
    im.interpActive = false;
}

// ============================================================================
// 播放控制(视频面板接管动画+内嵌音频) — 暂停/倍速/循环/seek/步帧
// ============================================================================
void FcpAnimPlayer::setPaused(bool p) { m_impl->ctlPaused = p; }
bool FcpAnimPlayer::isPaused() const { return m_impl->ctlPaused; }
void FcpAnimPlayer::setSpeed(double s) {
    if (s < 0.25) s = 0.25;
    if (s > 4.0) s = 4.0;
    m_impl->ctlSpeed = s;
}
double FcpAnimPlayer::getSpeed() const { return m_impl->ctlSpeed; }
void FcpAnimPlayer::setLoop(bool on) { m_impl->ctlLoop = on; }
// (#3067 F5) 有限循环: n<=0归一-1=无限; n>0播满n轮自动暂停回基态
void FcpAnimPlayer::setRepeatCount(int n) { m_impl->ctlRepeat = n > 0 ? n : -1; }
bool FcpAnimPlayer::isLooped() const { return m_impl->ctlLoop; }
double FcpAnimPlayer::duration() const {
    auto& im = *m_impl;
    return im.subset.empty() ? im.totalDur : im.subsetTotalDur;
}
double FcpAnimPlayer::position() const {
    auto& im = *m_impl;
    double total = im.subset.empty() ? im.totalDur : im.subsetTotalDur;
    if (total <= 0) return 0;
    return std::fmod(std::max(0.0, im.absTime), total);
}
void FcpAnimPlayer::seek(double tSeconds) {
    auto& im = *m_impl;
    if (!im.loaded || im.frameCount() <= 0) return;
    double total = im.subset.empty() ? im.totalDur : im.subsetTotalDur;
    if (total <= 0) return;
    // 循环: 任意目标取模; 非循环: 钳制[0, total)
    double t = tSeconds;
    if (im.ctlLoop) t = std::fmod(std::max(0.0, t), total);
    else t = std::clamp(t, 0.0, total - 1e-9);
    im.absTime = t;
    im.timeInFrame = 0;
    // 立即定位显示帧(未就绪→最近就绪前驱, 与startFromFrame一致)
    double tIn;
    int k = im.locateFromAbs(im.absTime, tIn);
    int prevFrame = im.curFrame;
    im.curFrame = k;
    im.timeInFrame = tIn;
    int disp = im.mapIdx(k);
    while (disp > 0 && !(im.frames[disp].ready && !im.frames[disp].rgba.empty()))
        disp--;
    im.curDisplay = disp;
    im.interpActive = false;
    // seek触发目标帧元数据(音频换曲+歌词更新 — 跳到带audio帧要换曲)
    if (k != prevFrame && !im.frameMetas.empty()) {
        if (auto* a = im.frameMetaAt(k, "audio")) {
            if (im.lastAudioFramePlayed != k) {
                im.lastAudioFramePlayed = k;
                im.pendingFrameAudio = *a;
                im.hasPendingFrameAudio = true;
            }
        }
        if (auto* t2 = im.frameMetaAt(k, "text"))
            im.currentLyrics = t2->text();
    }
}
void FcpAnimPlayer::stepFrame(int dir) {
    auto& im = *m_impl;
    if (!im.loaded || im.frameCount() <= 0) return;
    // 定位到目标帧起始时刻(下一帧=当前帧起点+当前帧时长; 上一帧=当前帧起点-1e-9)
    double tIn;
    int k = im.locateFromAbs(im.absTime, tIn);
    const std::vector<double>& pf = im.subset.empty() ? im.prefix : im.subsetPrefix;
    double target;
    if (dir > 0) {
        double curDur = (pf[k + 1] - pf[k]);
        target = pf[k] + curDur;        // 下一帧起点(取模由seek处理)
    } else {
        if (tIn > 0.05) target = pf[k]; // 帧内过了些时间→回本帧起点
        else if (k > 0) target = pf[k - 1]; // 帧开头→上一帧起点
        else target = 0;                // 首帧开头→保持
        if (target < 0) target = 0;
    }
    // 非循环向后步进超末帧: seek内部钳制; 循环: 取模回绕
    seek(target);
}
