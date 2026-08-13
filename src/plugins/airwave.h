#pragma once
// ============================================================================
// airwave.h — 音乐实时音频驱动的声浪系统
//
// 工作流程:
//   1. 常规音频: 后台线程异步解码完整音频为单声道 float32 PCM (使用 mpv)
//      MIDI 音频: 直接解析 MIDI 音符事件 (midi_parser)，按时间窗口计算能量
//   2. PCM/音符数据用于频段能量分析 (bass/mid/treble)
//   3. 每帧分析当前播放位置的频段能量 + 律动检测
//   4. 根据分析结果计算声浪力度 U (律动/重低音爆发/背景扰动)
//   5. 通过 host API physics_set_direct_wind 施加力到柔体
//
// 触发类型:
//   - 律动 (beat):       声浪基础力度 × airwaveBeatMult (默认50)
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

#include "midi_parser.h"
#include "system_audio_capture.h"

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
    float bassDerivative = 0;   // 低频能量变化率 (用于bassBurst检测)
    float totalDerivative = 0;  // 全频能量变化率 (用于律动检测)
    int   beatFlag = 0;         // 律动标志 (1=当前帧有律动脉冲)
    int   bassBurstFlag = 0;    // 重低音爆发标志
    float intensity = 0;        // 综合声浪强度 (0~1, 全频驱动)
};

// ---- 声浪事件类型 ----
enum class EventType {
    Idle = 0,       // 背景扰动
    Beat = 1,       // 律动脉冲
    BassBurst = 3,  // 重低音爆发
};

// ---- 声场事件 (SoundField mode) ----
// 每个声音触发事件产生一个声场冲击
struct SoundFieldEvent {
    float x = 0.0f;        // 左右定位: -1(全左) ~ +1(全右)
    float y = 0.0f;        // 上下定位: -1(低频/底部) ~ +1(高频/顶部)
    float force = 0.0f;    // 力度: 0~1 (归一化能量变化)
    int   bandIdx = 0;     // 触发频段索引 (0~31, 供调试)
};

// 声场冲击队列 (airwave插件 → host → ripples/particles/softbody)
struct SoundFieldImpact {
    float x = 0.0f;        // 同 SoundFieldEvent.x
    float y = 0.0f;        // 同 SoundFieldEvent.y
    float force = 0.0f;    // 同 SoundFieldEvent.force
};

// ---- 分段PCM数据 (解码线程→主线程传递) ----
struct SegmentData {
    std::vector<float> pcm;
    int64_t offsetSamples = 0;  // 在完整PCM中的偏移量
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

    // 异步加载音乐 (在独立线程中执行 loadMusic，不阻塞主线程)
    // 多次调用时自动去重: 仅最后一次请求生效
    void requestLoadMusic(const std::string& path);

    // 加载 MIDI 文件 (直接解析音符事件，无需PCM解码)
    // file: 已解析的 MIDI 数据（可复制或移动）
    void loadMidi(midi::MidiFile file);

    // 当前是否为 MIDI 模式
    bool isMidiMode() const { return m_isMidi; }

    // ---- 系统音频模式 ----
    // 使用 WASAPI Loopback 捕获系统声音输出进行分析
    void setSystemMode(bool enabled);
    bool isSystemMode() const { return m_systemMode; }
    bool isSystemCaptureReady() const { return m_systemMode && m_sysCapture.isReady(); }
    // 设置系统音频捕获窗口(毫秒), 影响频谱分析窗口大小
    void setSysCaptureMs(float ms) { m_sysCaptureMs = ms; }
    float getSysCaptureMs() const { return m_sysCaptureMs; }

    // 重置MIDI搜索游标（seek/跳转位置后调用）
    void resetMidiSearch() { m_midiSearchIdx = 0; m_lastPlayPos = -1; }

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
    
    void setMultipliers(float beat, float bass, float idle);
    
    // 设置基础力度 (来自 config airwaveBaseForce × forceFactor)
    void setBaseWindForce(float force) { m_baseWindForce = force; }

    // 设置声浪总体参数
    void setVolume(float vol) { m_volume = vol; }
    void setDuration(float dur) { m_duration = dur; }
    void setWavelength(float wl) { m_wavelength = wl; }
    void setFrequency(float freq) { m_frequency = freq; }
    void setDirection(float dir) { m_direction = dir; }
    void setAeroDirection(float dir) { m_aeroDirection = dir; }

