// ============================================================================
// avif_codec.cpp — 主体侧 AVIF/AV1 门面实现 (#1624 avif剥离插件)
//
// 原 libavif/libaom 本体(软编软解+MF硬件管线+selftest)已剥离进
// fcc_webm_plugin.dll(与webm共享avif_static静态库)。
// 本文件保持 avif_codec.h 接口原形不变 — 全部经 FccWebmApi av_* 转发;
// 插件缺失时安全降级(探测/解码/编码=失败, 硬件=No, 自测=明确报错)。
//
// 纯字节逻辑(isAvifData/avifHasAlphaTag)不依赖libavif, 主体本地实现
// (路由判别需在加载插件前完成; 与插件侧实现保持同一语义)。
// ============================================================================
#include "avif_codec.h"
#include "plugins/fcc_webm_api.h"
#include "log.h"

#include <algorithm>
#include <cstring>
#include <mutex>
#include <thread>

// webm_facade.cpp 全局命名空间实现: 懒加载插件单例(webm/avif 门面共享)
const FccWebmApi* webmPluginApiShared();

namespace avifc {

static const FccWebmApi* avapi() { return webmPluginApiShared(); }

// ============================================================================
// 纯字节逻辑: 容器探测(与插件侧同语义, 主体本地实现)
// ============================================================================
bool isAvifData(const uint8_t* data, size_t size) {
    if (!data || size < 12) return false;
    // ISOBMFF: size(4) + 'ftyp'(4) + majorBrand(4)
    if (memcmp(data + 4, "ftyp", 4) != 0) return false;
    uint32_t boxSize = ((uint32_t)data[0] << 24) | ((uint32_t)data[1] << 16) |
                       ((uint32_t)data[2] << 8) | (uint32_t)data[3];
    size_t brandEnd = std::min((size_t)boxSize, size);
    if (brandEnd < 12) return false;
    size_t brandCount = (brandEnd - 8) / 4;
    if (brandCount > 64) brandCount = 64;
    for (size_t i = 0; i < brandCount; i++) {
        size_t off = 8 + i * 4;
        if (off + 4 > brandEnd) break;
        const uint8_t* b = data + off;
        if (memcmp(b, "avif", 4) == 0 || memcmp(b, "avis", 4) == 0 ||
            memcmp(b, "avio", 4) == 0)
            return true;
    }
    return false;
}

bool avifHasAlphaTag(const uint8_t* data, size_t size) {
    if (!data || size < 8) return false;
    for (size_t i = 0; i + 4 <= size; i++) {
        if (data[i] == 'a' && data[i+1] == 'l' && data[i+2] == 'p' &&
            data[i+3] == 'h')
            return true;
    }
    return false;
}

// ============================================================================
// 探测/静态解码
// ============================================================================
bool probeSize(const uint8_t* data, size_t size, int& outW, int& outH,
               uint32_t* outFrameCount) {
    outW = outH = 0;
    if (outFrameCount) *outFrameCount = 0;
    const FccWebmApi* a = avapi();
    return a && a->av_probe_size &&
           a->av_probe_size(data, size, &outW, &outH, outFrameCount) != 0;
}

bool decodeRGBA(const uint8_t* data, size_t size,
                std::vector<uint8_t>& outRGBA, int& outW, int& outH,
                std::string* err) {
    outRGBA.clear();
    outW = outH = 0;
    if (!data || size == 0) { if (err) *err = "empty input"; return false; }
    const FccWebmApi* a = avapi();
    if (!a || !a->av_decode_rgba) {
        if (err) *err = "AVIF插件未安装 (fcc_webm_plugin.dll)";
        return false;
    }
    uint8_t* buf = nullptr;
    size_t bufSize = 0;
    char ebuf[256] = {};
    if (!a->av_decode_rgba(data, size, &buf, &bufSize, &outW, &outH,
                           ebuf, sizeof(ebuf))) {
        if (err) *err = ebuf[0] ? ebuf : "解码失败";
        return false;
    }
    outRGBA.assign(buf, buf + bufSize);
    a->free_buffer(buf);
    return true;
}

// ============================================================================
// 动画解码(含限定帧数+逐帧回调渐进交付)
// ============================================================================
// std::function 无C ABI → 静态桥(与原 fcp_anim_player 桥同构)
struct LimitedCbCtx {
    bool (*fn)(int, const AnimFrame&, void*);
    void* user;
};
static int avOnFrameBridge(int idx, const uint8_t* rgba, int w, int h,
                           double durSec, void* p) {
    auto* c = (LimitedCbCtx*)p;
    AnimFrame af;
    af.rgba.assign(rgba, rgba + (size_t)w * h * 4);
    af.w = w; af.h = h;
    af.durationSec = durSec > 0 ? durSec : 0.1;
    return c->fn(idx, af, c->user) ? 1 : 0;
}

bool decodeAnimFramesLimited(const uint8_t* data, size_t size, int maxFrames,
                             std::vector<AnimFrame>& outFrames, std::string* err,
                             bool (*onFrame)(int, const AnimFrame&, void*),
                             void* userData) {
    outFrames.clear();
    if (!data || size == 0) { if (err) *err = "empty input"; return false; }
    const FccWebmApi* a = avapi();
    if (!a || !a->av_decode_anim) {
        if (err) *err = "AVIF插件未安装 (fcc_webm_plugin.dll)";
        return false;
    }
    uint8_t** frames = nullptr;
    double* durs = nullptr;
    uint32_t count = 0;
    int w = 0, h = 0;
    char ebuf[256] = {};
    LimitedCbCtx ctx{ onFrame, userData };
    if (!a->av_decode_anim(data, size, maxFrames, &frames, &durs, &count,
                           &w, &h, onFrame ? avOnFrameBridge : nullptr,
                           onFrame ? &ctx : nullptr, ebuf, sizeof(ebuf))) {
        if (err) *err = ebuf[0] ? ebuf : "解码失败";
        return false;
    }
    outFrames.resize(count);
    size_t n = (size_t)w * h * 4;
    for (uint32_t i = 0; i < count; i++) {
        outFrames[i].rgba.assign(frames[i], frames[i] + n);
        a->free_buffer(frames[i]);
        outFrames[i].w = w;
        outFrames[i].h = h;
        outFrames[i].durationSec = durs[i] > 0 ? durs[i] : 0.1;
    }
    a->free_buffer((uint8_t*)frames);
    a->free_buffer((uint8_t*)durs);
    return true;
}

bool decodeAnimFrames(const uint8_t* data, size_t size,
                      std::vector<AnimFrame>& outFrames, std::string* err) {
    return decodeAnimFramesLimited(data, size, 0, outFrames, err);
}

// ============================================================================
// 编码
// ============================================================================
std::vector<uint8_t> encodeRGBA(const uint8_t* rgba, int w, int h,
                                int quality, bool lossless, int speed) {
    std::vector<uint8_t> out;
    if (!rgba || w <= 0 || h <= 0) return out;
    const FccWebmApi* a = avapi();
    if (!a || !a->av_encode_rgba) {
        dbgPrint("[avif] 编码失败: AVIF插件未安装\n");
        return out;
    }
    uint8_t* buf = nullptr;
    size_t bufSize = 0;
    if (!a->av_encode_rgba(rgba, w, h, quality, lossless ? 1 : 0, speed,
                           &buf, &bufSize))
        return out;
    out.assign(buf, buf + bufSize);
    a->free_buffer(buf);
    return out;
}

std::vector<uint8_t> encodeAnimFrames(const std::vector<const uint8_t*>& frames,
                                      const std::vector<double>& durationsSec,
                                      int w, int h, int quality, bool lossless,
                                      int speed, int keyframeInterval) {
    std::vector<uint8_t> out;
    if (frames.empty() || frames.size() != durationsSec.size() || w <= 0 || h <= 0)
        return out;
    const FccWebmApi* a = avapi();
    if (!a || !a->av_encode_anim) {
        dbgPrint("[avif] 动画编码失败: AVIF插件未安装\n");
        return out;
    }
    uint8_t* buf = nullptr;
    size_t bufSize = 0;
    if (!a->av_encode_anim(frames.data(), durationsSec.data(),
                           (uint32_t)frames.size(), w, h, quality,
                           lossless ? 1 : 0, speed,
                           keyframeInterval < 0 ? 0 : keyframeInterval,
                           &buf, &bufSize))
        return out;
    out.assign(buf, buf + bufSize);
    a->free_buffer(buf);
    return out;
}

const char* versionString() {
    const FccWebmApi* a = avapi();
    return (a && a->av_version_string) ? a->av_version_string()
                                       : "plugin-missing";
}

// ============================================================================
// 硬件能力检测(转发插件内 MFTEnumEx 检测; 缺插件=No)
// ============================================================================
static HwAvail mapHwAvail(int v) {
    return v == 1 ? HwAvail::Yes : (v == 2 ? HwAvail::No : HwAvail::Unknown);
}
HwAvail hwDecodeAvail() {
    const FccWebmApi* a = avapi();
    return (a && a->av_hw_decode_avail) ? mapHwAvail(a->av_hw_decode_avail())
                                        : HwAvail::No;
}
HwAvail hwEncodeAvail() {
    const FccWebmApi* a = avapi();
    return (a && a->av_hw_encode_avail) ? mapHwAvail(a->av_hw_encode_avail())
                                        : HwAvail::No;
}
const char* hwDetectorName() {
    const FccWebmApi* a = avapi();
    return (a && a->av_hw_detector_name) ? a->av_hw_detector_name() : "none";
}
void hwDetectRefresh() {
    if (const FccWebmApi* a = avapi(); a && a->av_hw_detect_refresh)
        a->av_hw_detect_refresh();
}
// 后台预热: 插件加载本身可能未发生 → 懒加载线程内执行(不阻塞调用方)
void hwDetectPrewarmAsync() {
    static std::once_flag once;
    std::call_once(once, [] {
        std::thread([] {
            const FccWebmApi* a = avapi();
            if (a && a->av_hw_prewarm_async) a->av_hw_prewarm_async();
        }).detach();
    });
}
bool hwAv1ExtMissing() {
    const FccWebmApi* a = avapi();
    return (a && a->av_hw_av1_ext_missing) &&
           a->av_hw_av1_ext_missing() != 0;
}

// ============================================================================
// #7314: AnimFrameStream — 流式逐帧解码(插件驻留解码器实例句柄转发)
// ============================================================================
struct AnimFrameStream::Impl {
    AvStream s = nullptr;
    int count = 0;
};

AnimFrameStream::AnimFrameStream() = default;
AnimFrameStream::~AnimFrameStream() {
    if (m_impl) {
        if (m_impl->s) {
            if (const FccWebmApi* a = avapi(); a && a->av_stream_close)
                a->av_stream_close(m_impl->s);
        }
        delete m_impl;
    }
}

bool AnimFrameStream::open(const uint8_t* data, size_t size, std::string* err,
                           bool forceSoftware) {
    if (!data || size < 12) { if (err) *err = "empty"; return false; }
    if (!isAvifData(data, size)) { if (err) *err = "not avif"; return false; }
    const FccWebmApi* a = avapi();
    if (!a || !a->av_stream_open) {
        if (err) *err = "AVIF插件未安装 (fcc_webm_plugin.dll)";
        return false;
    }
    delete m_impl;
    m_impl = new Impl();
    char ebuf[256] = {};
    m_impl->s = a->av_stream_open(data, size, forceSoftware ? 1 : 0,
                                  ebuf, sizeof(ebuf));
    if (!m_impl->s) {
        if (err) *err = ebuf[0] ? ebuf : "open failed";
        delete m_impl;
        m_impl = nullptr;
        return false;
    }
    m_impl->count = a->av_stream_frame_count(m_impl->s);
    return true;
}

bool AnimFrameStream::next(AnimFrame& out) {
    if (!m_impl || !m_impl->s) return false;
    const FccWebmApi* a = avapi();
    if (!a || !a->av_stream_next) return false;
    uint8_t* buf = nullptr;
    int w = 0, h = 0;
    double dur = 0;
    if (!a->av_stream_next(m_impl->s, &buf, &w, &h, &dur)) return false;
    out.rgba.assign(buf, buf + (size_t)w * h * 4);
    a->free_buffer(buf);
    out.w = w;
    out.h = h;
    out.durationSec = dur > 0 ? dur : 0.1;
    return true;
}

int AnimFrameStream::frameCount() const { return m_impl ? m_impl->count : 0; }

} // namespace avifc
