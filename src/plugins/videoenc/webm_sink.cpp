// ============================================================================
// webm_sink.cpp — WebM 流式封装实现 (libwebm mkvmuxer + libopus)
// 语义详见 webm_sink.h。AV1 OBU 判定逻辑与 fcc_webm_plugin(webm_codec.cpp)
// 同源: sequence header → CodecPrivate; FRAME OBU uncompressed_header 判关键帧。
// ============================================================================
#include "crt_safe.h"
#include "webm_sink.h"

#include "../fcc_videoenc_api.h"

#include <algorithm>
#include <cstring>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <mfapi.h>  // MFSampleExtension_CleanPoint(#2978)
#include <mfidl.h>  // IMFSample / IMFMediaBuffer
#include <wrl/client.h>

#include "mkvmuxer/mkvmuxer.h"
#ifdef FCC_HAS_OPUS
#include "opus.h"  // 3rd/opus/include (CMake: opus 目标 PUBLIC include)
#endif

#include "../../log.h"

namespace videoenc {

// FILE* 写入适配器(_wfopen — UTF-8 路径不能走 ANSI fopen)。可 seek:
// Segment::Finalize 需回填 Segment size / Cues。头文件在 videoenc 作用域
// 前置声明本类型, 定义不得置于匿名命名空间(否则与前置声明冲突)。
struct FileMkvWriterImpl : public mkvmuxer::IMkvWriter {
    FILE* fp = nullptr;
    int32_t Write(const void* buf, uint32_t len) override {
        if (!fp || !buf) return -1;
        return fwrite(buf, 1, len, fp) == len ? 0 : -1;
    }
    int64_t Position() const override {
        return fp ? (int64_t)_ftelli64(fp) : -1;
    }
    int32_t Position(int64_t position) override {
        return fp && _fseeki64(fp, (__int64)position, SEEK_SET) == 0 ? 0 : -1;
    }
    bool Seekable() const override { return fp != nullptr; }
    void ElementStartNotify(uint64_t, int64_t) override {}
};

namespace {

// ── AV1 OBU 遍历(header: forbidden|type4|hasExt|hasSize|reserved) ──
uint64_t rdLeb128(const uint8_t* p, size_t size, size_t& used) {
    uint64_t v = 0;
    used = 0;
    for (int i = 0; i < 8 && used < size; i++) {
        uint8_t b = p[used];
        v |= (uint64_t)(b & 0x7F) << (i * 7);
        used++;
        if (!(b & 0x80)) break;
    }
    return v;
}

template <typename F>
void forEachObu(const uint8_t* data, size_t size, F&& fn) {
    size_t pos = 0;
    while (pos < size) {
        uint8_t h = data[pos];
        int type = (h >> 3) & 0xF;
        bool hasExt = (h & 0x4) != 0;
        bool hasSize = (h & 0x2) != 0;
        size_t hdrLen = 1 + (hasExt ? 1 : 0);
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

// type 1 = SEQUENCE_HEADER(完整 OBU 字节含 header — CodecPrivate)
bool extractSeqHeader(const uint8_t* data, size_t size, std::vector<uint8_t>& out) {
    bool found = false;
    forEachObu(data, size, [&](int type, size_t off, size_t /*payload*/, size_t total) {
        if (type == 1) {
            out.assign(data + off, data + off + total);
            found = true;
            return false;
        }
        return true;
    });
    return found;
}

// type 6 = FRAME: 净荷首字节 show_existing_frame(1)|frame_type(2) → 00=KEY / 11=SWITCH
bool isKeyframeTU(const uint8_t* data, size_t size) {
    bool key = false, sawFrame = false;
    forEachObu(data, size, [&](int type, size_t /*off*/, size_t payloadOff, size_t /*total*/) {
        if (type == 6 && payloadOff < size) {
            uint8_t b = data[payloadOff];
            if (!(b & 0x80)) {
                uint8_t ft = (b >> 5) & 0x3;
                key = (ft == 0 || ft == 3);
            }
            sawFrame = true;
            return false;
        }
        return true;
    });
    return sawFrame && key;
}

std::wstring utf8ToW(const char* s) {
    if (!s) return {};
    int wl = MultiByteToWideChar(CP_UTF8, 0, s, -1, nullptr, 0);
    if (wl <= 1) return {};
    std::wstring w(wl - 1, 0);
    MultiByteToWideChar(CP_UTF8, 0, s, -1, w.data(), wl);
    return w;
}

// RFC 7845 OpusHead(19B): magic + version1 + channels + preSkip2LE +
// inputRate4LE + gain2LE + mappingFamily0(立体声)
std::vector<uint8_t> buildOpusHead(uint16_t preSkip, uint8_t channels) {
    std::vector<uint8_t> head(19, 0);
    memcpy(head.data(), "OpusHead", 8);
    head[8] = 1;
    head[9] = channels;
    head[10] = (uint8_t)(preSkip & 0xFF);
    head[11] = (uint8_t)(preSkip >> 8);
    const uint32_t rate = 48000;
    head[12] = (uint8_t)(rate & 0xFF);
    head[13] = (uint8_t)((rate >> 8) & 0xFF);
    head[14] = (uint8_t)((rate >> 16) & 0xFF);
    head[15] = (uint8_t)((rate >> 24) & 0xFF);
    head[18] = 0;
    return head;
}

constexpr int kOpusFrameSize = 960;          // 20ms @ 48kHz
constexpr uint64_t kOpusPktNs = 20000000ULL;  // 20ms
constexpr uint64_t kSeekPreRollNs = 80000000ULL;  // Opus 映射: 80ms

}  // namespace

bool WebmSink::init(const char* pathUtf8, int vCodec, int w, int h, int fps,
                    int videoBitrateKbps, int audioRate, int audioCh,
                    int audioBitrateKbps, std::string* err) {
    auto fail = [&](const char* what) {
        err_ = what;
        if (err) *err = err_;
        dbgPrint("[videoenc][webm] %s\n", what);
        close();
        return false;
    };
    if (vCodec != FCC_VCODEC_AV1) return fail("webm sink 仅支持 AV1 视频轨");
    if (!pathUtf8 || !pathUtf8[0]) return fail("空输出路径");
    if (w <= 0 || h <= 0 || fps <= 0) return fail("webm sink 参数无效");

    writer_ = new FileMkvWriterImpl();
    writer_->fp = fcc::wfopen(utf8ToW(pathUtf8).c_str(), L"wb+");
    if (!writer_->fp) return fail("打开 .webm 输出文件失败");
    setvbuf(writer_->fp, nullptr, _IOFBF, 256 * 1024);

    seg_ = new mkvmuxer::Segment();
    if (!seg_->Init(writer_)) return fail("mkvmuxer Segment::Init 失败");
    seg_->set_mode(mkvmuxer::Segment::kFile);
    seg_->OutputCues(true);
    seg_->AccurateClusterDuration(true);

    // ── V_AV1 视频轨(CodecPrivate 待首个编码 TU 到达后设置) ──
    vTrack_ = seg_->AddVideoTrack(w, h, 0);
    if (!vTrack_) return fail("AddVideoTrack 失败");
    mkvmuxer::VideoTrack* vt =
        static_cast<mkvmuxer::VideoTrack*>(seg_->GetTrackByNumber(vTrack_));
    if (!vt) return fail("GetTrackByNumber(video) 失败");
    vt->set_codec_id(mkvmuxer::Tracks::kAv1CodecId);
    // Colour 与编码器输入声明一致(BT.709 limited, NV12; recorder_session
    // bgraToNv12 / GPU 合成同源系数) — 标签错配则按标签解码的播放器偏色。
    {
        mkvmuxer::Colour colour;
        colour.set_matrix_coefficients(mkvmuxer::Colour::kBt709);
        colour.set_primaries(mkvmuxer::Colour::kIturBt709P);
        colour.set_transfer_characteristics(mkvmuxer::Colour::kIturBt709Tc);
        colour.set_range(mkvmuxer::Colour::kBroadcastRange);
        colour.set_chroma_siting_horz(mkvmuxer::Colour::kHalfCsh);
        colour.set_chroma_siting_vert(mkvmuxer::Colour::kHalfCsv);
        vt->SetColour(colour);
    }
    if (!seg_->CuesTrack(vTrack_)) return fail("CuesTrack 失败");

    w_ = w;
    h_ = h;
    fps_ = fps;

    // ── A_OPUS 音轨 ──
    if (audioRate > 0 && audioCh > 0) {
        if (audioRate != 48000 || audioCh != 2)
            return fail("WebM Opus 音轨须 48kHz 立体声");
#ifdef FCC_HAS_OPUS
        int oe = OPUS_OK;
        opus_ = opus_encoder_create(48000, 2, OPUS_APPLICATION_AUDIO, &oe);
        if (!opus_ || oe != OPUS_OK) return fail("opus_encoder_create 失败");
        if (audioBitrateKbps > 0)
            opus_encoder_ctl(opus_, OPUS_SET_BITRATE(audioBitrateKbps * 1000));
        opus_encoder_ctl(opus_, OPUS_SET_COMPLEXITY(8));  // 实时录制兼顾 CPU
        opus_encoder_ctl(opus_, OPUS_SET_SIGNAL(OPUS_SIGNAL_MUSIC));
        opus_encoder_ctl(opus_, OPUS_SET_VBR(1));
        opus_int32 skip = 0;
        opus_encoder_ctl(opus_, OPUS_GET_LOOKAHEAD(&skip));
        const uint16_t preSkip = (uint16_t)std::max<int32_t>(0, skip);
        std::vector<uint8_t> head = buildOpusHead(preSkip, 2);

        aTrack_ = seg_->AddAudioTrack(48000, 2, 0);
        if (!aTrack_) return fail("AddAudioTrack 失败");
        mkvmuxer::AudioTrack* at =
            static_cast<mkvmuxer::AudioTrack*>(seg_->GetTrackByNumber(aTrack_));
        if (!at) return fail("GetTrackByNumber(audio) 失败");
        at->set_codec_id(mkvmuxer::Tracks::kOpusCodecId);
        if (!at->SetCodecPrivate(head.data(), (uint64_t)head.size()))
            return fail("SetCodecPrivate(OpusHead) 失败");
        at->set_bit_depth(0);  // Opus 无固定位深
        // Matroska Opus 映射: CodecDelay=PreSkip, SeekPreRoll=80ms
        at->set_codec_delay((uint64_t)preSkip * 1000000000ULL / 48000ULL);
        at->set_seek_pre_roll(kSeekPreRollNs);
        audioRate_ = 48000;
        audioCh_ = 2;
#else
        return fail("libopus 未编译(运行 build.bat 克隆 3rd/opus) — WebM 音轨不可用");
#endif
    }

    (void)videoBitrateKbps;  // 码率属编码器侧(CBR/VBR), 容器无需
    dbgPrint("[videoenc][webm] muxer 就绪 %dx%d@%d audio=%d\n", w, h, fps,
             aTrack_ ? 1 : 0);
    return true;
}

bool WebmSink::setupVideoLocked(const uint8_t* tu, size_t size) {
    std::vector<uint8_t> seq;
    if (!extractSeqHeader(tu, size, seq)) {
        err_ = "首个 AV1 编码样本无 sequence header(CodecPrivate 必需)";
        return false;
    }
    mkvmuxer::VideoTrack* vt = vTrack_
        ? static_cast<mkvmuxer::VideoTrack*>(seg_->GetTrackByNumber(vTrack_))
        : nullptr;
    if (!vt || !vt->SetCodecPrivate(seq.data(), (uint64_t)seq.size())) {
        err_ = "SetCodecPrivate(AV1 seq header) 失败";
        return false;
    }
    tracksReady_ = true;
    dbgPrint("[videoenc][webm] CodecPrivate seq header %zuB\n", seq.size());
    return true;
}

uint64_t WebmSink::clampTsLocked(uint64_t tsNs, uint64_t trackNum) {
    // mkvmuxer TestFrame: 帧时间戳 < 当前 cluster 时间码 → 写入失败。
    // 视频(MF 样本时间)与音频(采样数累计)各自单调, 两者相对漂移可能倒序 →
    // 全局与单轨双双钳制。
    uint64_t out = tsNs;
    if (out < lastGlobalNs_) {
        out = lastGlobalNs_;
        clampCount_++;
    }
    uint64_t lastTrack = trackNum == vTrack_ ? lastVideoNs_ : lastAudioNs_;
    if (out <= lastTrack) out = lastTrack + 1;
    if (trackNum == vTrack_) lastVideoNs_ = out;
    else lastAudioNs_ = out;
    if (out > lastGlobalNs_) lastGlobalNs_ = out;
    return out;
}

bool WebmSink::writeFrameLocked(const uint8_t* data, size_t size,
                                uint64_t trackNum, uint64_t tsNs, bool isKey,
                                uint64_t durNs) {
    mkvmuxer::Frame frame;
    if (!frame.Init(data, (uint64_t)size)) {
        err_ = "mkvmuxer Frame::Init 失败";
        return false;
    }
    frame.set_track_number(trackNum);
    frame.set_timestamp(clampTsLocked(tsNs, trackNum));
    frame.set_is_key(isKey);
    if (durNs) frame.set_duration(durNs);
    if (!seg_->AddGenericFrame(&frame)) {
        err_ = "mkvmuxer AddGenericFrame 失败";
        return false;
    }
    return true;
}

void WebmSink::flushPendingAudioLocked() {
    for (const auto& p : pending_) {
        if (p.data.empty()) continue;
        if (!writeFrameLocked(p.data.data(), p.data.size(), aTrack_, p.tsNs,
                              true /*Opus 包独立可解码*/, 0))
            break;
    }
    pending_.clear();
}

bool WebmSink::writeVideoSample(IMFSample* s) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (!seg_ || !s) return false;
    Microsoft::WRL::ComPtr<IMFMediaBuffer> buf;
    if (FAILED(s->GetBufferByIndex(0, &buf)) || !buf) {
        err_ = "编码样本无缓冲";
        return false;
    }
    uint8_t* p = nullptr;
    DWORD maxLen = 0, curLen = 0;
    if (FAILED(buf->Lock(&p, &maxLen, &curLen)) || !p || curLen == 0) {
        err_ = "锁定编码样本失败";
        return false;
    }
    int64_t ts100 = -1, dur100 = -1;
    s->GetSampleTime(&ts100);
    s->GetSampleDuration(&dur100);
    uint64_t tsNs = ts100 > 0 ? (uint64_t)ts100 * 100ULL : 0;
    uint64_t durNs = dur100 > 0 ? (uint64_t)dur100 * 100ULL
                                : (uint64_t)(1e9 / fps_);
    if (durNs == 0 || durNs > 10000000ULL) durNs = (uint64_t)(1e9 / fps_);

    UINT32 clean = 0;
    bool key = isKeyframeTU(p, curLen);
    if (SUCCEEDED(s->GetUINT32(MFSampleExtension_CleanPoint, &clean)) && clean)
        key = true;

    if (!tracksReady_ && !setupVideoLocked(p, curLen)) {
        buf->Unlock();
        return false;
    }
    bool ok = writeFrameLocked(p, curLen, vTrack_, tsNs, key, durNs);
    buf->Unlock();
    if (!ok) return false;

    videoFrames_++;
    flushPendingAudioLocked();  // 首视频帧后把此前缓冲的音频按序补写
    if (videoFrames_ % 30 == 0 && writer_ && writer_->fp) fflush(writer_->fp);
    return true;
}

bool WebmSink::writeAudioPcm(const float* interleaved, size_t nFrames,
                             int64_t ts100ns) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (!seg_) return false;
    if (!aTrack_) return true;  // 会话未启用音频
#ifdef FCC_HAS_OPUS
    if (!opus_) return false;
    if (!interleaved || nFrames == 0) return true;
    const size_t need = (size_t)kOpusFrameSize * audioCh_;
    if (pcmAcc_.empty())
        accStartNs_ = (uint64_t)std::max<int64_t>(0, ts100ns) * 100ULL;
    pcmAcc_.insert(pcmAcc_.end(), interleaved, interleaved + nFrames * audioCh_);
    std::vector<unsigned char> out(4000);
    while (pcmAcc_.size() >= need) {
        opus_int32 len = opus_encode_float(opus_, pcmAcc_.data(), kOpusFrameSize,
                                           out.data(), (opus_int32)out.size());
        pcmAcc_.erase(pcmAcc_.begin(), pcmAcc_.begin() + need);
        if (len < 0) {
            err_ = "opus_encode_float 失败";
            return false;
        }
        AudioPkt pkt;
        pkt.data.assign(out.begin(), out.begin() + len);
        pkt.tsNs = accStartNs_;
        accStartNs_ += kOpusPktNs;
        audioFramesWritten_ += kOpusFrameSize;
        if (tracksReady_) {
            if (!writeFrameLocked(pkt.data.data(), pkt.data.size(), aTrack_,
                                  pkt.tsNs, true, 0))
                return false;
        } else {
            pending_.push_back(std::move(pkt));  // 等视频 CodecPrivate
        }
    }
    return true;
#else
    (void)interleaved; (void)nFrames; (void)ts100ns;
    err_ = "libopus 未编译";
    return false;
#endif
}

bool WebmSink::finalize(std::string* err) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (finalized_) return true;
    finalized_ = true;
    if (!seg_) return false;
    bool ok = true;
    if (videoFrames_ == 0) {
        err_ = "webm: 无视频帧";
        ok = false;
    } else {
        flushPendingAudioLocked();
        if (!seg_->Finalize()) {
            err_ = "mkvmuxer Finalize 失败";
            ok = false;
        }
    }
    if (writer_ && writer_->fp) {
        fflush(writer_->fp);
        fclose(writer_->fp);
        writer_->fp = nullptr;
    }
    dbgPrint("[videoenc][webm] finalize ok=%d video=%llu clamp=%llu err=%s\n",
             ok ? 1 : 0, (unsigned long long)videoFrames_,
             (unsigned long long)clampCount_, err_.c_str());
    if (!ok && err) *err = err_;
    return ok;
}

void WebmSink::close() {
    if (seg_) { delete seg_; seg_ = nullptr; }
    if (writer_) {
        if (writer_->fp) fclose(writer_->fp);
        delete writer_;
        writer_ = nullptr;
    }
#ifdef FCC_HAS_OPUS
    if (opus_) { opus_encoder_destroy(opus_); opus_ = nullptr; }
#endif
}

}  // namespace videoenc
