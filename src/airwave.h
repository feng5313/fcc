#pragma once
// ============================================================================
// airwave.h — 音乐实时音频驱动的声浪系统
//
// 工作流程 (统一系统音频模式):
//   1. WASAPI Loopback 捕获系统声音输出 (system_audio_capture)
//   2. PCM 数据用于频段能量分析 (bass/mid/treble, CPU Goertzel)
//   3. 每帧分析当前频段能量 + 律动检测
//   4. 根据分析结果计算声浪力度 U (律动/重低音爆发/背景扰动)
//   5. 直接调用主体物理接口 setDirectWind/setClothWind 施加力到柔体
//      声场冲击 → PluginHost::addSoundFieldImpact (水波/粒子消费)
//      低音爆发 → PluginHost::setBassBurstDrive
//
// 触发类型:
//   - 律动 (beat):       声浪基础力度 × airwaveBeatMult (默认50)
//   - 重低音爆发 (bass): 微风力度 × airwaveBassMult (默认100)
//   - 背景扰动 (idle):   微风力度 × airwaveIdleMult (音乐默认1, 非音乐默认0)
// ============================================================================
#include <string>
#include <vector>
#include <cstdint>
#include <cmath>
#include <cstring>

#include "system_audio_capture.h"

namespace airwave {

// ---- 分析结果 (每帧) ----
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
struct SoundFieldImpact {
    float x = 0.0f;        // 左右定位: -1(全左) ~ +1(全右)
    float y = 0.0f;        // 上下定位: -1(低频/底部) ~ +1(高频/顶部)
    float force = 0.0f;    // 力度: 0~1 (归一化能量变化)
};

// ---- 声浪系统核心类 ----
class AirWaveSystem {
public:
    AirWaveSystem();
    ~AirWaveSystem();

    // ---- 系统音频模式 ----
    // 使用 WASAPI Loopback 捕获系统声音输出进行分析 (所有情况统一使用)
    void setSystemMode(bool enabled);
    bool isSystemMode() const { return m_systemMode; }
    bool isSystemCaptureReady() const { return m_systemMode && m_sysCapture.isReady(); }

    // 每帧更新 (主循环调用, 内部固定60Hz步进)
    // playbackPos: 当前播放位置 (秒, 系统音频模式忽略)
    // dt: 帧间隔 (秒)
    void update(double playbackPos, float dt);

    // 清理 (程序退出时调用)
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
    // 获取并清空声场冲击队列 (主循环每帧消费)
    std::vector<SoundFieldImpact> consumeSoundFieldImpacts();

    // 获取当前分析结果 (供 UI 显示)
    AnalysisResult getAnalysis() const { return m_analysis; }

    // 获取当前事件类型
    EventType getCurrentEvent() const { return m_currentEvent; }

    // 获取当前力度倍率
    float getCurrentMultiplier() const { return m_currentMult; }

