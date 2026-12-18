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
    pushFluxSample(bandEnergy);   // 节律跟踪: 低频谱通量样本(30Hz)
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
// 节律跟踪: 低频谱通量 → 起音 → 周期锁定 → 拍段内响应
//   通量 = 40~120Hz 六带 log 幅度正差分和(鼓点攻击沿, 持续低音不产生通量), 每次分析一样本(30Hz)
//   起音 = 通量首次上穿 自适应阈值 K×局部均值(±1.5s)
//   周期 = 16s 窗通量自相关 谐波和 AC(L)+0.5AC(2L) 最大滞后(0.33~1.2s, 抛物线细化);
//          AC(T)/AC(0) ≥ 0.17 且周期连续一致(±4%) → 锁定(迟滞: 低于0.7倍才解锁)
//   相位 = 拍均通量最大的网格起点(段起点落在最强击点上)
//   响应 = 锁定时每拍段首个 ≥0.5×近期段最强 的起音, 且距上次响应≥1s
// ============================================================================
void AirWaveSystem::pushFluxSample(const float* bandEnergy) {
    static const int bandIdx[FLUX_BANDS] = {7, 8, 9, 10, 11, 12};   // freqs[] 40/50/60/80/100/120Hz
    float flux = 0.0f;
    constexpr float kRef = (1.0f / 30.0f) / 2.0f;   // 各带参考均值 τ≈2s
    for (int b = 0; b < FLUX_BANDS; b++) {
        float e = bandEnergy[bandIdx[b]];
        if (!std::isfinite(e) || e < 0.0f) e = 0.0f;
        if (m_fluxN < 1) m_bandRef[b] = e; else m_bandRef[b] += (e - m_bandRef[b]) * kRef;
        float v = std::log1p(10.0f * e / (m_bandRef[b] + 1e-12f));
        if (m_fluxN >= 1) { float d = v - m_bandLog[b]; if (d > 0.0f) flux += d; }
        m_bandLog[b] = v;
    }
    if (!std::isfinite(flux)) flux = 0.0f;
    // 预热: 前2s各带参考均值未稳(起步瞬态产生巨型通量→误锁), 不入环
    if (m_fluxWarm < 60) { m_fluxWarm++; return; }
    flux = std::min(flux, 40.0f);
    m_fluxClock += 1.0 / 30.0;
    m_flux[m_fluxIdx] = flux; m_fluxIdx = (m_fluxIdx + 1) % FLUX_N;
    if (m_fluxN < FLUX_N) m_fluxN++;
    m_fluxLast = flux;
    if (++m_fluxSinceAc >= 15) { m_fluxSinceAc = 0; updateBeatLock(); }
    if (m_fluxN < 91) return;

    // 自适应阈值: 局部均值(±1.5s) × K
    float sum = 0.0f;
    for (int k = 45; k >= -45; k--) sum += m_flux[(m_fluxIdx - 1 + k + FLUX_N) % FLUX_N];
    m_fluxThresh = 2.5f * sum / 91.0f;
    float prev = m_flux[(m_fluxIdx - 2 + FLUX_N) % FLUX_N];
    bool onset = (flux >= m_fluxThresh) && (prev < m_fluxThresh) && (flux >= prev);

    // 拍段统计(每样本): 段长=T(T>1.25s时减半, 半速感段落仍可每~1s响应一次); 段切换时 近期段最强 按切换段数减半衰减后与上段最强取大
    float segT = m_periodT;
    while (segT > 1.25f) segT *= 0.5f;
    int seg = (m_beatLocked && m_periodT > 0.0f) ? (int)std::floor((m_fluxClock - m_gridT0) / segT) : -1;
    if (seg >= 0 && seg != m_segLast) {
        if (m_segLast >= 0 && seg > m_segLast)
            m_runMax = std::max(m_runMax * std::pow(0.5f, float(seg - m_segLast)), m_segMax);
        else if (m_segLast >= 0) m_fireSeg = -1;   // 相位重锚导致段号回跳: 不再用旧段号拦截
        m_segMax = 0.0f; m_segLast = seg;
    }
    if (seg >= 0) m_segMax = std::max(m_segMax, flux);
    m_rhythmOk = 0;
    if (!onset) return;
    m_onsetCount++;
    if (m_lastOnsetT >= 0.0) m_lastIntv = float(m_fluxClock - m_lastOnsetT);
    m_lastOnsetT = m_fluxClock;

    // 响应: 锁定时每拍段首个 ≥0.5×近期段最强 的起音; 同段内更强(≥2×已响应强度)的击点可再响应(仍受1s限速)
    if (seg < 0 || flux < 0.5f * m_runMax || m_soundEventCd > (1.0f / 30.0f)) return;
    if (seg == m_fireSeg && flux < 2.0f * m_fireFlux) return;
    m_fireSeg = seg; m_fireFlux = flux; m_rhythmOk = 1;
    m_soundEventIdx++; m_soundHold = 0.20f; m_soundEventCd = 1.0f;
    m_soundPulse = 1.0f;   // 0.2s高电平后衰减
}

