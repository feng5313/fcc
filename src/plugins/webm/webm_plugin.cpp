// ============================================================================
// webm_plugin.cpp — fcc_webm_plugin.dll 入口
//
// 双通道:
// 1) 标准 fcc 插件 API (fcc_plugin_get_api): FCC_CAT_FILE_FORMAT,
//    can_handle ".webm", decode_image=首帧, create_thumbnail
//    → 主体 decodeViaPlugin / isPluginImageFormat 管线自动接入
// 2) 专属 FccWebmApi (fcc_webm_get_api): 编码(音轨/loop)/混音/全帧解码/
//    播放器句柄/selftest — 主体 WebmFacade 直连
//
// 硬编探测: 插件内自带 MFTEnumEx 探测(镜像 avif_codec.cpp detectMfEncoder;
// avifc:: 本体编入本插件, 探测逻辑独立于主体)。
// ============================================================================
#include "crt_safe.h"
#include "../fcc_plugin_api.h"
#include "../fcc_webm_api.h"
#include "webm_codec.h"
#include "audio_codec.h"
#include "../log.h"   // dbgPrint
#include "../../avif_codec.h"   // avifc:: AVIF编解码(编入本插件)
#include "../../avif_hw_mf.h"   // avifhw:: 硬件管线

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mfapi.h>
#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfuuid.lib")
#endif

// ============================================================================
// 内部工具: 读文件字节 (UTF-8 路径, 插件不依赖主体 image_decoder)
// ============================================================================
static std::vector<uint8_t> readFileBytesLocal(const std::string& path) {
    std::vector<uint8_t> out;
#ifdef _WIN32
    int wl = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
    if (wl <= 1) return out;
    std::wstring w(wl - 1, 0);
    MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, w.data(), wl);
    FILE* f = fcc::wfopen(w.c_str(), L"rb");
#else
    FILE* f = fcc::fileOpen(path.c_str(), "rb");
#endif
    if (!f) return out;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz > 0) {
        out.resize((size_t)sz);
        if (fread(out.data(), 1, (size_t)sz, f) != (size_t)sz) out.clear();
    }
    fclose(f);
    return out;
}

// ============================================================================
// FccWebmApi 实现 (C 包装 → webmc/audioc)
// ============================================================================
static int wvIsWebM(const uint8_t* data, size_t size) {
    return webmc::isWebMData(data, size) ? 1 : 0;
}

static int wvProbeSize(const uint8_t* data, size_t size,
                       int* outW, int* outH, uint32_t* outFrameCount) {
    return webmc::probeSize(data, size, *outW, *outH, outFrameCount) ? 1 : 0;
}

static int wvHasAudioTrack(const uint8_t* data, size_t size) {
    return webmc::hasAudioTrack(data, size) ? 1 : 0;
}

static int wvEncodeAnim(const uint8_t* const* frames, const double* durs,
                        uint32_t frameCount, int w, int h, int quality,
                        const uint8_t* const* audioPkts, const size_t* audioLens,
                        uint32_t audioCount,
                        const uint8_t* opusHead, size_t opusHeadLen,
                        double audioStartSec, double loopTotalSec,
                        void (*progress)(float, void*), void* progressUser,
                        uint8_t** out, size_t* outSize, char* err, int errBufSize) {
    *out = nullptr;
    *outSize = 0;
    if (err && errBufSize > 0) err[0] = 0;
    if (!frames || !durs || frameCount == 0) {
        if (err) snprintf(err, errBufSize, "参数无效");
        return 0;
    }
    std::vector<const uint8_t*> f(frames, frames + frameCount);
    std::vector<double> d(durs, durs + frameCount);
    // 硬编可用性由 webm_codec.cpp 内的 hwEncodeAvailLocal() 自行探测

    std::vector<uint8_t> bytes;
    std::string werr;
    bool hasAudio = audioPkts && audioCount > 0 && opusHead && opusHeadLen == 19;
    if (hasAudio) {
        webmc::WebMAudioPackets audio;
        audio.packets.resize(audioCount);
        for (uint32_t i = 0; i < audioCount; i++)
            audio.packets[i].assign(audioPkts[i], audioPkts[i] + audioLens[i]);
        audio.opusHead.assign(opusHead, opusHead + opusHeadLen);
        audio.startOffsetSec = audioStartSec > 0 ? audioStartSec : 0.0;
        webmc::WebMEncodeLoop loop;
        const webmc::WebMEncodeLoop* loopP = nullptr;
        if (loopTotalSec > 0) {
            loop.totalDurationSec = loopTotalSec;
            loopP = &loop;
        }
        if (!webmc::encodeAnimFramesToWebM(f, d, w, h, quality, bytes, &werr,
                                           &audio, loopP, progress, progressUser)) {
            if (err) snprintf(err, errBufSize, "%s", werr.c_str());
            return 0;
        }
    } else {
        webmc::WebMEncodeLoop loop;
        const webmc::WebMEncodeLoop* loopP = nullptr;
        if (loopTotalSec > 0) {
            loop.totalDurationSec = loopTotalSec;
            loopP = &loop;
        }
        if (!webmc::encodeAnimFramesToWebM(f, d, w, h, quality, bytes, &werr,
                                           nullptr, loopP, progress, progressUser)) {
            if (err) snprintf(err, errBufSize, "%s", werr.c_str());
            return 0;
        }
    }
    // 输出缓冲(malloc — 主体 free_buffer 用 free)
    uint8_t* buf = (uint8_t*)malloc(bytes.size() ? bytes.size() : 1);
    if (!buf) {
        if (err) snprintf(err, errBufSize, "内存分配失败");
        return 0;
    }
    if (!bytes.empty()) memcpy(buf, bytes.data(), bytes.size());
    *out = buf;
    *outSize = bytes.size();
    return 1;
}

