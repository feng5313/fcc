// ============================================================================
// mf_video_encoder.h — Media Foundation 视频编码器 (H.264/HEVC/AV1)
//
// AV1(codec=2, #2978): MFVideoFormat_AV1 输出 = AV1 OBU temporal unit, 由
// WebmSink 封装进 WebM(V_AV1); 无系统软编 MFT, 同 HEVC 仅硬件。
//
// 硬件 MFT(MFT_ENUM_FLAG_HARDWARE) 优先: NVIDIA NVENC / Intel QSV / AMD AMF。
// H.264 硬件枚举为空时回退系统软件编码 MFT(SYNCMFT|LOCALMFT, 如
// "Microsoft H264 Video Encoder") — 无任何硬件编码器的机器(国产卡/纯核显
// 无 MFT 注册)录制仍可用(CPU 编码, 帧率受 CPU 限制)。HEVC 无系统软编, 仅硬件。
// 系统内存 NV12 输入。⚠ 不注入 D3D device manager(SET_D3D_MANAGER):
// 实测注入后 NVIDIA MFT 色度损坏(U==V), 故 GPU 帧走主线程 staging 回读
// (recorder_session.submitVideoTexture) → 内存NV12 → submitNV12。
//
// 异步 MFT 事件泵驱动: METransformNeedInput → 允许 ProcessInput,
// METransformHaveOutput → ProcessOutput 取样本回调。同步 MFT(系统软编)直投/轮询。
// ============================================================================
#pragma once
#include <stdint.h>
#include <stdio.h>
#include <string>
#include <utility>
#include <wrl/client.h>

// MF 类型必须在命名空间外真实 include(前向声明会产生命名空间级同名类型冲突)
#include <windows.h>
#include <mfapi.h>
#include <mfobjects.h>
#include <mftransform.h>
#include <mfidl.h>
#include <mferror.h>   // MF_E_NO_EVENTS_AVAILABLE / MF_E_TRANSFORM_NEED_MORE_INPUT
#include <d3d11.h>     // #10886 GPU直通(ID3D11Device/ID3D11Texture2D)
#include <d3d10.h>     // ID3D10Multithread(设备多线程保护)

namespace videoenc {

class MfVideoEncoder {
public:
    // codec: 0=H.264 1=HEVC 2=AV1(WebM 容器, #2978); w/h 须为偶数; fps 名义帧率
    // bitrateKbps: 分辨率×质量自动映射的码率; quality: 1..100(AV1 质量模式等级)
    bool init(int codec, int w, int h, int fps, int bitrateKbps, int gopFrames,
              int quality, std::string* err);
    void close();

    bool ok() const { return mft_ != nullptr; }
    bool failed() const { return !err_.empty(); }
    const std::string& error() const { return err_; }

    // 异步 MFT: 是否已收到 NeedInput(可投帧); 同步 MFT 恒 true
    bool canSubmit() const { return !async_ || inputReady_; }

    // 紧凑 NV12 (stride=w): Y 平面 w*h + UV 交错 w*h/2
    // ts100ns: 相对录制开始的 100ns 单位时间戳
    bool submitNV12(const uint8_t* nv12, size_t len, int64_t ts100ns);

    // ── 宿主D3D设备(set_d3d_device传入; NV12纹理GPU回读用) ──
    // ⚠ 永不注入 MFT_MESSAGE_SET_D3D_MANAGER: 实测(RTX2080Ti/NV MFT)
    // 注入后色度平面损坏(U==V, 纹理/内存两输入皆损), 不注入则颜色正确。
    // GPU帧经 submitVideoTexture 主线程staging回读为内存NV12后走 submitNV12。
    static struct ID3D11Device* s_d3dDevice;

    // ── #10886 多GPU自动利用 ──
    // 选中MFT实例属另一GPU(与s_d3dDevice不同adapter)=true: 跨adapter无法零
    // 拷贝(NV驱动实测拒绝NV12共享纹理创建), 不注入device manager→MFT系统
    // 内存输入, 宿主走 submit_video_frame CPU回读路径
    bool crossAdapter() const { return crossAdapter_; }

    // 等待输入许可(异步 MFT 盲喂返回 MF_E_NOTACCEPTING — NVIDIA 实测),
    // 期间持续泵事件; maxMs 上限。同步 MFT 恒 true。
    // onSample: 等待期间到达的输出样本必须交付(不得丢弃, 否则丢帧)。
    template <typename F>
    bool waitInput(int maxMs, F&& onSample) {
        if (!mft_) return false;
        if (!async_) return true;  // 同步 MFT 随时可投
        const ULONGLONG t0 = GetTickCount64();
        for (;;) {
            if (inputReady_) return true;
            if (GetTickCount64() - t0 > (ULONGLONG)maxMs) {
                err_ = "waitInput timeout";
                return false;
            }
            // 事件驱动: NeedInput 由泵置位; 输出样本即时交付回调
            if (!pump(std::forward<F>(onSample))) return false;
            Sleep(2);
        }
    }

