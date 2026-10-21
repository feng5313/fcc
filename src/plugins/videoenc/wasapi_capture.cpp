// ============================================================================
// wasapi_capture.cpp — 进程/系统 loopback 音频采集实现
//
// 进程 loopback 模式参考微软 ApplicationLoopback 官方示例:
//   ActivateAudioInterfaceAsync(VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK,
//   AUDIOCLIENT_ACTIVATION_PARAMS{PROCESS_LOOPBACK, 本进程, INCLUDE}) →
//   Initialize(SHARED, LOOPBACK|EVENTCALLBACK) → 事件驱动采集。
// 激活失败(Win10 2004 前等)回退系统 loopback(默认渲染端点, 轮询模式)。
// ============================================================================
// SDK 版本守卫: audioclientactivationparams.h 的进程 loopback 类型仅在
// NTDDI_WIN10_FE(0x0A00000C) 之后定义, 必须在任何 include 前提升。
#undef NTDDI_VERSION
#define NTDDI_VERSION 0x0A00000C
#undef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#include "wasapi_capture.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <atomic>
#include <thread>
#include <vector>

#include <wrl/client.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <audioclientactivationparams.h>
#pragma comment(lib, "mmdevapi")   // ActivateAudioInterfaceAsync

#include "../../log.h"

namespace videoenc {

bool WasapiCapture::queryMixRate(int* rate, int* channels) {
    if (rate) *rate = 48000;
    if (channels) *channels = 2;
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    Microsoft::WRL::ComPtr<IMMDeviceEnumerator> en;
    bool ok = false;
    if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr,
                                   CLSCTX_ALL, IID_PPV_ARGS(&en)))) {
        IMMDevice* dev = nullptr;
        if (SUCCEEDED(en->GetDefaultAudioEndpoint(eRender, eConsole, &dev))) {
            IAudioClient* client = nullptr;
            WAVEFORMATEX* mix = nullptr;
            if (SUCCEEDED(dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL,
                                        nullptr, (void**)&client)) && client) {
                if (SUCCEEDED(client->GetMixFormat(&mix)) && mix) {
                    if (rate) *rate = (int)mix->nSamplesPerSec;
                    if (channels) *channels = (int)mix->nChannels;
                    CoTaskMemFree(mix);
                    ok = true;
                }
                client->Release();
            }
            dev->Release();
        }
    }
    CoUninitialize();
    return ok;
}

struct WasapiCapture::Impl {
    Microsoft::WRL::ComPtr<IAudioClient> client;
    Microsoft::WRL::ComPtr<IAudioCaptureClient> capture;
    HANDLE event = nullptr;   // EVENTCALLBACK 模式
    int channels = 2;
    bool eventMode = false;
    uint64_t framesSoFar = 0;  // 已送出总帧数(时间戳推算)
    std::thread thread;
};

// ---- IActivateAudioInterfaceCompletionHandler (进程 loopback 激活回调) ----
namespace {

class ActivateHandler : public IActivateAudioInterfaceCompletionHandler,
                        public IAgileObject {
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid,
                                             void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) ||
            riid == __uuidof(IActivateAudioInterfaceCompletionHandler) ||
            riid == __uuidof(IAgileObject)) {
            *ppv = static_cast<void*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override {
        return InterlockedIncrement(&ref_);
    }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG r = InterlockedDecrement(&ref_);
        if (!r) delete this;
        return r;
    }
    // 只置事件, 激活结果由等待线程从 op 取出(与官方示例一致)
    HRESULT STDMETHODCALLTYPE ActivateCompleted(
        IActivateAudioInterfaceAsyncOperation*) override {
        if (done_) SetEvent(done_);
        return S_OK;
    }
    void setEvent(HANDLE e) { done_ = e; }

private:
    ~ActivateHandler() = default;
    HANDLE done_ = nullptr;
    ULONG ref_ = 1;
};

}  // namespace

