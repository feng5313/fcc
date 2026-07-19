#pragma once
// ============================================================================
// airwave.h — 音乐实时音频驱动的声浪系统
//
// 工作流程:
//   1. 后台线程异步解码完整音频为单声道 float32 PCM (使用 ffmpeg.exe 或 mpv)
//   2. PCM 数据上传到 GPU (DX11 StructuredBuffer)
//   3. 每帧 GPU compute shader 分析当前播放位置的频段能量 + 节拍检测
//   4. 根据分析结果计算声浪力度 U (节拍/高潮/重低音爆发/背景扰动)
//   5. 通过 host API physics_set_direct_wind 施加力到柔体
//
// 触发类型:
//   - 节拍点 (beat):     微风力度 × airwaveBeatMult (默认20)
//   - 高潮点 (climax):   微风力度 × airwaveClimaxMult (默认100)
//   - 重低音爆发 (bass): 微风力度 × airwaveBassMult (默认500)
//   - 背景扰动 (idle):   微风力度 × airwaveIdleMult (默认2)
// ============================================================================
#include <string>
#include <vector>
#include <atomic>
#include <thread>
#include <mutex>
#include <cstdint>
#include <functional>

// Plugin logging function (defined in mpv_plugin_impl.cpp)
extern void pluginLog(const char* fmt, ...);

// Windows DX11 前向声明
struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11Buffer;
struct ID3D11ComputeShader;
struct ID3D11ShaderResourceView;
struct ID3D11UnorderedAccessView;

namespace airwave {

// ---- 分析结果 (每帧由 GPU 回读) ----
struct AnalysisResult {
    float bassEnergy = 0;       // 低频能量 (20-250Hz)
    float midEnergy = 0;        // 中频能量 (250-4000Hz)
    float trebleEnergy = 0;     // 高频能量 (4000-20000Hz)
    float totalEnergy = 0;      // 总能量
    float bassDerivative = 0;   // 低频能量变化率 (用于节拍检测)
    int   beatFlag = 0;         // 节拍标志 (1=当前帧有节拍)
    int   bassBurstFlag = 0;    // 重低音爆发标志
    int   climaxFlag = 0;       // 高潮标志
    float intensity = 0;        // 综合声浪强度 (0~1)
};

// ---- 声浪事件类型 ----
enum class EventType {
    Idle = 0,       // 背景扰动
    Beat = 1,       // 节拍点
    Climax = 2,     // 高潮点
    BassBurst = 3,  // 重低音爆发
};

// ---- 声浪系统核心类 ----
class AirWaveSystem {
public:
    AirWaveSystem();
    ~AirWaveSystem();

    // 初始化 (获取 DX11 device/context)
    void init(void* dx11Device, void* dx11Context);

    // 设置 host API 回调
    void setHostApi(const void* hostApi);

    // 加载音乐文件 (启动后台解码线程)
    void loadMusic(const std::string& path);

    // 每帧更新 (在 plugin update 回调中调用)
    // playbackPos: 当前播放位置 (秒)
    // dt: 帧间隔 (秒)
    void update(double playbackPos, float dt);

    // 清理
    void shutdown();

    // 恢复布料override (非音乐模式/暂停时调用)
    void restoreClothOverride();

    // ---- 配置 ----
    void setEnabled(bool enabled);
    bool isEnabled() const { return m_enabled; }
    
    void setMultipliers(float beat, float climax, float bass, float idle);
    
    // 设置基础风力 (来自 config windForceMax × forceFactor)
    void setBaseWindForce(float force) { m_baseWindForce = force; }
    
    // 设置声浪总体参数
    void setVolume(float vol) { m_volume = vol; }
    void setDuration(float dur) { m_duration = dur; }
    void setWavelength(float wl) { m_wavelength = wl; }
    void setFrequency(float freq) { m_frequency = freq; }
    void setDirection(float dir) { m_direction = dir; }

    // 获取当前分析结果 (供 UI 显示)
    AnalysisResult getAnalysis() const;

    // 获取当前事件类型
    EventType getCurrentEvent() const { return m_currentEvent; }

    // 获取当前力度倍率
    float getCurrentMultiplier() const { return m_currentMult; }

    // ---- 实时监控数据 (供声浪面板绘制曲线) ----
    static constexpr int HISTORY_LEN = 256;
    const float* getBassHistory() const { return m_bassHist; }
    const float* getForceHistory() const { return m_forceHist; }
    const float* getIntensityHistory() const { return m_intensityHist; }
    int getHistoryCount() const { return HISTORY_LEN; }
    int getHistoryOffset() const { return m_histOffset; }
    float getCurrentForceMag() const { return std::abs(m_forceDecayX) + std::abs(m_forceDecayY); }

    // PCM 是否已就绪
    bool isPCMReady() const { return m_pcmReady; }
    
    // PCM 待上传标记 (主线程检测)
    bool needGPUUpload() const { return m_gpuUploadPending; }

