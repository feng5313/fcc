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
#include <algorithm>  // std::max/min(输出自备缓冲容量)
#include <icodecapi.h>
#include <codecapi.h>
#include <dxgi1_2.h>  // #10886多GPU: LUID匹配(IDXGIDevice/IDXGIAdapter1/
                      // DXGI_ADAPTER_DESC1.AdapterLuid); 勿用<dxgi.h>=DX7古董头

#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d3d11.lib")  // #2978 AV1: D3D11CreateDevice(adapter 探测)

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
// codec 2 = AV1(MFVideoFormat_AV1 = FCC('AV01')) → WebM 容器(#2978)
static const GUID& outSubtype(int codec) {
    static const GUID kAv1 = {0x31305641, 0x0000, 0x0010,
                              {0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71}};
    if (codec == 1) return MFVideoFormat_HEVC;
    if (codec == 2) return kAv1;
    return MFVideoFormat_H264;
}

static const char* codecLabel(int codec) {
    return codec == 1 ? "HEVC" : (codec == 2 ? "AV1" : "H264");
}

bool MfVideoEncoder::init(int codec, int w, int h, int fps, int bitrateKbps,
                          int gopFrames, int quality, std::string* err,
                          bool preferSoftware) {
    w_ = w;
    h_ = h;
    // 会话状态复位(#3001): close()/失败重试复用同一对象时不得残留上一实例的
    // 异步标志(硬件实例 async=1, 软编回退若无此复位会误走事件泵路径)
    async_ = false;
    inputReady_ = false;
    drainDone_ = false;
    events_.Reset();
    outScratch_.Reset();
    outNeedsClientSample_ = false;
    outBufBytes_ = 0;
    outBufAlign_ = 0;
    err_.clear();
    // AV1/WebM(#2978): 必须注入 AV1-capable adapter 的 DXGI manager, 协商时序
    // 与 H.264/HEVC 不同 → 独立路径(见 initAv1)
    if (codec == 2) return initAv1(w, h, fps, bitrateKbps, gopFrames, quality, err);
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
    constexpr UINT32 kHw = 0x0004;                 // MFT_ENUM_FLAG_HARDWARE
    constexpr UINT32 kSoft = 0x0001 | 0x0010;      // SYNCMFT|LOCALMFT(系统软件编码 MFT)
    softEnc_ = false;
    HRESULT hrEnum;
    if (preferSoftware && codec == 0) {
        // (#3001) 硬件编码器有最小分辨率下限(实测小画布 SetOutputType=
        // MF_E_UNSUPPORTED_D3D_TYPE 0xC00D6D76) → 离线导出直接系统软编
        hrEnum = MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER, kSoft, &inInfo, &outInfo,
                           &acts, &n);
        softEnc_ = SUCCEEDED(hrEnum) && acts && n > 0;
        if (softEnc_)
            dbgPrint("[videoenc][enc] H264直接软件编码MFT(硬件不支持尺寸/指定软编)"
                     " (n=%u, CPU编码)\n", n);
    } else {
        hrEnum = MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER, kHw, &inInfo, &outInfo,
                           &acts, &n);
    }
    // H.264 硬件编码器为空(国产卡无 MFT 注册/纯虚拟机) → 系统软件编码 MFT
    // 回退(SYNCMFT|LOCALMFT, Win8+ 自带 "Microsoft H264 Video Encoder"):
    // 录制功能可用性优先, CPU 编码帧率受限于 CPU(日志注明)。HEVC 无系统软编。
    // (2026-11-01 风主令·事务#2544: 放宽 #2304 "仅硬件编码" 限制)
    if (!preferSoftware && (FAILED(hrEnum) || !acts || n == 0) && codec == 0) {
        if (acts) { CoTaskMemFree(acts); acts = nullptr; }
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
                 codec == 0 ? "H264 hw/sw" : codecLabel(codec),
                 (unsigned long)hrEnum, n);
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
        Microsoft::WRL::ComPtr<IMFMediaEventGenerator> ev;
        if (FAILED(mft_->QueryInterface(IID_PPV_ARGS(&ev))) || !ev) {
            // 系统软件编码 MFT(SYNCMFT|LOCALMFT) 可能仍报 MF_TRANSFORM_ASYNC=1
            // 却不实现 IMFMediaEventGenerator(E_NOINTERFACE, #3001 小画布软编回退
            // 实测) → 按同步 MFT 直投/轮询(可Submit恒 true, drain 轮询 ProcessOutput)
            dbgPrint("[videoenc][enc] 声明异步但无事件发生器 → 按同步MFT运行\n");
            async_ = false;
        } else {
            events_ = ev;
            // 事件统一由事件泵 GetEvent 轮询取, 不注册 BeginGetEvent 回调
        }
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
            if (codec == 2) {
                // codec 2(AV1) 走 initAv1(独立 D3D manager/协商序), 此处不可达
            } else {
                // H264/HEVC: 峰值受限 VBR(峰值=2×均值)
                v.uintVal = eAVEncCommonRateControlMode_PeakConstrainedVBR;
                if (FAILED(codecApi->SetValue(
                        &CODECAPI_AVEncCommonRateControlMode, &v)))
                    dbgPrint("[videoenc][enc] VBR模式设置失败(用默认)\n");
                v.uintVal = (ULONG)bitrateKbps * 1000;
                codecApi->SetValue(&CODECAPI_AVEncCommonMeanBitRate, &v);
                v.uintVal = (ULONG)bitrateKbps * 2000;  // peak = 2x mean
                codecApi->SetValue(&CODECAPI_AVEncCommonMaxBitRate, &v);
            }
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

    // 输出样本所有权(#3001): PROVIDES_SAMPLES 未置位 → ProcessOutput 必须交
    // 客户端自备缓冲(实测同步软编 pSample=NULL → E_INVALIDARG)
    {
        MFT_OUTPUT_STREAM_INFO osi = {};
        if (SUCCEEDED(mft_->GetOutputStreamInfo(0, &osi))) {
            outNeedsClientSample_ =
                !(osi.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES);
            outBufBytes_ = osi.cbSize ? (size_t)osi.cbSize : 0;
            outBufAlign_ = osi.cbAlignment;
            dbgPrint("[videoenc][enc] 输出样本=%s cbSize=%u align=%u flags=0x%X\n",
                     outNeedsClientSample_ ? "客户端自备" : "MFT自分配", osi.cbSize,
                     osi.cbAlignment, osi.dwFlags);
        }
    }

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
    dbgPrint("[videoenc][enc] %s%s编码器就绪 %dx%d@%d %dkbps (async=%d)\n",
             softEnc_ ? "系统软件" : "硬件", codecLabel(codec), w, h, fps,
             bitrateKbps, async_ ? 1 : 0);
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