static void wvFreeBuffer(uint8_t* buf) { free(buf); }

static const char* wvLastEncoder() { return webmc::lastEncoderName(); }

// ---- 混音 ----
// WvAudioTrig → audioc::AudioTrig(数据拷贝; 两条混音导出路径共用)
static std::vector<audioc::AudioTrig> buildTrigs(const WvAudioTrig* trigs,
                                                 uint32_t trigCount) {
    std::vector<audioc::AudioTrig> ts;
    ts.reserve(trigCount);
    for (uint32_t i = 0; i < trigCount; i++) {
        const WvAudioTrig& t = trigs[i];
        if (!t.data || t.dataSize == 0 || t.startSec < 0.0) continue;
        audioc::AudioTrig at;
        at.startSec = t.startSec;
        at.data.assign(t.data, t.data + t.dataSize);
        at.name = t.name ? t.name : "";
        at.frameLevel = t.frameLevel != 0;
        at.loopDefining = t.loopDefining != 0;
        ts.push_back(std::move(at));
    }
    return ts;
}

static int wvMixAudio(const WvAudioTrig* trigs, uint32_t trigCount,
                      double animEndSec,
                      uint8_t*** outPkts, size_t** outLens, uint32_t* outCount,
                      uint8_t* outOpusHead19, double* outTotalSec,
                      char* err, int errBufSize) {
    *outPkts = nullptr;
    *outLens = nullptr;
    *outCount = 0;
    if (err && errBufSize > 0) err[0] = 0;
    std::vector<audioc::AudioTrig> ts = buildTrigs(trigs, trigCount);
    std::vector<std::vector<uint8_t>> pkts;
    std::vector<uint8_t> head;
    double totalSec = 0;
    std::string merr;
    if (!audioc::mixAudioToOpusTrack(ts, animEndSec, pkts, head, totalSec, &merr)) {
        if (err) snprintf(err, errBufSize, "%s", merr.c_str());
        return 0;
    }
    *outTotalSec = totalSec;
    if (pkts.empty()) return 1; // 无有效音频 → 主体降级纯视频
    uint8_t** arr = (uint8_t**)malloc(pkts.size() * sizeof(uint8_t*) +
                                      pkts.size() * sizeof(size_t));
    if (!arr) {
        if (err) snprintf(err, errBufSize, "内存分配失败");
        return 0;
    }
    size_t* lens = (size_t*)(arr + pkts.size());
    for (size_t i = 0; i < pkts.size(); i++) {
        if (pkts[i].empty()) {
            arr[i] = (uint8_t*)malloc(1);
            arr[i][0] = 0;
            lens[i] = 0;
        } else {
            arr[i] = (uint8_t*)malloc(pkts[i].size());
            memcpy(arr[i], pkts[i].data(), pkts[i].size());
            lens[i] = pkts[i].size();
        }
    }
    *outPkts = arr;
    *outLens = lens;
    *outCount = (uint32_t)pkts.size();
    if (outOpusHead19 && head.size() == 19)
        memcpy(outOpusHead19, head.data(), 19);
    return 1;
}

// ---- 混音直出 PCM(48kHz/2ch/16bit 交织, 不编码) — MP4(AAC)导出路径 ----
// outPcm=malloc(pcmFrames*2), wv_free_buffer释放; pcmFrames=立体声帧数
static int wvMixAudioPcm(const WvAudioTrig* trigs, uint32_t trigCount,
                         double animEndSec, uint8_t** outPcm,
                         size_t* outFrames, double* outTotalSec,
                         char* err, int errBufSize) {
    *outPcm = nullptr;
    *outFrames = 0;
    *outTotalSec = 0;
    if (err && errBufSize > 0) err[0] = 0;
    std::vector<audioc::AudioTrig> ts = buildTrigs(trigs, trigCount);
    std::vector<int16_t> pcm;
    double totalSec = 0;
    std::string merr;
    if (!audioc::mixAudioToPcmTrack(ts, animEndSec, pcm, totalSec, &merr)) {
        if (err) snprintf(err, errBufSize, "%s", merr.c_str());
        return 0;
    }
    *outTotalSec = totalSec;
    if (pcm.empty()) return 1;  // 无有效音频 → 主体降级纯视频
    uint8_t* buf = (uint8_t*)malloc(pcm.size() * sizeof(int16_t));
    if (!buf) {
        if (err) snprintf(err, errBufSize, "内存分配失败");
        return 0;
    }
    memcpy(buf, pcm.data(), pcm.size() * sizeof(int16_t));
    *outPcm = buf;
    *outFrames = pcm.size() / 2;  // 立体声帧数
    return 1;
}