void AirWaveSystem::updateBeatLock() {
    int W = std::min(m_fluxN, FLUX_N);
    if (W < 240) return;   // 至少8s
    static float x[FLUX_N];
    float mean = 0.0f;
    for (int i = 0; i < W; i++) { x[i] = m_flux[(m_fluxIdx - W + i + FLUX_N) % FLUX_N]; mean += x[i]; }
    mean /= float(W);
    float ac0 = 0.0f;
    for (int i = 0; i < W; i++) { x[i] -= mean; ac0 += x[i] * x[i]; }
    ac0 = ac0 / float(W) + 1e-12f;
    constexpr int L0 = 10, L1 = 72;   // 0.33~2.4s(含半速感2拍周期, 段长按上式减半)
    float ac[2 * 72 + 1];
    for (int L = L0; L <= 2 * L1; L++) {
        float s = 0.0f;
        for (int i = 0; i + L < W; i++) s += x[i] * x[i + L];
        ac[L] = s / float(W - L);
    }
    auto S = [&](int L) { return ac[L] + 0.5f * ac[2 * L]; };   // 谐波和: 偏好基频而非半拍
    float bestS = -1e30f; int bestL = L0;
    for (int L = L0; L <= L1; L++) if (S(L) > bestS) { bestS = S(L); bestL = L; }
    float ym = S(std::max(L0, bestL - 1)), y0 = bestS, yp = S(std::min(L1, bestL + 1));
    float den = ym - 2.0f * y0 + yp;
    float frac = (std::fabs(den) > 1e-12f) ? std::clamp(0.5f * (ym - yp) / den, -0.5f, 0.5f) : 0.0f;
    float Tn = (float(bestL) + frac) / 30.0f;
    m_acRatio = ac[bestL] / ac0;
    m_TConsistent = (m_periodT > 0.0f && std::fabs(Tn - m_periodT) <= 0.04f * m_periodT) ? m_TConsistent + 1 : 1;
    m_periodT = (m_periodT > 0.0f && m_TConsistent > 1) ? 0.7f * m_periodT + 0.3f * Tn : Tn;
    constexpr float R = 0.17f;
    m_beatLocked = m_beatLocked ? (m_acRatio >= 0.7f * R && m_TConsistent >= 2)
                                : (m_acRatio >= R && m_TConsistent >= 3);
    if (!m_beatLocked) return;
    // 相位: 拍均通量最大的网格起点
    float Lf = m_periodT * 30.0f; int Lp = std::max(1, (int)Lf);
    float bestSum = -1e30f; int bestP = 0;
    for (int p = 0; p < Lp; p++) {
        float s = 0.0f;
        for (float pos = float(p); int(pos) + 1 < W; pos += Lf) {
            int i = int(pos);
            s += x[i] + 0.5f * (x[std::max(0, i - 1)] + x[std::min(W - 1, i + 1)]);
        }
        if (s > bestSum) { bestSum = s; bestP = p; }
    }
    // 相位粘滞: 新估计与当前网格起点模T比较, 偏差≤0.1T 时缓慢跟随(保持段号连续), 否则重锚
    double phNew = (m_fluxClock - double(W) / 30.0) + double(bestP) / 30.0;
    if (m_gridT0Valid) {
        double dph = std::fmod(phNew - m_gridT0, double(m_periodT));
        if (dph > 0.5 * m_periodT) dph -= m_periodT; else if (dph < -0.5 * m_periodT) dph += m_periodT;
        if (std::fabs(dph) <= 0.1 * m_periodT) m_gridT0 += 0.25 * dph;
        else { m_gridT0 = phNew; m_segLast = -1; m_fireSeg = -1; }
    } else {
        m_gridT0 = phNew; m_gridT0Valid = true; m_segLast = -1; m_fireSeg = -1;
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
        // 预热: 缓冲区初值全0 → 前4.3s均值偏低 → ratio虚高 → 节律脉冲/intensity钉在1
        // (启动/重开捕获瞬间全物种惊恐)。未填满期间整缓冲区跟随当前采样 → ratio=1
        if (m_histFilled < HISTORY_SIZE) {
            m_histFilled++;
            for (int i = 0; i < HISTORY_SIZE; i++) {
                m_bassHistory[i] = bassE;
                m_energyHistory[i] = totalE;
            }
        }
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

    // ---- 声浪节律脉冲包络: 事件由 pushFluxSample(谱通量节律跟踪)触发 → 1, 0.2s高电平后指数衰减 ----
    {
        m_soundEventCd -= dt;
        if (m_soundHold > 0.0f) {
            m_soundHold -= dt;
            m_soundPulse = std::max(m_soundPulse * std::exp(-6.7f * dt), 0.6f);   // 0.2s高电平
        } else {
            m_soundPulse *= std::exp(-6.7f * dt);
        }
        float disperseT = 0.0f;
        if (m_disperseEnabled && m_analysis.bassBurstFlag) {
            float loud = std::clamp((m_analysis.bassEnergy * m_volume - 1.5e-3f) / 1.05e-2f, 0.0f, 1.0f);
            loud = loud * loud * (3.0f - 2.0f * loud);
            disperseT = std::clamp(m_volume, 0.0f, 1.0f) * (0.35f + 0.65f * loud);
        }
        if (disperseT > 0.0f) m_disperseDrive = std::max(m_disperseDrive, disperseT);
        else m_disperseDrive *= std::exp(-3.3f * dt);
    }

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
        m_soundPulse = 0.0f;
        m_soundHold = 0.0f;
        m_disperseDrive = 0.0f;
        // 节律跟踪复位: 停用期间通量历史过期, 解锁并清拍段状态(通量环保留, 重新启用后按窗重估)
        m_lastOnsetT = -1.0;
        m_rhythmOk = 0;
        m_beatLocked = false;
        m_TConsistent = 0;
        m_segLast = -1; m_fireSeg = -1; m_runMax = 0.0f; m_segMax = 0.0f;
        m_gridT0Valid = false; m_fireFlux = 0.0f;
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
        constexpr float ANALYSIS_INTERVAL = 1.0f / 30.0f;
        if (m_analysisAccumulator >= ANALYSIS_INTERVAL) {
            m_analysisAccumulator = std::fmod(m_analysisAccumulator, ANALYSIS_INTERVAL);
            runAnalysisSystemAudio();
            if (m_soundFieldEnabled)
                detectSoundFieldEvents(dt);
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
    g_airwave.setDisperseEnabled(g_config.airwaveDisperse);  // 驱散开关(默认关)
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
        g_airwave.resetBehaviorEnvelopes();  // 残留脉冲不得持续驱动粒子行为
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