    // ---- 声浪事件驱动(节律事件/大音量重低音事件) ----
    // 由音频分析直接产生, 事件当帧即置脉冲(无平滑延迟), 保持后衰减。
    //   节律事件: 整体音量节拍跟踪(起音函数自相关 tempo + 预测窗 onset 拍检测)
    //   节律事件 → 粒子 昆虫/飞鸟/鱼群: 全体转向同一方向(每事件相对上次方向
    //              ±90°) + 加速30% — 不区分个体/群体, 同拍同向=群体响应
    //   大音量重低音事件 → 沿声浪力度方向加速50%驱散(受 m_disperseEnabled 开关节制, 默认关)
    //   脉冲保持时长 kEventHoldS(#17135 风主令 0.3s→0.15s)
    static constexpr float kEventHoldS = 0.15f;
    float getRhythmPulse() const { return m_rhythmPulse; }
    float getDispersePulse() const { return m_dispersePulse; }
    int getRhythmEventIdx() const { return m_rhythmIdx; }
    int getDisperseEventIdx() const { return m_disperseIdx; }
    // 声浪力度方向(3D水平: X=右, Z=画面深处) — 驱散方向
    float getForceDirX() const { return m_dirX; }
    float getForceDirZ() const { return m_dirZ; }
    // 节律事件共享转向方向(世界 3D 单位向量, X=右, Y=上/下(屏幕竖直), Z=画面深处):
    // 每个节律事件在上次方向的垂直平面内随机取新方向(相对上次方向恒为 90°
    // 转向, 含爬升/俯仰分量, 俯仰限 ±37°) — 全部鱼/鸟/虫同一事件转向同一方向
    // (风主令: 不再区分个体或群体; #17136 转向须为飞行方向垂直平面 90° 而非
    // 仅水平左右)
    float getTurnDirX() const { return m_turnX; }
    float getTurnDirY() const { return m_turnY; }
    float getTurnDirZ() const { return m_turnZ; }
    // 共享航向保持包络 0~1: 节律事件置 1, 之后 0.8s 线性衰减到 0 — 无持久航点
    // 状态的物种(昆虫, 目标为无状态随机 seek)在脉冲后继续朝共享方向飞,
    // 否则脉冲 0.15s 一结束即回原巡游方向=来回抖一下(#17142)
    float getTurnHold() const { return m_turnHold; }
    // 节律活跃 0/1: 距最近节律事件 < kRhythmLiveS(声浪不活跃时包络归零 → 恒 0)
    // 鱼群声浪系数非0的发射器在活跃期禁休游(idle/慢游), 期满恢复 (#3543)
    static constexpr float kRhythmLiveS = 5.0f;
    float getRhythmLive() const { return (m_turnHoldT < kRhythmLiveS) ? 1.0f : 0.0f; }
    // 大音量重低音驱散开关(默认关; 无UI, RPC: airwave/disperse)
    void setDisperseEnabled(bool v) {
        m_disperseEnabled = v;
        if (!v) { m_dispersePulse = 0.0f; m_disperseHold = 0.0f; }
    }
    bool isDisperseEnabled() const { return m_disperseEnabled; }
    // 行为包络归零 (声浪不活跃/禁用时调用, 防止残留脉冲继续驱动粒子)
    void resetBehaviorEnvelopes() {
        m_rhythmPulse = 0.0f; m_rhythmHold = 0.0f; m_turnHold = 0.0f; m_turnHoldT = 1e9f;
        m_dispersePulse = 0.0f; m_disperseHold = 0.0f;
    }
    // ---- 事件诊断 (RPC airwave/info: 实测记录核对音乐节律) ----
    struct SoundEventRec {
        double t = 0.0;      // 墙钟时刻(platformGetTime)
        int type = 0;        // 0=节律事件 1=大音量重低音事件
        float strength = 0;  // 起音通量
        float loud = 0;      // 低频绝对响度(bassEnergy×volume)
    };
    struct SoundEventStats {
        int rhythmCount = 0; int disperseCount = 0; int onsetCount = 0;
        float flux = 0; float thresh = 0;        // 低频谱通量/阈值(重低音事件源)
        float bass = 0; float loud = 0;
        // 节拍跟踪(整体音量): 周期(BPM)/拍计数/最近拍时刻/最近节律起音dB/显著度阈值
        float period = 0; float bpm = 0; float beatOnset = 0; float beatThresh = 0;
        int beatCount = 0; double lastBeatT = -1.0;
        bool disperseEnabled = false;
    };
    SoundEventStats getSoundEventStats() const;
    void getSoundEvents(std::vector<SoundEventRec>& out) const;

    // ---- 实时监控数据 (供声浪面板绘制曲线) ----
    static constexpr int HISTORY_LEN = 256;
    const float* getBassHistory() const { return m_bassHist; }
    const float* getForceHistory() const { return m_forceHist; }
    const float* getIntensityHistory() const { return m_intensityHist; }
    int getHistoryCount() const { return HISTORY_LEN; }
    int getHistoryOffset() const { return m_histOffset; }
    float getCurrentForceMag() const { return std::abs(m_forceDecayX) + std::abs(m_forceDecayZ); }

    // GPU 是否可用 (系统音频纯CPU分析, 恒 false; 保留接口供UI兼容)
    bool isGPUAvailable() const { return false; }

    // ---- 诊断探针 (--debug 日志) ----
    bool isSystemAudioReady() const { return m_sysCapture.isReady(); }
    int getSystemAudioAvailable() const { return m_sysCapture.getAvailableSamples(); }

private:
    // ---- 分析逻辑 ----
    void runAnalysisSystemAudio();  // 从系统音频捕获获取最新窗口做 Goertzel 分析
    void computeIntensity(float dt);
    void pushLoudnessSample(float totalEnergy);   // 整体音量 → 节拍跟踪 → 节律事件
    void pushOnsetSample(const float* bandEnergy); // 低频谱通量起音 → 大音量重低音事件
    void applyForces(float dt);
    void detectSoundFieldEvents(float dt);

    // ---- 成员变量 ----
    bool m_enabled = true;

    // ---- 系统音频模式 ----
    bool m_systemMode = false;       // 是否使用系统音频输出
    SystemAudioCapture m_sysCapture; // WASAPI Loopback 捕获器
    // 捕获窗口固定50ms, 无配置项 (决定频谱分析窗口大小)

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

