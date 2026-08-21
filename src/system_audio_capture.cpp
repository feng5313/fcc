// ============================================================================
// system_audio_capture.cpp — WASAPI Loopback 系统音频捕获实现
// ============================================================================
#include "system_audio_capture.h"
#include "log.h"   // dbgPrint — #1626: 移入主体, 替代插件 pluginLog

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

    dbgPrint("[系统音频] 捕获线程已启动\n");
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
    // 释放 WASAPI 资源 (幂等: 捕获线程正常退出时已自行释放并置空, 此处为兜底)
    releaseWASAPI();
#endif

    m_ready.store(false);
    dbgPrint("[系统音频] 捕获已停止\n");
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

void SystemAudioCapture::releaseWASAPI() {
    if (m_pAudioClient) {
        auto* ac = (IAudioClient*)m_pAudioClient;
        ac->Stop();  // 停止流 (未启动时 Stop 返回错误但无害)
        ac->Release();
        m_pAudioClient = nullptr;
    }
    if (m_pCaptureClient) {
        ((IAudioCaptureClient*)m_pCaptureClient)->Release();
        m_pCaptureClient = nullptr;
    }
    if (m_pDevice) {
        ((IMMDevice*)m_pDevice)->Release();
        m_pDevice = nullptr;
    }
}

std::wstring SystemAudioCapture::getDefaultEndpointId(void* enumeratorPtr) {
    auto* enumerator = (IMMDeviceEnumerator*)enumeratorPtr;
    IMMDevice* dev = nullptr;
    std::wstring id;
    HRESULT hr = enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &dev);
    if (SUCCEEDED(hr) && dev) {
        LPWSTR idStr = nullptr;   // GetId(LPWSTR*) 由系统分配内存, 须用 CoTaskMemFree 释放
        if (SUCCEEDED(dev->GetId(&idStr)) && idStr) {
            id = std::wstring(idStr);   // 设备实例ID字符串, 用于变更检测
            CoTaskMemFree(idStr);       // 释放 GetId 分配的字符串, 防内存泄漏
            idStr = nullptr;
        }
        dev->Release();
    }
    return id;  // 失败返回空串, 调用方据此跳过本轮检测(不误拆已工作的会话)
}

bool SystemAudioCapture::openLoopback(void* enumeratorPtr) {
    auto* enumerator = (IMMDeviceEnumerator*)enumeratorPtr;

    // 先释放旧会话资源 (幂等, 首次调用时成员为 nullptr 无副作用)
    releaseWASAPI();

    // ---- 1. 获取当前默认音频渲染端点 ----
    IMMDevice* device = nullptr;
    HRESULT hr = enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device);
    if (FAILED(hr) || !device) {
        dbgPrint("[系统音频] 无法获取默认渲染端点 (0x%08X)\n", hr);
        return false;
    }

    // ---- 2. 激活 IAudioClient ----
    IAudioClient* audioClient = nullptr;
    hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void**)&audioClient);
    if (FAILED(hr) || !audioClient) {
        dbgPrint("[系统音频] 无法激活 IAudioClient (0x%08X)\n", hr);
        device->Release();
        return false;
    }

    // ---- 3. 获取设备混音格式 ----
    WAVEFORMATEX* deviceFormat = nullptr;
    hr = audioClient->GetMixFormat(&deviceFormat);
    if (FAILED(hr) || !deviceFormat) {
        dbgPrint("[系统音频] 无法获取设备混音格式 (0x%08X)\n", hr);
        audioClient->Release();
        device->Release();
        return false;
    }

    // 读取设备格式到局部变量, 待 Start 成功后再提交到成员(避免失败时用新设备值污染旧会话状态)
    int fmtSampleRate = deviceFormat->nSamplesPerSec;
    int fmtChannels = deviceFormat->nChannels;
    bool fmtIsFloat = false;
    if (deviceFormat->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) {
        fmtIsFloat = true;
    } else if (deviceFormat->wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
        auto* ext = (WAVEFORMATEXTENSIBLE*)deviceFormat;
        fmtIsFloat = (ext->SubFormat == KSDATAFORMAT_SUBTYPE_IEEE_FLOAT);
    }

    dbgPrint("[系统音频] 设备格式: %dHz, %dch, %s\n",
              fmtSampleRate, fmtChannels, fmtIsFloat ? "float32" : "PCM16");

    // ---- 4. 初始化 Loopback Capture ----
    // AUDCLNT_STREAMFLAGS_LOOPBACK 获取系统输出混音; 轮询模式(无 EVENTCALLBACK)
    hr = audioClient->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK,
                                  10000000, 0, deviceFormat, nullptr);  // 缓冲100ms
    if (FAILED(hr)) {  // 回退: 不指定缓冲时长
        hr = audioClient->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK,
                                      0, 0, deviceFormat, nullptr);
    }
    if (FAILED(hr)) {
        dbgPrint("[系统音频] Initialize 失败 (0x%08X)\n", hr);
        CoTaskMemFree(deviceFormat);
        audioClient->Release();
        device->Release();
        return false;
    }

    // ---- 5. 获取 Capture Client ----
    IAudioCaptureClient* captureClient = nullptr;
    hr = audioClient->GetService(__uuidof(IAudioCaptureClient), (void**)&captureClient);
    if (FAILED(hr) || !captureClient) {
        dbgPrint("[系统音频] 无法获取 IAudioCaptureClient (0x%08X)\n", hr);
        CoTaskMemFree(deviceFormat);
        audioClient->Release();
        device->Release();
        return false;
    }

    // ---- 6. 开始捕获 ----
    hr = audioClient->Start();
    CoTaskMemFree(deviceFormat);  // 格式信息已读入成员, 释放混音格式内存(每条路径恰好一次)
    if (FAILED(hr)) {
        dbgPrint("[系统音频] Start 失败 (0x%08X)\n", hr);
        captureClient->Release();
        audioClient->Release();
        device->Release();
        return false;  // 成员保持 nullptr, 下一轮重试时重新打开
    }

    // 全部成功: 提交格式与COM资源到成员(保证成员与已启动会话严格一致, 供读取循环与stop()/releaseWASAPI()使用)
    m_sampleRate = fmtSampleRate;
    m_nativeChannels = fmtChannels;
    m_isFloat = fmtIsFloat;
    m_pDevice = device;
    m_pAudioClient = audioClient;
    m_pCaptureClient = captureClient;

    dbgPrint("[系统音频] Loopback 捕获已开始 (%dHz, %dch)\n", m_sampleRate, m_nativeChannels);
    return true;
}