    // 事件泵一拍: 处理待处理事件, 编码输出样本经 onSample 送出
    // (IMFSample* 由泵负责 Release, 回调内只读)。
    // onSample 返回 false 时中止并置错。返回 false = 会话错误。
    template <typename F>
    bool pump(F&& onSample) {
        if (!mft_) return false;
        if (!async_) return true;  // 同步 MFT 输出在 drain 里轮询
        for (;;) {
            MediaEventType type = {};
            IMFMediaEvent* ev = nullptr;
            HRESULT hr = events_->GetEvent(MF_EVENT_FLAG_NO_WAIT, &ev);
            if (hr == MF_E_NO_EVENTS_AVAILABLE) return true;
            if (FAILED(hr) || !ev) {
                setErrHr("GetEvent", hr);
                return false;
            }
            ev->GetType(&type);
            ev->Release();
            if (type == METransformNeedInput) {
                inputReady_ = true;
                continue;
            }
            if (type == METransformHaveOutput) {
                MFT_OUTPUT_DATA_BUFFER od = {};
                od.dwStreamID = 0;
                DWORD status = 0;
                HRESULT hr2 = mft_->ProcessOutput(0, 1, &od, &status);
                if (hr2 == MF_E_TRANSFORM_NEED_MORE_INPUT) continue;
                if (FAILED(hr2)) {
                    setErrHr("ProcessOutput", hr2);
                    return false;
                }
                IMFSample* s = od.pSample;  // 异步 MFT 自分配样本
                if (s) {
                    bool keep = onSample(s);
                    s->Release();
                    if (!keep) return false;
                }
                continue;
            }
            if (type == METransformDrainComplete) {
                drainDone_ = true;
                continue;
            }
            // 其余事件(流标记等)忽略
        }
    }

    // 排空: 发 CMD_DRAIN 后取出全部剩余输出(异步=泵至 DrainComplete,
    // 同步=轮询 ProcessOutput)。onSample 同上。
    template <typename F>
    bool drain(F&& onSample) {
        if (!mft_) return false;
        mft_->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0);
        drainDone_ = false;
        const ULONGLONG t0 = GetTickCount64();
        for (;;) {
            if (async_) {
                if (!pump(onSample)) return false;
                if (drainDone_) return true;
            } else {
                MFT_OUTPUT_DATA_BUFFER od = {};
                od.dwStreamID = 0;
                DWORD status = 0;
                HRESULT hr = mft_->ProcessOutput(0, 1, &od, &status);
                if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) return true;
                if (FAILED(hr)) {
                    setErrHr("ProcessOutput(drain)", hr);
                    return false;
                }
                IMFSample* s = od.pSample;
                if (s) {
                    bool keep = onSample(s);
                    s->Release();
                    if (!keep) return false;
                }
            }
            if (GetTickCount64() - t0 > 5000) {  // 硬件卡死保护
                err_ = "drain timeout";
                return false;
            }
            Sleep(1);
        }
    }

private:
    void setErrHr(const char* what, HRESULT hr) {
        char buf[160];
        snprintf(buf, sizeof(buf), "%s: 0x%08lX", what, (unsigned long)hr);
        err_ = buf;
    }

    // codec=2(AV1/WebM)专用初始化(#2978): 实测 NVIDIA AV1 Encoder MFT
    // ①必须注入 DXGI device manager(MFSTARTUP_FULL 下未注入 →
    //   SetOutputType=MF_E_UNSUPPORTED_D3D_TYPE 0xC00D6D76)
    // ②仅 AV1 编码能力 adapter 的 device 可用(本机=adapter[1], 逐 adapter
    //   试协商自动选定)
    // ③注入后输入类型可协商, 系统内存 NV12 样本照常喂入出 AV1 OBU TU
    //   (与 H.264/HEVC "注入致色度损坏"不同, AV1 必须注入)
    bool initAv1(int w, int h, int fps, int bitrateKbps, int gopFrames,
                 int quality, std::string* err);

    // #10886 多GPU: 选择块按activation属性LUID判定编码器归属adapter
    bool crossAdapter_ = false;
    bool softEnc_ = false;      // 系统软件编码 MFT 回退(硬件枚举为空时)
    int selLuidHi_ = 0;        // 选中MFT instance的adapter LUID(init记录)
    unsigned selLuidLo_ = 0;
    bool haveSelLuid_ = false;

    Microsoft::WRL::ComPtr<IMFTransform> mft_;
    Microsoft::WRL::ComPtr<IMFMediaEventGenerator> events_;
    // AV1(#2978): 协商成功的 adapter 的 DXGI device manager(MFT 持有引用,
    // 会话期内必须存活; close() 释放)
    Microsoft::WRL::ComPtr<IMFDXGIDeviceManager> dxgiMgr_;
    bool async_ = false;
    bool inputReady_ = false;  // 异步 MFT 收到 NeedInput
    bool drainDone_ = false;
    int w_ = 0, h_ = 0;
    std::string err_;
};

}  // namespace videoenc