    // ---- 声场模式 ----
    void setSoundField(bool enabled) { m_soundFieldEnabled = enabled; }
    bool isSoundFieldEnabled() const { return m_soundFieldEnabled; }
    // 获取并清空声场冲击队列 (host每帧消费)
    std::vector<SoundFieldImpact> consumeSoundFieldImpacts();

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

    // PCM 是否已就绪 (至少首段已解码)
    bool isPCMReady() const { return m_pcmReady; }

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
    // 使用 mpv 实例分段解码 (单一持久实例, 内部完成时长查询+分段解码)

    // ---- MIDI 分析 ----
    // MIDI 声浪分析: 从音符事件计算当前播放位置的频段能量
    void runAnalysisMidi(double playbackPos);

    // ---- GPU 资源管理 ----
    bool initGPU();
    void releaseGPU();
    void allocatePCMGPUBuffer(int64_t totalSamples);   // 主线程: 预分配全尺寸GPU缓冲
    void uploadSegmentToGPU(const float* pcm, int64_t sampleCount, int64_t offset); // 主线程: 增量上传
    void runAnalysisShader(double playbackPos);                    // GPU CS分析(已弃用, 保留)
    void runAnalysisCPU(double playbackPos);                       // CPU端Goertzel分析(当前使用)
    void checkGPUAllocation();      // 主线程: 检查并执行预分配
    void processPendingSegments();  // 主线程: 上传已解码的段到GPU+CPU缓冲

    // ---- 分析逻辑 ----
    void computeIntensity(float dt);
    void applyForces(float dt);

    // ---- 声场模式分析 ----
    void runSoundFieldAnalysisCPU(double playbackPos);
    void runSoundFieldAnalysisMidi(double playbackPos);
    void detectSoundFieldEvents(float dt);

    // ---- 系统音频分析 ----
    void runAnalysisSystemAudio();  // 从系统音频捕获获取最新窗口做 Goertzel 分析

    // ---- 成员变量 ----
    bool m_enabled = true;
    bool m_gpuReady = false;
    bool m_pcmReady = false;         // 至少首段已解码并可分析
    bool m_decoding = false;
    bool m_gpuAllocPending = false;  // 解码线程请求主线程预分配GPU缓冲
    int64_t m_gpuAllocSamples = 0;   // 需要分配的总采样数

    // ---- MIDI 模式 ----
    bool m_isMidi = false;           // 当前是否 MIDI 模式
    midi::MidiFile m_midiFile;       // MIDI 音符数据
    size_t m_midiSearchIdx = 0;      // 音符搜索游标（线性扫描优化）
    size_t m_midiSfSearchIdx = 0;    // 声场MIDI音符搜索游标(独立于m_midiSearchIdx)
    double m_lastPlayPos = -1;       // 上次播放位置（检测seek跳变）

    // ---- 系统音频模式 ----
    bool m_systemMode = false;       // 是否使用系统音频输出
    SystemAudioCapture m_sysCapture; // WASAPI Loopback 捕获器
    float m_sysCaptureMs = 100.0f;   // 捕获窗口(毫秒)

    // DX11
    ID3D11Device* m_device = nullptr;
    ID3D11DeviceContext* m_context = nullptr;
    ID3D11Buffer* m_pcmBuffer = nullptr;           // StructuredBuffer<float> (预分配全尺寸)
    ID3D11ShaderResourceView* m_pcmSRV = nullptr;
    ID3D11Buffer* m_resultBuffer = nullptr;         // UAV output
    ID3D11UnorderedAccessView* m_resultUAV = nullptr;
    ID3D11Buffer* m_readbackBuf[2] = {nullptr, nullptr}; // Double-buffered staging (async readback)
    int m_readbackSlot = 0;                        // Current copy target slot
    bool m_readbackHasData = false;                // At least one copy has been issued
    ID3D11Buffer* m_constBuffer = nullptr;          // Constants for compute shader
    ID3D11ComputeShader* m_analysisShader = nullptr;

    // PCM 元数据
    int m_sampleRate = 44100;
    int64_t m_pcmFrameCount = 0;       // 完整PCM总帧数 (由时长计算)
    int64_t m_gpuUploadedSamples = 0;  // 已实际上传到GPU的采样数 (≤m_pcmFrameCount)
    int64_t m_contiguousSamples = 0;  // 连续有效PCM数据的终点(无空洞) (≤m_gpuUploadedSamples)
    std::string m_currentPath;

    // CPU端PCM镜像 (用于CPU Goertzel分析, 彻底避免GPU readback)
    std::vector<float> m_cpuPCM;

    // 分段解码队列 (解码线程→主线程)
    std::vector<SegmentData> m_pendingSegments;
    std::mutex m_segmentMutex;

