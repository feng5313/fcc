// ============================================================================
// offline_encode.cpp — 离线帧序列编码实现 (#3001)
//
// 管线: RGBA 帧 →(信箱缩放)→ NV12(BT.709 limited, 与编码器输入类型声明一致)
//       → MF 编码 MFT(H.264/HEVC 硬件优先, H.264 无硬编回退系统软编; AV1 硬件)
//       → 封装器(MP4: IMFSinkWriter + AAC; WebM: libwebm + Opus)。
// 音轨: 宿主混音所得 float 立体声 PCM, 分块写入(与录制同为 sink 音频流)。
// 时间轴: ts_i = Σ前帧时长, dur_i = 本帧时长(逐帧可变; MFT 输出样本改写
//         SampleTime/SampleDuration, FIFO 兜底)。
// ============================================================================
#include "offline_encode.h"
#include "mf_video_encoder.h"
#include "mp4_sink.h"
#include "recorder_sink.h"
#include "recorder_session.h"  // mfAddRef/mfRelease/bitrateFromQuality/ScaleTables
#include "webm_sink.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <mfapi.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <deque>
#include <memory>
#include <thread>
#include <vector>

#include "../../log.h"

namespace videoenc {
namespace {

constexpr int64_t kSec100ns = 10000000;  // 1 秒的 100ns 单位数

// ── RGBA → NV12(BT.709 limited 16-235) ──
// 系数: Y=(47R+157G+16B)/256+16, U=(-26R-87G+113B)/256+128,
//       V=(113R-103G-10B)/256+128 (Kr=.2126/Kg=.7152/Kb=.0722, 色度幅度±112)。
// 与 MfVideoEncoder::init 输入类型声明(MF_MT_YUV_MATRIX=BT709,
// MFNominalRange_16_235)严格一致 → 容器按同口径解读, 颜色可复现。
// alpha 丢弃(H.264 无 alpha; 透明像素 RGB=0 → 黑底, 同 WebM/AV1 导出口径)。
void rgbaToNv12(const uint8_t* rgba, int w, int h, uint8_t* nv12) {
    uint8_t* yPlane = nv12;
    uint8_t* uvPlane = nv12 + (size_t)w * h;
    for (int y = 0; y < h; y++) {
        const uint8_t* row = rgba + (size_t)y * w * 4;
        uint8_t* yRow = yPlane + (size_t)y * w;
        for (int x = 0; x < w; x++) {
            int r = row[x * 4 + 0], g = row[x * 4 + 1], b = row[x * 4 + 2];
            yRow[x] = (uint8_t)(((47 * r + 157 * g + 16 * b + 128) >> 8) + 16);
        }
    }
    for (int uy = 0; uy < h / 2; uy++) {
        const uint8_t* r0 = rgba + (size_t)(uy * 2) * w * 4;
        const uint8_t* r1 = r0 + (size_t)w * 4;
        uint8_t* uvRow = uvPlane + (size_t)uy * w;
        for (int ux = 0; ux < w / 2; ux++) {
            int x = ux * 2;
            int rs = r0[x * 4] + r0[x * 4 + 4] + r1[x * 4] + r1[x * 4 + 4];
            int gs = r0[x * 4 + 1] + r0[x * 4 + 5] + r1[x * 4 + 1] +
                     r1[x * 4 + 5];
            int bs = r0[x * 4 + 2] + r0[x * 4 + 6] + r1[x * 4 + 2] +
                     r1[x * 4 + 6];
            int u = ((-26 * rs - 87 * gs + 113 * bs + 512) >> 10) + 128;
            int v = ((113 * rs - 103 * gs - 10 * bs + 512) >> 10) + 128;
            uvRow[ux * 2] = (uint8_t)std::clamp(u, 0, 255);
            uvRow[ux * 2 + 1] = (uint8_t)std::clamp(v, 0, 255);
        }
    }
}

// ── RGBA 信箱式缩放(双线性; 活动区写入, 区域外保持画布黑) ──
void scaleRgbaBilinear(const uint8_t* src, int sw, int sh, uint8_t* dstCanvas,
                       int canvasW, int dx0, int dy0, int fw, int fh,
                       const ScaleTables& tx) {
    for (int dy = 0; dy < fh; dy++) {
        int64_t sy = (((int64_t)dy * sh) << 8) / fh;
        int yi = (int)(sy >> 8);
        int fy = 0;
        if (yi >= sh - 1) {
            yi = sh - 1;
            fy = 0;
        } else {
            fy = (int)(sy & 0xFF);
        }
        const uint8_t* r0 = src + (size_t)yi * sw * 4;
        const uint8_t* r1 = r0 + (size_t)sw * 4;  // fy>0 ⇒ yi<sh-1 不越界
        uint8_t* out = dstCanvas + ((size_t)(dy0 + dy) * canvasW + dx0) * 4;
        for (int dx = 0; dx < fw; dx++) {
            int xi = tx.x0[dx], wx = tx.fx[dx];
            const uint8_t* p00 = r0 + (size_t)xi * 4;
            const uint8_t* p10 = p00 + 4;
            const uint8_t* p01 = r1 + (size_t)xi * 4;
            const uint8_t* p11 = p01 + 4;
            uint8_t* o = out + (size_t)dx * 4;
            for (int c = 0; c < 3; c++) {
                int top = p00[c] + (((p10[c] - p00[c]) * wx) >> 8);
                int bot = p01[c] + (((p11[c] - p01[c]) * wx) >> 8);
                o[c] = (uint8_t)(top + (((bot - top) * fy) >> 8));
            }
            o[3] = 255;
        }
    }
}

// ============================================================================
// OfflineRunner — 一次性帧序列编码(专用 MTA 线程内执行)
// ============================================================================
struct OfflineRunner {
    const FccVideoEncOfflineCfg* cfg;
    const uint8_t* const* frames;
    const double* durs;
    uint32_t n;
    void (*progress)(float, void*);
    void* progressUser;

