// ============================================================================
// webm_codec.cpp — WebM(AV1) 编解码实现 (插件版)
//
// 编码管线: RGBA → [硬编 MF AV1 MFT (avif_hw_mf) | 软编 libaom] → AV1 OBU TU
//           → mkvmuxer → WebM 容器
// 解码管线: mkvparser demux → AV1 OBU TU 序列 → libaom 软解 → RGBA
//
// libaom 符号来自 avif_static(lib.exe 合并 avif+aom), 零新增链接依赖。
// 硬编可用性: 插件内 MFTEnumEx 探测。
// ============================================================================
#include "webm_codec.h"
#include "avif_hw_mf.h"    // hwEncodeAv1ToObu (硬编OBU输出)
#include "log.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

extern "C" {
#include "aom/aom_encoder.h"
#include "aom/aomcx.h"
#include "aom/aom_decoder.h"
#include "aom/aomdx.h"
}

#include "mkvmuxer/mkvmuxer.h"
#include "mkvparser/mkvparser.h"

// libaom 公共头 (源码树 ext/aom; 构建产物配置头 aom_config.h 在 _deps/libaom-build/config)
#if defined(_MSC_VER) && __has_include("aom/aom_config.h")
// include路径已含构建树时直接可用
#include "aom/aom_config.h"
#endif

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <mfapi.h>
#include <mftransform.h>
#include <objbase.h>
#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfuuid.lib")

// ============================================================================
// 硬编可用性(插件本地探测): MFTEnumEx 枚举 AV1 硬件编码 MFT
// (镜像 avif_codec.cpp detectMfEncoder — 主体符号剥离后插件自带)
// ============================================================================
namespace webmc {
bool hwEncodeAvailLocal() {
    static std::once_flag once;
    static bool s_avail = false;
    std::call_once(once, [] {
        // COM套件: MFT的COM环境在ActivateObject时绑定; CLI/工作线程强制MTA
        // (RPC_E_CHANGED_MODE=已STA, 属正常)
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (FAILED(MFStartup(MF_VERSION, MFSTARTUP_FULL))) { s_avail = false; return; }
        // MFVideoFormat_AV1 = 'AV01' FourCC GUID
        GUID av1Subtype = { 0x31305641, 0x0000, 0x0010,
                            { 0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71 } };
        MFT_REGISTER_TYPE_INFO outInfo = {};
        outInfo.guidMajorType = MFMediaType_Video;
        outInfo.guidSubtype = av1Subtype;
        IMFActivate** activates = nullptr;
        UINT32 count = 0;
        HRESULT hr = MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER,
                               0x00000004 /*MFT_ENUM_FLAG_HARDWARE*/,
                               nullptr, &outInfo, &activates, &count);
        s_avail = SUCCEEDED(hr) && count > 0;
        if (activates) {
            for (UINT32 i = 0; i < count; i++) activates[i]->Release();
            CoTaskMemFree(activates);
        }
        dbgPrint("[webm] AV1硬编探测(插件): %s\n", s_avail ? "YES" : "no");
        // 注意: 不MFShutdown(编码管线复用平台; Shutdown杀事件工作线程)
    });
    return s_avail;
}
} // namespace webmc
#else
namespace webmc {
bool hwEncodeAvailLocal() { return false; }
} // namespace webmc
#endif