    // 解码线程
    std::thread m_decodeThread;
    std::atomic<bool> m_decodeCancel{false};

    // 异步加载线程 (封装 loadMusic 的阻塞调用，避免主线程卡顿)
    std::thread m_loadThread;
    std::mutex m_loadMutex;
    std::string m_pendingLoadPath;  // 待加载路径 (空=无待处理请求)

    // 分析结果
    AnalysisResult m_analysis;
    EventType m_currentEvent = EventType::Idle;
    float m_currentMult = 2.0f;

    // 能量历史 (用于律动检测)
    static constexpr int HISTORY_SIZE = 256; // ~4秒的历史 (@60fps), 提供稳定基线
    float m_bassHistory[HISTORY_SIZE] = {};
    float m_energyHistory[HISTORY_SIZE] = {};
    int m_historyIdx = 0;
    float m_bassAvg = 0;
    float m_energyAvg = 0;
    float m_bassPrev = 0;
    float m_totalPrev = 0;

    // 力度衰减状态 (曲线柔体: 力度方向)
    float m_forceDecayX = 0;
    float m_forceDecayY = 0;
    float m_forceTargetX = 0;
    float m_forceTargetY = 0;

    // 力度衰减状态 (全图布料: 气动方向)
    float m_clothForceDecayX = 0;
    float m_clothForceDecayY = 0;
    float m_clothForceTargetX = 0;
    float m_clothForceTargetY = 0;

    // 配置
    float m_beatMult = 50.0f;
    float m_bassMult = 500.0f;
    float m_idleMult = 1.0f;   // 默认: 无线框时1.0, 有线框时运行时设为0
    float m_baseWindForce = 0.00003f; // 默认声浪基础力度 (0.03 × 0.001)
    float m_volume = 1.0f;        // 整体声浪力度系数
    float m_duration = 0.5f;      // 声浪持续时间(秒)
    float m_wavelength = 0.4f;    // 声浪波纹波长(米)
    float m_frequency = 2.0f;     // 声浪波纹频率(Hz)
    float m_direction = 11.0f;    // 力度方向(事件力度): 0=随机, >0=几点钟方向(3=右,6=下,9=左,12=上)
    float m_aeroDirection = 10.0f; // 气动方向(全图气动): 0=随机, >0=几点钟方向

    // 方向 (固定或随机化) — 力度方向
    float m_dirX = -1.0f;  // 默认9点=向左
    float m_dirY = 0.0f;
    float m_dirTimer = 0;

    // 方向 (固定或随机化) — 气动方向
    float m_aeroDirX = -1.0f;
    float m_aeroDirY = 0.0f;
    float m_aeroDirTimer = 0;

    // host API
    const void* m_hostApi = nullptr;


    // 实时监控历史数据 (环形缓冲区)
    float m_bassHist[HISTORY_LEN] = {};
    float m_forceHist[HISTORY_LEN] = {};
    float m_intensityHist[HISTORY_LEN] = {};
    int m_histOffset = 0;
    float m_histAccumulator = 0;
    float m_analysisAccumulator = 0;  // 历史采样时间累加器 (固定间隔采样)

    // 事件冷却 (防止连续触发)
    float m_beatCooldown = 0;
    float m_bassBurstCooldown = 0;
    // 是否已向 host 推送过 bass drive（用于边沿清零，避免每帧写 0）
    bool m_bassDrivePushed = false;

    // 律动检测历史采样累加器 (fps解耦, 固定60采样/秒)
    float m_beatAccumulator = 0;

    // 布料override状态跟踪
    bool m_clothOverrideActive = false;

    // ---- 声场模式 ----
    bool m_soundFieldEnabled = true;     // 声场开关(默认开)

    // 声场冲击队列 (供 host 消费)
    std::vector<SoundFieldImpact> m_soundFieldImpacts;

    // 双声道能量 (声场定位用)
    float m_leftEnergy[32] = {};
    float m_rightEnergy[32] = {};
    float m_leftEnergyPrev[32] = {};
    float m_rightEnergyPrev[32] = {};

    // 每频段声场事件冷却 (秒)
    float m_bandCooldown[32] = {};

    // 每频段能量滑动平均 (用于onset检测基线 + force归一化)
    float m_bandAvg[32] = {};

    // 声场采样时间累加器
    float m_sfAccumulator = 0.0f;

    // 声场预热帧计数 (EMA基线收敛前不触发事件, 防止开头虚假水波)
    int m_sfWarmupFrames = 0;
};

// 全局实例
extern AirWaveSystem g_airwave;

} // namespace airwave