// ============================================================================
// 输出样本获取(#3001 实测铁证) — 系统 "H264 Encoder MFT"(SYNCMFT|LOCALMFT)为
// 同步 MFT(MF_TRANSFORM_ASYNC 属性不存在, QI IMFMediaEventGenerator=E_NOINTERFACE),
// GetOutputStreamInfo flags=0(PROVIDES_SAMPLES/CAN_PROVIDE 均未置位) → ProcessOutput
// 必须由客户端提供样本缓冲: pSample=NULL 直接 E_INVALIDARG(0x80070057);
// 缓冲不足返回 MF_E_BUFFERTOOSMALL(0xC00D36B1)。cbSize 随分辨率变化
// (102x74→32768, 1920x1080@30→3916800)。硬件异步 MFT(NVIDIA)flags=0x103
// 置位 PROVIDES_SAMPLES → 交 NULL 由 MFT 自分配。输出为 Annex-B AU(含 AUD)。
// ============================================================================
bool MfVideoEncoder::ensureOutScratch(size_t bytes) {
    if (outScratch_ && outBufBytes_ >= bytes) {
        IMFMediaBuffer* b = nullptr;
        if (SUCCEEDED(outScratch_->GetBufferByIndex(0, &b)) && b) {
            b->SetCurrentLength(0);  // 复用: 长度归零待 MFT 写入
            b->Release();
        }
        return true;
    }
    size_t sz = std::max(bytes, outBufBytes_ ? outBufBytes_ * 2 : (size_t)0);
    sz = std::min(std::max(sz, (size_t)4096), (size_t)64u << 20);
    IMFMediaBuffer* buf = nullptr;
    HRESULT hr = MFCreateAlignedMemoryBuffer((DWORD)sz, outBufAlign_ ? outBufAlign_ : 16,
                                             &buf);
    if (FAILED(hr) || !buf) hr = MFCreateMemoryBuffer((DWORD)sz, &buf);
    if (FAILED(hr) || !buf) {
        setErrHr("MFCreateMemoryBuffer(out)", hr);
        return false;
    }
    IMFSample* s = nullptr;
    hr = MFCreateSample(&s);
    if (FAILED(hr) || !s) {
        buf->Release();
        setErrHr("MFCreateSample(out)", hr);
        return false;
    }
    hr = s->AddBuffer(buf);
    buf->Release();
    if (FAILED(hr)) {
        s->Release();
        setErrHr("AddBuffer(out)", hr);
        return false;
    }
    outScratch_ = s;  // ComPtr 接管
    s->Release();
    outBufBytes_ = sz;
    return true;
}

