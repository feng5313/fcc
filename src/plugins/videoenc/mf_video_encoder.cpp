// ============================================================================
// mf_video_encoder.cpp — Media Foundation 硬件视频编码器实现
//
// 模式移植自 avif_hw_mf.cpp MfAv1Encoder(项目内已实战验证):
//   MFTEnumEx(HW|SORTANDFILTER) → ActivateObject → 异步解锁 →
//   ICodecAPI(VBR峰值码率+GOP) → 先Output后Input类型协商 →
//   事件泵 GetEvent(0) 非阻塞轮询驱动
// ============================================================================
#include "mf_video_encoder.h"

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
#include <mferror.h>
#include <icodecapi.h>
#include <codecapi.h>

#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfuuid.lib")

#include "../../log.h"

namespace videoenc {

// codec 索引 → MF 输出子类型(用 SDK 权威 GUID; 手写表曾把 H264 写成
// FCC('H263')/HEVC 写成非 FCC('HEVC'), 导致硬件枚举返回空)
static const GUID& outSubtype(int codec) {
    return codec == 1 ? MFVideoFormat_HEVC : MFVideoFormat_H264;
}

bool MfVideoEncoder::init(int codec, int w, int h, int fps, int bitrateKbps,
                          int gopFrames, std::string* err) {
    w_ = w;
    h_ = h;
    auto fail = [&](const char* what, HRESULT hr) {
        char buf[160];
        snprintf(buf, sizeof(buf), "%s: 0x%08lX", what, (unsigned long)hr);
        err_ = buf;
        if (err) *err = err_;
        dbgPrint("[videoenc][enc] %s\n", buf);
        return false;
    };

    MFT_REGISTER_TYPE_INFO inInfo = {};
    inInfo.guidMajorType = MFMediaType_Video;
    inInfo.guidSubtype = MFVideoFormat_NV12;
    MFT_REGISTER_TYPE_INFO outInfo = {};
    outInfo.guidMajorType = MFMediaType_Video;
    outInfo.guidSubtype = outSubtype(codec);
    IMFActivate** acts = nullptr;
    UINT32 n = 0;
    // 仅 HARDWARE 旗标(与 avif_hw_mf.cpp 已验证路径一致) — SORTANDFILTER 在
    // MFStartup 后会按"可构建完整拓扑"过滤, 硬件编码器会被清空
    constexpr UINT32 kHw = 0x0004;  // MFT_ENUM_FLAG_HARDWARE
    HRESULT hrEnum = MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER, kHw, &inInfo, &outInfo,
                               &acts, &n);
    if (FAILED(hrEnum) || !acts || n == 0) {
        char buf[160];
        snprintf(buf, sizeof(buf), "no hardware %s encoder (enum 0x%08lX n=%u)",
                 codec == 1 ? "HEVC" : "H264", (unsigned long)hrEnum, n);
        err_ = buf;
        if (err) *err = err_;
        dbgPrint("[videoenc][enc] %s\n", buf);
        if (acts) CoTaskMemFree(acts);
        return false;
    }
    HRESULT hr = acts[0]->ActivateObject(IID_PPV_ARGS(&mft_));
    for (UINT32 i = 0; i < n; i++) acts[i]->Release();
    CoTaskMemFree(acts);
    if (FAILED(hr) || !mft_) return fail("ActivateObject", hr);