// ---- 全帧解码 ----
static int wvDecodeFrames(const uint8_t* data, size_t size,
                          uint8_t*** outFrames, double** outDurs,
                          uint32_t* outCount, int* outW, int* outH,
                          char* err, int errBufSize) {
    *outFrames = nullptr;
    *outDurs = nullptr;
    *outCount = 0;
    if (err && errBufSize > 0) err[0] = 0;
    std::vector<webmc::WebMFrame> frames;
    std::string derr;
    if (!webmc::decodeWebMFrames(data, size, frames, &derr)) {
        if (err) snprintf(err, errBufSize, "%s", derr.c_str());
        return 0;
    }
    // 输出: 指针数组 + durs缓冲 一次性 malloc
    uint8_t** arr = (uint8_t**)malloc(frames.size() * sizeof(uint8_t*));
    double* durs = (double*)malloc(frames.size() * sizeof(double));
    if (!arr || !durs) {
        free(arr); free(durs);
        if (err) snprintf(err, errBufSize, "内存分配失败");
        return 0;
    }
    for (size_t i = 0; i < frames.size(); i++) {
        arr[i] = (uint8_t*)malloc(frames[i].rgba.size());
        memcpy(arr[i], frames[i].rgba.data(), frames[i].rgba.size());
        durs[i] = frames[i].durationSec;
    }
    *outFrames = arr;
    *outDurs = durs;
    *outCount = (uint32_t)frames.size();
    *outW = frames.empty() ? 0 : frames[0].w;
    *outH = frames.empty() ? 0 : frames[0].h;
    return 1;
}

// ============================================================================
// 播放器句柄: 复用原 WebmPlayer 逻辑(插件内自包含拷贝, 基于本插件codec)
// (#2567) 渐进式解码: 首帧解码完成即 loaded=true 可显示, 剩余帧在
// 同一装载线程继续解码追加 — 出图时间从"全片解码完"变为"首帧解码完"。
// frames/durations 由装载线程写/消费线程读, dataMu 互斥; frame_rgba 返回
// 内层 vector 堆缓冲指针(外层容器扩容仅搬移 vector 对象, 堆缓冲不动),
// 消费期间该帧缓冲不会被销毁(仅 unload 清空, 消费方与 unload 同线程)。
// ============================================================================
struct WvPlayerImpl {
    std::vector<std::vector<uint8_t>> frames;
    std::vector<double> durations;
    mutable std::mutex dataMu;      // frames/durations/w/h 读写互斥
    int w = 0, h = 0;
    uint32_t probeCount = 0;        // 容器预探总帧数(0=未知)
    std::atomic<bool> loaded{false};      // 首帧就绪即可显示
    std::atomic<bool> decodeDone{false};  // 全帧解码完成
    int curFrame = 0;               // 消费线程(update/seek/stepFrame)独占
    double timeAccumSec = 0;
    bool ctlPaused = false;
    double ctlSpeed = 1.0;
    bool ctlLoop = true;
    std::future<bool> loadFuture;
    std::atomic<bool> loading{false};     // 只覆盖到"首帧就绪"
    std::atomic<bool> abortReq{false};
    std::string loadingPath;        // loadAsync 幂等(同路径不重启解码)
    std::mutex pathMu;

    double totalDurationLocked() const {
        double t = 0;
        for (double d : durations) t += d;
        return t;
    }
    void locateTimeLocked(double t, int& frame, double& inFrame) const {
        if (durations.empty()) { frame = 0; inFrame = 0; return; }
        double acc = 0;
        for (int i = 0; i < (int)durations.size(); i++) {
            if (t < acc + durations[i]) { frame = i; inFrame = t - acc; return; }
            acc += durations[i];
        }
        frame = (int)durations.size() - 1;
        inFrame = durations.back();
    }
    // 失败/中止清理(装载线程)
    void resetForFailure() {
        loading.store(false);
        loaded.store(false);
        decodeDone.store(false);
        std::lock_guard<std::mutex> lk(dataMu);
        frames.clear(); durations.clear();
        w = h = 0; probeCount = 0;
    }
    bool loadImpl(const std::string& path) {
        if (abortReq.load(std::memory_order_relaxed)) { resetForFailure(); return false; }
        auto bytes = readFileBytesLocal(path);
        if (bytes.empty()) { resetForFailure(); return false; }
        if (abortReq.load(std::memory_order_relaxed)) { resetForFailure(); return false; }
        // 总帧数轻量预探(mkvparser 遍历计数, 不解码) — 渐进期 totalFrames 用
        int pw = 0, ph = 0;
        uint32_t pc = 0;
        bool probed = webmc::probeSize(bytes.data(), bytes.size(), pw, ph, &pc);
        {
            std::lock_guard<std::mutex> lk(dataMu);
            frames.clear(); durations.clear();
            w = 0; h = 0; probeCount = (probed ? pc : 0);
        }
        std::string derr;
        bool ok = webmc::decodeWebMFramesProgressive(
            bytes.data(), bytes.size(),
            [&](webmc::WebMFrame&& f, int idx) -> bool {
                if (abortReq.load(std::memory_order_relaxed)) return false;
                std::lock_guard<std::mutex> lk(dataMu);
                durations.push_back(f.durationSec > 0 ? f.durationSec : 0.1);
                frames.push_back(std::move(f.rgba));
                if (idx == 0) {
                    w = f.w; h = f.h;
                    curFrame = 0; timeAccumSec = 0;
                    ctlPaused = false; ctlSpeed = 1.0; ctlLoop = true;
                    loaded.store(true);    // 首帧即显(#2567)
                    loading.store(false);  // loading 语义只到首帧
                    dbgPrint("[webm-plugin] 首帧就绪 %dx%d (后台渐进解码中): %s\n",
                             w, h, path.c_str());
                }
                return true;
            },
            &derr);
        if (abortReq.load(std::memory_order_relaxed)) {
            resetForFailure();
            return false;
        }
        if (!ok) {
            dbgPrint("[webm-plugin] 解码失败: %s (%s)\n", derr.c_str(), path.c_str());
            resetForFailure();
            return false;
        }
        decodeDone.store(true);
        {
            std::lock_guard<std::mutex> lk(dataMu);
            probeCount = (uint32_t)frames.size();   // 探测数与实际对齐
        }
        dbgPrint("[webm-plugin] 渐进解码完成: %dx%d %zu帧: %s\n",
                 w, h, frames.size(), path.c_str());
        return true;
    }
};