bool WasapiCapture::start(const PcmCb& cb, std::string* err) {
    if (running_.load()) return true;
    cb_ = cb;
    impl_ = new Impl;
    impl_->event = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    bool ok = false;
    // ── 优先: 进程 loopback(仅本进程音频) ──
    {
        ActivateHandler* handler = new ActivateHandler;
        handler->setEvent(impl_->event);
        IActivateAudioInterfaceAsyncOperation* op = nullptr;
        AUDIOCLIENT_ACTIVATION_PARAMS params = {};
        params.ActivationType = AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK;
        params.ProcessLoopbackParams.ProcessLoopbackMode =
            PROCESS_LOOPBACK_MODE_INCLUDE_TARGET_PROCESS_TREE;
        params.ProcessLoopbackParams.TargetProcessId = GetCurrentProcessId();
        PROPVARIANT pv = {};
        pv.vt = VT_BLOB;
        pv.blob.cbSize = sizeof(params);
        pv.blob.pBlobData = (BYTE*)&params;
        ResetEvent(impl_->event);
        HRESULT hr = ActivateAudioInterfaceAsync(
            VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK,
            __uuidof(IAudioClient), &pv, handler, &op);
        if (SUCCEEDED(hr) && op) {
            WaitForSingleObject(impl_->event, 3000);
            HRESULT hrAct = E_FAIL;
            IUnknown* unk = nullptr;
            if (SUCCEEDED(op->GetActivateResult(&hrAct, &unk)) &&
                SUCCEEDED(hrAct) && unk) {
                IAudioClient* client = nullptr;
                if (SUCCEEDED(unk->QueryInterface(__uuidof(IAudioClient),
                                                  (void**)&client))) {
                    impl_->client = client;
                    client->Release();  // ComPtr 持有
                    impl_->eventMode = true;
                    mode_ = "process-loopback";
                    ok = true;
                }
                unk->Release();
            }
            op->Release();
        }
        handler->Release();
        dbgPrint("[videoenc][audio] %s\n",
                 ok ? "进程loopback激活成功" : "进程loopback不可用,回退系统loopback");
    }

    // ── 回退: 系统 loopback(默认渲染端点) ──
    if (!ok) {
        impl_->client.Reset();
        Microsoft::WRL::ComPtr<IMMDeviceEnumerator> en;
        if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr,
                                       CLSCTX_ALL,
                                       IID_PPV_ARGS(&en)))) {
            IMMDevice* dev = nullptr;
            if (SUCCEEDED(en->GetDefaultAudioEndpoint(eRender, eConsole,
                                                      &dev))) {
                IAudioClient* client = nullptr;
                if (SUCCEEDED(dev->Activate(__uuidof(IAudioClient),
                                            CLSCTX_ALL, nullptr,
                                            (void**)&client))) {
                    impl_->client = client;
                    client->Release();
                    mode_ = "system-loopback";
                    ok = true;
                }
                dev->Release();
            }
        }
        if (!ok) {
            if (err) *err = "no audio capture device";
            return false;
        }
    }

    // ── 混音格式: 官方 ApplicationLoopback 做法 — 从默认渲染端点取(进程
    //    loopback 的 IAudioClient::GetMixFormat 运行失败), 仅用于 Initialize ──
    WAVEFORMATEX* mix = nullptr;
    {
        Microsoft::WRL::ComPtr<IMMDeviceEnumerator> en;
        Microsoft::WRL::ComPtr<IMMDevice> dev;
        if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr,
                                       CLSCTX_ALL, IID_PPV_ARGS(&en))) &&
            SUCCEEDED(en->GetDefaultAudioEndpoint(eRender, eConsole, &dev)) &&
            dev) {
            IAudioClient* ac = nullptr;
            if (SUCCEEDED(dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL,
                                        nullptr, (void**)&ac)) && ac) {
                HRESULT hrm = ac->GetMixFormat(&mix);
                if (FAILED(hrm)) {
                    char b[96];
                    snprintf(b, sizeof(b), "endpoint GetMixFormat: 0x%08lX",
                             (unsigned long)hrm);
                    dbgPrint("[videoenc][audio] %s\n", b);
                    if (err && err->empty()) *err = b;
                }
                ac->Release();
            } else {
                if (err && err->empty()) *err = "endpoint activate failed";
            }
        }
    }
    if (!mix) {
        if (err) *err = "endpoint GetMixFormat failed";
        return false;
    }
    rate_ = (int)mix->nSamplesPerSec;
    impl_->channels = mix->nChannels;

    // ── 初始化: 进程loopback要求 EVENTCALLBACK; 系统loopback轮询 ──
    REFERENCE_TIME bufDur = impl_->eventMode ? 200000 : 1000000;  // 20/100ms
    DWORD flags = AUDCLNT_STREAMFLAGS_LOOPBACK;
    if (impl_->eventMode) flags |= AUDCLNT_STREAMFLAGS_EVENTCALLBACK;
    HRESULT hr = impl_->client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags,
                                           bufDur, 0, mix, nullptr);
    if (FAILED(hr) && impl_->eventMode) {
        // 个别驱动不接受事件模式 → 退轮询
        flags &= ~AUDCLNT_STREAMFLAGS_EVENTCALLBACK;
        impl_->eventMode = false;
        hr = impl_->client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags,
                                       1000000, 0, mix, nullptr);
    }
    if (FAILED(hr)) {
        char buf[128];
        snprintf(buf, sizeof(buf), "IAudioClient::Initialize: 0x%08lX",
                 (unsigned long)hr);
        if (err) *err = buf;
        CoTaskMemFree(mix);
        return false;
    }
    if (impl_->eventMode &&
        FAILED(impl_->client->SetEventHandle(impl_->event))) {
        impl_->eventMode = false;
    }
    hr = impl_->client->GetService(__uuidof(IAudioCaptureClient),
                                   (void**)&impl_->capture);
    if (FAILED(hr)) {
        CoTaskMemFree(mix);
        if (err) *err = "GetService(IAudioCaptureClient) failed";
        return false;
    }
    impl_->client->Start();
    CoTaskMemFree(mix);

    running_ = true;
    impl_->thread = std::thread(&WasapiCapture::threadLoop, this);
    dbgPrint("[videoenc][audio] 采集启动 %s rate=%d ch=%d event=%d\n",
             mode_.c_str(), rate_, impl_->channels, impl_->eventMode ? 1 : 0);
    return true;
}