    // 异步 MFT 解锁(否则所有方法返回 MF_E_TRANSFORM_ASYNC_LOCKED)
    {
        Microsoft::WRL::ComPtr<IMFAttributes> attrs;
        if (SUCCEEDED(mft_->GetAttributes(&attrs)) && attrs) {
            UINT32 isAsync = 0;
            if (SUCCEEDED(attrs->GetUINT32(MF_TRANSFORM_ASYNC, &isAsync)) &&
                isAsync) {
                attrs->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE);
                async_ = true;
            }
        }
    }
    if (async_) {
        if (FAILED(mft_->QueryInterface(IID_PPV_ARGS(&events_))) || !events_) {
            return fail("QueryInterface(IMFMediaEventGenerator)", E_NOINTERFACE);
        }
        // 事件统一由事件泵 GetEvent 轮询取, 不注册 BeginGetEvent 回调
    }

    // ICodecAPI: 峰值受限VBR(码率映射自质量) + GOP
    if (gopFrames <= 0) gopFrames = fps * 2;
    {
        Microsoft::WRL::ComPtr<ICodecAPI> codecApi;
        if (SUCCEEDED(mft_->QueryInterface(IID_PPV_ARGS(&codecApi))) &&
            codecApi) {
            VARIANT v;
            VariantInit(&v);
            v.vt = VT_UI4;
            v.uintVal = eAVEncCommonRateControlMode_PeakConstrainedVBR;
            if (FAILED(codecApi->SetValue(&CODECAPI_AVEncCommonRateControlMode, &v)))
                dbgPrint("[videoenc][enc] VBR模式设置失败(用默认)\n");
            v.uintVal = (ULONG)bitrateKbps * 1000;
            codecApi->SetValue(&CODECAPI_AVEncCommonMeanBitRate, &v);
            v.uintVal = (ULONG)bitrateKbps * 2000;  // peak = 2x mean
            codecApi->SetValue(&CODECAPI_AVEncCommonMaxBitRate, &v);
            v.uintVal = (ULONG)gopFrames;
            if (FAILED(codecApi->SetValue(&CODECAPI_AVEncMPVGOPSize, &v)))
                dbgPrint("[videoenc][enc] GOP设置失败(用默认)\n");
            // 屏幕录制关闭B帧: 输出时间戳保持输入顺序(低延迟, 拖动友好)
            v.uintVal = 0;
            codecApi->SetValue(&CODECAPI_AVEncMPVDefaultBPictureCount, &v);
            VariantClear(&v);
        }
    }

    // 类型协商: 先 Output(编码码流) 后 Input(NV12)
    const GUID& outSub = outSubtype(codec);
    bool outOk = false;
    Microsoft::WRL::ComPtr<IMFMediaType> outType;
    for (DWORD ti = 0;; ti++) {
        Microsoft::WRL::ComPtr<IMFMediaType> t;
        HRESULT hr2 = mft_->GetOutputAvailableType(0, ti, &t);
        if (hr2 != S_OK || !t) break;
        GUID sub = {};
        if (SUCCEEDED(t->GetGUID(MF_MT_SUBTYPE, &sub)) && sub == outSub) {
            // 以枚举类型为基底(含驱动必需属性)改尺寸/帧率/码率
            if (SUCCEEDED(MFCreateMediaType(&outType)) && outType) {
                if (FAILED(t->CopyAllItems(outType.Get()))) {
                    outType.Reset();
                } else {
                    MFSetAttributeSize(outType.Get(), MF_MT_FRAME_SIZE,
                                       (UINT32)w, (UINT32)h);
                    MFSetAttributeRatio(outType.Get(), MF_MT_FRAME_RATE,
                                        (UINT32)fps, 1);
                    outType->SetUINT32(MF_MT_AVG_BITRATE,
                                       (UINT32)bitrateKbps * 1000);
                    outType->SetUINT32(MF_MT_INTERLACE_MODE,
                                       (UINT32)MFVideoInterlace_Progressive);
                }
            }
            t.Reset();
            if (outType) { outOk = true; break; }
        }
    }
    if (!outOk) {
        // 裸类型强设(补全编码器必需属性)
        if (FAILED(MFCreateMediaType(&outType))) return fail("MFCreateMediaType", E_FAIL);
        outType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        outType->SetGUID(MF_MT_SUBTYPE, outSub);
        MFSetAttributeSize(outType.Get(), MF_MT_FRAME_SIZE, (UINT32)w, (UINT32)h);
        MFSetAttributeRatio(outType.Get(), MF_MT_FRAME_RATE, (UINT32)fps, 1);
        outType->SetUINT32(MF_MT_AVG_BITRATE, (UINT32)bitrateKbps * 1000);
        outType->SetUINT32(MF_MT_INTERLACE_MODE,
                           (UINT32)MFVideoInterlace_Progressive);
    }
    hr = mft_->SetOutputType(0, outType.Get(), 0);
    if (FAILED(hr)) return fail("SetOutputType", hr);

    bool inOk = false;
    Microsoft::WRL::ComPtr<IMFMediaType> inType;
    for (DWORD ti = 0;; ti++) {
        Microsoft::WRL::ComPtr<IMFMediaType> t;
        HRESULT hr2 = mft_->GetInputAvailableType(0, ti, &t);
        if (hr2 != S_OK || !t) break;
        GUID sub = {};
        if (SUCCEEDED(t->GetGUID(MF_MT_SUBTYPE, &sub)) &&
            sub == MFVideoFormat_NV12) {
            if (SUCCEEDED(MFCreateMediaType(&inType)) && inType) {
                if (FAILED(t->CopyAllItems(inType.Get()))) {
                    inType.Reset();
                } else {
                    MFSetAttributeSize(inType.Get(), MF_MT_FRAME_SIZE,
                                       (UINT32)w, (UINT32)h);
                    // 显式声明 NV12 颜色语义(BT.709 limited) — 缺省时
                    // 部分 MFT 按 unknown 重缩放, 造成色域漂移
                    inType->SetUINT32(MF_MT_YUV_MATRIX,
                                      MFVideoTransferMatrix_BT709);
                    inType->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE,
                                      MFNominalRange_16_235);
                }
            }
            t.Reset();
            if (inType) { inOk = true; break; }
        }
    }
    if (!inOk) {
        if (FAILED(MFCreateMediaType(&inType))) return fail("MFCreateMediaType", E_FAIL);
        inType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        inType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
        MFSetAttributeSize(inType.Get(), MF_MT_FRAME_SIZE, (UINT32)w, (UINT32)h);
        inType->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
        inType->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
    }
    hr = mft_->SetInputType(0, inType.Get(), 0);
    if (FAILED(hr)) return fail("SetInputType", hr);

    mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
    dbgPrint("[videoenc][enc] 硬件%s编码器就绪 %dx%d@%d %dkbps VBR (async=%d)\n",
             codec == 1 ? "HEVC" : "H264", w, h, fps, bitrateKbps,
             async_ ? 1 : 0);
    return true;
}