static WvPlayer wvPlayerCreate() { return (WvPlayer)new WvPlayerImpl(); }
static void wvPlayerDestroy(WvPlayer p) {
    auto* im = (WvPlayerImpl*)p;
    if (!im) return;
    if (im->loadFuture.valid()) {
        im->abortReq.store(true);
        im->loadFuture.wait();
    }
    delete im;
}
static int wvPlayerLoadAsync(WvPlayer p, const char* pathUtf8) {
    auto* im = (WvPlayerImpl*)p;
    std::string path = pathUtf8 ? pathUtf8 : "";
    // (#2567) 幂等: 同路径已加载/装载中(含启动预热与showImage双触发)直接
    // 返回, 不中止重启 — 重启会丢弃已解帧从零重解, 双份全片解码。
    {
        std::lock_guard<std::mutex> lk(im->pathMu);
        if (path == im->loadingPath &&
            (im->loaded.load() || im->loading.load()))
            return 1;
        im->loadingPath = path;
    }
    if (im->loadFuture.valid()) {
        im->abortReq.store(true);
        im->loadFuture.wait();
    }
    im->loadFuture = {};
    im->abortReq.store(false);
    im->loaded.store(false);
    im->decodeDone.store(false);
    {
        std::lock_guard<std::mutex> lk(im->dataMu);
        im->frames.clear(); im->durations.clear();
    }
    im->loading.store(true);
    im->loadFuture = std::async(std::launch::async, [im, path]() -> bool {
        return im->loadImpl(path);
    });
    return 1;
}
static int wvPlayerIsLoading(WvPlayer p) {
    // loading 只覆盖到"首帧就绪"(与 WebpPlayer 同语义): 消费端首帧即建纹理
    return ((WvPlayerImpl*)p)->loading.load() ? 1 : 0;
}
static int wvPlayerIsLoaded(WvPlayer p) { return ((WvPlayerImpl*)p)->loaded.load() ? 1 : 0; }
static void wvPlayerAbortLoad(WvPlayer p) {
    auto* im = (WvPlayerImpl*)p;
    if (im->loadFuture.valid()) { im->abortReq.store(true); return; }
    im->resetForFailure();
    std::lock_guard<std::mutex> lk(im->pathMu);
    im->loadingPath.clear();
}
// unload 语义 = 归零但句柄存活(与原 WebmPlayer::unload 一致)
static void wvPlayerUnload(WvPlayer p) {
    auto* im = (WvPlayerImpl*)p;
    if (im->loadFuture.valid()) {
        im->abortReq.store(true);
        im->loadFuture.wait();
    }
    im->loadFuture = {};
    im->abortReq.store(false);
    im->resetForFailure();
    im->curFrame = 0; im->timeAccumSec = 0;
    im->ctlPaused = false; im->ctlSpeed = 1.0; im->ctlLoop = true;
    std::lock_guard<std::mutex> lk(im->pathMu);
    im->loadingPath.clear();
}
static int wvPlayerUpdate(WvPlayer p, double dtSec) {
    auto* im = (WvPlayerImpl*)p;
    if (!im->loaded.load() || im->ctlPaused) return 0;
    int wasFrame = im->curFrame;
    bool advanced = false;
    std::lock_guard<std::mutex> lk(im->dataMu);
    if (im->durations.empty()) return 0;
    int cur = std::clamp(im->curFrame, 0, (int)im->durations.size() - 1);
    im->curFrame = cur;
    double maxAccum = im->durations[cur] * 2.0;
    im->timeAccumSec += dtSec * im->ctlSpeed;
    if (im->timeAccumSec > maxAccum) im->timeAccumSec = maxAccum;
    while (im->timeAccumSec >= im->durations[im->curFrame]) {
        im->timeAccumSec -= im->durations[im->curFrame];
        int next = im->curFrame + 1;
        if (next >= (int)im->durations.size()) {
            // 渐进解码未追上: 停在已解末帧等新帧(非完播) / 完播则循环或停
            if (!im->decodeDone.load()) break;
            if (im->ctlLoop) { im->curFrame = 0; im->timeAccumSec = 0; }
            else { im->curFrame = (int)im->durations.size() - 1; im->timeAccumSec = 0;
                   im->ctlPaused = true; }
        } else {
            im->curFrame = next;
        }
        advanced = true;
    }
    return (im->curFrame != wasFrame || advanced) ? 1 : 0;
}
static const uint8_t* wvPlayerFrameRgba(WvPlayer p) {
    auto* im = (WvPlayerImpl*)p;
    if (!im->loaded.load()) return nullptr;
    std::lock_guard<std::mutex> lk(im->dataMu);
    if (im->frames.empty()) return nullptr;
    int idx = std::clamp(im->curFrame, 0, (int)im->frames.size() - 1);
    // 内层 vector 堆缓冲稳定(外层扩容仅搬移对象), 消费期间不被销毁
    return im->frames[idx].data();
}
static int wvPlayerWidth(WvPlayer p) { return ((WvPlayerImpl*)p)->w; }
static int wvPlayerHeight(WvPlayer p) { return ((WvPlayerImpl*)p)->h; }
static int wvPlayerIsAnimated(WvPlayer p) {
    auto* im = (WvPlayerImpl*)p;
    if (!im->loaded.load()) return 0;
    std::lock_guard<std::mutex> lk(im->dataMu);
    return im->frames.size() > 1 ? 1 : 0;
}
static void wvPlayerReset(WvPlayer p) {
    auto* im = (WvPlayerImpl*)p;
    if (!im->loaded.load()) return;
    im->curFrame = 0; im->timeAccumSec = 0;
}
static void wvPlayerSetPaused(WvPlayer p, int paused) { ((WvPlayerImpl*)p)->ctlPaused = paused != 0; }
static int wvPlayerIsPaused(WvPlayer p) { return ((WvPlayerImpl*)p)->ctlPaused ? 1 : 0; }
static void wvPlayerSetSpeed(WvPlayer p, double s) {
    if (s < 0.25) s = 0.25;
    if (s > 4.0) s = 4.0;
    ((WvPlayerImpl*)p)->ctlSpeed = s;
}
static double wvPlayerGetSpeed(WvPlayer p) { return ((WvPlayerImpl*)p)->ctlSpeed; }
static void wvPlayerSetLoop(WvPlayer p, int loop) { ((WvPlayerImpl*)p)->ctlLoop = loop != 0; }
static int wvPlayerIsLooped(WvPlayer p) { return ((WvPlayerImpl*)p)->ctlLoop ? 1 : 0; }
static double wvPlayerDuration(WvPlayer p) {
    auto* im = (WvPlayerImpl*)p;
    if (!im->loaded.load()) return 0;
    std::lock_guard<std::mutex> lk(im->dataMu);
    return im->totalDurationLocked();
}
static double wvPlayerPosition(WvPlayer p) {
    auto* im = (WvPlayerImpl*)p;
    if (!im->loaded.load()) return 0;
    std::lock_guard<std::mutex> lk(im->dataMu);
    if (im->durations.empty()) return 0;
    double acc = 0;
    for (int i = 0; i < im->curFrame && i < (int)im->durations.size(); i++)
        acc += im->durations[i];
    return acc + im->timeAccumSec;
}
static void wvPlayerSeek(WvPlayer p, double tSec) {
    auto* im = (WvPlayerImpl*)p;
    if (!im->loaded.load()) return;
    std::lock_guard<std::mutex> lk(im->dataMu);
    if (im->durations.empty()) return;
    double total = im->totalDurationLocked();
    if (total <= 0) return;
    double t = tSec;
    if (im->ctlLoop) {
        if (t < 0) t += total * (int)std::ceil(-t / total);
        t = std::fmod(t, total);
    } else {
        t = std::clamp(t, 0.0, total - 0.001);
    }
    int frame = 0; double inFrame = 0;
    im->locateTimeLocked(t, frame, inFrame);
    im->curFrame = frame;
    im->timeAccumSec = inFrame;
}
static void wvPlayerStepFrame(WvPlayer p, int dir) {
    auto* im = (WvPlayerImpl*)p;
    if (!im->loaded.load()) return;
    std::lock_guard<std::mutex> lk(im->dataMu);
    int count = (int)im->durations.size();
    if (count <= 0) return;
    if (dir > 0) {
        int next = im->curFrame + 1;
        if (next >= count)
            next = im->ctlLoop ? 0 : count - 1;
        im->curFrame = next;
        im->timeAccumSec = 0;
    } else {
        if (im->timeAccumSec > 0.03 || im->curFrame <= 0) {
            im->timeAccumSec = 0;
        } else {
            int prev = im->curFrame - 1;
            if (prev < 0) prev = im->ctlLoop ? count - 1 : 0;
            im->curFrame = prev;
            im->timeAccumSec = 0;
        }
    }
}
static int wvPlayerCurrentFrame(WvPlayer p) { return ((WvPlayerImpl*)p)->curFrame; }
static int wvPlayerTotalFrames(WvPlayer p) {
    auto* im = (WvPlayerImpl*)p;
    if (!im->loaded.load()) return 0;
    std::lock_guard<std::mutex> lk(im->dataMu);
    if (im->decodeDone.load()) return (int)im->frames.size();
    // 渐进解码中: 容器预探数优先(无则已解数, 随解码增长)
    return im->probeCount > 0 ? (int)im->probeCount : (int)im->frames.size();
}
static int wvIsAv1NoAudioFile(const char* pathUtf8) {
    auto bytes = readFileBytesLocal(pathUtf8);
    if (bytes.empty()) return 0;
    if (!webmc::isWebMData(bytes.data(), bytes.size())) return 0;
    int w = 0, h = 0;
    uint32_t fc = 0;
    if (!webmc::probeSize(bytes.data(), bytes.size(), w, h, &fc)) return 0;
    if (w <= 0 || h <= 0 || fc == 0) return 0;
    return webmc::hasAudioTrack(bytes.data(), bytes.size()) ? 0 : 1;
}

