// ============================================================================
// webm_sink.h/.cpp — WebM 流式封装 (libwebm mkvmuxer + libopus)
//
// 视频轨 V_AV1: MF AV1 硬件编码输出的 OBU temporal unit 直接入块;
//   CodecPrivate = AV1 sequence header OBU(Matroska AV1 映射必需) — 首个编码
//   样本到达时才可得, 故 tracks/header 延迟到首帧写入(此前音频包缓冲)。
//   Colour = BT.709 limited(与 mf_video_encoder 输入类型声明同源)。
//   关键帧以 OBU 内容判定(NVIDIA AV1 MFT 不设 MFSampleExtension_CleanPoint),
//   否则 libwebm 收不到关键帧标志 → Cues 为空无法 seek。
// 音频轨 A_OPUS: float32 交错 PCM → libopus(48k stereo, 20ms/包) → OpusHead
//   CodecPrivate + CodecDelay(PreSkip)/SeekPreRoll(80ms)。libopus 缺失时
//   init 失败(不静默丢音轨 — 录制含音频是硬需求)。
// 时间轴: 视频 ts=MF 样本时间(100ns→ns), 音频 ts=已写帧数累计; 全局单调钳制
//   (mkvmuxer TestFrame: 帧时间戳 < cluster 时间码 = 错误)。
// ============================================================================
#pragma once
#include <stdint.h>

#include <mutex>
#include <string>
#include <vector>

#include "recorder_sink.h"

namespace mkvmuxer {
class Segment;
}
struct OpusEncoder;

namespace videoenc {

class WebmSink : public RecorderSink {
public:
    ~WebmSink() override { close(); }

    // pathUtf8: UTF-8 .webm; vCodec 须为 FCC_VCODEC_AV1(本封装只写 AV1 轨)。
    // audioRate 须为 48000(Opus 固定采样率族), <=0 = 无音轨。
    bool init(const char* pathUtf8, int vCodec, int w, int h, int fps,
              int videoBitrateKbps, int audioRate, int audioCh,
              int audioBitrateKbps, std::string* err) override;
    void close() override;

    bool writeVideoSample(IMFSample* s) override;
    bool writeAudioPcm(const float* interleaved, size_t nFrames,
                       int64_t ts100ns) override;
    bool finalize(std::string* err) override;
    const std::string& error() const override { return err_; }

private:
    struct AudioPkt {
        std::vector<uint8_t> data;
        uint64_t tsNs = 0;
    };

    // 首个视频 TU: 提取 sequence header → CodecPrivate, tracks 就绪。
    bool setupVideoLocked(const uint8_t* tu, size_t size);
    // 把缓冲音频按时间序写入(首视频帧之后)。
    void flushPendingAudioLocked();
    // 单帧入块(时间戳钳制 + SimpleBlock/BlockGroup 由 mkvmuxer 决定)。
    bool writeFrameLocked(const uint8_t* data, size_t size, uint64_t trackNum,
                          uint64_t tsNs, bool isKey, uint64_t durNs);
    // 单调时间戳钳制(全局 + 本轨), ns 单位。
    uint64_t clampTsLocked(uint64_t tsNs, uint64_t trackNum);

    struct FileMkvWriterImpl* writer_ = nullptr;  // FILE* 适配器(不透明)
    mkvmuxer::Segment* seg_ = nullptr;
    uint64_t vTrack_ = 0, aTrack_ = 0;
    bool tracksReady_ = false;   // 视频 CodecPrivate 已设(可写 header)
    bool finalized_ = false;
    int w_ = 0, h_ = 0, fps_ = 30;
    int audioRate_ = 48000, audioCh_ = 2;

    OpusEncoder* opus_ = nullptr;
    std::vector<float> pcmAcc_;       // 20ms(960 帧/声道)累积
    uint64_t accStartNs_ = 0;         // 累积段首帧时间戳
    std::vector<AudioPkt> pending_;   // header 就绪前缓冲的音频包
    uint64_t lastGlobalNs_ = 0;       // 已写出的最大全局时间戳
    uint64_t lastVideoNs_ = 0;
    uint64_t lastAudioNs_ = 0;
    uint64_t audioFramesWritten_ = 0;  // 已编码为 Opus 包的样本帧数
    uint64_t videoFrames_ = 0;
    uint64_t clampCount_ = 0;
    std::string err_;
    std::mutex mtx_;  // 视频编码线程 / 音频采集线程并发
};

}  // namespace videoenc