void WasapiCapture::threadLoop() {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    std::vector<float> stereo;
    std::vector<float> silence;
    while (running_.load()) {
        if (impl_->eventMode)
            WaitForSingleObject(impl_->event, 200);
        else
            Sleep(10);

        UINT32 pending = 0;
        if (FAILED(impl_->capture->GetNextPacketSize(&pending))) break;
        while (pending > 0 && running_.load()) {
            BYTE* data = nullptr;
            UINT32 frames = 0;
            DWORD flags = 0;
            if (FAILED(impl_->capture->GetBuffer(&data, &frames, &flags,
                                                 nullptr, nullptr)))
                break;
            if (frames > 0) {
                int64_t ts = (int64_t)((double)impl_->framesSoFar *
                                       10000000.0 / rate_);
                if (data && !(flags & AUDCLNT_BUFFERFLAGS_SILENT)) {
                    // 混音格式 float32 交错 → 立体声
                    const float* src = (const float*)data;
                    if (impl_->channels == 2) {
                        stereo.assign(src, src + (size_t)frames * 2);
                        if (cb_) cb_(stereo.data(), frames, ts);
                    } else {
                        stereo.resize((size_t)frames * 2);
                        int ch = impl_->channels;
                        for (UINT32 i = 0; i < frames; i++) {
                            float l = 0.f, r = 0.f;
                            int nl = 0, nr = 0;
                            for (int c = 0; c < ch; c++) {
                                float v = src[(size_t)i * ch + c];
                                if (c & 1) { r += v; nr++; }
                                else       { l += v; nl++; }
                            }
                            stereo[(size_t)i * 2] = nl ? l / nl : 0.f;
                            stereo[(size_t)i * 2 + 1] = nr ? r / nr : 0.f;
                        }
                        if (cb_) cb_(stereo.data(), frames, ts);
                    }
                } else {
                    // 静音块: 送零样本保持音轨时间连续
                    silence.assign((size_t)frames * 2, 0.f);
                    if (cb_) cb_(silence.data(), frames, ts);
                }
                impl_->framesSoFar += frames;
                framesOut_.store(impl_->framesSoFar);
            }
            impl_->capture->ReleaseBuffer(frames);
            if (FAILED(impl_->capture->GetNextPacketSize(&pending))) break;
        }
    }
    if (impl_->client) impl_->client->Stop();
    CoUninitialize();
    dbgPrint("[videoenc][audio] 采集线程退出 (累计 %llu 帧 ≈ %.1fs)\n",
             (unsigned long long)impl_->framesSoFar,
             (double)impl_->framesSoFar / rate_);
}

void WasapiCapture::stop() {
    if (!running_.exchange(false)) return;
    if (impl_) {
        if (impl_->thread.joinable()) impl_->thread.join();
        impl_->capture.Reset();
        impl_->client.Reset();
        if (impl_->event) {
            CloseHandle(impl_->event);
            impl_->event = nullptr;
        }
        delete impl_;
        impl_ = nullptr;
    }
}

}  // namespace videoenc