// ============================================================================
// AVIF/AV1 组实现 (avifc:: 本体编入本插件;
// C 包装转发, 主体经 avif_codec.cpp 门面消费)
// ============================================================================
static int avIsAvifData(const uint8_t* data, size_t size) {
    return avifc::isAvifData(data, size) ? 1 : 0;
}
static int avHasAlphaTag(const uint8_t* data, size_t size) {
    return avifc::avifHasAlphaTag(data, size) ? 1 : 0;
}
static int avProbeSize(const uint8_t* data, size_t size,
                       int* outW, int* outH, uint32_t* outFrameCount) {
    return avifc::probeSize(data, size, *outW, *outH, outFrameCount) ? 1 : 0;
}
static int avDecodeRgba(const uint8_t* data, size_t size,
                        uint8_t** out, size_t* outSize, int* outW, int* outH,
                        char* err, int errBufSize) {
    *out = nullptr; *outSize = 0;
    if (err && errBufSize > 0) err[0] = 0;
    std::vector<uint8_t> rgba;
    std::string aerr;
    if (!avifc::decodeRGBA(data, size, rgba, *outW, *outH, &aerr)) {
        if (err) snprintf(err, errBufSize, "%s", aerr.c_str());
        return 0;
    }
    uint8_t* buf = (uint8_t*)malloc(rgba.size() ? rgba.size() : 1);
    if (!buf) return 0;
    if (!rgba.empty()) memcpy(buf, rgba.data(), rgba.size());
    *out = buf;
    *outSize = rgba.size();
    return 1;
}
// C 回调桥 → avifc::AnimFrame 回调(拷贝交付, 生命周期独立)
struct AvCbWrap { AvFrameCb fn; void* user; };
static bool avOnFrameBridge(int idx, const avifc::AnimFrame& af, void* p) {
    auto* w = (AvCbWrap*)p;
    return w->fn(idx, af.rgba.data(), af.w, af.h, af.durationSec, w->user) != 0;
}
static int avDecodeAnim(const uint8_t* data, size_t size, int maxFrames,
                        uint8_t*** outFrames, double** outDurs, uint32_t* outCount,
                        int* outW, int* outH,
                        AvFrameCb onFrame, void* onFrameUser,
                        char* err, int errBufSize) {
    *outFrames = nullptr; *outDurs = nullptr; *outCount = 0;
    if (err && errBufSize > 0) err[0] = 0;
    std::vector<avifc::AnimFrame> frames;
    std::string aerr;
    AvCbWrap wrap{ onFrame, onFrameUser };
    bool (*cb)(int, const avifc::AnimFrame&, void*) =
        onFrame ? avOnFrameBridge : nullptr;
    if (!avifc::decodeAnimFramesLimited(data, size, maxFrames, frames, &aerr,
                                        cb, onFrame ? &wrap : nullptr)) {
        if (err) snprintf(err, errBufSize, "%s", aerr.c_str());
        return 0;
    }
    uint8_t** arr = (uint8_t**)malloc(frames.size() * sizeof(uint8_t*));
    double* durs = (double*)malloc(frames.size() * sizeof(double));
    if (!arr || !durs) {
        free(arr); free(durs);
        if (err) snprintf(err, errBufSize, "内存分配失败");
        return 0;
    }
    for (size_t i = 0; i < frames.size(); i++) {
        size_t n = (size_t)frames[i].w * frames[i].h * 4;
        arr[i] = (uint8_t*)malloc(n ? n : 1);
        if (n) memcpy(arr[i], frames[i].rgba.data(), n);
        durs[i] = frames[i].durationSec;
    }
    *outFrames = arr;
    *outDurs = durs;
    *outCount = (uint32_t)frames.size();
    *outW = frames.empty() ? 0 : frames[0].w;
    *outH = frames.empty() ? 0 : frames[0].h;
    return 1;
}
static int avEncodeRgba(const uint8_t* rgba, int w, int h, int quality,
                        int lossless, int speed, uint8_t** out, size_t* outSize) {
    *out = nullptr; *outSize = 0;
    auto bytes = avifc::encodeRGBA(rgba, w, h, quality, lossless != 0, speed);
    if (bytes.empty()) return 0;
    uint8_t* buf = (uint8_t*)malloc(bytes.size());
    if (!buf) return 0;
    memcpy(buf, bytes.data(), bytes.size());
    *out = buf;
    *outSize = bytes.size();
    return 1;
}
static int avEncodeAnim(const uint8_t* const* frames, const double* durs,
                        uint32_t frameCount, int w, int h, int quality,
                        int lossless, int speed, int keyframeInterval,
                        uint8_t** out, size_t* outSize) {
    *out = nullptr; *outSize = 0;
    if (!frames || !durs || frameCount == 0) return 0;
    std::vector<const uint8_t*> f(frames, frames + frameCount);
    std::vector<double> d(durs, durs + frameCount);
    auto bytes = avifc::encodeAnimFrames(f, d, w, h, quality, lossless != 0,
                                         speed, keyframeInterval);
    if (bytes.empty()) return 0;
    uint8_t* buf = (uint8_t*)malloc(bytes.size());
    if (!buf) return 0;
    memcpy(buf, bytes.data(), bytes.size());
    *out = buf;
    *outSize = bytes.size();
    return 1;
}
static const char* avVersionString() { return avifc::versionString(); }