void SystemAudioCapture::captureThreadFunc() {
    // COM 初始化 (独立线程需要自己的 STA/MTA)
    HRESULT hrCo = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool coInitialized = SUCCEEDED(hrCo);

    // 设置较低优先级, 避免抢占音频播放线程
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);

    IMMDeviceEnumerator* enumerator = nullptr;
    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                  __uuidof(IMMDeviceEnumerator), (void**)&enumerator);
    if (FAILED(hr) || !enumerator) {
        dbgPrint("[系统音频] 无法创建 IMMDeviceEnumerator (0x%08X)\n", hr);
        if (coInitialized) CoUninitialize();
        m_running.store(false);
        return;
    }

    // ---- 捕获循环 + 默认端点变更检测 + 读取失效自愈 ----
    // 关键修复: WASAPI Loopback 绑定到具体渲染端点。切换系统默认输出设备后旧端点静音,
    // 若不重连则声浪/声场永久失效。本循环提供三重保障:
    //   (1) 每 CHECK_INTERVAL_MS 轮询默认端点ID, 变更/初始打开/失败重试时重建 Loopback;
    //   (2) 重建时重置环形缓冲, 丢弃旧设备残留数据避免污染频谱分析;
    //   (3) 连续读取失败(设备被禁用/拔出但仍为默认, ID不变)时强制重连, 实现自愈。
    constexpr int MAX_FRAMES_PER_PACKET = 4800;   // 每次最多处理帧数(100ms@48kHz)
    float convBuf[MAX_FRAMES_PER_PACKET * 2];      // float32 交错立体声转换缓冲
    const DWORD CHECK_INTERVAL_MS = 500;          // 默认端点变更检测周期
    const int READ_ERR_REOPEN_THRESHOLD = 30;     // 连续读取失败次数阈值(≈150ms)触发强制重连
    DWORD lastCheckTick = 0;                       // =0使首轮立即检测, 之后统一按 CHECK_INTERVAL_MS 节奏
    std::wstring lastDeviceId;                    // 空=尚未建立会话(首轮触发初始打开)
    bool opened = false;
    int readErrStreak = 0;                         // 跨轮累计的连续读取失败计数(成功读取即清零)

    while (m_running.load()) {
        Sleep(5);

        // ---- (1) 定期检测默认渲染端点变更 / 初始打开 / 失败重试 (统一时间门控, 避免高频COM调用) ----
        DWORD nowTick = GetTickCount();
        if ((nowTick - lastCheckTick) >= CHECK_INTERVAL_MS) {
            lastCheckTick = nowTick;
            std::wstring curId = getDefaultEndpointId(enumerator);
            if (!curId.empty() && curId != lastDeviceId) {
                if (!lastDeviceId.empty())
                    dbgPrint("[系统音频] 检测到默认音频输出设备变更，重新连接 Loopback...\n");
                opened = openLoopback(enumerator);   // 内部先 releaseWASAPI() 旧会话再开新会话
                if (opened) {
                    lastDeviceId = curId;            // (2)仅成功后更新ID, 失败则下轮自动重试
                    readErrStreak = 0;               //     +重置环形缓冲:丢弃旧设备残留数据避免污染频谱分析
                    std::lock_guard<std::mutex> lk(m_ringMutex);
                    memset(m_ringBuffer, 0, sizeof(m_ringBuffer));
                    m_ringWritePos = 0;
                    m_ringFilled = 0;
                    m_ready.store(false);
                } else {
                    dbgPrint("[系统音频] Loopback 重连失败, %dms后重试\n", CHECK_INTERVAL_MS);
                }
            }
            // curId为空(COM瞬态错误):跳过本轮,保留现有会话,下轮再查——不误拆已工作的捕获
        }

        if (!opened || !m_pCaptureClient) continue;   // 会话未就绪则等待下一轮

        auto* captureClient = (IAudioCaptureClient*)m_pCaptureClient;

        UINT32 packetLength = 0;
        while (true) {   // 循环读取所有可用数据包
            hr = captureClient->GetNextPacketSize(&packetLength);
            if (FAILED(hr)) { ++readErrStreak; break; }      // 真实错误(客户端失效)才计数
            if (packetLength == 0) break;                     // 暂无数据:正常轮询状态,非错误

            BYTE* pData = nullptr;
            UINT32 numFramesAvailable = 0;
            DWORD flags = 0;
            hr = captureClient->GetBuffer(&pData, &numFramesAvailable, &flags, nullptr, nullptr);
            if (FAILED(hr)) { ++readErrStreak; break; }       // 真实错误才计数

            readErrStreak = 0;                                 // 成功读取:清零连续失败计数

            if (flags & AUDCLNT_BUFFERFLAGS_SILENT) {   // 静音包:跳过(ring buffer保留旧数据即可)
                captureClient->ReleaseBuffer(numFramesAvailable);
                continue;
            }

            if (numFramesAvailable > MAX_FRAMES_PER_PACKET)
                numFramesAvailable = MAX_FRAMES_PER_PACKET;

            int frameCount = (int)numFramesAvailable;   // 格式转换:设备原生格式→float32交错立体声
            int ch = m_nativeChannels;

            if (m_isFloat && ch == 2) {                 // float32立体声:直接拷贝
                memcpy(convBuf, pData, frameCount * 2 * sizeof(float));
            } else if (m_isFloat && ch >= 1) {          // float32多声道→混为立体声
                const float* src = (const float*)pData;
                for (int i = 0; i < frameCount; i++) {
                    float l = src[i * ch];
                    float r = (ch >= 2) ? src[i * ch + 1] : l;
                    convBuf[i * 2] = l;
                    convBuf[i * 2 + 1] = r;
                }
            } else {                                     // PCM16→float32立体声(clamp防溢出)
                const int16_t* src = (const int16_t*)pData;
                for (int i = 0; i < frameCount; i++) {
                    float l = std::clamp((float)src[i * ch] / 32768.0f, -1.0f, 1.0f);
                    float r = std::clamp((float)((ch >= 2) ? src[i * ch + 1] : src[i * ch]) / 32768.0f, -1.0f, 1.0f);
                    convBuf[i * 2] = l;
                    convBuf[i * 2 + 1] = r;
                }
            }

            captureClient->ReleaseBuffer(numFramesAvailable);

            writeToRingBuffer(convBuf, frameCount);   // 写入环形缓冲(内部置 m_ready=true)
        }

        // ---- (3)连续读取失败自愈:设备被禁用/拔出但仍为默认(ID不变)时强制重连 ----
        if (readErrStreak >= READ_ERR_REOPEN_THRESHOLD && m_running.load()) {
            dbgPrint("[系统音频] Loopback持续读取失败(%d次),强制重连\n", readErrStreak);
            readErrStreak = 0;
            opened = openLoopback(enumerator);        // releaseWASAPI()释放已失效客户端并重建新会话
            if (opened) {
                std::lock_guard<std::mutex> lk(m_ringMutex);
                memset(m_ringBuffer, 0, sizeof(m_ringBuffer));
                m_ringWritePos = 0;
                m_ringFilled = 0;
                m_ready.store(false);
            } else {
                opened = false;                        // 重建失败:标记未就绪,交由(1)按500ms节奏重试
            }
        }
    }


    // ---- 清理 ---- releaseWASAPI() 停止并释放当前会话资源 (幂等, stop() 兜底再调一次无害)
    releaseWASAPI();
    enumerator->Release();

    if (coInitialized) CoUninitialize();
    dbgPrint("[系统音频] 捕获线程结束\n");
}


#else // !_WIN32
void SystemAudioCapture::captureThreadFunc() {
    // Non-Windows: no-op
}
#endif
