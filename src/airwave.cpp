// ============================================================================
// airwave.cpp — 音乐实时音频驱动的声浪系统实现
//
// 统一系统音频模式(WASAPI Loopback)分析, CPU Goertzel 频谱分析,
// 直接调用主体物理接口施力。
// ============================================================================
#include "airwave.h"
#include "rand_util.h"
#include "log.h"
#include "config.h"
#include "curve.h"
#include "softbody.h"
#include "softbody_render.h"
#include "viewer.h"
#include "platform_time.h"
#include "plugins/plugin_host.h"
#include "particle/particle_system.h" // hasExternalWindConsumers(声浪源判定)

#include <cmath>
#include <algorithm>
#include <cstdio>

namespace airwave {

AirWaveSystem::AirWaveSystem() {
    memset(m_bassHistory, 0, sizeof(m_bassHistory));
    memset(m_energyHistory, 0, sizeof(m_energyHistory));
}

AirWaveSystem::~AirWaveSystem() {
    shutdown();
}

// ============================================================================
// 系统音频模式: 从 WASAPI Loopback 捕获获取最新窗口做 Goertzel 分析
// 捕获窗口固定 50ms
// ============================================================================
void AirWaveSystem::runAnalysisSystemAudio() {
    if (!m_sysCapture.isReady()) return;

    constexpr int CHANNELS = 2;
    constexpr int MAX_WINDOW = 16384;  // 最大窗口 (250ms @48000Hz ≈ 12000, 16k 够用)

    // 固定 50ms 捕获窗口
    constexpr float SYS_CAPTURE_MS = 50.0f;
    int sysSampleRate = m_sysCapture.getSampleRate();
    int windowSize = (int)(sysSampleRate * SYS_CAPTURE_MS / 1000.0f);
    if (windowSize < 1024) windowSize = 1024;
    if (windowSize > MAX_WINDOW) windowSize = MAX_WINDOW;

    // 从环形缓冲获取最新的 windowSize 个采样帧 (交错 float32 立体声)
    static float sysWindow[MAX_WINDOW * CHANNELS];
    int got = m_sysCapture.getLatestWindow(sysWindow, windowSize);
    if (got <= 0) return;

    int availableFrames = got;
    if (availableFrames < 256) return;  // 数据太少, 跳过

    // 32个频段中心频率 (低频更密集, 覆盖5Hz~20000Hz)
    static const float freqs[32] = {
        5, 8, 12, 16, 20, 25, 30, 40, 50, 60, 80, 100,
        120, 160, 220, 300, 450, 650, 900, 1300, 1800, 2500, 3500,
        5000, 6500, 8000, 10000, 13000, 16000, 18000, 19000, 20000
    };

    // Hann 窗 (动态大小, 缓存上次的)
    static float s_hann[MAX_WINDOW];
    static int s_hannSize = 0;
    if (s_hannSize != windowSize) {
        for (int i = 0; i < windowSize; i++)
            s_hann[i] = 0.5f - 0.5f * cosf(2.0f * 3.14159265358979f *
                                           (float)i / (float)(windowSize - 1));
        s_hannSize = windowSize;
    }

    // 提取窗口
    static float winL[MAX_WINDOW], winR[MAX_WINDOW];
    int analyzeFrames = std::min(availableFrames, windowSize);

    for (int i = 0; i < analyzeFrames; i++) {
        float l = sysWindow[i * CHANNELS];
        float r = sysWindow[i * CHANNELS + 1];
        winL[i] = l * s_hann[i];
        winR[i] = r * s_hann[i];
    }
    // 不足部分补零
    for (int i = analyzeFrames; i < windowSize; i++) {
        winL[i] = 0.0f;
        winR[i] = 0.0f;
    }

    // 对每个通道跑32频段Goertzel
    auto goertzelBands = [&](const float* win, float* bands) {
        for (int b = 0; b < 32; b++) {
            int k = (int)(windowSize * freqs[b] / sysSampleRate + 0.5f);
            if (k < 1) k = 1;
            float omega = 2.0f * 3.14159265358979f * k / windowSize;
            float coeff = 2.0f * cosf(omega);
            float s1 = 0, s2 = 0;
            for (int i = 0; i < windowSize; i++) {
                float s0 = win[i] + coeff * s1 - s2;
                s2 = s1;
                s1 = s0;
            }
            bands[b] = s1 * s1 + s2 * s2 - coeff * s1 * s2;
        }
    };

    float bandL[32], bandR[32];
    goertzelBands(winL, bandL);
    goertzelBands(winR, bandR);

    // 声场模式: 存储左右声道各频段能量
    if (m_soundFieldEnabled) {
        memcpy(m_leftEnergy, bandL, sizeof(bandL));
        memcpy(m_rightEnergy, bandR, sizeof(bandR));
    }

    // 使用mono = (L+R)/2 做标准分析
    float bandEnergy[32];
    float norm = 1.0f / (windowSize * windowSize * 0.25f);
    for (int i = 0; i < 32; i++)
        bandEnergy[i] = (bandL[i] + bandR[i]) * 0.5f * norm;

    // 累加频段到bass/mid/treble
    float bass = 0, mid = 0, treble = 0;
    for (int i = 0; i < 12; i++) bass += bandEnergy[i];
    for (int i = 12; i < 23; i++) mid += bandEnergy[i];
    for (int i = 23; i < 32; i++) treble += bandEnergy[i];

    m_analysis.bassEnergy = (std::isfinite(bass)) ? bass : 0;
    m_analysis.midEnergy = (std::isfinite(mid)) ? mid : 0;
    m_analysis.trebleEnergy = (std::isfinite(treble)) ? treble : 0;
    m_analysis.totalEnergy = m_analysis.bassEnergy + m_analysis.midEnergy + m_analysis.trebleEnergy;
    pushLoudnessSample(m_analysis.totalEnergy);  // 整体音量节拍跟踪 → 节律事件
    pushOnsetSample(bandEnergy);                 // 低频谱通量起音 → 大音量重低音事件
}

// ============================================================================
// 整体音量节拍跟踪 → 节律事件(风主令: 节律直接由音频分析产生, 由整体音量决定
// 而不看频率; 原低频谱通量起音过滤节律已废除)。
//   1. 起音函数 o[t] = max(L[t]-L[t-1], 0), L=整体音量 dB(10·log10 总能量)
//      = 响度上升沿(dB)半波整流; 静音(总能量 < 1e-6)置 0
//   2. tempo: 起音函数自相关(τ∈[0.30,1.00]s)×对数高斯先验(中心120BPM/1octave)
//      取峰 → 拍周期 P (EMA) — 拍间隔稳定不漂
//   3. 相位: 预测窗 onset 拍检测 — 下一拍预测 t_next=上次拍+P, 窗
//      [t_next-0.25P, t_next+0.25P] 内首个显著起音(o≥门, 上升沿)=拍(即时
//      触发, 延迟=1分析步); 窗内无起音→跳拍(相位推进不触发, 静音不误报)
//   4. 确认拍起音显著 → 节律事件(冷却1s, 墙钟)
// (原 Ellis DP 滚动窗拍链实测末端逐帧跳变=拍计数虚增/相位不稳, 已废)
// ============================================================================
void AirWaveSystem::pushLoudnessSample(float totalEnergy) {
    // 预热(2s): 参考未稳不入环(两个事件源共用计数)
    float e = (std::isfinite(totalEnergy) && totalEnergy > 0.0f) ? totalEnergy : 0.0f;
    float loudDb = 10.0f * std::log10(e + 1e-7f);
    if (m_onsetWarm < kOnsetWarmSamples) {
        m_onsetWarm++; m_onsetClock += kOnsetDt; m_loudPrevDb = loudDb;
        return;
    }
    m_onsetClock += kOnsetDt;
    // 1. 起音函数 = 整体音量 dB 正向差分(响度上升 dB 数; 拍点典型 1~6dB)
    constexpr float kSilenceEnergy = 1.0e-6f;   // 整体音量静音门(≈-60dB)
    float o = 0.0f;
    if (e >= kSilenceEnergy) o = std::max(loudDb - m_loudPrevDb, 0.0f);
    m_loudPrevDb = loudDb;
    o = std::min(o, 12.0f);
    const float prevO = (m_beatHistCount > 0)
        ? m_beatHist[(m_beatHistIdx - 1 + kBeatWinN) % kBeatWinN] : 0.0f;
    m_beatHist[m_beatHistIdx] = o;
    m_beatHistIdx = (m_beatHistIdx + 1) % kBeatWinN;
    if (m_beatHistCount < kBeatWinN) m_beatHistCount++;
    const int n = m_beatHistCount;
    auto O = [&](int t) { return m_beatHist[(m_beatHistIdx - n + kBeatWinN + t) % kBeatWinN]; };

    // 2. tempo: 起音函数自相关 × 对数高斯先验(中心120BPM=30样本, σ=1octave)
    if (n >= 2 * kBeatPMax) {
        float bestSc = -1e30f; int acfP = kBeatPMax;
        for (int p = kBeatPMin; p <= kBeatPMax; p++) {
            float ac = 0.0f; const int cnt = n - p;
            for (int t = 0; t < cnt; t++) ac += O(t) * O(t + p);
            ac /= float(std::max(cnt, 1));
            float lp = std::log(float(p) / 30.0f);
            float sc = ac * std::exp(-0.5f * lp * lp);
            if (sc > bestSc) { bestSc = sc; acfP = p; }
        }
        // ACF 峰与当前估计同 tempo(|log2比|<0.15) → 慢 EMA 微调; 偏离(倍频跳变)
        // 锁定后只接受当前周期 ±(0.5 octave) 邻域的 ACF 峰(慢 EMA 跟踪渐变);
        // 倍频候选(八分/四分音符 ACF 峰逐帧交替)忽略; 初始化(拍数<8)或失锁
        // (连续跳拍≥3)才全范围快速采纳 ACF 峰
        const float lgR = std::log(float(acfP) / m_beatPeriod) * 1.4426950f;
        if (m_beatMiss >= 3 || m_beatCount < 8) {
            m_beatPeriod += (float(acfP) - m_beatPeriod) * 0.5f;
        } else if (std::fabs(lgR) < 0.5f) {
            m_beatPeriod += (float(acfP) - m_beatPeriod) * 0.05f;
        }
    }
    const float P = m_beatPeriod * kOnsetDt;      // 拍周期(秒)
    const double now = m_onsetClock;              // 当前样本时刻(分析时钟)
    // 3. 相位: 预测窗 onset 拍检测
    if (m_nextBeatT < 0.0) {
        // 相位未锁定: 首个显著起音(≥2dB 上升沿)定初相位
        if (o >= 2.0f && o >= prevO) {
            m_nextBeatT = now + P;
            m_lastBeatT = now;
            m_beatCount++;
            m_beatOnset = o;
            m_beatPeak = std::max(o, m_beatPeak * std::exp(-kOnsetDt / 3.0f));
            m_beatThresh = std::max(0.8f, 0.35f * m_beatPeak);
        }
        return;
    }
    // 显著度门: 绝对 0.8dB + 0.35×近期拍起音峰值包络(τ≈3s)
    m_beatPeak *= std::exp(-kOnsetDt / 3.0f);
    m_beatThresh = std::max(0.8f, 0.35f * m_beatPeak);
    const double tol = 0.18 * P;                  // 预测窗 ±(onset 时间抖动≈分析步+捕获窗)
    if (now < m_nextBeatT - tol) return;          // 未进预测窗
    const bool onset = (o >= m_beatThresh) && (o >= prevO);
    if (!onset && now < m_nextBeatT + tol) return; // 窗内等待起音
    // 确认拍: 起音帧(即时) 或 窗尾无起音(跳拍, 相位推进不触发)
    const double beatT = onset ? now : m_nextBeatT;
    m_nextBeatT = beatT + P;
    m_lastBeatT = beatT;
    m_beatCount++;
    if (!onset) { m_beatMiss++; return; }         // 跳拍: 静音/弱段不误报(连续≥3=失锁)
    m_beatOnset = o;
    m_beatPeak = std::max(o, m_beatPeak);
    // 起音确认拍间隔反馈微调拍周期(相位锁定后跟踪渐变 tempo; 间隔须在±20%内)
    if (m_prevOnsetBeatT >= 0.0) {
        const float ivS = float((beatT - m_prevOnsetBeatT) / kOnsetDt);
        const float rI = ivS / m_beatPeriod;
        if (rI > 0.8f && rI < 1.2f) m_beatPeriod += (ivS - m_beatPeriod) * 0.10f;
    }
    m_prevOnsetBeatT = beatT;
    m_beatMiss = 0;
    // 4. 节律事件: 冷却 1s(风主令, 墙钟; 容差1.5分析步防拍周期整除冷却时边界抖动)
    double nowT = platformGetTime();
    if (nowT - m_lastRhythmT < 1.0 - 1.5 * kOnsetDt) return;
    m_lastRhythmT = nowT;
    m_rhythmIdx++;
    m_rhythmHold = kEventHoldS;
    m_rhythmPulse = 1.0f;
    recordSoundEvent(0, o, m_analysis.bassEnergy * m_volume);   // 引擎侧事件记录(debug-server airwave events)
    m_turnHold = 1.0f;                    // 航向保持包络(昆虫等无持久航点物种)
    m_turnHoldT = 0.0f;
    // 共享转向方向(3D): 在上次方向 d 的垂直平面内随机取新方向 — 相对 d 恒为
    // 90° 转向(飞行方向垂直平面, 含爬升/俯仰; #17136 风主令, 非仅水平左右),
    // 俯仰 |y| ≤ 0.6(±37°, 防撞顶/地); 全部鱼/鸟/虫同一事件转向同一方向
    {
        const float dx = m_turnX, dy = m_turnY, dz = m_turnZ;
        // side = normalize(cross(d, 世界竖直(0,1,0))) = (dz, 0, -dx); up' = cross(side, d)
        float sx = dz, sy = 0.0f, sz = -dx;
        float sl = std::sqrt(sx * sx + sz * sz);
        if (sl < 1e-4f) { sx = 1.0f; sz = 0.0f; sl = 1.0f; }   // d 近竖直退化
        sx /= sl; sz /= sl;
        const float ux = -sz * dy, uy = sz * dx - sx * dz, uz = sx * dy;
        // 垂直平面内随机角 θ: 俯仰 |sinθ|≤0.6 → θ∈±asin(0.6) 或 π±asin(0.6)
        const float thMax = std::asin(0.6f);
        const float r01 = float(frand::u32() & 0x00FFFFFFu) * (1.0f / 16777216.0f);
        float th = (2.0f * r01 - 1.0f) * thMax;
        if (frand::u32() & 1u) th += 3.14159265f;
        const float c = std::cos(th), s = std::sin(th);
        m_turnX = c * sx + s * ux;
        m_turnY = c * sy + s * uy;
        m_turnZ = c * sz + s * uz;
    }
}

// ============================================================================
// 低频谱通量起音 → 大音量重低音事件(驱散, 默认关):
// 40~120Hz 六带 log 幅度正差分和 = 谱通量(鼓点攻击沿; 持续低音不产生通量) →
// 上穿自适应阈值(2.0×前1.5s均值)=起音; 低频绝对响度(bass×volume) ≥ 大音量门 且
// 冷却3s 且 开关开 → 0.3s 驱散脉冲。事件当帧置脉冲 → 同帧传粒子 uniform。
// ============================================================================
void AirWaveSystem::pushOnsetSample(const float* bandEnergy) {

    // 六带中心频率 40/50/60/80/100/120Hz (runAnalysisSystemAudio 的 freqs[7..12])
    static const int kBands[kOnsetBands] = {7, 8, 9, 10, 11, 12};
    float flux = 0.0f;
    for (int b = 0; b < kOnsetBands; b++) {
        float e = bandEnergy[kBands[b]];
        if (!std::isfinite(e) || e < 0.0f) e = 0.0f;
        // 各带能量运行均值(τ≈2s)作 log 参考; 相对参考的 log 幅度增量=攻击沿
        if (m_onsetWarm == 0) m_bandRef[b] = e;
        else m_bandRef[b] += (e - m_bandRef[b]) * (kOnsetDt / 2.0f);
        float lg = std::log1p(10.0f * e / (m_bandRef[b] + 1e-12f));
        if (m_onsetWarm > 0) {
            float d = lg - m_bandLog[b];
            if (d > 0.0f) flux += d;
        }
        m_bandLog[b] = lg;
    }
    if (!std::isfinite(flux)) flux = 0.0f;
    if (m_onsetWarm < kOnsetWarmSamples) return;  // 预热计数/时钟由 pushLoudnessSample 推进
    flux = std::min(flux, 40.0f);
    m_onsetFlux = flux;

    // 通量历史环
    m_onsetHist[m_onsetHistIdx] = flux;
    m_onsetHistIdx = (m_onsetHistIdx + 1) % kOnsetHistN;
    if (m_onsetHistCount < kOnsetHistN) m_onsetHistCount++;
    if (m_onsetHistCount < kOnsetThreshWin) return;

    // 自适应阈值 = 2.0 × 前 kOnsetThreshWin 样本均值; 上穿=起音
    float sum = 0.0f;
    for (int k = 1; k <= kOnsetThreshWin; k++)
        sum += m_onsetHist[(m_onsetHistIdx - 1 - k + 2 * kOnsetHistN) % kOnsetHistN];
    m_onsetThresh = 2.0f * sum / float(kOnsetThreshWin);
    float prev = m_onsetHist[(m_onsetHistIdx - 2 + 2 * kOnsetHistN) % kOnsetHistN];
    bool onset = (flux >= m_onsetThresh) && (prev < m_onsetThresh);
    if (!onset) return;
    m_onsetCount++;

    if (!onset) return;
    m_onsetCount++;
    if (!m_disperseEnabled) return;   // 驱散开关关: 低频起音无消费者

    // ---- 大音量重低音事件(驱散, 默认关; 脉冲保持 kEventHoldS) ----
    float loud = m_analysis.bassEnergy * m_volume;
    if (!std::isfinite(loud) || loud < 0.0f) loud = 0.0f;
    // 冷却 3s(风主令): 重低音响应不连续触发, 每3秒最多一次(墙钟;
    // ⚠不用 m_onsetClock: 实际泵步数偏离60Hz时冷却秒数会缩水)
    constexpr float kDisperseCooldown = 3.0f;
    double nowT = platformGetTime();
    if (nowT - m_lastDisperseT < kDisperseCooldown) return;
    constexpr float kLoudMin = 7.0e-4f;     // 大音量门(实测低频 p94 附近)
    constexpr float kLoudRange = 1.8e-3f;   // 满幅区间(实测峰值 ≈2.5e-3)
    float amp = std::clamp((loud - kLoudMin) / kLoudRange, 0.0f, 1.0f);
    if (amp <= 0.0f) return;
    m_lastDisperseT = nowT;
    m_disperseIdx++;
    m_disperseHold = kEventHoldS;
    m_dispersePulse = 1.0f;
    recordSoundEvent(1, flux, loud);
}

void AirWaveSystem::recordSoundEvent(int type, float strength, float loud) {
    SoundEventRec& r = m_eventRec[m_eventRecIdx];
    r.t = platformGetTime();
    r.type = type;
    r.strength = strength;
    r.loud = loud;
    m_eventRecIdx = (m_eventRecIdx + 1) % kEventRecN;
    if (m_eventRecCount < kEventRecN) m_eventRecCount++;
}

AirWaveSystem::SoundEventStats AirWaveSystem::getSoundEventStats() const {
    SoundEventStats s;
    s.rhythmCount = m_rhythmIdx;
    s.disperseCount = m_disperseIdx;
    s.onsetCount = m_onsetCount;
    s.flux = m_onsetFlux;
    s.thresh = m_onsetThresh;
    s.bass = m_analysis.bassEnergy;
    s.loud = m_analysis.bassEnergy * m_volume;
    // 节拍跟踪(整体音量): 周期秒/BPM/拍计数/最近拍时刻/最近拍起音dB/显著度门
    s.period = m_beatPeriod * kOnsetDt;
    s.bpm = 60.0f / std::max(s.period, 1e-3f);
    s.beatCount = m_beatCount;
    s.lastBeatT = m_lastBeatT;
    s.beatOnset = m_beatOnset;
    s.beatThresh = m_beatThresh;
    s.disperseEnabled = m_disperseEnabled;
    return s;
}

void AirWaveSystem::getSoundEvents(std::vector<SoundEventRec>& out) const {
    out.clear();
    for (int i = 0; i < m_eventRecCount; i++) {
        int src = (m_eventRecIdx - m_eventRecCount + i + kEventRecN) % kEventRecN;
        out.push_back(m_eventRec[src]);
    }
}

// ============================================================================
// 声场模式: onset detection
// 对每个频段, 检测能量相对于历史均值的突变
//
// 定位算法 (标准):
//   x = clamp((R - L) / (L + R + eps), -1, 1)   立体声左右定位
//   y = 频段索引映射: band 0(最低频)→-1(底部), band 31(最高频)→+1(顶部)
//   f = 该频段当前能量相对于历史均值的比值 (力度=音量能量, 自适应归一化)
//
// 力度计算 (参照 computeIntensity 的 ratio 方式):
//   ratio = curEnergy / bandAvg (当前能量/历史均值)
//   ratio=1 → 能量持平历史, force≈0
//   ratio=2 → 明显增大, force≈0.33
//   ratio=3 → 强烈, force≈0.67
//   ratio≥4 → 爆发, force=1.0
// ============================================================================
void AirWaveSystem::detectSoundFieldEvents(float dt) {
    if (!m_soundFieldEnabled) return;

    // 预热期: 前几帧用保守值初始化EMA基线, 不触发事件
    // 保守初始化使预热结束后持续声音的ratio自然>1, 能正常触发onset
    m_sfWarmupFrames++;
    constexpr int SF_WARMUP_FRAMES = 3; // ~0.1s @30Hz, 仅需建立有效基线

    // 冷却递减
    for (int b = 0; b < 32; b++)
        m_bandCooldown[b] = std::max(m_bandCooldown[b] - dt, 0.0f);

    // 归一化系数: 基准 WINDOW_SIZE=16384 与50ms捕获窗口不同步是刻意的,
    // energyScale 对数映射阈值均按此基准调校, 不随窗口大小变化。
    constexpr int WINDOW_SIZE = 16384;
    float norm = 1.0f / (WINDOW_SIZE * WINDOW_SIZE * 0.25f);

    // 滑动平均更新系数: EMA α=0.05, 约20帧(~0.67s @30Hz分析率)收敛
    constexpr float EMA_ALPHA = 0.05f;

    // 第一遍: 更新各频段均值 + 检测触发, 收集候选事件
    struct Candidate {
        float x, y, force;
        int bandIdx;
    };
    std::vector<Candidate> candidates;

    for (int b = 0; b < 32; b++) {
        // 归一化能量 (mono) — 防御 NaN/Inf
        float monoCur = (m_leftEnergy[b] + m_rightEnergy[b]) * 0.5f * norm;
        float monoPrev = (m_leftEnergyPrev[b] + m_rightEnergyPrev[b]) * 0.5f * norm;
        if (!std::isfinite(monoCur)) monoCur = 0.0f;
        if (!std::isfinite(monoPrev)) monoPrev = 0.0f;

        // 保存上一帧能量
        m_leftEnergyPrev[b] = m_leftEnergy[b];
        m_rightEnergyPrev[b] = m_rightEnergy[b];

        // 更新滑动平均 (EMA)
        // 预热期内用保守值初始化: 设为实测能量的50%, 这样预热结束后
        // 持续声音的ratio = cur/avg = cur/(0.5*cur) = 2.0 > threshold, 能正常触发
        if (m_bandAvg[b] < 1e-15f || !std::isfinite(m_bandAvg[b]))
            m_bandAvg[b] = monoCur * 0.5f;  // 保守初始化: 实测能量的50%
        else
            m_bandAvg[b] = m_bandAvg[b] * (1.0f - EMA_ALPHA) + monoCur * EMA_ALPHA;

        // 预热期: 仅积累EMA基线, 不触发事件
        if (m_sfWarmupFrames <= SF_WARMUP_FRAMES) continue;

        if (m_bandCooldown[b] > 0.0f) continue;

        // 无阈值设计: 完全由力度(能量)控制
        // force = 相对变化(ratio) × 绝对能量(音量), 小音量→力度低, 大音量→力度高
        float ratio = (m_bandAvg[b] > 1e-15f)
                      ? (monoCur / m_bandAvg[b]) : 0.0f;

        // ratio > 1 才有意义 (能量高于平均)
        if (ratio <= 1.0f) continue;

        // 相对变化部分: (ratio-1)/3 映射到 0~1
        float relForce = std::clamp((ratio - 1.0f) / 3.0f, 0.0f, 1.0f);

        // 绝对能量部分: 对数映射反映实际音量 (#2267 分段线性)
        // 典型值: 强音monoCur≈1e-4, 中等≈1e-6, 微弱≈1e-8
        // 强音段 (1e-7~1e-4): (lg+10)/6, lg=-7→0.5, lg=-4(强音)→1.0
        //   与旧单段曲线完全一致, 标准/高音量手感与#10288标定零漂移
        // 低音量段 (1e-13~1e-7): 斜率减半 0.5×(lg+13)/6, 1e-10→0.25, 1e-13→0
        //   低音量事件不再被归零丢弃, 按线性比例产生浅水波;
        //   1e-13(≈-130dBFS, 信噪底)以下仍触底为0, 只防微量信噪杂波
        float energyScale = 0.0f;
        if (monoCur > 1e-15f) {
            float lg = log10f(monoCur);
            if (lg >= -7.0f)
                energyScale = std::clamp((lg + 10.0f) / 6.0f, 0.0f, 1.0f);
            else
                energyScale = std::clamp(0.5f * (lg + 13.0f) / 6.0f, 0.0f, 0.5f);
        }
        if (energyScale < 0.01f) continue;

        float force = relForce * energyScale;
        if (force < 0.01f) continue;

        // 频段力度系数: 律动力度(beatMult)作用于中高频, 重低音力度(bassMult)作用于低频
        float freqCoeff = 1.0f;
        if (b < 12)
            freqCoeff = m_bassMult / 100.0f;   // bass频段: 重低音力度系数
        else
            freqCoeff = m_beatMult / 50.0f;    // mid/treble频段: 律动力度系数
        force = std::clamp(force * freqCoeff, 0.0f, 1.0f);

        // 立体声定位: x = (R - L) / (L + R)
        float sumLR = m_leftEnergy[b] + m_rightEnergy[b];
        float x = (sumLR > 1e-12f)
                  ? std::clamp((m_rightEnergy[b] - m_leftEnergy[b]) / sumLR, -1.0f, 1.0f)
                  : 0.0f;

        // 频率定位: y = 线性映射 band index
        float y = -1.0f + 2.0f * (float)b / 31.0f;

        candidates.push_back({x, y, force, b});
    }


    if (candidates.empty()) return;

    // 第二遍: 合并相邻频段 (band index 差≤2 的合并为一个)
    // 合并规则: 能量加权平均 x/y, 取最大 force
    // 同时记录所有被合并的 bandIdx 用于冷却设置
    std::vector<Candidate> merged;
    std::vector<std::vector<int>> mergedBands; // 每个merged事件包含的band列表
    std::vector<bool> used(candidates.size(), false);

    for (size_t i = 0; i < candidates.size(); i++) {
        if (used[i]) continue;
        Candidate m = candidates[i];
        used[i] = true;
        float totalForce = m.force;
        std::vector<int> bandList = {m.bandIdx};

        // 合并的范围扩展: 使用当前已合并band的最大最小值来判断
        int minBand = m.bandIdx;
        int maxBand = m.bandIdx;

        for (size_t j = i + 1; j < candidates.size(); j++) {
            if (used[j]) continue;
            int bj = candidates[j].bandIdx;
            // 如果与当前合并组中任一band相差≤2, 则合并
            bool adjacent = (bj >= minBand - 2 && bj <= maxBand + 2);
            if (adjacent) {
                float f = candidates[j].force;
                m.x = (m.x * totalForce + candidates[j].x * f) / (totalForce + f);
                m.y = (m.y * totalForce + candidates[j].y * f) / (totalForce + f);
                m.force = std::max(m.force, f);
                totalForce += f;
                bandList.push_back(bj);
                minBand = std::min(minBand, bj);
                maxBand = std::max(maxBand, bj);
                used[j] = true;
            }
        }
        merged.push_back(m);
        mergedBands.push_back(std::move(bandList));
    }

    // 第三遍: 按force排序, 只保留最强的几个 (防混乱)
    // 合并索引和bandList同步排序
    std::vector<int> order(merged.size());
    for (size_t i = 0; i < merged.size(); i++) order[i] = (int)i;
    std::sort(order.begin(), order.end(),
              [&](int a, int b) { return merged[a].force > merged[b].force; });

    constexpr int MAX_EVENTS_PER_FRAME = 6;
    int count = std::min((int)merged.size(), MAX_EVENTS_PER_FRAME);

    for (int i = 0; i < count; i++) {
        int idx = order[i];
        int centerBand = merged[idx].bandIdx;

        // 对合并组中所有band设置冷却, 防止下一帧重复触发
        float cd = 0.2f;
        if (centerBand < 12) cd = 0.22f;
        else if (centerBand < 23) cd = 0.22f;
        for (int b : mergedBands[idx])
            m_bandCooldown[b] = cd;

        SoundFieldImpact impact;
        impact.x = merged[idx].x;
        impact.y = merged[idx].y;
        impact.force = merged[idx].force * m_volume;
        m_soundFieldImpacts.push_back(impact);
    }
}

// ============================================================================
// 分析逻辑: 律动检测 + 力度计算
// ============================================================================
void AirWaveSystem::computeIntensity(float dt) {
    // 固定时间间隔采样能量历史 (与面板曲线一样, fps解耦)
    // 这样HISTORY_SIZE=256在任何fps下都覆盖相同的时间窗口(~4.3秒 @60采样/秒)
    m_beatAccumulator += dt;
    constexpr float BEAT_SAMPLE_INTERVAL = 1.0f / 60.0f;
    while (m_beatAccumulator >= BEAT_SAMPLE_INTERVAL) {
        m_beatAccumulator -= BEAT_SAMPLE_INTERVAL;
        m_historyIdx = (m_historyIdx + 1) % HISTORY_SIZE;
        // 防御: NaN/Inf 绝不进入历史环形缓冲区
        // 一旦污染会导致 sum=NaN → avg=NaN → ratio=0 永久死锁
        float bassE = m_analysis.bassEnergy;
        float totalE = m_analysis.totalEnergy;
        if (!std::isfinite(bassE)) bassE = 0.0f;
        if (!std::isfinite(totalE)) totalE = 0.0f;
        m_bassHistory[m_historyIdx] = bassE;
        m_energyHistory[m_historyIdx] = totalE;
    }

    // 历史均值 (bass + total energy) — 跳过残留的 NaN/Inf (防御性)
    float bassSum = 0, energySum = 0;
    for (int i = 0; i < HISTORY_SIZE; i++) {
        float bv = m_bassHistory[i];
        float ev = m_energyHistory[i];
        if (std::isfinite(bv)) bassSum += bv;
        if (std::isfinite(ev)) energySum += ev;
    }
    m_bassAvg = bassSum / HISTORY_SIZE;
    m_energyAvg = energySum / HISTORY_SIZE;

    // 能量变化率
    m_analysis.bassDerivative = m_analysis.bassEnergy - m_bassPrev;
    m_bassPrev = m_analysis.bassEnergy;
    m_analysis.totalDerivative = m_analysis.totalEnergy - m_totalPrev;
    m_totalPrev = m_analysis.totalEnergy;

    float bassRatio = (m_bassAvg > 1e-10f) ?
                      (m_analysis.bassEnergy / (m_bassAvg + 1e-10f)) : 0;
    float totalRatio = (m_energyAvg > 1e-10f) ?
                       (m_analysis.totalEnergy / (m_energyAvg + 1e-10f)) : 0;

    // 系统音频为连续PCM频谱能量, 使用 PCM 阈值
    const float beatThreshold   = 1.44f;
    const float bassThreshold   = 2.5f;
    const float intensityDiv    = 3.0f;
    const float burstDriveBase  = 2.5f; // set_bass_burst_drive 的 t 计算
    const float burstDriveRange = 5.0f;

    // ---- 连续强度 (全频驱动) ----
    // intensity 由全频能量比值映射, 范围0~1
    float rawIntensity = std::clamp(totalRatio / intensityDiv, 0.0f, 1.0f);
    m_analysis.intensity = std::isfinite(rawIntensity) ? rawIntensity : 0.0f;

    // 冷却
    m_beatCooldown = std::max(m_beatCooldown - dt, 0.0f);
    m_bassBurstCooldown = std::max(m_bassBurstCooldown - dt, 0.0f);

    // 律动检测 — 独立, 基于全频能量
    m_analysis.beatFlag = 0;
    m_analysis.bassBurstFlag = 0;

    if (totalRatio > beatThreshold && m_analysis.totalDerivative > 0 && m_beatCooldown <= 0) {
        m_analysis.beatFlag = 1;
        m_beatCooldown = 0.15f;
    }

    // 重低音爆发 — 独立检测, 基于bass频段 (与律动独立, 可同时触发)
    // bassRatio = bassEnergy / bassAvg
    // 爆发窗口 = 声浪持续时间 m_duration (粒子发射倍增 / 水波冲击共用)
    if (bassRatio > bassThreshold && m_analysis.bassDerivative > 0 && m_bassBurstCooldown <= 0) {
        m_analysis.bassBurstFlag = 1;
        float burstWin = m_duration;
        if (burstWin < 0.05f) burstWin = 0.05f;
        m_bassBurstCooldown = burstWin;
    }

    // ---- 力度倍率叠加 (不互斥) ----
    // 基础事件倍率: 1.0 + 律动 + 重低音 (加法叠加)
    // idleMult: 总体力度系数(乘法), 控制声浪对全图布料的整体强度
    //   idleMult=0 → 零力度(布料冻结); idleMult=1 → 标准; idleMult=2 → 双倍
    float eventBoost = 1.0f;
    if (m_analysis.beatFlag) eventBoost += m_beatMult;
    if (m_analysis.bassBurstFlag) eventBoost += m_bassMult;

    // 事件类型记录 (仅用于面板UI指示器显示)
    if (m_analysis.bassBurstFlag)
        m_currentEvent = EventType::BassBurst;
    else if (m_analysis.beatFlag)
        m_currentEvent = EventType::Beat;
    else
        m_currentEvent = EventType::Idle;

    // 连续力度 = baseWindForce * intensity(全频) * eventBoost * volume * idleMult
    // intensity保证连续性(0~1), eventBoost提供事件放大, idleMult控制整体强度
    m_currentMult = eventBoost;

    // ---- 声浪事件脉冲包络: 事件触发→1, 0.3s 高电平后 τ=0.12s 衰减 ----
    // (事件本体的触发/限速在 pushOnsetSample; 此处只做包络时间推进)
    // 保持期满后指数回落 τ=0.04s(#17136: 原 τ0.12 回落拖到 ~0.5s, 加速观感远超
    // 0.15s 需求; 0.04s 回到 5% 仅 ~0.12s, 总观感 ≈0.25s 且速度不突变)
    m_rhythmHold = std::max(m_rhythmHold - dt, 0.0f);
    if (m_rhythmHold > 0.0f) m_rhythmPulse = 1.0f;
    else m_rhythmPulse *= std::exp(-dt / 0.04f);
    if (m_rhythmPulse < 1e-3f) m_rhythmPulse = 0.0f;
    m_disperseHold = std::max(m_disperseHold - dt, 0.0f);
    if (m_disperseHold > 0.0f) m_dispersePulse = 1.0f;
    else m_dispersePulse *= std::exp(-dt / 0.04f);
    if (m_dispersePulse < 1e-3f) m_dispersePulse = 0.0f;
    // 航向保持包络: 平台 0.65s(昆虫稳定飞新方向) 后 0.3s 线性衰减(总 ~0.95s≈
    // 冷却期, 下一事件重置); 原纯线性 0.8s 在 0.35s 后权重<0.56 即被巡游 seek 混回
    m_turnHoldT += dt;
    m_turnHold = (m_turnHoldT < 0.65f) ? 1.0f
                : std::max(1.0f - (m_turnHoldT - 0.65f) / 0.3f, 0.0f);

    // 粒子/水波驱动: 爆发窗口内按 live bassRatio → intensity01
    // t = clamp((bassRatio - burstDriveBase) / burstDriveRange, 0, 1)
    // 仅在窗口开着或需要清零时回调，避免每帧冗余写 0
    if (m_enabled && m_bassBurstCooldown > 0.0f) {
        float t = (bassRatio - burstDriveBase) / burstDriveRange;
        if (t < 0.0f) t = 0.0f;
        if (t > 1.0f) t = 1.0f;
        plugins().setBassBurstDrive(t, m_bassBurstCooldown);
        m_bassDrivePushed = true;
    } else if (m_bassDrivePushed) {
        plugins().setBassBurstDrive(0.0f, 0.0f);
        m_bassDrivePushed = false;
    }
}

void AirWaveSystem::applyForces(float dt) {
    // ================================================================
    // 完全分离的双通道力度模型
    //   通道1 (曲线柔体): totalForce(含事件倍率) × 力度方向 → direct_wind
    //     GPU shader中仅曲线粒子(isCurveParticle)受此力影响
    //   通道2 (全图布料): totalForce × 气动方向 → cloth_wind
    //     GPU shader中仅布料粒子(!isCurveParticle)受此力影响
    // ================================================================
    float totalForce = m_baseWindForce * m_analysis.intensity * m_currentMult * m_volume;

    // ---- 力度方向 (曲线柔体通道) ----
    // 3D空间风向(与天空云风向同语义#11550): 0~360°(0=北+Z深处,90=右,顺时针); -1=随机
    m_dirTimer -= dt;
    if (m_dirTimer <= 0) {
        m_dirTimer = 0.2f + (float)(frand::u32() % 100) / 100.0f * 0.3f;
        if (m_direction < 0.0f) {
            float angle = (float)(frand::u32() % 360) / 360.0f * 2.0f * 3.14159265f;
            m_dirX = sinf(angle);
            m_dirZ = cosf(angle);
        } else {
            float angle = m_direction * 3.14159265f / 180.0f;
            angle += ((float)(frand::u32() % 100) / 100.0f - 0.5f) * 0.52f;
            m_dirX = sinf(angle);
            m_dirZ = cosf(angle);
        }
    }

    // ---- 气动方向 (全图布料通道) ----
    m_aeroDirTimer -= dt;
    if (m_aeroDirTimer <= 0) {
        m_aeroDirTimer = 0.2f + (float)(frand::u32() % 100) / 100.0f * 0.3f;
        if (m_aeroDirection < 0.0f) {
            float angle = (float)(frand::u32() % 360) / 360.0f * 2.0f * 3.14159265f;
            m_aeroDirX = sinf(angle);
            m_aeroDirZ = cosf(angle);
        } else {
            float angle = m_aeroDirection * 3.14159265f / 180.0f;
            angle += ((float)(frand::u32() % 100) / 100.0f - 0.5f) * 0.52f;
            m_aeroDirX = sinf(angle);
            m_aeroDirZ = cosf(angle);
        }
    }

    // ---- 通道1: 曲线柔体力 (力度方向) ----
    m_forceTargetX = m_dirX * totalForce;
    m_forceTargetZ = m_dirZ * totalForce;

    float decayRate = 1.0f / m_duration;
    float attackRate = 20.0f;
    float rateX = (std::abs(m_forceTargetX) > std::abs(m_forceDecayX)) ? attackRate : decayRate;
    float rateZ = (std::abs(m_forceTargetZ) > std::abs(m_forceDecayZ)) ? attackRate : decayRate;
    float alphaX = 1.0f - expf(-rateX * dt);
    float alphaZ = 1.0f - expf(-rateZ * dt);
    m_forceDecayX += (m_forceTargetX - m_forceDecayX) * alphaX;
    m_forceDecayZ += (m_forceTargetZ - m_forceDecayZ) * alphaZ;

    float finalMag = std::sqrt(m_forceDecayX * m_forceDecayX + m_forceDecayZ * m_forceDecayZ);
    if (m_enabled && finalMag > 1e-7f) {
        setDirectWind(true, m_forceDecayX, m_forceDecayZ,
                      m_wavelength, m_frequency);
    } else {
        setDirectWind(false, 0, 0, 0, 0);
    }

    // ---- 通道2: 全图布料力 (气动方向) ----
    // 布料力 = baseForce × intensity × eventMult × volume (包含事件倍率, 与曲线通道一致)
    // GPU shader中布料粒子额外乘以clothBoost(airwaveClothBoost×idleMult)放大
    float clothForce = m_baseWindForce * m_analysis.intensity * m_currentMult * m_volume;
    m_clothForceTargetX = m_aeroDirX * clothForce;
    m_clothForceTargetZ = m_aeroDirZ * clothForce;

    float crateX = (std::abs(m_clothForceTargetX) > std::abs(m_clothForceDecayX)) ? attackRate : decayRate;
    float crateZ = (std::abs(m_clothForceTargetZ) > std::abs(m_clothForceDecayZ)) ? attackRate : decayRate;
    float calphaX = 1.0f - expf(-crateX * dt);
    float calphaZ = 1.0f - expf(-crateZ * dt);
    m_clothForceDecayX += (m_clothForceTargetX - m_clothForceDecayX) * calphaX;
    m_clothForceDecayZ += (m_clothForceTargetZ - m_clothForceDecayZ) * calphaZ;

    float clothMag = std::sqrt(m_clothForceDecayX * m_clothForceDecayX +
                               m_clothForceDecayZ * m_clothForceDecayZ);
    if (m_enabled && clothMag > 1e-7f) {
        setClothWind(true, m_clothForceDecayX, m_clothForceDecayZ);
    } else {
        setClothWind(false, 0, 0);
    }
}

void AirWaveSystem::update(double playbackPos, float dt) {
    if (!m_enabled) {
        setDirectWind(false, 0, 0, 0, 0);
        setClothWind(false, 0, 0);
        resetBehaviorEnvelopes();   // 残留声浪事件脉冲不得继续驱动粒子行为
        if (m_bassDrivePushed) {
            plugins().setBassBurstDrive(0.0f, 0.0f);
            m_bassDrivePushed = false;
        }
        // 恢复布料override
        if (m_clothOverrideActive) {
            setClothOverride(false);
            m_clothOverrideActive = false;
        }
        // 恢复force disable
        setClothForceDisable(false);
        return;
    }

    // idleMult>0: 强制启用全图布料(无线框时背景扰动需要)
    // idleMult=0: 强制禁用全图布料(有线框时冻结外层布料粒子)
    bool needOverride = (m_idleMult > 0.0f);
    if (needOverride != m_clothOverrideActive) {
        setClothOverride(needOverride);
        m_clothOverrideActive = needOverride;
    }

    // ============================================================
    // 系统音频模式: 使用 WASAPI Loopback 实时捕获系统声音
    // 不依赖文件解码, 不依赖播放位置, 可在图片模式工作
    // ============================================================
    if (dt > 0.0f && m_sysCapture.isReady()) {
        m_analysisAccumulator += dt;
        // 频谱分析 60Hz: 声浪事件(节律/重低音)检测延迟 = 1分析步(16.7ms)+捕获窗,
        // 保证事件到粒子行为 < 50ms
        constexpr float ANALYSIS_INTERVAL = 1.0f / 60.0f;
        bool analysed = false;
        if (m_analysisAccumulator >= ANALYSIS_INTERVAL) {
            m_analysisAccumulator = std::fmod(m_analysisAccumulator, ANALYSIS_INTERVAL);
            runAnalysisSystemAudio();
            analysed = true;
        }
        // 声场冲击事件仍按 30Hz 节拍(与原行为一致)
        if (analysed && m_soundFieldEnabled) {
            m_sfAccumulator += dt;
            constexpr float SF_INTERVAL = 1.0f / 30.0f;
            if (m_sfAccumulator >= SF_INTERVAL) {
                m_sfAccumulator = std::fmod(m_sfAccumulator, SF_INTERVAL);
                detectSoundFieldEvents(dt);
            }
        }
    }
    computeIntensity(dt);
    applyForces(dt);
    // 记录历史数据
    m_histAccumulator += dt;
    constexpr float HIST_SAMPLE_INTERVAL = 1.0f / 60.0f;
    while (m_histAccumulator >= HIST_SAMPLE_INTERVAL) {
        m_histAccumulator -= HIST_SAMPLE_INTERVAL;
        m_bassHist[m_histOffset] = m_analysis.bassEnergy;
        m_forceHist[m_histOffset] = getCurrentForceMag();
        m_intensityHist[m_histOffset] = m_analysis.intensity;
        m_histOffset = (m_histOffset + 1) % HISTORY_LEN;
    }
}

void AirWaveSystem::shutdown() {
    // 停止系统音频捕获
    m_sysCapture.stop();
    m_systemMode = false;
    // 恢复布料override
    restoreClothOverride();
}

void AirWaveSystem::restoreClothOverride() {
    if (m_clothOverrideActive) {
        setClothOverride(false);
        m_clothOverrideActive = false;
    }
    // 同时恢复force disable
    setClothForceDisable(false);
}

void AirWaveSystem::setEnabled(bool enabled) {
    m_enabled = enabled;
    if (!enabled) {
        m_forceDecayX = 0;
        m_forceDecayZ = 0;
        m_clothForceDecayX = 0;
        m_clothForceDecayZ = 0;
    }
}

void AirWaveSystem::setSystemMode(bool enabled) {
    if (m_systemMode == enabled) return;
    m_systemMode = enabled;
    if (enabled) {
        // 启动系统音频捕获
        if (!m_sysCapture.start()) {
            dbgPrint("[声浪] 系统音频捕获启动失败\n");
            m_systemMode = false;
        }
    } else {
        // 停止系统音频捕获
        m_sysCapture.stop();
    }
}

void AirWaveSystem::setMultipliers(float beat, float bass, float idle) {
    m_beatMult = beat;
    m_bassMult = bass;
    m_idleMult = idle;
}

std::vector<SoundFieldImpact> AirWaveSystem::consumeSoundFieldImpacts() {
    std::vector<SoundFieldImpact> result;
    result.swap(m_soundFieldImpacts);
    return result;
}

// 全局实例
AirWaveSystem g_airwave;

// ============================================================================
// 主体接入: 每帧更新 (参数同步 + 固定步进 + 声场冲击分发)
// ============================================================================
void frameUpdateAirwave() {
    static double s_lastUpdateTime = 0;
    static float s_airwaveAccumulator = 0;
    static bool s_prevPanelOpen = false;

    // 视频模式(视频/动画GIF, 走MPV音视频管线)禁用音频分析与全图气动。
    //   停止WASAPI Loopback捕获(省CPU); 面板强制关闭; 声浪整体停用。
    // 音乐模式(isMusic)不受影响。
    bool isVideoMode = g_viewer.isVideo || g_viewer.isAnimatedGif;
    bool isMusicMode = g_viewer.isMusic;

    // 图片模式: 分析必要条件 = 柔体线框 或 水波特效(hasWaterRippleEffect
    //   =水面线框, #10446)。声浪力仅作用于曲线柔体, 声场冲击仅作用于水波,
    //   两者都无 → 分析结果无处消费 → 停捕获+跳过分析。
    // 音乐模式无条件需要分析; 声浪面板打开时保持分析(实时曲线监控)。
    // 粒子发射器(云雾/烟雾等)与全屏粒子带声浪系数>0 也是消费方, 需一并判定。
    bool hasCurves = false;
    bool hasRipple = false;
    bool hasParticleWindConsumer = false;
    bool hasSwayConsumer = false;   // 树林/草地摆动消费声浪(阵风)
    bool skipByNoFx = false;
    if (!isVideoMode && !isMusicMode && !g_config.airwavePanelOpen) {
        hasCurves = hasSoftbodyCurves(g_overlay.currentCurves());
        hasRipple = hasWaterRippleEffect();
        hasParticleWindConsumer =
            (particles::g_particleSystem &&
             particles::g_particleSystem->hasExternalWindConsumers()) ||
            (particles::g_particleSystemFS && // 全屏粒子同为声浪消费者
             particles::g_particleSystemFS->hasExternalWindConsumers());
        hasSwayConsumer = hasWindSwayCurves();
        if (!hasCurves && !hasRipple && !hasParticleWindConsumer &&
            !hasSwayConsumer)
            skipByNoFx = true;
    }

    // 每帧从g_config同步参数到声浪系统（设置窗口/面板/切图per-image覆盖的修改都生效）
    // 参数同步必须在主循环完成, 与面板是否打开无关。
    // 面板只是调整参数的工具(写g_config), 不是参数/默认值的来源;
    // 面板UI每帧从g_config初始化显示, 面板关闭时参数仍来自g_config。
    g_airwave.setEnabled(isVideoMode ? false : g_config.airwaveEnabled);
    g_airwave.setSoundField(g_config.airwaveSoundField);
    g_airwave.setDisperseEnabled(g_config.airwaveDisperse);  // 大音量重低音驱散(默认关)
    g_airwave.setVolume(g_config.airwaveVolume);
    g_airwave.setDuration(g_config.airwaveDuration);
    g_airwave.setWavelength(g_config.airwaveWavelength);
    g_airwave.setFrequency(g_config.airwaveFrequency);
    g_airwave.setMultipliers(g_config.airwaveBeatMult,
                             g_config.airwaveBassMult,
                             g_config.airwaveIdleMult);
    g_airwave.setDirection(g_config.airwaveDirection);
    g_airwave.setAeroDirection(g_config.airwaveAeroDirection);
    g_airwave.setBaseWindForce(g_config.airwaveBaseForce * g_config.forceFactor);

    // 系统音频捕获按需启停: 视频模式 或 无柔体/水波消费方(图片模式)
    // → 停止WASAPI Loopback捕获线程(彻底停止音频分析, 省CPU);
    // 其余情况(音乐模式/有特效/面板打开)统一启用 (捕获窗口固定50ms, 无配置项)
    g_airwave.setSystemMode(!isVideoMode && !skipByNoFx);

    // 视频模式强制关闭声浪面板(J键/热键已禁用, 面板失去入口;
    // 此处兜底: 音乐/图片模式打开面板后切到视频 → 立即关闭)
    // 3D模型查看模式(fbx)特效不支持 — 同款兜底(#2636)
    bool isFbxView = g_viewer.fbxPlayer.isLoaded() || g_viewer.pendingFbxLoad;
    if ((isVideoMode || isFbxView) && g_config.airwavePanelOpen) {
        g_config.airwavePanelOpen = false;
        dbgPrint("[声浪#1684] 视频/3D模型模式: 声浪/声场面板已强制关闭\n");
    }

    // 检测airwavePanelOpen变化: false→true时设置justOpened标记(重置面板跟随位置)
    {
        bool curPanelOpen = g_config.airwavePanelOpen;
        if (curPanelOpen && !s_prevPanelOpen) {
            g_airwavePanelJustOpened = true;  // airwave_panel.cpp (同命名空间)
        }
        s_prevPanelOpen = curPanelOpen;
    }

    bool awEnabled = g_airwave.isEnabled();
    bool isSystemMode = g_airwave.isSystemMode();

    // 声浪活跃 = 声浪开关开启 且 系统音频模式可用 (统一系统音频驱动)
    // (skipByNoFx 时捕获已停, isSystemMode=false → airwaveActive 自然为 false)
    bool airwaveActive = awEnabled && isSystemMode;

    // 诊断探针(--debug 日志): 每秒输出声浪活跃链路状态 → 平直问题定位:
    // enabled/systemMode/panelOpen/曲线数/粒子数/捕获就绪/样本量/低音能量,
    // 以及已同步参数值(beat/bass/idle/vol/dur/base) — 验证面板关闭时
    // 参数同样来自 g_config。
    {
        static double s_lastProbe = -1.0;
        double nowT = platformGetTime();
        if (nowT - s_lastProbe >= 1.0) {
            s_lastProbe = nowT;
            dbgPrint("[声浪#1669] active=%d enabled=%d sys=%d panel=%d music=%d "
                     "video=%d "
                     "curves=%d parts=%d skipNoFx=%d capReady=%d avail=%d bass=%.5g "
                     "#1691 beat=%.1f bassM=%.1f idle=%.2f vol=%.2f dur=%.3f "
                     "base=%.6g\n",
                     (int)airwaveActive, (int)awEnabled, (int)isSystemMode,
                     (int)g_config.airwavePanelOpen, (int)isMusicMode,
                     (int)isVideoMode,
                     (int)countSoftbodyCurves(g_overlay.currentCurves()),
                     (int)g_softbody.particleCount, (int)skipByNoFx,
                     (int)g_airwave.isSystemAudioReady(),
                     g_airwave.getSystemAudioAvailable(),
                     g_airwave.getAnalysis().bassEnergy,
                     g_config.airwaveBeatMult, g_config.airwaveBassMult,
                     g_config.airwaveIdleMult, g_config.airwaveVolume,
                     g_config.airwaveDuration,
                     g_config.airwaveBaseForce * g_config.forceFactor);
        }
    }

    if (airwaveActive) {
        // ── 系统音频模式 (音乐/图片模式统一) ──
        // 系统音频不依赖播放位置, playbackPos 传 0
        double curTime = platformGetTime();
        float frameDt = (s_lastUpdateTime > 0)
            ? std::clamp((float)(curTime - s_lastUpdateTime), 0.001f, 0.1f)
            : 1.0f / 60.0f;
        s_lastUpdateTime = curTime;

        constexpr float AIRWAVE_FIXED_DT = 1.0f / 60.0f;
        s_airwaveAccumulator += frameDt;
        if (s_airwaveAccumulator > AIRWAVE_FIXED_DT * 4)
            s_airwaveAccumulator = AIRWAVE_FIXED_DT * 2;
        int maxSteps = 4;
        while (s_airwaveAccumulator >= AIRWAVE_FIXED_DT && maxSteps-- > 0) {
            s_airwaveAccumulator -= AIRWAVE_FIXED_DT;
            g_airwave.update(0.0, AIRWAVE_FIXED_DT);
        }
        if (g_airwave.isSoundFieldEnabled()) {
            auto impacts = g_airwave.consumeSoundFieldImpacts();
            for (const auto& imp : impacts) {
                plugins().addSoundFieldImpact(imp.x, imp.y, imp.force);
            }
        }
    } else {
        // 声浪不活跃: 关闭直接风力+布料风力, 恢复布料override和forceDisable
        setDirectWind(false, 0, 0, 0, 0);
        setClothWind(false, 0, 0);
        g_airwave.resetBehaviorEnvelopes();  // 残留事件脉冲不得持续驱动粒子行为
        g_airwave.restoreClothOverride();
        setClothForceDisable(false);
        // 清低音爆发驱动残留(视频模式切入/声浪关闭瞬间,
        // 水波bassBurst触发器不再残留已过期的爆发窗口)
        plugins().setBassBurstDrive(0.0f, 0.0f);
        s_lastUpdateTime = 0;
        s_airwaveAccumulator = 0;
    }
}

} // namespace airwave