namespace webmc {

static const char* s_lastEncoder = "aom-sw";

const char* lastEncoderName() { return s_lastEncoder; }

// ============================================================================
// AV1 OBU 工具: sequence header 提取(CodecPrivate必需) + keyframe 判定
// AV1 OBU布局: obu_header(1B): forbidden(1) type(4) has_size(1) reserved(2)
// ============================================================================
namespace obu {

static inline uint64_t rdLeb128(const uint8_t* p, size_t size, size_t& used) {
    uint64_t v = 0;
    used = 0;
    for (int i = 0; i < 8 && used < size; i++) {
        uint8_t b = p[used];
        v |= (uint64_t)(b & 0x7F) << (i * 7);
        used++; // 先计长再break — break时已含当前字节
        if (!(b & 0x80)) break;
    }
    return v;
}

// 遍历OBU; fn(obuType, byteOff, payloadOff, totalBytes含header) 返回false=停止
// payloadOff = header(id+ext+leb128 size)之后的净荷起始 — uncompressed header在此
// OBU header位布局(AV1 spec 5.3.1):
//   forbidden(1) | type(4) | has_extension(1) | has_size_field(1) | reserved(1)
//   [+extension_header(1B, 若has_extension)] [+leb128 obu_size, 若has_size_field]
template <typename F>
static void forEachObu(const uint8_t* data, size_t size, F&& fn) {
    size_t pos = 0;
    while (pos < size) {
        uint8_t h = data[pos];
        int type = (h >> 3) & 0xF;
        bool hasExt = (h & 0x4) != 0;
        bool hasSize = (h & 0x2) != 0;
        size_t hdrLen = 1 + (hasExt ? 1 : 0);
        if (pos + hdrLen >= size && !hasSize) return;
        if (pos + hdrLen > size) return;
        size_t obuSize = size - pos - hdrLen;
        size_t szLen = 0;
        if (hasSize) {
            if (pos + hdrLen >= size) return;
            obuSize = (size_t)rdLeb128(data + pos + hdrLen, size - pos - hdrLen, szLen);
            hdrLen += szLen;
        }
        if (pos + hdrLen + obuSize > size) return;
        if (!fn(type, pos, pos + hdrLen, hdrLen + obuSize)) return;
        pos += hdrLen + obuSize;
    }
}

// 从 temporal unit 提取 sequence header OBU 完整字节(header+size+payload)
static bool extractSeqHeader(const uint8_t* data, size_t size,
                             std::vector<uint8_t>& out) {
    bool found = false;
    forEachObu(data, size, [&](int type, size_t off, size_t payloadOff, size_t total) {
        if (type == 1) { // SEQUENCE_HEADER
            out.assign(data + off, data + off + total);
            found = true;
            return false;
        }
        return true;
    });
    return found;
}

// 判定 temporal unit 是否关键帧: FRAME OBU(6) uncompressed_header 首字节:
//   show_existing_frame(1bit,msb) frame_type(2bits): 00=KEY_FRAME / 11=SWITCH(随机接入点)
// 净荷首字节位于OBU header(id+ext+leb128 size)之后 — 不可读成leb128
// size首字节(size≥128时其bit7=1恒判非关键帧 → 空Cues无法seek)
static bool isKeyframeTU(const uint8_t* data, size_t size) {
    bool key = false;
    bool sawFrame = false;
    forEachObu(data, size, [&](int type, size_t off, size_t payloadOff, size_t total) {
        if (type == 6 && payloadOff < size) {
            uint8_t b = data[payloadOff];
            if (!(b & 0x80)) { // show_existing_frame=0
                uint8_t ft = (b >> 5) & 0x3;
                key = (ft == 0 /*KEY*/ || ft == 3 /*SWITCH*/);
            }
            sawFrame = true;
            return false;
        }
        return true;
    });
    return sawFrame && key;
}

} // namespace obu

// ============================================================================
// mkvparser 内存读取适配器
// ============================================================================
struct WebMMemReader : public mkvparser::IMkvReader {
    const uint8_t* d;
    size_t n;
    explicit WebMMemReader(const uint8_t* dd, size_t nn) : d(dd), n(nn) {}
    int Read(long long offset, long len, unsigned char* buf) override {
        if (offset < 0 || len < 0) return -1;
        if ((size_t)offset + (size_t)len > n) return -1;
        memcpy(buf, d + (size_t)offset, (size_t)len);
        return 0;
    }
    int Length(long long* total, long long* available) override {
        if (total) *total = (long long)n;
        if (available) *available = (long long)n;
        return 0;
    }
};

// ============================================================================
// 探测: EBML 头 + DocType — 直接用 mkvparser::EBMLHeader 解析(可靠)
// ============================================================================
bool isWebMData(const uint8_t* data, size_t size) {
    if (!data || size < 12) return false;
    WebMMemReader reader(data, size);
    long long pos = 0;
    mkvparser::EBMLHeader ebml;
    if (ebml.Parse(&reader, pos) != 0) return false;
    if (!ebml.m_docType) return false;
    return strcmp(ebml.m_docType, "webm") == 0 || strcmp(ebml.m_docType, "matroska") == 0;
}

bool probeSize(const uint8_t* data, size_t size, int& outW, int& outH,
               uint32_t* outFrameCount) {
    outW = outH = 0;
    if (outFrameCount) *outFrameCount = 0;
    WebMMemReader reader(data, size);
    long long pos = 0;
    mkvparser::EBMLHeader ebml;
    if (ebml.Parse(&reader, pos) != 0) return false;
    mkvparser::Segment* segRaw = nullptr;
    if (mkvparser::Segment::CreateInstance(&reader, pos, segRaw) != 0 || !segRaw)
        return false;
    std::unique_ptr<mkvparser::Segment> seg(segRaw);
    if (seg->Load() < 0) return false;
    const mkvparser::Tracks* tracks = seg->GetTracks();
    if (!tracks) return false;
    const mkvparser::VideoTrack* vt = nullptr;
    for (unsigned long i = 0; i < tracks->GetTracksCount(); i++) {
        const mkvparser::Track* t = tracks->GetTrackByIndex(i);
        if (t && t->GetType() == mkvparser::Track::kVideo) {
            vt = static_cast<const mkvparser::VideoTrack*>(t);
            break;
        }
    }
    if (!vt) return false;
    outW = (int)vt->GetWidth();
    outH = (int)vt->GetHeight();
    if (outFrameCount) {
        uint32_t count = 0;
        const mkvparser::Cluster* c = seg->GetFirst();
        while (c && !c->EOS()) {
            const mkvparser::BlockEntry* be = nullptr;
            if (c->GetFirst(be) == 0) {
                while (be && !be->EOS()) {
                    const mkvparser::Block* b = be->GetBlock();
                    if (b && b->GetTrackNumber() == vt->GetNumber())
                        count += b->GetFrameCount();
                    if (c->GetNext(be, be) != 0) break;
                }
            }
            c = seg->GetNext(c);
        }
        *outFrameCount = count;
    }
    return outW > 0 && outH > 0;
}

// ============================================================================
// 探测音频轨: mkvparser遍历Tracks查kAudio (智能路由用)
// ============================================================================
bool hasAudioTrack(const uint8_t* data, size_t size) {
    if (!data || size < 12) return false;
    WebMMemReader reader(data, size);
    long long pos = 0;
    mkvparser::EBMLHeader ebml;
    if (ebml.Parse(&reader, pos) != 0) return false;
    mkvparser::Segment* segRaw = nullptr;
    if (mkvparser::Segment::CreateInstance(&reader, pos, segRaw) != 0 || !segRaw)
        return false;
    std::unique_ptr<mkvparser::Segment> seg(segRaw);
    if (seg->Load() < 0) return false;
    const mkvparser::Tracks* tracks = seg->GetTracks();
    if (!tracks) return false;
    for (unsigned long i = 0; i < tracks->GetTracksCount(); i++) {
        const mkvparser::Track* t = tracks->GetTrackByIndex(i);
        if (t && t->GetType() == mkvparser::Track::kAudio)
            return true;
    }
    return false;
}


// ============================================================================
// 软编: libaom AV1 — RGBA →(BT.709 full-range I420)→ temporal unit 序列
// ============================================================================
static bool swEncodeAv1(const std::vector<const uint8_t*>& frames,
                        int w, int h, int quality,
                        std::vector<std::vector<uint8_t>>& obuTUs,
                        std::string& err, int gopFrames = 0,
                        void (*progress)(float, void*) = nullptr,
                        void* progressUser = nullptr) {
    obuTUs.clear();
    aom_codec_iface_t* iface = aom_codec_av1_cx();
    if (!iface) { err = "aom_codec_av1_cx 不可用"; return false; }

    aom_codec_enc_cfg_t cfg;
    if (aom_codec_enc_config_default(iface, &cfg, 0) != AOM_CODEC_OK) {
        err = "aom_codec_enc_config_default 失败";
        return false;
    }
    cfg.g_w = (unsigned)w;
    cfg.g_h = (unsigned)h;
    cfg.g_timebase.num = 1;
    cfg.g_timebase.den = 1000; // ms
    cfg.g_threads = (unsigned)std::min(16u, std::max(1u, std::thread::hardware_concurrency()));
    cfg.g_lag_in_frames = 0;   // 顺序输出TU
    cfg.rc_end_usage = AOM_Q;  // 恒定质量
    cfg.g_usage = AOM_USAGE_GOOD_QUALITY;
    // AOM_Q 模式 rc_target_bitrate 仍须>0 (aom_codec_enc_init 校验)
    // 质量→bpp 启发式(与 avifc 硬编一致): q50≈0.65bpp q90≈2.85bpp (12bit/px NV12等价)
    double bpp = 0.15 + (std::clamp(quality, 1, 100) / 100.0) * 3.0;
    cfg.rc_target_bitrate = (unsigned int)std::max<uint64_t>(
        100000, (uint64_t)(bpp * w * h * 12.0 * 0.25 /*每秒≈4帧假设*/) / 1000); // kbps
    if (cfg.rc_target_bitrate < 25) cfg.rc_target_bitrate = 25; // 最低25kbps

    aom_codec_ctx_t codec;
    aom_codec_err_t initErr = aom_codec_enc_init(&codec, iface, &cfg, 0);
    if (initErr != AOM_CODEC_OK) {
        const char* msg = aom_codec_err_to_string(initErr);
        err = std::string("aom_codec_enc_init 失败: ") + (msg ? msg : "?");
        return false;
    }
    struct CtxGuard {
        aom_codec_ctx_t* c;
        ~CtxGuard() { aom_codec_destroy(c); }
    } guard{&codec};

    if (aom_codec_control(&codec, AOME_SET_CPUUSED, 8) != AOM_CODEC_OK)
        dbgPrint("[webm] 警告: AOME_SET_CPUUSED(8) 失败\n");
    int cq = 63 - (std::clamp(quality, 1, 100) * 63) / 100;
    if (aom_codec_control(&codec, AOME_SET_CQ_LEVEL, cq) != AOM_CODEC_OK)
        dbgPrint("[webm] 警告: AOME_SET_CQ_LEVEL 失败\n");
    // BT.709 full-range (RGBA直转YUV无范围压缩, 解码端按full标签还原)
    if (aom_codec_control(&codec, AV1E_SET_COLOR_PRIMARIES, AOM_CICP_CP_BT_709) != AOM_CODEC_OK ||
        aom_codec_control(&codec, AV1E_SET_TRANSFER_CHARACTERISTICS, AOM_CICP_TC_BT_709) != AOM_CODEC_OK ||
        aom_codec_control(&codec, AV1E_SET_MATRIX_COEFFICIENTS, AOM_CICP_MC_BT_709) != AOM_CODEC_OK ||
        aom_codec_control(&codec, AV1E_SET_COLOR_RANGE, AOM_CR_FULL_RANGE) != AOM_CODEC_OK)
        dbgPrint("[webm] 警告: AV1E_SET_COLOR_* 部分失败\n");

    aom_image_t img;
    if (!aom_img_alloc(&img, AOM_IMG_FMT_I420, (unsigned)w, (unsigned)h, 32)) {
        err = "aom_img_alloc 失败";
        return false;
    }
    struct ImgGuard { aom_image_t* i; ~ImgGuard() { aom_img_free(i); } } ig{&img};
    img.cp = AOM_CICP_CP_BT_709;
    img.tc = AOM_CICP_TC_BT_709;
    img.mc = AOM_CICP_MC_BT_709;
    img.range = AOM_CR_FULL_RANGE;

    auto rgbaToI420 = [&](const uint8_t* rgba) {
        for (int y = 0; y < h; y++) {
            const uint8_t* rp = rgba + (size_t)y * w * 4;
            uint8_t* yp = img.planes[0] + (size_t)y * img.stride[0];
            for (int x = 0; x < w; x++) {
                double r = rp[x * 4] / 255.0, g = rp[x * 4 + 1] / 255.0,
                       b = rp[x * 4 + 2] / 255.0;
                yp[x] = (uint8_t)std::clamp(
                    (int)((0.2126 * r + 0.7152 * g + 0.0722 * b) * 255 + 0.5), 0, 255);
            }
        }
        for (int y = 0; y < h / 2; y++) {
            uint8_t* up = img.planes[1] + (size_t)y * img.stride[1];
            uint8_t* vp = img.planes[2] + (size_t)y * img.stride[2];
            for (int x = 0; x < w / 2; x++) {
                double r = 0, g = 0, b = 0;
                for (int dy = 0; dy < 2; dy++)
                    for (int dx = 0; dx < 2; dx++) {
                        const uint8_t* rp = rgba + ((size_t)(y * 2 + dy) * w + x * 2 + dx) * 4;
                        r += rp[0]; g += rp[1]; b += rp[2];
                    }
                r /= (255.0 * 4); g /= (255.0 * 4); b /= (255.0 * 4);
                up[x] = (uint8_t)std::clamp(
                    (int)((-0.1146 * r - 0.3854 * g + 0.5 * b) * 255 + 128 + 0.5), 0, 255);
                vp[x] = (uint8_t)std::clamp(
                    (int)((0.5 * r - 0.4542 * g - 0.0458 * b) * 255 + 128 + 0.5), 0, 255);
            }
        }
    };

    // 逐帧编码: pts=帧号(单调); 质量模式下时序不影响输出质量
    // muxer 侧使用真实显示时间戳(durationsSec), 编码 pts 仅作参考帧序
    // gopFrames>0: 周期keyframe(循环展开seek点): kf_mode=DISABLED关自动
    // keyframe, 每周期首帧 AOM_EFLAG_FORCE_KF 强制(逐帧flags即时生效)
    if (gopFrames > 0) cfg.kf_mode = AOM_KF_DISABLED;
    for (size_t i = 0; i < frames.size(); i++) {
        unsigned flags = (gopFrames > 0 && i % (size_t)gopFrames == 0)
                             ? AOM_EFLAG_FORCE_KF : 0;
        rgbaToI420(frames[i]);
        if (aom_codec_encode(&codec, &img, (aom_codec_pts_t)i, 1, flags) != AOM_CODEC_OK) {
            err = std::string("aom_codec_encode 帧") + std::to_string(i) + "失败: " +
                  aom_codec_error(&codec);
            return false;
        }
        if (progress) progress((float)(double)(i + 1) / (double)frames.size(), progressUser);
        aom_codec_iter_t iter = nullptr;
        while (const aom_codec_cx_pkt_t* p = aom_codec_get_cx_data(&codec, &iter)) {
            if (p->kind == AOM_CODEC_CX_FRAME_PKT && p->data.frame.sz > 0)
                obuTUs.emplace_back((const uint8_t*)p->data.frame.buf,
                                    (const uint8_t*)p->data.frame.buf + p->data.frame.sz);
        }
    }
    // flush (lag=0 时通常无残留)
    aom_codec_encode(&codec, nullptr, 0, 1, 0);
    aom_codec_iter_t iter = nullptr;
    while (const aom_codec_cx_pkt_t* p = aom_codec_get_cx_data(&codec, &iter)) {
        if (p->kind == AOM_CODEC_CX_FRAME_PKT && p->data.frame.sz > 0)
            obuTUs.emplace_back((const uint8_t*)p->data.frame.buf,
                                (const uint8_t*)p->data.frame.buf + p->data.frame.sz);
    }
    if (obuTUs.empty()) { err = "软编无输出"; return false; }
    return true;
}

// ============================================================================
// mkvmuxer 内存写入适配器
// ============================================================================
struct WebMMemWriter : public mkvmuxer::IMkvWriter {
    std::vector<uint8_t>& out;
    size_t cur = 0; // 写入游标(文件seek语义; Finalize会回写段长再seek回末尾)
    explicit WebMMemWriter(std::vector<uint8_t>& o) : out(o) { out.clear(); }
    mkvmuxer::int32 Write(const void* buf, mkvmuxer::uint32 len) override {
        const uint8_t* p = (const uint8_t*)buf;
        if (cur + len > out.size()) out.resize(cur + len);
        memcpy(out.data() + cur, p, len);
        cur += len;
        return 0;
    }
    mkvmuxer::int64 Position() const override { return (mkvmuxer::int64)cur; }
    mkvmuxer::int32 Position(mkvmuxer::int64 position) override {
        if (position < 0) return -1;
        cur = (size_t)position; // 纯seek(不截断, 后续Write覆盖)
        return 0;
    }
    bool Seekable() const override { return true; }
    void ElementStartNotify(mkvmuxer::uint64, mkvmuxer::int64) override {}
};

// ============================================================================
// muxer: AV1 OBU temporal units (+可选 Opus 音轨) → WebM 容器
// - EBML DocType=webm, V_AV1 视频轨; audioOpus 非空时追加 A_OPUS 音轨
// - CodecPrivate: 视频=AV1 sequence header OBU; 音频=OpusHead(19B)
// - Colour: BT.709 + range(limited/full)
// - 逐帧 BlockDuration (变长帧时长); 音视频时间戳归并写cluster
// - loopSec>0 且>基础时长: 视频TU按周期复用展开到loopSec(尾帧截齐)
// - Cues(关键帧索引) + Finalize 回填 duration
// ============================================================================
static bool muxInternal(const std::vector<Av1TempUnit>& tus,
                        int w, int h, bool fullRange,
                        const WebMAudioPackets* audioOpus,
                        double loopSec,
                        std::vector<uint8_t>& out, std::string* err) {
    out.clear();
    if (tus.empty() || w <= 0 || h <= 0) {
        if (err) *err = "mux参数无效";
        return false;
    }
    // CodecPrivate: 第一个可用 sequence header OBU
    std::vector<uint8_t> seqHeader;
    for (const auto& tu : tus) {
        if (tu.data && tu.size > 0 && obu::extractSeqHeader(tu.data, tu.size, seqHeader))
            break;
    }
    if (seqHeader.empty()) {
        if (err) *err = "未找到 AV1 sequence header OBU (CodecPrivate必需)";
        return false;
    }

    WebMMemWriter writer(out);
    mkvmuxer::Segment seg;
    if (!seg.Init(&writer)) {
        if (err) *err = "mkvmuxer Segment::Init 失败";
        return false;
    }
    seg.set_mode(mkvmuxer::Segment::kFile);
    seg.OutputCues(true);
    seg.AccurateClusterDuration(true);

    uint64_t track = seg.AddVideoTrack(w, h, 0);
    if (!track) {
        if (err) *err = "AddVideoTrack 失败";
        return false;
    }
    mkvmuxer::VideoTrack* vt =
        static_cast<mkvmuxer::VideoTrack*>(seg.GetTrackByNumber(track));
    if (!vt) {
        if (err) *err = "GetTrackByNumber 失败";
        return false;
    }
    vt->set_codec_id(mkvmuxer::Tracks::kAv1CodecId); // V_AV1
    if (!vt->SetCodecPrivate(seqHeader.data(), (uint64_t)seqHeader.size())) {
        if (err) *err = "SetCodecPrivate(seq header) 失败";
        return false;
    }
    // Colour: 与编码系数一致 — 硬编NV12是BT.601 limited(rgbaToNv12),
    // 统一标BT.709会令按标签解码的播放器(mpv/浏览器)矩阵错配偏色。
    // limited=BT.601: matrix=6(SMPTE170M), primaries=6, transfer=13(sRGB,源数据即sRGB)
    //   — 与AVIF路径colr box(601/limited/sRGB)完全对齐
    // full(软编I420 BT.709 full): matrix=1, primaries=1, transfer=1
    {
        mkvmuxer::Colour colour;
        if (fullRange) {
            colour.set_matrix_coefficients(mkvmuxer::Colour::kBt709);
            colour.set_primaries(mkvmuxer::Colour::kIturBt709P);
            colour.set_transfer_characteristics(mkvmuxer::Colour::kIturBt709Tc);
        } else {
            colour.set_matrix_coefficients(mkvmuxer::Colour::kSmpte170MMc);  // BT.601
            colour.set_primaries(mkvmuxer::Colour::kSmpte170MP);
            colour.set_transfer_characteristics(mkvmuxer::Colour::kIec6196621); // sRGB
        }
        colour.set_range(fullRange ? mkvmuxer::Colour::kFullRange
                                   : mkvmuxer::Colour::kBroadcastRange);
        colour.set_chroma_siting_horz(mkvmuxer::Colour::kHalfCsh);
        colour.set_chroma_siting_vert(mkvmuxer::Colour::kHalfCsv);
        vt->SetColour(colour);
    }
    if (!seg.CuesTrack(track)) {
        if (err) *err = "CuesTrack 失败";
        return false;
    }

    // ---- A_OPUS 音轨 ----
    uint64_t atrack = 0;
    if (audioOpus && !audioOpus->packets.empty()) {
        if (audioOpus->opusHead.size() != 19) {
            if (err) *err = "音频轨 CodecPrivate(OpusHead) 无效";
            return false;
        }
        atrack = seg.AddAudioTrack(48000, 2, 0);
        if (!atrack) {
            if (err) *err = "AddAudioTrack 失败";
            return false;
        }
        mkvmuxer::AudioTrack* at =
            static_cast<mkvmuxer::AudioTrack*>(seg.GetTrackByNumber(atrack));
        if (!at) {
            if (err) *err = "GetTrackByNumber(audio) 失败";
            return false;
        }
        at->set_codec_id(mkvmuxer::Tracks::kOpusCodecId); // A_OPUS
        if (!at->SetCodecPrivate(audioOpus->opusHead.data(),
                                 (uint64_t)audioOpus->opusHead.size())) {
            if (err) *err = "SetCodecPrivate(OpusHead) 失败";
            return false;
        }
        at->set_bit_depth(0); // Opus 无固定位深(浮点MDCT), 0=不定
        // Matroska Opus 映射(规范): CodecDelay=PreSkip, SeekPreRoll=80ms
        uint16_t preSkip = audioOpus->opusHead[10] |
                           ((uint16_t)audioOpus->opusHead[11] << 8);
        at->set_codec_delay((uint64_t)preSkip * 1000000000ULL / 48000ULL);
        at->set_seek_pre_roll(80000000ULL);
    }

    // ---- 帧写入: 视频/音频时间戳归并(mkv要求cluster内block按时间升序) ----
    struct Pending {
        uint64_t ts;           // 绝对时间戳(ns)
        uint64_t track;
        bool isKey;
        const uint8_t* data;
        size_t size;
        uint64_t dur;          // BlockDuration(ns); 音频包不用(等时长由下一包隐含)
        bool hasDur;
    };
    std::vector<Pending> pend;
    pend.reserve(tus.size() + (audioOpus ? audioOpus->packets.size() : 0));

    // 视频: 累计时间戳; loopSec>基础时长时TU按周期复用展开
    {
        // 周期时长: muxer按全部TU计算单周期(编码器只喂基础周期, TU自包含)
        double baseDur = 0.0; // 一个周期时长
        for (const auto& tu : tus)
            baseDur += tu.durationSec > 0 ? tu.durationSec : 0.1;
        bool looping = loopSec > baseDur + 1e-9;
        double targetEnd = looping ? loopSec : baseDur;
        uint64_t tsNs = 0;
        double accSec = 0.0;
        size_t i = 0;
        while (accSec < targetEnd - 1e-9) {
            // 循环: TU按序周期复用(TU自包含解码安全); 非循环: 按序一遍
            const auto& tu = tus[i % tus.size()];
            if (!tu.data || tu.size == 0) { // 空TU跳过(时间不推进)
                i++;
                if (!looping && i >= tus.size()) break;
                if (i > tus.size() * 1000000) break; // 全空防护
                continue;
            }
            double dur = tu.durationSec > 0 ? tu.durationSec : 0.1;
            if (accSec + dur > targetEnd) dur = targetEnd - accSec; // 尾帧截齐
            if (dur <= 1e-9) break;
            uint64_t dns = (uint64_t)(dur * 1e9 + 0.5);
            pend.push_back({tsNs, track, tu.isKey, tu.data, tu.size, dns, true});
            tsNs += dns;
            accSec += dur;
            i++;
            if (!looping && i >= tus.size()) break;
        }
    }
    // 音频: 20ms/包, startOffset 起累计
    if (audioOpus && atrack) {
        double off = audioOpus->startOffsetSec > 0 ? audioOpus->startOffsetSec : 0.0;
        uint64_t tsNs = (uint64_t)(off * 1e9 + 0.5);
        constexpr uint64_t kPktDur = 20000000ULL; // 20ms
        for (const auto& pkt : audioOpus->packets) {
            if (pkt.empty()) { tsNs += kPktDur; continue; }
            // Opus包=独立随机接入点 → keyframe标志置位(Matroska惯例,
            // libwebm示例同): 不置位时mpv a_skip_to_keyframe语义下报
            // "incorrect keyframe flag"警告(handle_block: require_keyframes)
            pend.push_back({tsNs, atrack, true, pkt.data(), pkt.size(), 0, false});
            tsNs += kPktDur;
        }
    }
    std::stable_sort(pend.begin(), pend.end(),
                     [](const Pending& a, const Pending& b) { return a.ts < b.ts; });

    bool anyOk = false;
    for (const auto& p : pend) {
        mkvmuxer::Frame frame;
        if (!frame.Init(p.data, (uint64_t)p.size)) continue;
        frame.set_track_number(p.track);
        frame.set_timestamp(p.ts);
        frame.set_is_key(p.isKey);
        if (p.hasDur) frame.set_duration(p.dur);
        if (!seg.AddGenericFrame(&frame)) continue;
        anyOk = true;
    }
    if (!anyOk) {
        if (err) *err = "所有帧写入失败";
        return false;
    }
    if (!seg.Finalize()) {
        if (err) *err = "mkvmuxer Finalize 失败";
        return false;
    }
    return true;
}

bool muxAv1ObusToWebM(const std::vector<Av1TempUnit>& tus,
                      int w, int h, bool fullRange,
                      std::vector<uint8_t>& out, std::string* err) {
    return muxInternal(tus, w, h, fullRange, nullptr, 0.0, out, err);
}

// 视频+Opus音轨双轨 mux
bool muxAv1OpusToWebM(const std::vector<Av1TempUnit>& tus,
                      int w, int h, bool fullRange,
                      const WebMAudioPackets& audio,
                      std::vector<uint8_t>& out, std::string* err) {
    if (audio.packets.empty() || audio.opusHead.size() != 19) {
        if (err) *err = "音轨数据无效(空包/OpusHead缺失)";
        return false;
    }
    return muxInternal(tus, w, h, fullRange, &audio, 0.0, out, err);
}

// ============================================================================
// 编码入口: RGBA帧序列 → WebM(AV1) [+可选 Opus 音轨]
// 硬编(MF AV1, NV12 limited)优先 → 软编(libaom, I420 full)回退
// audio 非空: 双轨mux(muxAv1OpusToWebM); 失败即返回false(不静默丢音轨)
// loop 非空且totalDurationSec>基础时长: 只编码基础帧序列, muxer周期复用展开
// (例: 437周期28帧循环→只编码28帧, 26分钟→秒级, 视觉等价)
// ============================================================================
bool encodeAnimFramesToWebM(const std::vector<const uint8_t*>& frames,
                            const std::vector<double>& durationsSec,
                            int w, int h, int quality,
                            std::vector<uint8_t>& out, std::string* err,
                            const WebMAudioPackets* audio,
                            const WebMEncodeLoop* loop,
                            void (*progress)(float, void*),
                            void* progressUser) {
    out.clear();
    if (frames.empty() || frames.size() != durationsSec.size() || w <= 0 || h <= 0) {
        if (err) *err = "参数无效";
        return false;
    }
    // 进度语义: 编码阶段[0,0.9] + mux 0.95 + 完成1.0(由调用方置位)
    auto report = [&](float p) { if (progress) progress(p, progressUser); };
    double baseDur = 0.0;
    for (double d : durationsSec) baseDur += (d > 0 ? d : 0.1);
    bool looping = loop && loop->totalDurationSec > baseDur + 1e-9;
    double loopSec = looping ? loop->totalDurationSec : 0.0;

    // 编码器级循环展开 — 帧指针周期复用构造全序列喂编码器。
    // P帧参考前帧, 周期重复内容残差≈0 → 体积从"每帧全量"(muxer复用=1.2GB)
    // 降为≈28关键帧+微小P帧(几MB); GOP=基础周期帧数(每周期keyframe=seek点)
    std::vector<const uint8_t*> encFrames;
    std::vector<double> encDurs;
    int gopFrames = 0;
    if (looping) {
        // 逐帧累计至loopSec(含尾帧, muxer截齐其时长; 浮点容差1e-9)
        double acc = 0.0;
        size_t idx = 0;
        while (true) {
            double d = durationsSec[idx % frames.size()];
            if (d <= 0) d = 0.1;
            // 下一帧完整放入后是否超目标: 超且已≥loopSec即停;
            // 尾帧=不足一整帧但覆盖到loopSec的那帧(muxer截齐)
            if (acc >= loopSec - 1e-9) break;
            acc += d;
            idx++;
        }
        size_t total = idx;
        encFrames.reserve(total);
        encDurs.reserve(total);
        for (size_t i = 0; i < total; i++) {
            size_t k = i % frames.size();
            encFrames.push_back(frames[k]);
            double d = durationsSec[k] > 0 ? durationsSec[k] : 0.1;
            encDurs.push_back(d);
        }
        // 最后一帧时长截齐loopSec(展开累计可能超出)
        double acc2 = 0.0;
        for (size_t i = 0; i + 1 < encDurs.size(); i++) acc2 += encDurs[i];
        if (!encDurs.empty())
            encDurs.back() = std::max(0.001, loopSec - acc2);
        gopFrames = (int)frames.size(); // 每周期一个keyframe
        // 码率预算: 硬编CBR按"基础周期目标体积×周期数/总时长"。
        // 单周期目标字节 = bpp×w×h×12×(baseDur秒内帧数折算),
        // 总码率 = 周期数×单周期字节×8 / loopSec — P帧残差≈0时体积≈单周期×周期数
        dbgPrint("[webm] 循环: 编码器级展开 %zu帧(周期%zu帧×%zu, GOP=%d)\n",
                 encFrames.size(), frames.size(),
                 (size_t)(loopSec / baseDur + 0.5), gopFrames);
    } else {
        encFrames = frames;
        encDurs = durationsSec;
    }

    std::vector<Av1TempUnit> tus;
    bool fullRange = true;

#ifdef _WIN32
    // 硬编路径: MF AV1 Encoder MFT (NV12 → AV1 OBU TU)
    if (webmc::hwEncodeAvailLocal()) {
        std::vector<avifhw::Av1ObuFrame> hwFrames;
        std::string herr;
        // 硬编进度映射到[0.02,0.88](编码主体)
        struct HwProg { void (*cb)(float, void*); void* user; } hp{progress, progressUser};
        if (avifhw::hwEncodeAv1ToObu(encFrames, w, h, quality, hwFrames, &herr,
                                     gopFrames,
                                     [](float p, void* u) {
                                         auto* h = (HwProg*)u;
                                         if (h->cb) h->cb(0.02f + p * 0.86f, h->user);
                                     },
                                     &hp)) {
            // MF编码器逐帧一一对应(喂N帧出N个TU) — 时序按输入帧号
            tus.reserve(hwFrames.size());
            for (size_t i = 0; i < hwFrames.size(); i++) {
                Av1TempUnit tu;
                tu.data = hwFrames[i].data.data();
                tu.size = hwFrames[i].data.size();
                // 关键帧判定以OBU内容为准(obu::isKeyframeTU, 编码器无关)。
                // NVIDIA AV1 MFT不设置MFSampleExtension_CleanPoint(恒返回
                // MF_E_ATTRIBUTENOTFOUND)→hwFrames[i].isKey恒false→libwebm收不到
                // 任何关键帧标志→不建cue点(空Cues)+cluster只按时间阈值划分→
                // mpv/fcc无法seek。OBU内容判定与SW路径一致,
                // 且CleanPoint若可用(其他MFT)仍作补充(OR)。
                tu.isKey = hwFrames[i].isKey || obu::isKeyframeTU(tu.data, tu.size);
                tu.durationSec = encDurs.size() > i ? encDurs[i] : 0.1;
                tus.push_back(tu);
            }
            { size_t kcnt = 0; for (auto& t : tus) if (t.isKey) kcnt++;
              dbgPrint("[webm] 硬编关键帧(OBU判定): %zu/%zu\n", kcnt, tus.size()); }
            fullRange = false; // NV12 BT.601 limited (rgbaToNv12)
            s_lastEncoder = "hw-mf-av1";
            report(0.95f); // mux前
            bool muxOk = muxInternal(tus, w, h, fullRange, audio, 0.0, out, err);
            if (muxOk) {
                dbgPrint("[webm] 硬编完成: %dx%d %zu帧 %zu字节 (MF AV1%s%s)\n",
                         w, h, hwFrames.size(), out.size(),
                         audio ? " + Opus音轨" : "",
                         looping ? " 编码器级循环" : "");
                return true;
            }
            dbgPrint("[webm] 硬编mux失败回退软编: %s\n", err ? err->c_str() : "?");
            tus.clear();
            out.clear();
        } else {
            dbgPrint("[webm] 硬编失败回退软编: %s\n", herr.c_str());
        }
    }
#endif

    // 软编路径: libaom (I420 BT.709 full-range)
    std::vector<std::vector<uint8_t>> obuStorage;
    {
        std::string serr;
        // 软编进度映射到[0.02,0.88](编码主体); 硬编失败回退时进度会回跳(可接受,
        // 硬编失败通常发生在首帧前)
        auto swProg = std::make_pair(progress, progressUser);
        if (!swEncodeAv1(encFrames, w, h, quality, obuStorage, serr, gopFrames,
                         [](float p, void* u) {
                             auto* pp = (std::pair<void(*)(float, void*), void*>*)u;
                             if (pp->first) pp->first(0.02f + p * 0.86f, pp->second);
                         },
                         (void*)&swProg)) {
            if (err) *err = "软编失败: " + serr;
            return false;
        }
    }
    s_lastEncoder = "aom-sw";
    tus.clear();
    tus.reserve(obuStorage.size());
    for (size_t i = 0; i < obuStorage.size(); i++) {
        Av1TempUnit tu;
        tu.data = obuStorage[i].data();
        tu.size = obuStorage[i].size();
        tu.isKey = obu::isKeyframeTU(tu.data, tu.size);
        tu.durationSec = encDurs.size() > i ? encDurs[i] : 0.1;
        tus.push_back(tu);
    }
    report(0.95f); // mux前
    bool muxOk = muxInternal(tus, w, h, true /*full*/, audio, 0.0, out, err);
    if (!muxOk) {
        return false;
    }
    dbgPrint("[webm] 软编完成: %dx%d %zu帧 %zu字节 (libaom%s%s)\n",
             w, h, obuStorage.size(), out.size(),
             audio ? " + Opus音轨" : "",
             looping ? " 编码器级循环" : "");
    return true;
}

bool encodeStaticToWebM(const uint8_t* rgba, int w, int h, int quality,
                        std::vector<uint8_t>& out, std::string* err) {
    std::vector<const uint8_t*> frames{rgba};
    std::vector<double> durs{0.04}; // 单帧时长(默认25fps语义)
    return encodeAnimFramesToWebM(frames, durs, w, h, quality, out, err);
}

// ============================================================================
// 解码: WebM(AV1) → RGBA 帧序列
// mkvparser demux → libaom 软解(I420) → RGBA(BT.709, 按range标签还原)
// ============================================================================
bool decodeWebMFrames(const uint8_t* data, size_t size,
                      std::vector<WebMFrame>& outFrames,
                      std::string* err) {
    outFrames.clear();
    return decodeWebMFramesProgressive(
        data, size,
        [&](WebMFrame&& f, int) {
            outFrames.push_back(std::move(f));
            return true;
        },
        err);
}

bool decodeWebMFramesProgressive(
    const uint8_t* data, size_t size,
    const std::function<bool(WebMFrame&&, int frameIdx)>& sink,
    std::string* err) {
    if (!data || size < 12) {
        if (err) *err = "空数据";
        return false;
    }
    WebMMemReader reader(data, size);
    long long pos = 0;
    mkvparser::EBMLHeader ebml;
    if (ebml.Parse(&reader, pos) != 0) {
        if (err) *err = "EBML头解析失败";
        return false;
    }
    mkvparser::Segment* segRaw = nullptr;
    if (mkvparser::Segment::CreateInstance(&reader, pos, segRaw) != 0 || !segRaw) {
        if (err) *err = "Segment创建失败";
        return false;
    }
    std::unique_ptr<mkvparser::Segment> seg(segRaw);
    if (seg->Load() < 0) {
        if (err) *err = "Segment加载失败";
        return false;
    }
    const mkvparser::Tracks* tracks = seg->GetTracks();
    if (!tracks) {
        if (err) *err = "无Tracks";
        return false;
    }
    const mkvparser::VideoTrack* vt = nullptr;
    for (unsigned long i = 0; i < tracks->GetTracksCount(); i++) {
        const mkvparser::Track* t = tracks->GetTrackByIndex(i);
        if (t && t->GetType() == mkvparser::Track::kVideo) {
            vt = static_cast<const mkvparser::VideoTrack*>(t);
            break;
        }
    }
    if (!vt) {
        if (err) *err = "无视频轨";
        return false;
    }
    std::string codecId = vt->GetCodecId() ? vt->GetCodecId() : "";
    if (codecId != "V_AV1") {
        if (err) *err = "仅支持 V_AV1 轨道, 实际: " + codecId;
        return false;
    }
    const int W = (int)vt->GetWidth(), H = (int)vt->GetHeight();
    if (W <= 0 || H <= 0) {
        if (err) *err = "视频尺寸无效";
        return false;
    }
    // CodecPrivate = AV1 seq header
    size_t cpSize = 0;
    const unsigned char* cpData = vt->GetCodecPrivate(cpSize);

    aom_codec_ctx_t codec;
    aom_codec_iface_t* iface = aom_codec_av1_dx();
    if (!iface || aom_codec_dec_init(&codec, iface, nullptr, 0) != AOM_CODEC_OK) {
        if (err) *err = "aom_codec_dec_init(AV1) 失败";
        return false;
    }
    struct CtxGuard {
        aom_codec_ctx_t* c;
        ~CtxGuard() { aom_codec_destroy(c); }
    } decGuard{&codec};

    // I420 → RGBA — 按标签选择矩阵(不写死BT.709)。
    // 优先级: AV1码流CICP(im->mc) > 容器Colour(matrix_coefficients) > 601缺省。
    // matrix值: 1=BT.709, 2=unspecified, 5=BT.470bg(601), 6=SMPTE170M(601)
    const mkvparser::Colour* trackColour = vt->GetColour();
    auto pickMatrix = [trackColour](int cicpMc, double& Kr, double& Kg, double& Kb) {
        long long mc = cicpMc; // aom解码镜像码流CICP; 0=INVALID(无码流标签)
        if (mc <= 0 && trackColour &&
            trackColour->matrix_coefficients != mkvparser::Colour::kValueNotPresent)
            mc = trackColour->matrix_coefficients;
        bool bt709 = (mc == 1); // 5/6=601, 2/0/其他=601缺省(SD惯例)
        Kr = bt709 ? 0.2126 : 0.299;
        Kg = bt709 ? 0.7152 : 0.587;
        Kb = bt709 ? 0.0722 : 0.114;
    };
    auto yuvToRgba = [&](const aom_image_t* im, std::vector<uint8_t>& rgba) {
        rgba.assign((size_t)W * H * 4, 255);
        bool full = (im->range == AOM_CR_FULL_RANGE);
        double Kr, Kg, Kb;
        pickMatrix(im->mc, Kr, Kg, Kb);
        for (int cy = 0; cy < (H + 1) / 2; cy++) {
            const uint8_t* up = im->planes[1] + (size_t)cy * im->stride[1];
            const uint8_t* vp = im->planes[2] + (size_t)cy * im->stride[2];
            for (int cx = 0; cx < (W + 1) / 2; cx++) {
                double U, V;
                if (full) {
                    U = up[cx] / 255.0 - 0.5;
                    V = vp[cx] / 255.0 - 0.5;
                } else {
                    U = (up[cx] - 128.0) / 224.0;
                    V = (vp[cx] - 128.0) / 224.0;
                }
                for (int dy = 0; dy < 2; dy++) {
                    for (int dx = 0; dx < 2; dx++) {
                        int px = cx * 2 + dx, py = cy * 2 + dy;
                        if (px >= W || py >= H) continue;
                        uint8_t yv = im->planes[0][(size_t)py * im->stride[0] + px];
                        double Yc = full ? (yv / 255.0) : ((yv - 16.0) / 219.0);
                        // Kr/Kg/Kb按标签选择(709或601), 色度增量=2(1-K)C
                        double R = Yc + 2 * (1 - Kr) * V;
                        double G = Yc - 2 * (1 - Kb) * Kb / Kg * U - 2 * (1 - Kr) * Kr / Kg * V;
                        double B = Yc + 2 * (1 - Kb) * U;
                        size_t off = ((size_t)py * W + px) * 4;
                        rgba[off + 0] = (uint8_t)std::clamp((int)(R * 255 + 0.5), 0, 255);
                        rgba[off + 1] = (uint8_t)std::clamp((int)(G * 255 + 0.5), 0, 255);
                        rgba[off + 2] = (uint8_t)std::clamp((int)(B * 255 + 0.5), 0, 255);
                        rgba[off + 3] = 255;
                    }
                }
            }
        }
    };

    // 先喂 CodecPrivate(seq header) 保证解码器配置(部分实现需要)
    if (cpData && cpSize > 0)
        aom_codec_decode(&codec, cpData, (unsigned int)cpSize, nullptr);

    const mkvparser::Cluster* cluster = seg->GetFirst();
    std::vector<uint8_t> buf;
    int frameIdx = 0;
    bool sinkStop = false;   // sink 返回 false: 中止剩余解码(非失败)
    while (cluster && !cluster->EOS()) {
        const mkvparser::BlockEntry* be = nullptr;
        if (cluster->GetFirst(be) != 0) { cluster = seg->GetNext(cluster); continue; }
        while (be && !be->EOS()) {
            const mkvparser::Block* block = be->GetBlock();
            if (block && block->GetTrackNumber() == vt->GetNumber()) {
                // 帧时长: BlockGroup Duration原始值 × TimecodeScale = ns
                // (mkvmuxer写duration_ns/scale; 默认scale=1ms → d单位ms)
                double durSec = 0.1;
                if (be->GetKind() == mkvparser::BlockEntry::kBlockGroup) {
                    const mkvparser::BlockGroup* bg =
                        static_cast<const mkvparser::BlockGroup*>(be);
                    long long d = bg->GetDurationTimeCode(); // timecode单位(float截断)
                    if (d > 0) durSec = d * 1e-3; // 默认 TimecodeScale=1ms
                }
                int fc = block->GetFrameCount();
                for (int i = 0; i < fc; i++) {
                    const mkvparser::Block::Frame& fr = block->GetFrame(i);
                    buf.resize((size_t)fr.len);
                    if (fr.Read(&reader, buf.data()) != 0) continue;
                    if (aom_codec_decode(&codec, buf.data(), (unsigned int)buf.size(), nullptr) != AOM_CODEC_OK)
                        continue;
                    aom_codec_iter_t iter = nullptr;
                    const aom_image_t* im = aom_codec_get_frame(&codec, &iter);
                    while (im) {
                        WebMFrame wf;
                        wf.durationSec = durSec > 0.001 ? durSec : 0.1;
                        wf.w = W;
                        wf.h = H;
                        yuvToRgba(im, wf.rgba);
                        if (sink && !sink(std::move(wf), frameIdx)) {
                            sinkStop = true;
                            break;
                        }
                        frameIdx++;
                        im = aom_codec_get_frame(&codec, &iter);
                    }
                    if (sinkStop) break;
                }
            }
            if (sinkStop) break;
            if (cluster->GetNext(be, be) != 0) break;
        }
        if (sinkStop) break;
        cluster = seg->GetNext(cluster);
    }
    if (frameIdx == 0 && !sinkStop) {
        if (err) *err = "无解码帧";
        return false;
    }
    return true;
}

} // namespace webmc
