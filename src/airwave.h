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

    // 声浪节律脉冲 0~1: 节律事件(起音间隔过滤)触发, 0.2s高电平后指数衰减 τ≈0.15s,
    // 供粒子 昆虫/飞鸟/鱼群 节律响应(垂直平面随机转向+短加速); 事件驱动而非连续强度
    float getSoundPulse() const { return m_soundPulse; }
    // 声浪事件索引(每个放行的节律事件+1, 取模64): GPU 随机转向按事件取hash → 同一脉冲内方向
    // 稳定(按墙钟时间分桶会在脉冲中途换向→昆虫/鸟冲量正负抵消=无响应)
    int getSoundEventIdx() const { return m_soundEventIdx; }
    // 节律跟踪诊断(RPC airwave/info): 事件数/起音数/最近起音触发响应/锁定/周期一致次数/
    // 周期/周期性强度/当前拍段/近期最强通量/起音阈值/最近通量/最近起音间隔/限速剩余
    struct SoundDebug {
        int events; int onsets; int rhythmOk; int locked; int tConsistent;
        float period; float acRatio; int segLast; float runMax;
        float fluxThresh; float fluxLast; float lastIntv; float eventCd;
    };
    SoundDebug getSoundDebug() const {
        return SoundDebug{m_soundEventIdx, m_onsetCount, m_rhythmOk, m_beatLocked ? 1 : 0, m_TConsistent,
                          m_periodT, m_acRatio, m_segLast, m_runMax,
                          m_fluxThresh, m_fluxLast, m_lastIntv, m_soundEventCd};
    }
    // 通量历史(时间有序 [时刻, 通量], 最早→最新) 与采样时钟 — 供RPC离线验证对齐
    struct FluxRec { double t; float v; };
    void getFluxHistory(std::vector<FluxRec>& out) const {
        out.clear();
        for (int i = 0; i < m_fluxN; i++) {
            int src = (m_fluxIdx - m_fluxN + i + FLUX_N) % FLUX_N;
            out.push_back(FluxRec{m_fluxClock - (m_fluxN - i) / 30.0, m_flux[src]});
        }
    }
    double getFluxClock() const { return m_fluxClock; }
    // 超重低音驱散驱动 0~1: bassBurst 事件 × 大音量(绝对低频能量×音量滑条),
    // 衰减 τ≈0.3s; 粒子沿声浪力度方向(directWind)被驱散
    float getDisperseDrive() const { return m_disperseDrive; }
    // 行为包络归零 (声浪不活跃/禁用时调用, 防止残留脉冲持续驱动粒子)
    void resetBehaviorEnvelopes() { m_soundPulse = 0.0f; m_soundHold = 0.0f; m_disperseDrive = 0.0f; }
    // 超重低音驱散开关: 默认关, config.airwaveDisperse(设置文件/RPC)控制
    void setDisperseEnabled(bool v) { m_disperseEnabled = v; if (!v) m_disperseDrive = 0.0f; }
    bool isDisperseEnabled() const { return m_disperseEnabled; }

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
    // 节律跟踪: pushFluxSample 由 runAnalysisSystemAudio 每次分析调用(30Hz) — 低频谱通量样本
    // 入环 + 自适应阈值起音检测 + 拍段内响应; updateBeatLock 每15样本 — 通量自相关周期/锁定/相位
    void pushFluxSample(const float* bandEnergy);
    void updateBeatLock();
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

    // 声浪节律脉冲: 节律事件(通量跟踪放行)触发→1, 0.2s高电平后指数衰减; 禁用/无捕获时归零
    float m_soundPulse = 0.0f;
    float m_soundHold = 0.0f;    // 节律脉冲高电平保持计时(0.2s)
    float m_soundEventCd = 0.0f; // 节律响应限速(1秒内最多一次)
    double m_lastOnsetT = -1.0;  // 上次起音时刻(通量时钟, 间隔诊断)
    int m_fireSeg = -1;          // 上次响应所在拍段(每拍段最多响应一次)
    float m_fireFlux = 0.0f;     // 上次响应的起音强度(同段内≥2×才允许再响应)


    // ---- 声浪节律跟踪: 低频谱通量 + 通量自相关周期锁定 + 拍段内最强起音响应 ----
    // 起音 = 30~120Hz 六带 log 幅度正差分和(谱通量)首次上穿 自适应阈值(K×局部均值);
    // 周期 = 通量自相关谐波和 AC(L)+0.5AC(2L) 最大滞后(0.33~1.2s), AC(T)/AC(0)≥阈值且
    // 连续一致 → 锁定; 相位 = 拍均通量最大的网格起点; 响应 = 每拍段首个 ≥0.5×近期最强 的起音.
    // 原能量比起音(低频/快速均值施密特)在流行乐上仅18%落在鼓点±80ms且晚100ms, 无法跟踪节律
    static constexpr int FLUX_N = 480;         // 通量历史(30Hz × 16s)
    static constexpr int FLUX_BANDS = 6;       // 40/50/60/80/100/120Hz
    float m_flux[FLUX_N] = {};                 // 低频谱通量样本
    double m_fluxClock = 0.0;                  // 通量采样时钟(每样本+1/30s)
    int m_fluxIdx = 0; int m_fluxN = 0;        // 环形写指针 / 已填样本数
    int m_fluxWarm = 0;                        // 预热计数(前60样本=2s不入环: 各带参考均值未稳)
    float m_bandRef[FLUX_BANDS] = {};          // 各带能量运行均值(τ≈2s, log 参考)
    float m_bandLog[FLUX_BANDS] = {};          // 上次各带 log 值
    int m_fluxSinceAc = 0;                     // 距上次自相关更新的样本数
    float m_periodT = 0.0f;                    // 节律周期(0=未知)
    float m_acRatio = 0.0f;                    // 周期性强度 AC(T)/AC(0)
    int m_TConsistent = 0;                     // 周期连续一致(±4%)次数
    bool m_beatLocked = false;                 // 节律锁定
    double m_gridT0 = 0.0;                     // 拍段网格起点: 拍段k = [T0+kT, T0+(k+1)T)
    bool m_gridT0Valid = false;                // 网格起点是否已锚定(相位粘滞)
    int m_segLast = -1; float m_segMax = 0.0f; // 当前拍段内最强通量
    float m_runMax = 0.0f;                     // 近期各拍段最强通量(段切换时按0.5衰减更新)
    float m_fluxThresh = 0.0f;                 // 最近起音阈值 K×局部均值(诊断)
    float m_fluxLast = 0.0f;                   // 最近通量样本(诊断)
    int m_onsetCount = 0;                      // 起音总数(诊断)
    int m_rhythmOk = 0;                        // 最近起音是否触发了响应(诊断)
    float m_lastIntv = 0.0f;                   // 最近起音间隔(诊断)
    int m_histFilled = 0;        // 能量历史预热计数: 未满256前整缓冲区跟随当前采样
    int m_soundEventIdx = 0;    // 声浪事件计数(节律桶)
    float m_disperseDrive = 0.0f;  // 超重低音驱散驱动 (bassBurst×大音量, 指数衰减)
    bool m_disperseEnabled = false; // 驱散开关(默认关)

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
