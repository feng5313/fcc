// ============================================================================
// mp4_sink.cpp — MP4 封装实现 (IMFSinkWriter)
// ============================================================================
#include "mp4_sink.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <mfapi.h>
#include <mftransform.h>
#include <mfobjects.h>
#include <mfidl.h>      // mfreadwrite.h 依赖(IMFMediaSource/IMFAttributes)
#include <mfreadwrite.h>
#include <mferror.h>

#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "mfreadwrite.lib")

#include "../../log.h"

namespace videoenc {

// codec 索引 → MF 输出子类型(SDK 权威 GUID, 见 mf_video_encoder.cpp 同款修正)
static const GUID& outSubtype(int codec) {
    return codec == 1 ? MFVideoFormat_HEVC : MFVideoFormat_H264;
}

static std::wstring utf8ToW(const char* s) {
    if (!s) return {};
    int wl = MultiByteToWideChar(CP_UTF8, 0, s, -1, nullptr, 0);
    if (wl <= 1) return {};
    std::wstring w(wl - 1, 0);
    MultiByteToWideChar(CP_UTF8, 0, s, -1, w.data(), wl);
    return w;
}

bool Mp4Sink::init(const char* pathUtf8, int vCodec, int w, int h, int fps,
                   int videoBitrateKbps, int audioRate, int audioCh,
                   int audioBitrateKbps, std::string* err) {
    auto fail = [&](const char* what, HRESULT hr) {
        char buf[180];
        snprintf(buf, sizeof(buf), "%s: 0x%08lX", what, (unsigned long)hr);
        err_ = buf;
        if (err) *err = err_;
        dbgPrint("[videoenc][mp4] %s\n", buf);
        return false;
    };

    Microsoft::WRL::ComPtr<IMFAttributes> attrs;
    HRESULT hr = MFCreateAttributes(&attrs, 2);
    if (FAILED(hr)) return fail("MFCreateAttributes", hr);
    // 文件实时写入不节流(记录场景 WriteSample 立即落盘)
    attrs->SetUINT32(MF_SINK_WRITER_DISABLE_THROTTLING, TRUE);

    hr = MFCreateSinkWriterFromURL(utf8ToW(pathUtf8).c_str(), nullptr,
                                   attrs.Get(), &writer_);
    if (FAILED(hr) || !writer_) return fail("MFCreateSinkWriterFromURL", hr);

    // ── 视频流: 编码样本透传(输入子类型=H264/HEVC) ──
    Microsoft::WRL::ComPtr<IMFMediaType> vType;
    MFCreateMediaType(&vType);
    vType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    vType->SetGUID(MF_MT_SUBTYPE, outSubtype(vCodec));
    MFSetAttributeSize(vType.Get(), MF_MT_FRAME_SIZE, (UINT32)w, (UINT32)h);
    MFSetAttributeRatio(vType.Get(), MF_MT_FRAME_RATE, (UINT32)fps, 1);
    vType->SetUINT32(MF_MT_AVG_BITRATE, (UINT32)videoBitrateKbps * 1000);
    vType->SetUINT32(MF_MT_INTERLACE_MODE,
                     (UINT32)MFVideoInterlace_Progressive);
    // 色彩语义显式声明(BT.709 limited, 与编码器输入类型声明同口径):
    // 容器写 colr/VUI 后解码侧不再按分辨率猜测矩阵/传输函数 → 颜色可复现
    vType->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
    vType->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709);
    vType->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
    vType->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
    hr = writer_->AddStream(vType.Get(), &videoStream_);
    if (FAILED(hr)) return fail("AddStream(video)", hr);