MfVideoEncoder::OutResult MfVideoEncoder::processOutputOne(IMFSample** ppSample) {
    if (!mft_ || !ppSample) return OutResult::Error;
    size_t need = outBufBytes_ ? outBufBytes_ : ((size_t)w_ * h_ * 2 + 4096);
    for (int attempt = 0; attempt < 3; attempt++) {
        if (outNeedsClientSample_ && !ensureOutScratch(need)) return OutResult::Error;
        MFT_OUTPUT_DATA_BUFFER od = {};
        od.dwStreamID = 0;
        od.pSample = outNeedsClientSample_ ? outScratch_.Get() : nullptr;
        DWORD status = 0;
        HRESULT hr = mft_->ProcessOutput(0, 1, &od, &status);
        if (od.pEvents) od.pEvents->Release();
        IMFSample* s = od.pSample;  // 客户端自备时=同一对象
        if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) {
            if (s && s != outScratch_.Get()) s->Release();
            return OutResult::NeedMore;
        }
        if (hr == MF_E_BUFFERTOOSMALL && outNeedsClientSample_) {
            dbgPrint("[videoenc][enc] 输出缓冲不足(%zu B) → 扩容重试\n", need);
            need = std::min(need * 2, (size_t)64u << 20);
            outScratch_.Reset();
            outBufBytes_ = 0;
            continue;
        }
        if (FAILED(hr)) {
            if (s && s != outScratch_.Get()) s->Release();
            setErrHr("ProcessOutput", hr);
            return OutResult::Error;
        }
        if (!s) return OutResult::NeedMore;
        ULONG len = 0;
        IMFMediaBuffer* b = nullptr;
        if (SUCCEEDED(s->GetBufferByIndex(0, &b)) && b) {
            b->GetCurrentLength(&len);
            b->Release();
        }
        if (len == 0) {  // 空样本不落容器
            if (s != outScratch_.Get()) s->Release();
            return OutResult::NeedMore;
        }
        s->AddRef();  // 交调用方持有(其负责 Release)
        *ppSample = s;
        return OutResult::GotSample;
    }
    setErrHr("ProcessOutput", MF_E_BUFFERTOOSMALL);
    return OutResult::Error;
}