    // 力度衰减状态 (曲线柔体: 力度方向) — Z=世界深处分量(3D水平风)
    float m_forceDecayX = 0;
    float m_forceDecayZ = 0;
    float m_forceTargetX = 0;
    float m_forceTargetZ = 0;

    // 力度衰减状态 (全图布料: 气动方向) — Z=世界深处分量
    float m_clothForceDecayX = 0;
    float m_clothForceDecayZ = 0;
    float m_clothForceTargetX = 0;
    float m_clothForceTargetZ = 0;

    // 配置 — 默认值必须与 config.h FccConfig 严格一致:
    // g_airwave 构造后未同步前仅生存一帧, 但保持一致可杜绝任何
    // "面板关闭时用类内默认值"的回归路径。
    float m_beatMult = 50.0f;
    float m_bassMult = 100.0f;  // config默认100
    float m_idleMult = 1.0f;    // 默认: 无线框时1.0, 有线框时运行时设为0
    float m_baseWindForce = 0.03f * 0.001f; // 默认声浪基础力度 (0.03 × forceFactor)
    float m_volume = 1.0f;        // 整体声浪力度系数
    float m_duration = 0.16f;     // 声浪持续时间(秒)
    float m_wavelength = 0.4f;    // 声浪波纹波长(米)
    float m_frequency = 2.0f;     // 声浪波纹频率(Hz)
    // 力度方向(事件力度): 3D空间风向(与天空云风向同语义#11550) —
    //   0~360°(0=北+Z画面深处,90=东右,顺时针); -1=随机
    float m_direction = 330.0f;
    // 气动方向(全图气动): 3D空间风向同上语义; -1=随机
    float m_aeroDirection = 300.0f;

    // 方向单位向量 (固定或随机化) — 力度方向 (X=右, Z=深处)
    float m_dirX = -1.0f;  // 默认9点=向左
    float m_dirZ = 0.0f;
    float m_dirTimer = 0;

    // 方向单位向量 (固定或随机化) — 气动方向
    float m_aeroDirX = -1.0f;
    float m_aeroDirZ = 0.0f;
    float m_aeroDirTimer = 0;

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
    // 是否已推送过 bass drive（用于边沿清零，避免每帧写 0）
    bool m_bassDrivePushed = false;

