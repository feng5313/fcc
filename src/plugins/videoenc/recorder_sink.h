// ============================================================================
// recorder_sink.h — 录制封装器统一接口
//
// Mp4Sink(IMFSinkWriter: H.264/HEVC 样本透传 + MF 内建 AAC) 与
// WebmSink(libwebm mkvmuxer: V_AV1 + A_OPUS) 实现同一接口,
// RecorderSession 按 codec 选择实例(#2978: 视频编码加入 WEBM)。
//
// 线程契约: writeVideoSample = 编码线程; writeAudioPcm = WASAPI 采集线程;
// 实现方须自行互斥(两个线程并发调用)。ts100ns = 相对录制开始的 100ns 单位。
// ============================================================================
#pragma once
#include <stdint.h>
#include <string>

struct IMFSample;

namespace videoenc {

class RecorderSink {
public:
    virtual ~RecorderSink() = default;

    // vCodec: FCC_VCODEC_*; audioRate<=0 = 无音频流。失败置 err 返回 false。
    virtual bool init(const char* pathUtf8, int vCodec, int w, int h, int fps,
                      int videoBitrateKbps, int audioRate, int audioCh,
                      int audioBitrateKbps, std::string* err) = 0;

    // 编码码流样本(视频)/ float32 交错 PCM(音频)。
    virtual bool writeVideoSample(IMFSample* s) = 0;
    virtual bool writeAudioPcm(const float* interleaved, size_t nFrames,
                               int64_t ts100ns) = 0;

    // 收尾封装(写 Cues/Duration/Segment size)。阻塞。
    virtual bool finalize(std::string* err) = 0;
    virtual void close() = 0;
    virtual const std::string& error() const = 0;
};

}  // namespace videoenc