// ---- AV1 硬件能力 ----
static void avHwPrewarmAsync() { avifc::hwDetectPrewarmAsync(); }
static void avHwDetectRefresh() { avifc::hwDetectRefresh(); }
static int mapHwAvail(avifc::HwAvail v) {
    return v == avifc::HwAvail::Yes ? 1 : (v == avifc::HwAvail::No ? 2 : 0);
}
static int avHwDecodeAvail() { return mapHwAvail(avifc::hwDecodeAvail()); }
static int avHwEncodeAvail() { return mapHwAvail(avifc::hwEncodeAvail()); }
static int avHwAv1ExtMissing() { return avifc::hwAv1ExtMissing() ? 1 : 0; }
static const char* avHwDetectorName() { return avifc::hwDetectorName(); }

// ---- 流式动画解码器句柄(驻留实例; 硬解MFT驻留/软解libavif驻留) ----
static AvStream avStreamOpen(const uint8_t* data, size_t size,
                             int forceSoftware, char* err, int errBufSize) {
    if (err && errBufSize > 0) err[0] = 0;
    auto* s = new avifc::AnimFrameStream();
    std::string aerr;
    if (!s->open(data, size, &aerr, forceSoftware != 0)) {
        if (err) snprintf(err, errBufSize, "%s", aerr.c_str());
        delete s;
        return nullptr;
    }
    return (AvStream)s;
}
static int avStreamNext(AvStream s, uint8_t** outRgba, int* outW, int* outH,
                        double* outDurSec) {
    *outRgba = nullptr;
    auto* st = (avifc::AnimFrameStream*)s;
    avifc::AnimFrame af;
    if (!st->next(af)) return 0;
    size_t n = (size_t)af.w * af.h * 4;
    uint8_t* buf = (uint8_t*)malloc(n ? n : 1);
    if (!buf) return 0;
    if (n) memcpy(buf, af.rgba.data(), n);
    *outRgba = buf;
    *outW = af.w;
    *outH = af.h;
    *outDurSec = af.durationSec;
    return 1;
}
static int avStreamFrameCount(AvStream s) {
    return ((avifc::AnimFrameStream*)s)->frameCount();
}
static void avStreamClose(AvStream s) {
    delete (avifc::AnimFrameStream*)s;
}


