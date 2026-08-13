// ============================================================================
// system_audio_capture.cpp — WASAPI Loopback 系统音频捕获实现
// ============================================================================
#include "system_audio_capture.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <functiondiscoverykeys_devpkey.h>

#pragma comment(lib, "ole32.lib")
#endif

#include <cmath>
#include <algorithm>

SystemAudioCapture::SystemAudioCapture() {
    memset(m_ringBuffer, 0, sizeof(m_ringBuffer));
}

SystemAudioCapture::~SystemAudioCapture() {
    stop();
}

bool SystemAudioCapture::start() {
#ifdef _WIN32
    if (m_running.load()) return true;

    // COM 初始化 (捕获线程独立初始化)
    // 实际的 COM 初始化在 captureThreadFunc 中完成

    m_ready.store(false);
    m_ringWritePos = 0;
    m_ringFilled = 0;

    m_running.store(true);
    m_thread = std::thread(&SystemAudioCapture::captureThreadFunc, this);

    pluginLog("[系统音频] 捕获线程已启动\n");
    return true;
#else
    return false;
#endif
}

void SystemAudioCapture::stop() {
    if (!m_running.load()) return;

    m_running.store(false);
    if (m_thread.joinable()) m_thread.join();

#ifdef _WIN32
    // 释放 WASAPI 资源
    if (m_pCaptureClient) {
        ((IAudioCaptureClient*)m_pCaptureClient)->Release();
        m_pCaptureClient = nullptr;
    }
    if (m_pAudioClient) {
        ((IAudioClient*)m_pAudioClient)->Release();
        m_pAudioClient = nullptr;
    }
    if (m_pDevice) {
        ((IMMDevice*)m_pDevice)->Release();
        m_pDevice = nullptr;
    }
#endif

    m_ready.store(false);
    pluginLog("[系统音频] 捕获已停止\n");
}

void SystemAudioCapture::writeToRingBuffer(const float* interleaved, int sampleCount) {
    // sampleCount = 采样帧数 (每帧2个float: L,R)
    // 总 float 数 = sampleCount * 2
    int totalFloats = sampleCount * 2;

    std::lock_guard<std::mutex> lock(m_ringMutex);

    if (totalFloats >= RING_CAPACITY) {
        // 数据比环形缓冲还大: 只保留最后 RING_CAPACITY 个 float
        int offset = totalFloats - RING_CAPACITY;
        memcpy(m_ringBuffer, interleaved + offset, RING_CAPACITY * sizeof(float));
        m_ringWritePos = 0;
        m_ringFilled = RING_CAPACITY;
    } else {
        int remaining = RING_CAPACITY - m_ringWritePos;
        if (totalFloats <= remaining) {
            memcpy(m_ringBuffer + m_ringWritePos, interleaved, totalFloats * sizeof(float));
        } else {
            // 环形绕回
            memcpy(m_ringBuffer + m_ringWritePos, interleaved, remaining * sizeof(float));
            memcpy(m_ringBuffer, interleaved + remaining, (totalFloats - remaining) * sizeof(float));
        }
        m_ringWritePos = (m_ringWritePos + totalFloats) % RING_CAPACITY;
        m_ringFilled = std::min(m_ringFilled + totalFloats, RING_CAPACITY);
    }

    m_ready.store(true);
}

int SystemAudioCapture::getAvailableSamples() const {
    std::lock_guard<std::mutex> lock(m_ringMutex);
    return m_ringFilled / 2;  // 每帧2个float
}

int SystemAudioCapture::getLatestWindow(float* outPCM, int sampleCount) {
    int totalFloats = sampleCount * 2;

    std::lock_guard<std::mutex> lock(m_ringMutex);

    int available = m_ringFilled;
    int toRead = std::min(totalFloats, available);
    if (toRead <= 0) return 0;

    // 从环形缓冲读取最新的 toRead 个 float
    // 最新数据结束位置 = m_ringWritePos (写入位置 = 下一个可写位置)
    // 最新数据开始位置 = m_ringWritePos - toRead (可能为负, 需绕回)
    int readEnd = m_ringWritePos;  // 不含此位置
    int readStart = readEnd - toRead;
    if (readStart < 0) {
        // 跨环形边界: 分两段拷贝
        readStart += RING_CAPACITY;
        int firstPart = RING_CAPACITY - readStart;
        memcpy(outPCM, m_ringBuffer + readStart, firstPart * sizeof(float));
        int secondPart = toRead - firstPart;
        memcpy(outPCM + firstPart, m_ringBuffer, secondPart * sizeof(float));
    } else {
        memcpy(outPCM, m_ringBuffer + readStart, toRead * sizeof(float));
    }

    // 如果不足 totalFloats, 尾部补零
    if (toRead < totalFloats) {
        memset(outPCM + toRead, 0, (totalFloats - toRead) * sizeof(float));
    }

    return toRead / 2;  // 返回采样帧数
}

