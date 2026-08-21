#pragma once
// ============================================================================
// system_audio_capture.h — WASAPI Loopback 系统音频捕获
//
// 捕获 Windows 系统默认音频渲染端点（扬声器/耳机）的输出混音，
// 用于声浪/声场系统的实时频谱分析。
//
// 工作流程:
//   1. start(): 后台线程初始化 WASAPI loopback capture
//   2. 捕获线程持续读取系统音频数据 → 转为 float32 交错立体声 → 写入环形缓冲
//   3. 主线程通过 getLatestWindow() 获取最新 N 个采样用于分析
//
// 特性:
//   - 自动适配设备原生采样率（通常 44100/48000）
//   - 输出统一为 float32 交错立体声 (L,R,L,R,...)
//   - 线程安全: 环形缓冲使用 mutex 保护
//   - 自动处理设备变更/格式切换
// ============================================================================
#include <vector>
#include <atomic>
#include <thread>
#include <mutex>
#include <cstdint>
#include <cstring>
#include <string>

// 日志 (#1626: 移入主体, 使用 dbgPrint)
void dbgPrint(const char* fmt, ...);

class SystemAudioCapture {
public:
    SystemAudioCapture();
    ~SystemAudioCapture();

    // 启动捕获
    bool start();

    // 停止捕获
    void stop();

    // 是否正在运行
    bool isRunning() const { return m_running.load(); }

    // 获取采样率
    int getSampleRate() const { return m_sampleRate; }

    // 获取声道数 (始终为2: 立体声)
    int getChannels() const { return 2; }

    // 数据是否就绪 (至少有一帧数据)
    bool isReady() const { return m_ready.load(); }

    // 获取最新的 PCM 窗口数据 (交错 float32 立体声)
    // outPCM: 输出缓冲区, 容量 >= sampleCount
    // sampleCount: 需要的采样数 (每个采样包含2个float: L,R)
    // 返回实际写入的采样数 (可能 < sampleCount 如果缓冲数据不足)
    int getLatestWindow(float* outPCM, int sampleCount);

    // 获取环形缓冲中当前可用的采样数
    int getAvailableSamples() const;

private:
    // WASAPI 捕获线程
    void captureThreadFunc();

    // 将 WASAPI 捕获的数据格式转换并写入环形缓冲
    void writeToRingBuffer(const float* interleaved, int sampleCount);

#ifdef _WIN32
    // ---- WASAPI 设备管理 (仅 Windows) ----
    // 打开当前默认渲染端点并启动 Loopback 捕获 (内部先释放旧资源, 幂等可重入)
    // 成功返回 true 并更新 m_pDevice/m_pAudioClient/m_pCaptureClient/m_sampleRate/
    // m_nativeChannels/m_isFloat; 失败返回 false (成员保持为 nullptr)
    bool openLoopback(void* enumerator);
    // 释放当前持有的 WASAPI COM 资源 (幂等, 可重复调用)
    void releaseWASAPI();
    // 查询当前默认渲染端点的 InterfaceId; 失败返回空串 (调用方据此跳过本轮检测)
    std::wstring getDefaultEndpointId(void* enumerator);
#endif

    // 环形缓冲 (交错 float32: L,R,L,R,...)
    // 容量: ~2秒数据 @48000Hz 立体声 = 48000*2*2 = 192000 floats
    static constexpr int RING_CAPACITY = 192000;
    float m_ringBuffer[RING_CAPACITY] = {};
    int m_ringWritePos = 0;      // 下一个写入位置 (以 float 为单位)
    int m_ringFilled = 0;        // 已填充的 float 数 (<= RING_CAPACITY)
    mutable std::mutex m_ringMutex;

    // 线程控制
    std::thread m_thread;
    std::atomic<bool> m_running{false};
    std::atomic<bool> m_ready{false};

    // 设备格式
    int m_sampleRate = 48000;
    int m_nativeChannels = 2;
    bool m_isFloat = false;        // 设备混音格式是否为 float32 (由 openLoopback 设置)

    // WASAPI 内部状态 (void* 避免 expose COM 接口)
    void* m_pDevice = nullptr;       // IMMDevice*
    void* m_pAudioClient = nullptr;  // IAudioClient*
    void* m_pCaptureClient = nullptr;// IAudioCaptureClient*
};