// ============================================================================
// FccWebmApi 表
// ============================================================================
static const FccWebmApi kWebmApi = {
    FCC_WEBM_API_VERSION,
    wvIsWebM, wvProbeSize, wvHasAudioTrack,
    wvEncodeAnim, wvFreeBuffer, wvLastEncoder, wvMixAudio,
    wvDecodeFrames,
    wvPlayerCreate, wvPlayerDestroy, wvPlayerLoadAsync, wvPlayerIsLoading,
    wvPlayerIsLoaded, wvPlayerAbortLoad, wvPlayerUnload, wvPlayerUpdate,
    wvPlayerFrameRgba, wvPlayerWidth, wvPlayerHeight, wvPlayerIsAnimated,
    wvPlayerReset, wvPlayerSetPaused, wvPlayerIsPaused, wvPlayerSetSpeed,
    wvPlayerGetSpeed, wvPlayerSetLoop, wvPlayerIsLooped, wvPlayerDuration,
    wvPlayerPosition, wvPlayerSeek, wvPlayerStepFrame, wvPlayerCurrentFrame,
    wvPlayerTotalFrames, wvIsAv1NoAudioFile,
    // v2: AVIF组
    avIsAvifData, avHasAlphaTag, avProbeSize,
    avDecodeRgba, avDecodeAnim, avEncodeRgba, avEncodeAnim, avVersionString,
    avHwPrewarmAsync, avHwDetectRefresh, avHwDecodeAvail, avHwEncodeAvail,
    avHwAv1ExtMissing, avHwDetectorName,
    avStreamOpen, avStreamNext, avStreamFrameCount, avStreamClose,
    // v3: 混音直出 PCM(MP4/AAC 导出)
    wvMixAudioPcm,
};