#ifdef _WIN32

void SystemAudioCapture::captureThreadFunc() {
    // COM 初始化 (独立线程需要自己的 STA/MTA)
    HRESULT hrCo = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool coInitialized = SUCCEEDED(hrCo);

    // 设置较低优先级, 避免抢占音频播放线程
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);

    // ---- 1. 获取默认音频渲染端点 ----
    IMMDeviceEnumerator* enumerator = nullptr;
    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                  __uuidof(IMMDeviceEnumerator), (void**)&enumerator);
    if (FAILED(hr) || !enumerator) {
        pluginLog("[系统音频] 无法创建 IMMDeviceEnumerator (0x%08X)\n", hr);
        if (coInitialized) CoUninitialize();
        m_running.store(false);
        return;
    }

    IMMDevice* device = nullptr;
    hr = enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device);
    if (FAILED(hr) || !device) {
        pluginLog("[系统音频] 无法获取默认渲染端点 (0x%08X)\n", hr);
        enumerator->Release();
        if (coInitialized) CoUninitialize();
        m_running.store(false);
        return;
    }
    m_pDevice = device;

    // ---- 2. 激活 IAudioClient ----
    IAudioClient* audioClient = nullptr;
    hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void**)&audioClient);
    if (FAILED(hr) || !audioClient) {
        pluginLog("[系统音频] 无法激活 IAudioClient (0x%08X)\n", hr);
        device->Release();
        m_pDevice = nullptr;
        enumerator->Release();
        if (coInitialized) CoUninitialize();
        m_running.store(false);
        return;
    }
    m_pAudioClient = audioClient;

    // ---- 3. 获取设备混音格式 ----
    WAVEFORMATEX* deviceFormat = nullptr;
    hr = audioClient->GetMixFormat(&deviceFormat);
    if (FAILED(hr) || !deviceFormat) {
        pluginLog("[系统音频] 无法获取设备混音格式 (0x%08X)\n", hr);
        audioClient->Release();
        m_pAudioClient = nullptr;
        device->Release();
        m_pDevice = nullptr;
        enumerator->Release();
        if (coInitialized) CoUninitialize();
        m_running.store(false);
        return;
    }

    m_sampleRate = deviceFormat->nSamplesPerSec;
    m_nativeChannels = deviceFormat->nChannels;
    bool isFloat = false;

    // 检查是否为 float 格式
    if (deviceFormat->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) {
        isFloat = true;
    } else if (deviceFormat->wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
        auto* ext = (WAVEFORMATEXTENSIBLE*)deviceFormat;
        isFloat = (ext->SubFormat == KSDATAFORMAT_SUBTYPE_IEEE_FLOAT);
    }

    pluginLog("[系统音频] 设备格式: %dHz, %dch, %s\n",
              m_sampleRate, m_nativeChannels, isFloat ? "float32" : "PCM16");

    // ---- 4. 初始化 Loopback Capture ----
    // 使用 AUDCLNT_STREAMFLAGS_LOOPBACK 获取系统输出混音
    // 不使用 EVENTCALLBACK (loopback 轮询模式, 避免需要 SetEventHandle)
    // 缓冲时长: 100ms (hnsDuration = 1ms * 100)
    hr = audioClient->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                  AUDCLNT_STREAMFLAGS_LOOPBACK,
                                  10000000, 0, deviceFormat, nullptr);

    if (FAILED(hr)) {
        // 回退: 不指定缓冲时长
        hr = audioClient->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                      AUDCLNT_STREAMFLAGS_LOOPBACK,
                                      0, 0, deviceFormat, nullptr);
    }

    if (FAILED(hr)) {
        pluginLog("[系统音频] Initialize 失败 (0x%08X)\n", hr);
        CoTaskMemFree(deviceFormat);
        audioClient->Release();
        m_pAudioClient = nullptr;
        device->Release();
        m_pDevice = nullptr;
        enumerator->Release();
        if (coInitialized) CoUninitialize();
        m_running.store(false);
        return;
    }

    // ---- 5. 获取 Capture Client ----
    IAudioCaptureClient* captureClient = nullptr;
    hr = audioClient->GetService(__uuidof(IAudioCaptureClient), (void**)&captureClient);
    if (FAILED(hr) || !captureClient) {
        pluginLog("[系统音频] 无法获取 IAudioCaptureClient (0x%08X)\n", hr);
        CoTaskMemFree(deviceFormat);
        audioClient->Release();
        m_pAudioClient = nullptr;
        device->Release();
        m_pDevice = nullptr;
        enumerator->Release();
        if (coInitialized) CoUninitialize();
        m_running.store(false);
        return;
    }
    m_pCaptureClient = captureClient;

    // ---- 6. 开始捕获 ----
    hr = audioClient->Start();
    if (FAILED(hr)) {
        pluginLog("[系统音频] Start 失败 (0x%08X)\n", hr);
        captureClient->Release();
        m_pCaptureClient = nullptr;
        CoTaskMemFree(deviceFormat);
        audioClient->Release();
        m_pAudioClient = nullptr;
        device->Release();
        m_pDevice = nullptr;
        enumerator->Release();
        if (coInitialized) CoUninitialize();
        m_running.store(false);
        return;
    }

    pluginLog("[系统音频] Loopback 捕获已开始 (%dHz, %dch)\n", m_sampleRate, m_nativeChannels);

    // ---- 7. 捕获循环 ----
    // 转换缓冲: 将任意格式/声道转为 float32 交错立体声
    // 每次最多处理 4800 帧 (100ms @48000Hz)
    constexpr int MAX_FRAMES_PER_PACKET = 4800;
    float convBuf[MAX_FRAMES_PER_PACKET * 2];  // 立体声 float32

    while (m_running.load()) {
        // 等待数据可用 (短睡眠减少 CPU)
        Sleep(5);

        UINT32 packetLength = 0;
        // 循环读取所有可用数据包
        while (true) {
            hr = captureClient->GetNextPacketSize(&packetLength);
            if (FAILED(hr) || packetLength == 0) break;

            BYTE* pData = nullptr;
            UINT32 numFramesAvailable = 0;
            DWORD flags = 0;
            hr = captureClient->GetBuffer(&pData, &numFramesAvailable, &flags, nullptr, nullptr);
            if (FAILED(hr)) break;

            if (flags & AUDCLNT_BUFFERFLAGS_SILENT) {
                // 静音包: 写入零
                captureClient->ReleaseBuffer(numFramesAvailable);
                continue;
            }

            if (numFramesAvailable > MAX_FRAMES_PER_PACKET)
                numFramesAvailable = MAX_FRAMES_PER_PACKET;

            // 格式转换: 设备原生格式 → float32 交错立体声
            int frameCount = (int)numFramesAvailable;
            int ch = m_nativeChannels;

            if (isFloat && ch == 2) {
                // 最理想情况: float32 立体声, 直接拷贝
                memcpy(convBuf, pData, frameCount * 2 * sizeof(float));
            } else if (isFloat && ch >= 1) {
                // float32 多声道 → 混为立体声
                const float* src = (const float*)pData;
                for (int i = 0; i < frameCount; i++) {
                    float l = src[i * ch];
                    float r = (ch >= 2) ? src[i * ch + 1] : l;
                    convBuf[i * 2] = l;
                    convBuf[i * 2 + 1] = r;
                }
            } else {
                // PCM16 → float32 立体声
                const int16_t* src = (const int16_t*)pData;
                for (int i = 0; i < frameCount; i++) {
                    float l = (float)src[i * ch] / 32768.0f;
                    float r = (ch >= 2) ? (float)src[i * ch + 1] / 32768.0f : l;
                    convBuf[i * 2] = l;
                    convBuf[i * 2 + 1] = r;
                }
            }

            captureClient->ReleaseBuffer(numFramesAvailable);

            // 写入环形缓冲
            writeToRingBuffer(convBuf, frameCount);
        }
    }

    // ---- 8. 清理 ----
    audioClient->Stop();
    CoTaskMemFree(deviceFormat);

    captureClient->Release();
    m_pCaptureClient = nullptr;
    audioClient->Release();
    m_pAudioClient = nullptr;
    device->Release();
    m_pDevice = nullptr;
    enumerator->Release();

    if (coInitialized) CoUninitialize();
    pluginLog("[系统音频] 捕获线程结束\n");
}

#else // !_WIN32
void SystemAudioCapture::captureThreadFunc() {
    // Non-Windows: no-op
}
#endif