    // 是否正在解码
    bool isDecoding() const { return m_decoding; }

    // 获取 PCM 信息
    int getPCMSampleRate() const { return m_sampleRate; }
    int64_t getPCMFrameCount() const { return m_pcmFrameCount; }

    // GPU 是否可用
    bool isGPUAvailable() const { return m_gpuReady; }

private:
    // ---- 音频解码 ----
    void decodeThreadFunc(const std::string path);
    // 使用 mpv 实例解码完整音频为单声道 float32 PCM
    bool decodeWithMPV(const std::string& path, std::vector<float>& outPCM,
                       int& outSampleRate, int64_t& outFrameCount);

    // ---- GPU 资源管理 ----
    bool initGPU();
    void releaseGPU();
    void uploadPCMToGPU(const float* pcm, int64_t sampleCount);  // 主线程调用
    void runAnalysisShader(double playbackPos);                   // 主线程调用
    void checkPendingUpload();  // 主线程: 检查并上传待上传的 PCM

    // ---- 分析逻辑 ----
    void computeIntensity(float dt);
    void applyForces(float dt);

    // ---- 成员变量 ----
    bool m_enabled = true;
    bool m_gpuReady = false;
    bool m_pcmReady = false;
    bool m_decoding = false;
    bool m_gpuUploadPending = false;  // PCM 解码完成, 等待主线程 GPU 上传

    // DX11
    ID3D11Device* m_device = nullptr;
    ID3D11DeviceContext* m_context = nullptr;
    ID3D11Buffer* m_pcmBuffer = nullptr;           // StructuredBuffer<float>
    ID3D11ShaderResourceView* m_pcmSRV = nullptr;
    ID3D11Buffer* m_resultBuffer = nullptr;         // UAV output
    ID3D11UnorderedAccessView* m_resultUAV = nullptr;
    ID3D11Buffer* m_readbackBuffer = nullptr;       // Staging buffer for CPU readback
    ID3D11Buffer* m_constBuffer = nullptr;          // Constants for compute shader
    ID3D11ComputeShader* m_analysisShader = nullptr;

    // PCM 数据
    std::vector<float> m_pcmData;
    int m_sampleRate = 44100;
    int64_t m_pcmFrameCount = 0;
    std::string m_currentPath;

    // 解码线程
    std::thread m_decodeThread;
    std::mutex m_pcmMutex;
    std::atomic<bool> m_decodeCancel{false};

    // 分析结果
    AnalysisResult m_analysis;
    EventType m_currentEvent = EventType::Idle;
    float m_currentMult = 2.0f;

    // 能量历史 (用于节拍检测)
    static constexpr int HISTORY_SIZE = 256; // ~4秒的历史 (@60fps), 提供稳定基线
    float m_bassHistory[HISTORY_SIZE] = {};
    float m_energyHistory[HISTORY_SIZE] = {};
    int m_historyIdx = 0;
    float m_bassAvg = 0;
    float m_energyAvg = 0;
    float m_bassPrev = 0;

    // 力度衰减状态
    float m_forceDecayX = 0;
    float m_forceDecayY = 0;
    float m_forceTargetX = 0;
    float m_forceTargetY = 0;

    // 配置
    float m_beatMult = 20.0f;
    float m_climaxMult = 100.0f;
    float m_bassMult = 500.0f;
    float m_idleMult = 1.0f;   // 默认: 无线框时1.0, 有线框时运行时设为0
    float m_baseWindForce = 0.3f; // 默认微风力度
    float m_volume = 1.0f;        // 整体声浪力度系数
    float m_duration = 0.5f;      // 声浪持续时间(秒)
    float m_wavelength = 0.4f;    // 声浪波纹波长(米)
    float m_frequency = 2.0f;     // 声浪波纹频率(Hz)
    float m_direction = 12.0f;    // 声浪方向: 0=随机, >0=几点钟方向(3=右,6=下,9=左,12=上)

    // 方向 (固定或随机化)
    float m_dirX = -1.0f;  // 默认9点=向左
    float m_dirY = 0.0f;
    float m_dirTimer = 0;

    // host API
    const void* m_hostApi = nullptr;

    // 高潮检测
    float m_climaxEnergy = 0;

    // 实时监控历史数据 (环形缓冲区)
    float m_bassHist[HISTORY_LEN] = {};
    float m_forceHist[HISTORY_LEN] = {};
    float m_intensityHist[HISTORY_LEN] = {};
    int m_histOffset = 0;
    float m_histAccumulator = 0;  // 历史采样时间累加器 (固定间隔采样)

    // 事件冷却 (防止连续触发)
    float m_beatCooldown = 0;
    float m_bassBurstCooldown = 0;

    // 节拍检测历史采样累加器 (fps解耦, 固定60采样/秒)
    float m_beatAccumulator = 0;

    // 布料override状态跟踪
    bool m_clothOverrideActive = false;
};

// 全局实例
extern AirWaveSystem g_airwave;

} // namespace airwave
