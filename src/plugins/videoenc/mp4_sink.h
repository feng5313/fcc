// ============================================================================
// mp4_sink.h/.cpp — MP4 封装 (IMFSinkWriter)
//
// 视频流: H.264/HEVC 编码样本透传(无二次转码);
// 音频流: float32 PCM 输入 → sink writer 内建 AAC 编码(目标类型经
//         IMFSinkWriterEncoderConfig::SetTargetMediaType 指定码率)。
// WriteSample 多线程安全(每流一线程: 视频编码线程/音频采集线程)。
// ============================================================================
#pragma once
#include <stdint.h>
#include <string>
#include <wrl/client.h>

#include <windows.h>
#include <mfapi.h>
#include <mfobjects.h>
#include <mfidl.h>      // IMFMediaSource/IMFAttributes — mfreadwrite.h 依赖
#include <mfreadwrite.h>

namespace videoenc {

class Mp4Sink {
public:
    // path: UTF-8 .mp4 输出路径
    // vCodec: 0=H.264 1=HEVC; 视频流输入类型=编码后子类型(透传)
    // audioRate/audioBitrateKbps: 音频目标; audioRate<=0 表示无音频流
    bool init(const char* pathUtf8, int vCodec, int w, int h, int fps,
              int videoBitrateKbps, int audioRate, int audioCh,
              int audioBitrateKbps, std::string* err);
    void close();

    // 供宿主写入: 流索引(init 后有效; 无音频时 audioStream=-1)
    DWORD videoStream() const { return videoStream_; }
    DWORD audioStream() const { return audioStream_; }
    bool hasAudio() const { return audioStream_ != (DWORD)-1; }
    const std::string& error() const { return err_; }

    // 编码样本(视频) / float32 交错 PCM(音频) 写入; 线程安全
    bool writeVideoSample(struct IMFSample* s);
    bool writeAudioPcm(const float* interleaved, size_t nFrames,
                       int64_t ts100ns);
    // 收尾封装(写 moov 等)。阻塞。成功后文件完整。
    bool finalize(std::string* err);

private:
    Microsoft::WRL::ComPtr<IMFSinkWriter> writer_;
    DWORD videoStream_ = (DWORD)-1;
    DWORD audioStream_ = (DWORD)-1;
    int audioRate_ = 48000;
    int audioCh_ = 2;
    bool finalized_ = false;
    std::string err_;
};

}  // namespace videoenc