// 导出(FCC_WEBM_PLUGIN_BUILD → fcc_webm_api.h 内声明带 dllexport)
const FccWebmApi* fcc_webm_get_api(void) { return &kWebmApi; }

// ============================================================================
// 标准 fcc 插件 API (FCC_CAT_FILE_FORMAT)
// ============================================================================
static const FccHostApi* s_host = nullptr;

static bool webmPluginInit(const FccHostApi* host) {
    s_host = host;
    if (host && host->register_format) host->register_format(".webm", 0 /*image*/);
    return true;
}
static void webmPluginShutdown() { s_host = nullptr; }

static bool ffCanHandle(const char* ext) {
    return ext && _stricmp(ext, ".webm") == 0;
}
static bool ffDecodeImage(const char* path, uint8_t** outPixels,
                          int* outW, int* outH, int* outOrigW, int* outOrigH) {
    *outPixels = nullptr;
    auto bytes = readFileBytesLocal(path);
    if (bytes.empty() || !webmc::isWebMData(bytes.data(), bytes.size())) return false;
    std::vector<webmc::WebMFrame> frames;
    std::string err;
    if (!webmc::decodeWebMFrames(bytes.data(), bytes.size(), frames, &err) ||
        frames.empty())
        return false;
    size_t n = (size_t)frames[0].w * frames[0].h * 4;
    uint8_t* px = (uint8_t*)malloc(n);
    if (!px) return false;
    memcpy(px, frames[0].rgba.data(), n);
    *outPixels = px;
    *outW = *outOrigW = frames[0].w;
    *outH = *outOrigH = frames[0].h;
    return true;
}
static void ffFreePixels(void* pixels) { free(pixels); }
static bool ffCreateThumbnail(const char* path, uint8_t** outPixels,
                              int* outW, int* outH, int maxDim) {
    if (!ffDecodeImage(path, outPixels, outW, outH, nullptr, nullptr)) return false;
    if (maxDim <= 0 || (*outW <= maxDim && *outH <= maxDim)) return true;
    // 最近邻降采样(缩略图容差足够)
    double s = std::min((double)maxDim / *outW, (double)maxDim / *outH);
    int tw = std::max(1, (int)(*outW * s)), th = std::max(1, (int)(*outH * s));
    uint8_t* out = (uint8_t*)malloc((size_t)tw * th * 4);
    if (!out) { free(*outPixels); *outPixels = nullptr; return false; }
    for (int y = 0; y < th; y++) {
        int sy = y * *outH / th;
        for (int x = 0; x < tw; x++) {
            int sx = x * *outW / tw;
            memcpy(out + (size_t)(y * tw + x) * 4,
                   *outPixels + (size_t)(sy * *outW + sx) * 4, 4);
        }
    }
    free(*outPixels);
    *outPixels = out;
    *outW = tw;
    *outH = th;
    return true;
}

// FccFileFormatPluginFuncs 成员序: can_handle/decode_image/free_pixels/
// encode_image/get_metadata/create_thumbnail/decode_audio/free_audio/
// convert_file/extract_page/page_count (#progress是convert_file参数)
static const FccFileFormatPluginFuncs kFileFormatFuncs = {
    ffCanHandle, ffDecodeImage, ffFreePixels,
    nullptr /*encode_image*/, nullptr /*get_metadata*/, ffCreateThumbnail,
    nullptr /*decode_audio*/, nullptr /*free_audio*/,
    nullptr /*convert_file*/, nullptr /*extract_page*/, nullptr /*page_count*/,
};

static const FccPluginApi kPluginApi = {
    FCC_PLUGIN_API_VERSION,
    FCC_CAT_FILE_FORMAT,
    "webm_codec",
    "WebM(AV1) codec & player (libaom/mkvmuxer/libopus + MF AV1 hw encode)",
    webmPluginInit,
    webmPluginShutdown,
    nullptr /*update*/,
    &kFileFormatFuncs,
    nullptr /*handle_command*/,
    { nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr },
};

// 导出: fcc_plugin_api.h 声明(extern "C" 无attr) + WINDOWS_EXPORT_ALL_SYMBOLS OFF
// → 定义处直接 extern "C" __declspec(dllexport) 与 mpv 插件(全导出模式)不同
// 属性差异会 C2375 — 统一走 /export 链接器指令(声明保持一致)
extern "C" const FccPluginApi* fcc_plugin_get_api(void) { return &kPluginApi; }
#pragma comment(linker, "/export:fcc_plugin_get_api")