bool MfVideoEncoder::submitNV12(const uint8_t* nv12, size_t len,
                                int64_t ts100ns) {
    if (!mft_) return false;
    if (async_ && !inputReady_) return false;  // 未收到 NeedInput 拒投
    // 异步 MFT: 必须先收到 METransformNeedInput 才接受输入
    // (同步 MFT 直投)
    IMFSample* s = nullptr;
    if (FAILED(MFCreateSample(&s))) return false;
    IMFMediaBuffer* b = nullptr;
    if (FAILED(MFCreateMemoryBuffer((DWORD)len, &b)) || !b) {
        s->Release();
        return false;
    }
    BYTE* p = nullptr;
    if (FAILED(b->Lock(&p, nullptr, nullptr))) {
        b->Release();
        s->Release();
        return false;
    }
    memcpy(p, nv12, len);
    b->Unlock();
    b->SetCurrentLength((DWORD)len);
    s->AddBuffer(b);
    b->Release();
    s->SetSampleTime(ts100ns);
    s->SetSampleDuration(0);  // 单帧样本, 时长由容器侧按时间戳差推
    HRESULT hr = mft_->ProcessInput(0, s, 0);
    s->Release();
    if (FAILED(hr)) {
        char buf[128];
        snprintf(buf, sizeof(buf), "ProcessInput: 0x%08lX", (unsigned long)hr);
        err_ = buf;
        dbgPrint("[videoenc][enc] %s\n", buf);
        return false;
    }
    if (async_) inputReady_ = false;  // 许可已消费, 等下一个 NeedInput
    return true;
}

void MfVideoEncoder::close() {
    if (mft_) {
        mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_STREAMING, 0);
        mft_->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
        mft_.Reset();
    }
    events_.Reset();
}

}  // namespace videoenc