    Microsoft::WRL::ComPtr<IMFMediaType> vIn;
    MFCreateMediaType(&vIn);
    vIn->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    vIn->SetGUID(MF_MT_SUBTYPE, outSubtype(vCodec));
    MFSetAttributeSize(vIn.Get(), MF_MT_FRAME_SIZE, (UINT32)w, (UINT32)h);
    MFSetAttributeRatio(vIn.Get(), MF_MT_FRAME_RATE, (UINT32)fps, 1);
    vIn->SetUINT32(MF_MT_AVG_BITRATE, (UINT32)videoBitrateKbps * 1000);
    vIn->SetUINT32(MF_MT_INTERLACE_MODE, (UINT32)MFVideoInterlace_Progressive);
    vIn->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
    vIn->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709);
    vIn->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
    vIn->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
    hr = writer_->SetInputMediaType(videoStream_, vIn.Get(), nullptr);
    if (FAILED(hr)) return fail("SetInputMediaType(video)", hr);

    // ── 音频流: float PCM 输入 → AAC 目标(内建编码器) ──
    if (audioRate > 0 && audioCh > 0) {
        Microsoft::WRL::ComPtr<IMFMediaType> aType;
        MFCreateMediaType(&aType);
        aType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        aType->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC);
        aType->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, (UINT32)audioRate);
        aType->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, (UINT32)audioCh);
        aType->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
        aType->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND,
                         (UINT32)audioBitrateKbps * 125);
        hr = writer_->AddStream(aType.Get(), &audioStream_);
        if (FAILED(hr)) {
            audioStream_ = (DWORD)-1;
            dbgPrint("[videoenc][mp4] AddStream(audio)失败(无音轨继续): "
                     "0x%08lX\n",
                     (unsigned long)hr);
        }
    }
    if (audioStream_ != (DWORD)-1) {
        Microsoft::WRL::ComPtr<IMFMediaType> aIn;
        MFCreateMediaType(&aIn);
        aIn->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        aIn->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_Float);
        aIn->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, (UINT32)audioRate);
        aIn->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, (UINT32)audioCh);
        aIn->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 32);
        aIn->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT,
                       (UINT32)audioCh * 4);
        aIn->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND,
                       (UINT32)audioRate * audioCh * 4);
        hr = writer_->SetInputMediaType(audioStream_, aIn.Get(), nullptr);
        audioInputFloat_ = SUCCEEDED(hr);
        if (FAILED(hr)) {
            // float 输入不被接受: 尝试 16bit PCM(sink writer 内建转换)
            Microsoft::WRL::ComPtr<IMFMediaType> aIn16;
            MFCreateMediaType(&aIn16);
            aIn16->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
            aIn16->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
            aIn16->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND,
                             (UINT32)audioRate);
            aIn16->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, (UINT32)audioCh);
            aIn16->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
            aIn16->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT,
                             (UINT32)audioCh * 2);
            aIn16->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND,
                             (UINT32)audioRate * audioCh * 2);
            hr = writer_->SetInputMediaType(audioStream_, aIn16.Get(),
                                            nullptr);
            audioInputFloat_ = SUCCEEDED(hr);  // PCM16 输入: 写入前转 16bit
            if (FAILED(hr)) {
                audioStream_ = (DWORD)-1;
                dbgPrint("[videoenc][mp4] 音频输入类型协商失败(无音轨): "
                         "0x%08lX\n",
                         (unsigned long)hr);
            }
        }
    }

    hr = writer_->BeginWriting();
    if (FAILED(hr)) return fail("BeginWriting", hr);
    audioRate_ = audioRate > 0 ? audioRate : 48000;
    audioCh_ = audioCh > 0 ? audioCh : 2;
    dbgPrint("[videoenc][mp4] sink writer 就绪 %dx%d@%d audio=%d\n", w, h, fps,
             audioStream_ != (DWORD)-1 ? 1 : 0);
    return true;
}

bool Mp4Sink::writeVideoSample(IMFSample* s) {
    if (!writer_ || videoStream_ == (DWORD)-1 || !s) return false;
    HRESULT hr = writer_->WriteSample(videoStream_, s);
    if (FAILED(hr)) {
        char buf[128];
        snprintf(buf, sizeof(buf), "WriteSample(video): 0x%08lX",
                 (unsigned long)hr);
        err_ = buf;
        return false;
    }
    return true;
}

bool Mp4Sink::writeAudioPcm(const float* interleaved, size_t nFrames,
                            int64_t ts100ns) {
    if (!writer_ || audioStream_ == (DWORD)-1) return false;
    if (!interleaved || nFrames == 0) return true;
    const size_t samples = nFrames * (size_t)audioCh_;  // 交错声道样本数
    const DWORD bytes =
        (DWORD)(samples * (audioInputFloat_ ? sizeof(float) : sizeof(int16_t)));
    IMFSample* s = nullptr;
    IMFMediaBuffer* b = nullptr;
    if (FAILED(MFCreateSample(&s)) || FAILED(MFCreateMemoryBuffer(bytes, &b))) {
        if (b) b->Release();
        if (s) s->Release();
        return false;
    }
    BYTE* p = nullptr;
    if (FAILED(b->Lock(&p, nullptr, nullptr))) {
        b->Release();
        s->Release();
        return false;
    }
    if (audioInputFloat_) {
        memcpy(p, interleaved, bytes);
    } else {
        // 协商结果是 16bit PCM 输入: float → int16(sink writer 再转 AAC)
        if (pcm16Scratch_.size() < samples) pcm16Scratch_.resize(samples);
        for (size_t i = 0; i < samples; i++) {
            int v = (int)(interleaved[i] * 32767.0f);
            if (v < -32768) v = -32768;
            if (v > 32767) v = 32767;
            pcm16Scratch_[i] = (int16_t)v;
        }
        memcpy(p, pcm16Scratch_.data(), bytes);
    }
    b->Unlock();
    b->SetCurrentLength(bytes);
    s->AddBuffer(b);
    b->Release();
    s->SetSampleTime(ts100ns);
    s->SetSampleDuration((int64_t)nFrames * 10000000 / audioRate_);
    HRESULT hr = writer_->WriteSample(audioStream_, s);
    s->Release();
    if (FAILED(hr)) return false;
    return true;
}

bool Mp4Sink::finalize(std::string* err) {
    if (!writer_) return false;
    if (finalized_) return true;
    HRESULT hr = writer_->Finalize();
    finalized_ = true;
    if (FAILED(hr)) {
        char buf[128];
        snprintf(buf, sizeof(buf), "Finalize: 0x%08lX", (unsigned long)hr);
        err_ = buf;
        if (err) *err = err_;
        return false;
    }
    return true;
}

void Mp4Sink::close() {
    writer_.Reset();
}

}  // namespace videoenc