    // ---- 声浪事件驱动(节律/大音量重低音) ----
    // 节律事件: 直接由音频整体音量节拍跟踪产生(不经声浪起音过滤, 风主令) —
    //   整体音量 dB 正向差分=起音函数 → 滚动窗 Ellis 动态规划拍链(全局最优,
    //   tempo 先验由起音自相关估计) → 拍链新拍落在显著起音上 = 节律事件(冷却1s)。
    // 大音量重低音事件: 40~120Hz 六带 log 幅度正差分和(谱通量)上穿自适应阈值
    //   且低频绝对响度 ≥ 大音量门 → 驱散(受开关门控, 冷却3s)。
    static constexpr float kOnsetDt = 1.0f / 60.0f;  // 分析采样间隔(与频谱分析同频)
    static constexpr int kOnsetBands = 6;         // 40/50/60/80/100/120Hz
    static constexpr int kOnsetHistN = 128;       // 低频通量历史环(≈2.1s)
    static constexpr int kOnsetThreshWin = 90;    // 阈值窗口(≈1.5s)
    static constexpr int kOnsetWarmSamples = 120; // 预热(2s): 参考均值未稳不入环
    float m_bandRef[kOnsetBands] = {};   // 各带能量运行均值(τ≈2s, log 参考)
    float m_bandLog[kOnsetBands] = {};   // 上次各带 log 幅度
    float m_onsetHist[kOnsetHistN] = {}; // 低频通量历史环
    int m_onsetHistIdx = 0; int m_onsetHistCount = 0;
    int m_onsetWarm = 0;
    double m_onsetClock = 0.0;           // 分析时钟(每分析样本 +1/60s)
    float m_onsetFlux = 0.0f;            // 最近低频通量(诊断)
    float m_onsetThresh = 0.0f;          // 最近低频起音阈值(诊断)
    int m_onsetCount = 0;                // 低频起音计数
    // 节拍跟踪(整体音量): 起音函数历史环(ACF tempo) + 预测窗 onset 拍检测
    static constexpr int kBeatWinN = 300;        // 起音函数历史环(5s@60Hz)
    static constexpr int kBeatPMin = 18;         // 拍周期搜索下限 0.30s(200BPM)
    static constexpr int kBeatPMax = 60;         // 拍周期搜索上限 1.00s(60BPM)
    float m_loudPrevDb = -70.0f;                 // 上次整体音量 dB
    float m_beatHist[kBeatWinN] = {};            // 起音函数(音量 dB 正差分)历史环
    int m_beatHistIdx = 0; int m_beatHistCount = 0;
    float m_beatPeriod = 30.0f;          // 拍周期估计(样本, 先验 120BPM=0.5s, ACF EMA)
    int m_beatMiss = 0;                  // 连续跳拍计数(≥3=失锁→ACF 全范围重估 tempo)
    float m_beatOnset = 0.0f;            // 最近拍的起音强度 dB(诊断)
    float m_beatPeak = 0.0f;             // 近期拍起音峰值包络(显著度门参考, τ≈3s)
    float m_beatThresh = 0.0f;           // 起音显著度阈值 dB(诊断)
    double m_nextBeatT = -1.0;           // 预测下一拍时刻(分析时钟; <0=相位未锁定)
    double m_lastBeatT = -1.0;           // 最近确认拍时刻(分析时钟)
    double m_prevOnsetBeatT = -1.0;      // 上次起音确认拍时刻(拍间隔反馈)
    int m_beatCount = 0;                 // 确认拍计数
    double m_lastRhythmT = -1.0;         // 上次节律事件时刻(冷却1s, 墙钟)
    double m_lastDisperseT = -1.0;       // 上次重低音事件时刻(冷却3s, 墙钟)
    float m_rhythmPulse = 0.0f;          // 节律事件脉冲 0~1
    float m_rhythmHold = 0.0f;           // 节律脉冲高电平保持计时(kEventHoldS)
    float m_dispersePulse = 0.0f;        // 大音量重低音驱散脉冲 0~1
    float m_disperseHold = 0.0f;
    int m_rhythmIdx = 0;                 // 节律事件序号(GPU 随机转向 hash 源)
    int m_disperseIdx = 0;               // 重低音事件序号
    bool m_disperseEnabled = false;      // 驱散开关(默认关, config.airwaveDisperse/RPC)
    // 节律事件共享转向方向(世界 3D 单位向量 X=右/Y=竖直/Z=深处): 每事件在
    // 上次方向的垂直平面内随机(相对上次恒 90°, 俯仰限 ±37°), 全体鱼/鸟/虫同向
    float m_turnX = 1.0f;
    float m_turnY = 0.0f;
    float m_turnZ = 0.0f;
    float m_turnHold = 0.0f;              // 航向保持包络(事件后平台0.65s, 再0.3s线性衰减)
    float m_turnHoldT = 1e9f;             // 距最近节律事件秒数(包络计时)
    // 事件记录环(诊断/RPC airwave/events)
    static constexpr int kEventRecN = 64;
    SoundEventRec m_eventRec[kEventRecN] = {};
    int m_eventRecIdx = 0; int m_eventRecCount = 0;
    void recordSoundEvent(int type, float strength, float loud);

    // 律动检测历史采样累加器 (fps解耦, 固定60采样/秒)
    float m_beatAccumulator = 0;

    // 布料override状态跟踪
    bool m_clothOverrideActive = false;

    // ---- 声场模式 ----
    bool m_soundFieldEnabled = true;     // 声场开关(默认开)

    // 声场冲击队列 (供主循环消费)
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

// J键刚打开面板标记 (airwave_panel.cpp 定义; frameUpdateAirwave 检测面板打开边沿)
extern bool g_airwavePanelJustOpened;

// (#2998) 统一面板关闭入口 — Esc/退出热键(q)悬停关闭链与其他owner面板同语义。
// 面板走宿主ui_begin路径(插件API回调表, 非直接ImGui::Begin), 此前无owner关闭
// 入口(#2220关闭链/悬停白名单均缺) → 按键悬停其上只拦截不关闭。状态权威=
// g_config.airwavePanelOpen; closePanelUI置脏落盘(settingsTick节流)。
bool isPanelOpenUI();
void closePanelUI();

// ---- 主体接入接口 (main_dx11 / renderer 调用) ----

// 每帧更新声浪系统 (参数同步 + 固定步进 update + 声场冲击分发)
// 在 plugins().update() 之后、物理更新之前由主循环调用
void frameUpdateAirwave();

// 注册声浪监控面板的 J 键绑定 (启动时调用一次)
void registerAirwaveKeybinds();

// 绘制声浪/声场设置面板 (renderer.cpp 的 ImGui 阶段调用)
void drawAirwavePanel();

} // namespace airwave