// (#2311修复) submitNV12Tex 已删除: SET_D3D_MANAGER 注入会使 NVIDIA MFT
// 色度损坏(U==V, 纹理/内存输入皆损), 无 manager 则颜色正确。GPU 合成帧由
// RecorderSession::submitVideoTexture 在主线程 staging 回读为内存 NV12 后
// 走 submitNV12(系统内存输入, 编码器GPU照常硬件加速)。

// ============================================================================
// AV1(WebM)初始化(#2978) — D:\temp\av1probe.cpp 实测结论:
//   未注入 manager → SetOutputType(AV1)=MF_E_UNSUPPORTED_D3D_TYPE(0xC00D6D76);
//   注入 AV1-capable adapter 的 device manager → 输入类型可枚举, NV12(枚举副本
//   或裸类型)协商通过, 系统内存 NV12 样本喂入产出 AV1 OBU temporal unit。
//   非 AV1 adapter(本机 adapter[0]/[2])注入后仍被拒 → 逐 adapter 试协商。
// ============================================================================
bool MfVideoEncoder::initAv1(int w, int h, int fps, int bitrateKbps,
                             int gopFrames, int quality, std::string* err) {
    auto fail = [&](const char* what, HRESULT hr) {
        char buf[160];
        snprintf(buf, sizeof(buf), "%s: 0x%08lX", what, (unsigned long)hr);
        err_ = buf;
        if (err) *err = err_;
        dbgPrint("[videoenc][enc] %s\n", buf);
        return false;
    };

    // ① AV1 输出子类型硬件实例(与 H264/HEVC 同: 仅 HARDWARE 旗标)
    MFT_REGISTER_TYPE_INFO inInfo = {};
    inInfo.guidMajorType = MFMediaType_Video;
    inInfo.guidSubtype = MFVideoFormat_NV12;
    MFT_REGISTER_TYPE_INFO outInfo = {};
    outInfo.guidMajorType = MFMediaType_Video;
    outInfo.guidSubtype = outSubtype(2);
    IMFActivate** acts = nullptr;
    UINT32 n = 0;
    constexpr UINT32 kHw = 0x0004;
    HRESULT hr = MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER, kHw, &inInfo, &outInfo, &acts, &n);
    if (FAILED(hr) || !acts || n == 0) {
        if (acts) { CoTaskMemFree(acts); acts = nullptr; }
        hr = MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER, kHw, nullptr, &outInfo, &acts, &n);
    }
    if (FAILED(hr) || !acts || n == 0) {
        if (acts) CoTaskMemFree(acts);
        return fail("no hardware AV1 encoder", hr);
    }

    // ② 逐 adapter 建 D3D11 device + DXGI device manager(AV1 编码能力按
    //    adapter 而定; MFSTARTUP_FULL 由会话已完成)
    Microsoft::WRL::ComPtr<IMFDXGIDeviceManager> mgrs[8];
    int nm = 0;
    IDXGIFactory2* factory = nullptr;
    if (SUCCEEDED(CreateDXGIFactory1(__uuidof(IDXGIFactory2), (void**)&factory)) && factory) {
        for (int i = 0; i < 8; i++) {
            IDXGIAdapter1* ad = nullptr;
            if (FAILED(factory->EnumAdapters1(i, &ad)) || !ad) break;
            ID3D11Device* dev = nullptr;
            ID3D11DeviceContext* ctx = nullptr;
            if (SUCCEEDED(D3D11CreateDevice(ad, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0,
                                            nullptr, 0, D3D11_SDK_VERSION, &dev,
                                            nullptr, &ctx)) && dev) {
                UINT tok = 0;
                IMFDXGIDeviceManager* m = nullptr;
                if (SUCCEEDED(MFCreateDXGIDeviceManager(&tok, &m)) && m) {
                    m->ResetDevice(dev, tok);
                    mgrs[nm++] = m;  // ComPtr 接管
                }
                if (ctx) ctx->Release();
                dev->Release();
            }
            ad->Release();
        }
        factory->Release();
    }
    if (nm == 0) {
        for (UINT32 i = 0; i < n; i++) acts[i]->Release();
        CoTaskMemFree(acts);
        return fail("AV1: 无可用D3D11 adapter", DXGI_ERROR_NOT_FOUND);
    }

    // ③ 实例 × manager 试协商(首个全通过者即选)
    bool ok = false;
    int selAdapter = -1;
    bool selQuality = false;
    int selLevel = 0;
    for (UINT32 a = 0; a < n && !ok; a++) {
        for (int mi = 0; mi < nm && !ok; mi++) {
            Microsoft::WRL::ComPtr<IMFTransform> cand;
            if (FAILED(acts[a]->ActivateObject(IID_PPV_ARGS(&cand))) || !cand) continue;
            IMFAttributes* at = nullptr;
            if (SUCCEEDED(cand->GetAttributes(&at)) && at) {
                UINT32 asy = 0;
                if (SUCCEEDED(at->GetUINT32(MF_TRANSFORM_ASYNC, &asy)) && asy) {
                    at->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE);
                    async_ = true;
                }
                at->Release();
            }
            HRESULT hrMgr = cand->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER,
                                                 (ULONG_PTR)mgrs[mi].Get());
            if (FAILED(hrMgr)) {
                dbgPrint("[videoenc][enc] AV1 adapter[%d] SET_D3D_MANAGER=0x%08lX\n",
                         mi, (unsigned long)hrMgr);
                continue;
            }

            // 码控必须先于类型协商(codec 0/1 与 avif_hw_mf 已验证顺序):
            // 协商后再设模式/码率不生效(实测质量滑块无效 → 画面模糊)。
            // AV1 首选质量模式(Quality + CODECAPI_AVEncCommonQuality, avif_hw_mf
            // 已验证: 等级越高越保真, 按内容分配比特) — 质量100=最高保真;
            // 质量模式不被支持时退峰值受限 VBR(均值=分辨率×质量映射码率,
            // 峰值=2×)。B帧=0: 输出与输入时间戳同序。
            Microsoft::WRL::ComPtr<ICodecAPI> api;
            bool qualityMode = false;
            int qLevel = quality < 1 ? 1 : (quality > 100 ? 100 : quality);
            if (SUCCEEDED(cand->QueryInterface(IID_PPV_ARGS(&api))) && api) {
                VARIANT v;
                VariantInit(&v);
                v.vt = VT_UI4;
                v.uintVal = eAVEncCommonRateControlMode_Quality;
                if (SUCCEEDED(api->SetValue(&CODECAPI_AVEncCommonRateControlMode, &v))) {
                    v.uintVal = (ULONG)qLevel;
                    qualityMode = SUCCEEDED(api->SetValue(&CODECAPI_AVEncCommonQuality, &v));
                }
                if (!qualityMode) {
                    v.uintVal = eAVEncCommonRateControlMode_PeakConstrainedVBR;
                    api->SetValue(&CODECAPI_AVEncCommonRateControlMode, &v);
                    v.uintVal = (ULONG)bitrateKbps * 1000;
                    if (FAILED(api->SetValue(&CODECAPI_AVEncCommonMeanBitRate, &v)))
                        dbgPrint("[videoenc][enc] AV1均值码率设置失败(用默认)\n");
                    v.uintVal = (ULONG)bitrateKbps * 2000;  // peak = 2x mean
                    api->SetValue(&CODECAPI_AVEncCommonMaxBitRate, &v);
                }
                if (gopFrames > 0) {
                    v.uintVal = (ULONG)gopFrames;
                    if (FAILED(api->SetValue(&CODECAPI_AVEncMPVGOPSize, &v)))
                        dbgPrint("[videoenc][enc] AV1 GOP设置失败(用默认)\n");
                }
                v.uintVal = 0;
                api->SetValue(&CODECAPI_AVEncMPVDefaultBPictureCount, &v);
                VariantClear(&v);
            }

            // 输出类型: 以枚举到的 AV1 类型为基底(含驱动必需属性), 覆盖
            // 尺寸/帧率/码率/逐行(avif_hw_mf 同法); 枚举不到则退裸类型。
            Microsoft::WRL::ComPtr<IMFMediaType> outT;
            for (DWORD ti = 0; ti < 8; ti++) {
                Microsoft::WRL::ComPtr<IMFMediaType> t;
                if (cand->GetOutputAvailableType(0, ti, &t) != S_OK || !t) break;
                GUID sub = {};
                if (SUCCEEDED(t->GetGUID(MF_MT_SUBTYPE, &sub)) &&
                    sub == outSubtype(2)) {
                    if (SUCCEEDED(MFCreateMediaType(&outT)) && outT &&
                        FAILED(t->CopyAllItems(outT.Get())))
                        outT.Reset();
                }
                if (outT) break;
            }
            bool enumBase = outT != nullptr;
            if (!outT) {
                if (FAILED(MFCreateMediaType(&outT)) || !outT) continue;
                outT->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
                outT->SetGUID(MF_MT_SUBTYPE, outSubtype(2));
            }
            MFSetAttributeSize(outT.Get(), MF_MT_FRAME_SIZE, (UINT32)w, (UINT32)h);
            MFSetAttributeRatio(outT.Get(), MF_MT_FRAME_RATE, (UINT32)fps, 1);
            outT->SetUINT32(MF_MT_AVG_BITRATE, (UINT32)bitrateKbps * 1000);
            outT->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
            HRESULT hrOut = cand->SetOutputType(0, outT.Get(), 0);
            if (FAILED(hrOut) && enumBase) {
                // 枚举副本可能携带 DXGI surface 语义(内存 NV12 管线 →
                // MF_E_UNSUPPORTED_D3D_TYPE): 退裸 AV1 类型重试
                Microsoft::WRL::ComPtr<IMFMediaType> bare;
                if (SUCCEEDED(MFCreateMediaType(&bare)) && bare) {
                    bare->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
                    bare->SetGUID(MF_MT_SUBTYPE, outSubtype(2));
                    MFSetAttributeSize(bare.Get(), MF_MT_FRAME_SIZE, (UINT32)w, (UINT32)h);
                    MFSetAttributeRatio(bare.Get(), MF_MT_FRAME_RATE, (UINT32)fps, 1);
                    bare->SetUINT32(MF_MT_AVG_BITRATE, (UINT32)bitrateKbps * 1000);
                    bare->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
                    hrOut = cand->SetOutputType(0, bare.Get(), 0);
                    dbgPrint("[videoenc][enc] AV1裸类型 SetOutputType=0x%08lX\n",
                             (unsigned long)hrOut);
                }
            }

            // 输入须在输出之后协商: NVIDIA AV1 MFT 输出未定时一律
            // MF_E_TRANSFORM_TYPE_NOT_SET; 优先枚举 NV12 副本(保留厂商私有属性),
            // 否则裸 NV12
            Microsoft::WRL::ComPtr<IMFMediaType> inT;
            HRESULT hrEnum = MF_E_TRANSFORM_TYPE_NOT_SET;
            for (DWORD ti = 0; ti < 8; ti++) {
                Microsoft::WRL::ComPtr<IMFMediaType> t;
                hrEnum = cand->GetInputAvailableType(0, ti, &t);
                if (FAILED(hrEnum) || !t) break;
                GUID sub = {};
                if (SUCCEEDED(t->GetGUID(MF_MT_SUBTYPE, &sub)) &&
                    sub == MFVideoFormat_NV12) {
                    if (SUCCEEDED(MFCreateMediaType(&inT)) && inT &&
                        FAILED(t->CopyAllItems(inT.Get())))
                        inT.Reset();
                }
                if (inT) break;
            }
            if (!inT) {
                if (FAILED(MFCreateMediaType(&inT)) || !inT) continue;
                inT->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
                inT->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
            }
            MFSetAttributeSize(inT.Get(), MF_MT_FRAME_SIZE, (UINT32)w, (UINT32)h);
            MFSetAttributeRatio(inT.Get(), MF_MT_FRAME_RATE, (UINT32)fps, 1);
            // 颜色语义与 recorder_session bgraToNv12(BT.709 limited)一致;
            // WebmSink Colour 标签同源, 缺省声明会被 MFT 重缩放致色域错配
            inT->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
            inT->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
            inT->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
            inT->SetUINT32(MF_MT_DEFAULT_STRIDE, (UINT32)w);
            inT->SetUINT32(MF_MT_ALL_SAMPLES_INDEPENDENT, 1);
            HRESULT hrIn = cand->SetInputType(0, inT.Get(), 0);

            if (FAILED(hrIn) || FAILED(hrOut)) {
                dbgPrint("[videoenc][enc] AV1 adapter[%d] inst[%u] 协商失败 out=0x%08lX "
                         "inEnum=0x%08lX in=0x%08lX\n",
                         mi, a, (unsigned long)hrOut, (unsigned long)hrEnum,
                         (unsigned long)hrIn);
                continue;
            }

            mft_ = cand.Get();
            dxgiMgr_ = mgrs[mi].Get();  // 会话期持有(MFT 依赖)
            {  // 输出样本所有权(#3001): AV1 硬件实例置位 PROVIDES_SAMPLES
                MFT_OUTPUT_STREAM_INFO osi = {};
                if (SUCCEEDED(mft_->GetOutputStreamInfo(0, &osi))) {
                    outNeedsClientSample_ =
                        !(osi.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES);
                    outBufBytes_ = osi.cbSize ? (size_t)osi.cbSize : 0;
                    outBufAlign_ = osi.cbAlignment;
                }
            }
            selAdapter = mi;
            selQuality = qualityMode;
            selLevel = qLevel;
            ok = true;
        }
    }
    for (UINT32 i = 0; i < n; i++) acts[i]->Release();
    CoTaskMemFree(acts);

    if (!ok) {
        dxgiMgr_.Reset();
        err_ = "AV1 协商失败(无 AV1 编码能力 adapter)";
        if (err) *err = err_;
        dbgPrint("[videoenc][enc] %s (adapters=%d)\n", err_.c_str(), nm);
        return false;
    }

    if (async_ && FAILED(mft_->QueryInterface(IID_PPV_ARGS(&events_))) ) {
        return fail("QueryInterface(IMFMediaEventGenerator)", E_NOINTERFACE);
    }
    mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
    dbgPrint("[videoenc][enc] 硬件AV1编码器就绪 %dx%d@%d %s(等级%d) 映射%dkbps "
             "adapter[%d] (async=%d)\n",
             w, h, fps, selQuality ? "质量模式" : "峰值VBR", selLevel, bitrateKbps,
             selAdapter, async_ ? 1 : 0);
    return true;
}

void MfVideoEncoder::close() {
    if (mft_) {
        mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_STREAMING, 0);
        mft_->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
        mft_.Reset();
    }
    events_.Reset();
    dxgiMgr_.Reset();  // AV1(#2978): MFT 释放后再放 manager
    outScratch_.Reset();
    outNeedsClientSample_ = false;
    outBufBytes_ = 0;
    outBufAlign_ = 0;
    async_ = false;
    inputReady_ = false;
    drainDone_ = false;
}

}  // namespace videoenc

// #10886 GPU直通: 静态D3D设备定义(宿主set_d3d_device写入)
ID3D11Device* videoenc::MfVideoEncoder::s_d3dDevice = nullptr;

