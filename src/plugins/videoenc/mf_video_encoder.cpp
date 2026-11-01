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
#include <dxgi1_2.h>  // #10886多GPU: LUID匹配(IDXGIDevice/IDXGIAdapter1/
                      // DXGI_ADAPTER_DESC1.AdapterLuid); 勿用<dxgi.h>=DX7古董头

#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "dxgi.lib")

#include "../../log.h"

namespace videoenc {

// ── #10886 多GPU辅助: adapter LUID判定(字段名AdapterLuid, SDK shared\dxgi.h
// 权威定义; GetAdapter出参IDXGIAdapter*, QI IDXGIAdapter1取Desc1) ──
static bool deviceAdapterLuid(IUnknown* dev, LUID* out) {
    IDXGIDevice1* dxgiDev = nullptr;
    if (FAILED(dev->QueryInterface(__uuidof(IDXGIDevice1), (void**)&dxgiDev)) ||
        !dxgiDev)
        return false;
    IDXGIAdapter* ad = nullptr;
    bool ok = false;
    if (SUCCEEDED(dxgiDev->GetAdapter(&ad)) && ad) {
        DXGI_ADAPTER_DESC d = {};
        if (SUCCEEDED(ad->GetDesc(&d))) { *out = d.AdapterLuid; ok = true; }
        ad->Release();
    }
    dxgiDev->Release();
    return ok;
}

// MFT activation对象的所属adapter LUID(mfapi.h MFT_ENUM_ADAPTER_LUID blob;
// 硬件枚举per-adapter实例携带; 无属性=不可判定)
static bool activationLuid(IMFActivate* act, LUID* out) {
    IMFAttributes* attrs = nullptr;
    if (FAILED(act->QueryInterface(__uuidof(IMFAttributes), (void**)&attrs)) ||
        !attrs)
        return false;
    UINT8 buf[16] = {};
    UINT32 cb = 0;
    HRESULT hr = attrs->GetBlob(MFT_ENUM_ADAPTER_LUID, buf, (UINT32)sizeof(buf), &cb);
    attrs->Release();
    if (FAILED(hr) || cb < sizeof(LUID)) return false;
    *out = *(const LUID*)buf;
    return true;
}

static bool luidEq(const LUID& a, const LUID& b) {
    return a.HighPart == b.HighPart && a.LowPart == b.LowPart;
}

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
    softEnc_ = false;
    // H.264 硬件编码器为空(国产卡无 MFT 注册/纯虚拟机) → 系统软件编码 MFT
    // 回退(SYNCMFT|LOCALMFT, Win8+ 自带 "Microsoft H264 Video Encoder"):
    // 录制功能可用性优先, CPU 编码帧率受限于 CPU(日志注明)。HEVC 无系统软编。
    // (2026-11-01 风主令·事务#2544: 放宽 #2304 "仅硬件编码" 限制)
    if ((FAILED(hrEnum) || !acts || n == 0) && codec == 0) {
        if (acts) { CoTaskMemFree(acts); acts = nullptr; }
        constexpr UINT32 kSoft = 0x0001 | 0x0010;  // SYNCMFT|LOCALMFT
        hrEnum = MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER, kSoft, &inInfo, &outInfo,
                           &acts, &n);
        if (SUCCEEDED(hrEnum) && acts && n > 0) {
            softEnc_ = true;
            dbgPrint("[videoenc][enc] 无硬件H264编码器 → 系统软件编码MFT回退"
                     " (n=%u, CPU编码)\n", n);
        }
    }
    if (FAILED(hrEnum) || !acts || n == 0) {
        char buf[160];
        snprintf(buf, sizeof(buf), "no %s encoder (enum 0x%08lX n=%u)",
                 codec == 1 ? "hardware HEVC" : "H264 hw/sw", (unsigned long)hrEnum, n);
        err_ = buf;
        if (err) *err = err_;
        dbgPrint("[videoenc][enc] %s\n", buf);
        if (acts) CoTaskMemFree(acts);
        return false;
    }
    // #10886多GPU + #2311: 编码器instance选择 — 优先**非**渲染adapter的
    // 实例(把编码负载offload到空闲GPU, 风主#2311指示; 系统内存输入天然
    // 跨adapter); 无其他GPU实例时用渲染adapter实例; 都无=[0]。
    UINT32 pick = 0;
    crossAdapter_ = false;
    haveSelLuid_ = false;
    dbgPrint("[videoenc][enc] 多GPU枚举: n=%u s_d3dDevice=%p\n", n,
             (void*)s_d3dDevice);
    if (s_d3dDevice && n > 1) {
        LUID renderLuid = {};
        if (deviceAdapterLuid(s_d3dDevice, &renderLuid)) {
            dbgPrint("[videoenc][enc] 多GPU枚举: n=%u renderLuid=%08lX:%08lX\n",
                     n, (unsigned long)renderLuid.HighPart,
                     (unsigned long)renderLuid.LowPart);
            for (UINT32 i = 0; i < n; i++) {
                LUID al = {};
                bool has = activationLuid(acts[i], &al);
                dbgPrint("[videoenc][enc] instance[%u] luid=%s "
                         "%08lX:%08lX\n",
                         i, has ? "有" : "无", (unsigned long)al.HighPart,
                         (unsigned long)al.LowPart);
                if (has && !luidEq(al, renderLuid)) {
                    pick = i;
                    break;
                }
            }
            if (pick != 0)
                dbgPrint("[videoenc][enc] 多GPU: 编码offload到空闲GPU"
                         " instance[%u/%u]\n",
                         pick, n);
        }
    }
    if (s_d3dDevice) {
        LUID selL = {};
        if (activationLuid(acts[pick], &selL)) {
            selLuidHi_ = selL.HighPart;
            selLuidLo_ = (unsigned)selL.LowPart;
            haveSelLuid_ = true;
            LUID renderLuid = {};
            if (deviceAdapterLuid(s_d3dDevice, &renderLuid) &&
                !luidEq(selL, renderLuid)) {
                crossAdapter_ = true;
                dbgPrint("[videoenc][enc] 多GPU自动利用: 编码器在另一GPU,"
                         " 启用共享句柄路径\n");
            }
        }
    }
    HRESULT hr = acts[pick]->ActivateObject(IID_PPV_ARGS(&mft_));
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

    // (#2311根因修复) 永不注入 MFT_MESSAGE_SET_D3D_MANAGER:
    // 实测(RTX 2080Ti + NVIDIA H.264 MFT)注入后色度平面损坏(U==V,
    // DXGISurfaceBuffer纹理输入与系统内存输入皆损, 信箱清屏值128也漂移为
    // 191), 不注入则颜色精确正确(红图E2E铁证)。GPU合成帧改由宿主主线程
    // staging回读NV12后走系统内存输入(编码器GPU硬件加速不受影响)。
    // 多GPU: 系统内存输入天然跨adapter(编码器照常在其GPU执行)。
    if (s_d3dDevice) {
        // 主设备开多线程保护(主线程回读与渲染并发使用)
        if (ID3D10Multithread* mt10 = nullptr;
            SUCCEEDED(s_d3dDevice->QueryInterface(
                __uuidof(ID3D10Multithread), (void**)&mt10)) && mt10) {
            mt10->SetMultithreadProtected(TRUE);
            mt10->Release();
        }
        if (crossAdapter_)
            dbgPrint("[videoenc][enc] 多GPU: 编码器在另一GPU, "
                     "系统内存输入(硬件编码照常在该GPU执行)\n");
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
    dbgPrint("[videoenc][enc] %s%s编码器就绪 %dx%d@%d %dkbps VBR (async=%d)\n",
             softEnc_ ? "系统软件" : "硬件", codec == 1 ? "HEVC" : "H264",
             w, h, fps, bitrateKbps, async_ ? 1 : 0);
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

// (#2311修复) submitNV12Tex 已删除: SET_D3D_MANAGER 注入会使 NVIDIA MFT
// 色度损坏(U==V, 纹理/内存输入皆损), 无 manager 则颜色正确。GPU 合成帧由
// RecorderSession::submitVideoTexture 在主线程 staging 回读为内存 NV12 后
// 走 submitNV12(系统内存输入, 编码器GPU照常硬件加速)。

void MfVideoEncoder::close() {
    if (mft_) {
        mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_STREAMING, 0);
        mft_->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
        mft_.Reset();
    }
    events_.Reset();
}

}  // namespace videoenc

// #10886 GPU直通: 静态D3D设备定义(宿主set_d3d_device写入)
ID3D11Device* videoenc::MfVideoEncoder::s_d3dDevice = nullptr;