    int codec = 0, srcW = 0, srcH = 0, outW = 0, outH = 0, fps = 30;
    int bitrate = 0, gopFrames = 0, quality = 88;
    int audioRate = 0, audioCh = 2, audioKbps = 192;
    bool scaleNeeded_ = false;
    int fitW = 0, fitH = 0, dx0_ = 0, dy0_ = 0;
    ScaleTables tx_;
    std::vector<uint8_t> canvas_;  // RGBA 信箱画布(黑底, 缩放期复用)
    std::vector<uint8_t> nv12_;
    std::deque<int64_t> pendingTs_, pendingDur_;
    int64_t lastOutTs_ = -1;
    MfVideoEncoder enc_;
    std::unique_ptr<RecorderSink> sink_;
    std::string err_;
    bool failed_ = false;
    uint32_t encodedN = 0;

    void report(float f) { if (progress) progress(f, progressUser); }

    void run();
    bool onSample(IMFSample* s);
    bool encodeOne(uint32_t i, int64_t ts, int64_t dur);
    void writeAudio();
};

bool OfflineRunner::onSample(IMFSample* s) {
    int64_t ts = -1, dur = 0;
    s->GetSampleTime(&ts);
    if (!pendingTs_.empty()) {
        if (ts < 0) ts = pendingTs_.front();  // MFT 未传播时间戳 → FIFO 兜底
        pendingTs_.pop_front();
        dur = pendingDur_.front();
        pendingDur_.pop_front();
    } else if (ts < 0) {
        ts = (lastOutTs_ < 0) ? 0 : lastOutTs_ + kSec100ns / fps;
        dur = kSec100ns / fps;
    } else {
        dur = (lastOutTs_ < 0) ? kSec100ns / fps : (ts - lastOutTs_);
    }
    if (dur <= 0 || dur > kSec100ns) dur = kSec100ns / fps;
    s->SetSampleTime(ts);
    s->SetSampleDuration(dur);
    lastOutTs_ = ts;
    encodedN++;
    if (!sink_ || !sink_->writeVideoSample(s)) {
        err_ = "write video: " + (sink_ ? sink_->error() : std::string("no sink"));
        failed_ = true;
        return false;
    }
    return true;
}

bool OfflineRunner::encodeOne(uint32_t i, int64_t ts, int64_t dur) {
    const uint8_t* src = frames[i];
    if (scaleNeeded_) {
        scaleRgbaBilinear(src, srcW, srcH, canvas_.data(), outW, dx0_, dy0_,
                          fitW, fitH, tx_);
        src = canvas_.data();
    }
    rgbaToNv12(src, outW, outH, nv12_.data());
    auto sampleCb = [this](IMFSample* s) { return onSample(s); };
    // 同步 MFT(软编回退): 投帧前先取空可用输出, 否则 ProcessInput=MF_E_NOTACCEPTING
    if (!enc_.isAsync() && !enc_.drainAvailable(sampleCb)) {
        if (err_.empty()) err_ = enc_.error();
        failed_ = true;
        return false;
    }
    if (!enc_.waitInput(5000, sampleCb)) {
        err_ = enc_.error().empty() ? "等待编码器输入许可超时" : enc_.error();
        failed_ = true;
        return false;
    }
    if (!enc_.submitNV12(nv12_.data(), nv12_.size(), ts)) {
        err_ = enc_.error().empty() ? "提交帧给编码器失败" : enc_.error();
        failed_ = true;
        return false;
    }
    pendingTs_.push_back(ts);
    pendingDur_.push_back(dur);
    if (!enc_.pump(sampleCb)) {
        if (err_.empty()) err_ = enc_.error();
        failed_ = true;
        return false;
    }
    return true;
}

// 音轨: float 立体声交织分块写入(100ms/块); 时间戳按已写帧数推进
void OfflineRunner::writeAudio() {
    // 无音轨流时 writeAudioPcm 返回 false(封装器自行判定), 此处只判数据
    if (!cfg->pcmFloat || cfg->pcmFrames == 0 || !sink_) return;
    size_t chunk = std::max<size_t>(1, (size_t)audioRate / 10);  // 100ms
    size_t off = 0;
    while (off < cfg->pcmFrames) {
        size_t cnt = std::min(chunk, cfg->pcmFrames - off);
        int64_t ts = (int64_t)((double)off * kSec100ns / audioRate);
        if (!sink_->writeAudioPcm(cfg->pcmFloat + off * audioCh, cnt, ts)) {
            dbgPrint("[videoenc][offline] 音频样本写入失败(忽略音轨后续): %s\n",
                     sink_->error().c_str());
            return;
        }
        off += cnt;
    }
    dbgPrint("[videoenc][offline] 音轨写入 %.2fs (%zu帧 @%dHz)\n",
             (double)off / audioRate, off, audioRate);
}

void OfflineRunner::run() {
    HRESULT hrCo = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool coUninit = SUCCEEDED(hrCo);
    if (!mfAddRef()) {
        err_ = "MFStartup失败";
        if (coUninit) CoUninitialize();
        return;
    }
    report(0.02f);
    // 硬件编码器有最小分辨率/对齐下限(实测小画布 SetOutputType=
    // MF_E_UNSUPPORTED_D3D_TYPE 0xC00D6D76) → H.264 失败回退系统软件编码 MFT
    bool okEnc = enc_.init(codec, outW, outH, fps, bitrate, gopFrames, quality,
                           &err_);
    if (!okEnc && codec == FCC_VCODEC_H264) {
        dbgPrint("[videoenc][offline] 硬件编码器不接受 %dx%d(%s) → 软件编码MFT重试\n",
                 outW, outH, err_.c_str());
        enc_.close();
        err_.clear();
        okEnc = enc_.init(codec, outW, outH, fps, bitrate, gopFrames, quality,
                          &err_, true);
    }
    if (!okEnc) {
        if (err_.empty()) err_ = "编码器初始化失败";
        mfRelease();
        if (coUninit) CoUninitialize();
        return;
    }
    sink_ = codec == 2 ? std::unique_ptr<RecorderSink>(new WebmSink())
                       : std::unique_ptr<RecorderSink>(new Mp4Sink());
    if (!sink_->init(cfg->outputPath, codec, outW, outH, fps, bitrate, audioRate,
                     audioCh, audioKbps, &err_)) {
        if (err_.empty()) err_ = "封装器初始化失败";
        enc_.close();
        mfRelease();
        if (coUninit) CoUninitialize();
        return;
    }
    report(0.05f);

    writeAudio();

    int64_t cum100ns = 0;
    for (uint32_t i = 0; i < n && !failed_; i++) {
        double d = durs ? durs[i] : 1.0 / fps;
        if (!(d > 0.0)) d = 1.0 / fps;
        int64_t dur = (int64_t)std::llround(d * kSec100ns);
        if (dur <= 0) dur = kSec100ns / fps;
        if (!encodeOne(i, cum100ns, dur)) break;
        cum100ns += dur;
        report(0.05f + 0.85f * (float)(i + 1) / (float)n);
    }
    if (!failed_) {
        auto sampleCb = [this](IMFSample* s) { return onSample(s); };
        if (!enc_.drain(sampleCb)) {
            if (err_.empty()) err_ = "编码器排空失败: " + enc_.error();
            failed_ = true;
        }
    }
    report(0.95f);

    std::string ferr;
    if (sink_ && !sink_->finalize(&ferr) && err_.empty())
        err_ = "封装收尾失败: " + ferr;
    if (sink_) sink_->close();
    enc_.close();
    mfRelease();
    if (coUninit) CoUninitialize();
    report(0.99f);
    dbgPrint("[videoenc][offline] %s: %u帧→%u样本 %dx%d@%d %dkbps codec=%d err=%s\n",
             failed_ || !err_.empty() ? "失败" : "成功", n, encodedN, outW, outH,
             fps, bitrate, codec, err_.c_str());
}

}  // namespace

bool encodeOfflineFrames(const FccVideoEncOfflineCfg* cfg,
                         const uint8_t* const* frames, uint32_t frameCount,
                         const double* durationsSec,
                         void (*progress)(float, void*), void* progressUser,
                         std::string* err) {
    auto setErr = [&](const std::string& msg) {
        if (err) *err = msg;
        dbgPrint("[videoenc][offline] %s\n", msg.c_str());
        return false;
    };
    if (!cfg || cfg->structSize != sizeof(FccVideoEncOfflineCfg))
        return setErr("配置结构不匹配");
    if (!frames || frameCount == 0) return setErr("没有帧可编码");
    if (cfg->codec < FCC_VCODEC_H264 || cfg->codec > FCC_VCODEC_AV1)
        return setErr("不支持的编码器");
    if (cfg->srcW <= 0 || cfg->srcH <= 0) return setErr("帧尺寸无效");
    if (!cfg->outputPath || !cfg->outputPath[0]) return setErr("输出路径为空");

    OfflineRunner r;
    r.cfg = cfg;
    r.frames = frames;
    r.durs = durationsSec;
    r.n = frameCount;
    r.progress = progress;
    r.progressUser = progressUser;
    r.codec = cfg->codec == FCC_VCODEC_HEVC ? 1 : (cfg->codec == FCC_VCODEC_AV1 ? 2 : 0);
    r.srcW = cfg->srcW;
    r.srcH = cfg->srcH;
    // 输出尺寸: 0 → 源取偶(动画画布常为奇数, NV12/H.264 要求偶数)
    r.outW = cfg->outW > 0 ? cfg->outW : (cfg->srcW & ~1);
    r.outH = cfg->outH > 0 ? cfg->outH : (cfg->srcH & ~1);
    if ((r.outW & 1) || (r.outH & 1) || r.outW < 16 || r.outH < 16 ||
        r.outW > 7680 || r.outH > 4320)
        return setErr("输出尺寸须为偶数 16..7680x4320(当前 " +
                      std::to_string(r.outW) + "x" + std::to_string(r.outH) + ")");

    // 名义帧率: 配置优先, 否则由帧序列时长推导
    double totalSec = 0.0;
    for (uint32_t i = 0; i < frameCount; i++) {
        double d = durationsSec ? durationsSec[i] : 0.0;
        if (d > 0.0) totalSec += d;
    }
    if (cfg->fps > 0) {
        r.fps = std::clamp(cfg->fps, 1, 240);
    } else {
        r.fps = totalSec > 0.0 ? (int)std::llround((double)frameCount / totalSec) : 12;
        r.fps = std::clamp(r.fps, 1, 240);
    }
    r.quality = std::clamp(cfg->quality, 1, 100);
    r.bitrate = cfg->bitrateKbps > 0
                    ? std::clamp(cfg->bitrateKbps, 300, 200000)
                    : bitrateFromQuality(r.quality, r.outW, r.outH, r.fps);
    r.gopFrames = cfg->gopFrames > 0 ? cfg->gopFrames : r.fps * 2;

    // 音轨(可选): WebM(Opus)仅支持 48k 族 — 源≠48k 时先重采样到 48k 再送编,
    // 封装写入真实采样率(旧实现固定报 48k 却送源采样率数据=时长/音调错乱
    // #3296/refine3 项7); MP4(AAC)随宿主混音采样率
    FccVideoEncOfflineCfg cfgLocal{};
    std::vector<float> pcm48k;
    if (cfg->pcmFloat && cfg->pcmFrames > 0 && cfg->sampleRate > 0) {
        if (r.codec == 2 && cfg->sampleRate != 48000) {
            StereoResampler rs;
            rs.process(cfg->pcmFloat, cfg->pcmFrames,
                       (double)cfg->sampleRate / 48000.0, pcm48k);
            cfgLocal = *cfg;
            cfgLocal.pcmFloat = pcm48k.data();
            cfgLocal.pcmFrames = (uint32_t)(pcm48k.size() / 2);
            r.cfg = &cfgLocal;
            r.audioRate = 48000;
        } else {
            r.audioRate = cfg->sampleRate;
        }
        r.audioCh = 2;
        r.audioKbps = cfg->audioBitrateKbps > 0
                          ? std::clamp(cfg->audioBitrateKbps, 32, 320)
                          : 192;
    }

    // 信箱式缩放几何(源≠输出时)
    if (r.srcW != r.outW || r.srcH != r.outH) {
        r.scaleNeeded_ = true;
        double rSrc = (double)r.srcW / r.srcH;
        double rOut = (double)r.outW / r.outH;
        int fw, fh;
        if (rSrc > rOut) {
            fw = r.outW;
            fh = (int)((double)fw / rSrc + 0.5);
        } else {
            fh = r.outH;
            fw = (int)((double)fh * rSrc + 0.5);
        }
        r.fitW = std::clamp(fw & ~1, 2, r.outW);
        r.fitH = std::clamp(fh & ~1, 2, r.outH);
        r.dx0_ = ((r.outW - r.fitW) / 2) & ~1;
        r.dy0_ = ((r.outH - r.fitH) / 2) & ~1;
        r.tx_.build(r.srcW, r.fitW);
        r.canvas_.assign((size_t)r.outW * r.outH * 4, 0);
    }
    r.nv12_.assign((size_t)r.outW * r.outH * 3 / 2, 0);

    dbgPrint("[videoenc][offline] 开始 codec=%d %u帧 %dx%d→%dx%d@%d %dkbps "
             "audio=%.2fs@%dHz\n",
             r.codec, frameCount, r.srcW, r.srcH, r.outW, r.outH, r.fps,
             r.bitrate, (double)cfg->pcmFrames / std::max(1, r.audioRate),
             r.audioRate);

    // MF 管线在专用 MTA 线程(宿主主线程是 STA; 与录制会话一致)
    std::thread th([&r] { r.run(); });
    th.join();

    if (r.failed_ || !r.err_.empty()) return setErr(r.err_);
    if (r.encodedN == 0) return setErr("编码器无输出样本");
    return true;
}

}  // namespace videoenc
