// ============================================================================
// airwave.cpp — 音乐实时音频驱动的声浪系统实现
// 使用 mpv 插件自身解码音频, GPU compute shader 频域分析
// ============================================================================
#include "airwave.h"
#include "fcc_plugin_api.h"
#include "../log.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#endif

#include "mpv/client.h"

#include <cmath>
#include <algorithm>
#include <cstdio>
#include <cstring>

#ifdef _WIN32
#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "d3dcompiler.lib")
#endif

namespace airwave {

// ============================================================================
// HLSL Compute Shader: Goertzel 频率分析
// ============================================================================
static const char* s_analysisCS = R"HLSL(
#define WINDOW_SIZE 4096

struct AnalysisOutput {
    float bassEnergy;
    float midEnergy;
    float trebleEnergy;
    float totalEnergy;
};

StructuredBuffer<float> pcmBuffer : register(t0);
RWStructuredBuffer<AnalysisOutput> result : register(u0);

cbuffer AnalysisCB : register(b0) {
    float sampleRate;
    float frameCount;
    float playPos;
    float windowSize;
};

static const float freqs[32] = {
    30, 40, 50, 60, 70, 80, 100, 120, 150, 180, 220, 250,
    300, 400, 500, 700, 1000, 1500, 2000, 2500, 3000, 3500, 4000,
    5000, 6000, 8000, 10000, 12000, 14000, 16000, 18000, 20000
};

groupshared float s_energy[32];

[numthreads(32, 1, 1)]
void main(uint3 gtid : SV_GroupThreadID) {
    int startIdx = (int)playPos - WINDOW_SIZE / 2;
    if (startIdx < 0) startIdx = 0;
    int maxStart = (int)frameCount - WINDOW_SIZE;
    if (startIdx > maxStart) startIdx = maxStart;
    if (maxStart < 0) {
        if (gtid.x == 0) {
            result[0].bassEnergy = 0;
            result[0].midEnergy = 0;
            result[0].trebleEnergy = 0;
            result[0].totalEnergy = 0;
        }
        return;
    }

    float freq = freqs[gtid.x];
    float k = (int)(WINDOW_SIZE * freq / sampleRate);
    float omega = 2.0 * 3.14159265358979 * k / WINDOW_SIZE;
    float coeff = 2.0 * cos(omega);

    float s1 = 0, s2 = 0;
    [loop]
    for (int i = 0; i < WINDOW_SIZE; i++) {
        int idx = startIdx + i;
        if (idx < 0 || idx >= (int)frameCount) break;
        float sample = pcmBuffer[idx];
        float w = 0.5 - 0.5 * cos(2.0 * 3.14159265358979 * (float)i / (float)(WINDOW_SIZE - 1));
        sample *= w;
        float s0 = sample + coeff * s1 - s2;
        s2 = s1;
        s1 = s0;
    }
    float energy = s1 * s1 + s2 * s2 - coeff * s1 * s2;
    s_energy[gtid.x] = energy;

    GroupMemoryBarrierWithGroupSync();

    if (gtid.x == 0) {
        float bass = 0, mid = 0, treble = 0;
        [unroll]
        for (int i = 0; i < 12; i++) bass += s_energy[i];
        [unroll]
        for (int i = 12; i < 23; i++) mid += s_energy[i];
        [unroll]
        for (int i = 23; i < 32; i++) treble += s_energy[i];

        float norm = 1.0 / (WINDOW_SIZE * WINDOW_SIZE * 0.25);
        bass *= norm;
        mid *= norm;
        treble *= norm;

        result[0].bassEnergy = bass;
        result[0].midEnergy = mid;
        result[0].trebleEnergy = treble;
        result[0].totalEnergy = bass + mid + treble;
    }
}
)HLSL";

// ============================================================================
// AirWaveSystem 实现
// ============================================================================
AirWaveSystem::AirWaveSystem() {
    memset(m_bassHistory, 0, sizeof(m_bassHistory));
    memset(m_energyHistory, 0, sizeof(m_energyHistory));
}

AirWaveSystem::~AirWaveSystem() {
    shutdown();
}

void AirWaveSystem::init(void* dx11Device, void* dx11Context) {
#ifdef _WIN32
    m_device = (ID3D11Device*)dx11Device;
    m_context = (ID3D11DeviceContext*)dx11Context;
    if (m_device && m_context) {
        initGPU();
    }
#endif
}

void AirWaveSystem::setHostApi(const void* hostApi) {
    m_hostApi = hostApi;
}

// ============================================================================
// 音频解码 — 使用 mpv 实例 (ao=pcm) 后台异步分段解码
// 单一持久 mpv 实例完成全部分段解码, 避免反复 create/destroy 的开销
// ============================================================================

// 读取 raw float32 PCM 文件
static bool readPCMFile(const char* path, std::vector<float>& outPCM) {
    HANDLE hFile = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ,
                               NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hFile == INVALID_HANDLE_VALUE) return false;

    LARGE_INTEGER fileSize;
    GetFileSizeEx(hFile, &fileSize);
    size_t totalBytes = (size_t)fileSize.QuadPart;
    size_t totalSamples = totalBytes / sizeof(float);

    if (totalSamples == 0) {
        CloseHandle(hFile);
        return false;
    }

    outPCM.resize(totalSamples);
    DWORD bytesRead = 0;
    bool ok = ReadFile(hFile, outPCM.data(), (DWORD)totalBytes, &bytesRead, NULL) &&
              bytesRead == totalBytes;
    CloseHandle(hFile);
    if (!ok) outPCM.clear();
    return ok;
}

void AirWaveSystem::decodeThreadFunc(const std::string path) {
#ifdef _WIN32
    // 声浪预解码让位于 mpv 音频线程，避免抢占导致播放卡顿
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
#endif
    m_decoding = true;
    pluginLog("[声浪] 开始分段解码: %s\n", path.c_str());

    constexpr double SEGMENT_SEC = 30.0;  // 30秒/段: 减少段数, 降低mpv loadfile开销
    constexpr int SAMPLE_RATE = 44100;

    char tempDir[MAX_PATH];
    GetTempPathA(MAX_PATH, tempDir);
    std::string pcmFile = std::string(tempDir) + "fcc_airwave_pcm.raw";

    // ---- 单一 mpv 实例用于全部分段 ----
    mpv_handle* decMpv = mpv_create();
    if (!decMpv) {
        pluginLog("[声浪] mpv_create 失败\n");
        m_decoding = false;
        return;
    }

    mpv_set_option_string(decMpv, "vo", "null");
    mpv_set_option_string(decMpv, "ao", "pcm");
    mpv_set_option_string(decMpv, "ao-pcm-file", pcmFile.c_str());
    mpv_set_option_string(decMpv, "ao-pcm-waveheader", "no");
    mpv_set_option_string(decMpv, "audio-channels", "stereo");
    mpv_set_option_string(decMpv, "audio-format", "float");
    mpv_set_option_string(decMpv, "audio-samplerate", "44100");
    mpv_set_option_string(decMpv, "terminal", "no");
    mpv_set_option_string(decMpv, "config", "no");
    mpv_set_option_string(decMpv, "load-scripts", "no");
    mpv_set_option_string(decMpv, "gapless-audio", "no");
    mpv_set_option_string(decMpv, "keep-open", "no");
    mpv_set_option_string(decMpv, "loop-file", "no");
    mpv_set_option_string(decMpv, "audio-buffer", "0.2");
    mpv_set_option_string(decMpv, "cache", "no");

    if (mpv_initialize(decMpv) < 0) {
        pluginLog("[声浪] mpv_initialize 失败\n");
        mpv_destroy(decMpv);
        m_decoding = false;
        return;
    }

    // ---- Phase 1: 加载首段 (0-10s), 同时获取时长 ----
    DeleteFileA(pcmFile.c_str());

    char startStr0[64], endStr0[64];
    snprintf(startStr0, sizeof(startStr0), "%.3f", 0.0);
    snprintf(endStr0, sizeof(endStr0), "%.3f", SEGMENT_SEC);
    mpv_set_property_string(decMpv, "start", startStr0);
    mpv_set_property_string(decMpv, "end", endStr0);

    const char* loadCmd[] = {"loadfile", path.c_str(), NULL};
    if (mpv_command(decMpv, loadCmd) < 0) {
        pluginLog("[声浪] loadfile 失败\n");
        mpv_set_property_string(decMpv, "start", "0");
        mpv_set_property_string(decMpv, "end", "0");
        mpv_terminate_destroy(decMpv);
        m_decoding = false;
        return;
    }

    // 等待 FILE_LOADED (获取 duration) → 继续 END_FILE (PCM 写入完成)
    double duration = -1.0;
    bool decodeError = false;
    while (!m_decodeCancel.load()) {
        mpv_event* event = mpv_wait_event(decMpv, 0.5);
        if (event->event_id == MPV_EVENT_FILE_LOADED) {
            mpv_get_property(decMpv, "duration", MPV_FORMAT_DOUBLE, &duration);
        } else if (event->event_id == MPV_EVENT_END_FILE) {
            auto* ef = (mpv_event_end_file*)event->data;
            if (ef->reason == MPV_END_FILE_REASON_ERROR) {
                decodeError = true;
                pluginLog("[声浪] 首段解码错误: %s\n", mpv_error_string(ef->error));
            }
            break;
        } else if (event->event_id == MPV_EVENT_SHUTDOWN) {
            break;
        }
    }

    if (m_decodeCancel.load()) {
        mpv_set_property_string(decMpv, "start", "0");
        mpv_set_property_string(decMpv, "end", "0");
        mpv_terminate_destroy(decMpv);
        pluginLog("[声浪] 解码被取消\n");
        m_decoding = false;
        return;
    }

    if (duration <= 0 || decodeError) {
        pluginLog("[声浪] 无法获取时长或解码失败 (dur=%.1f err=%d)\n", duration, (int)decodeError);
        mpv_set_property_string(decMpv, "start", "0");
        mpv_set_property_string(decMpv, "end", "0");
        mpv_terminate_destroy(decMpv);
        m_decoding = false;
        return;
    }

    // 立体声: 每帧2个采样值(交错 L,R,L,R,...)
    constexpr int CHANNELS = 2;
    int64_t totalSamples = (int64_t)(duration * SAMPLE_RATE * CHANNELS * 1.01);
    int totalSegments = (int)std::ceil(duration / SEGMENT_SEC);

    pluginLog("[声浪] 时长 %.1f秒, %d段, 总采样 %lld (立体声交错)\n",
              duration, totalSegments, (long long)totalSamples);

    // 通知主线程预分配 GPU 缓冲 (不等待, 段会在 GPU 就绪后上传)
    m_gpuAllocSamples = totalSamples;
    m_gpuAllocPending = true;

    // 读取首段 PCM 并推入队列
    std::vector<float> seg0PCM;
    if (readPCMFile(pcmFile.c_str(), seg0PCM) && !seg0PCM.empty()) {
        SegmentData sdata;
        sdata.pcm = std::move(seg0PCM);
        sdata.offsetSamples = 0;
        {
            std::lock_guard<std::mutex> lock(m_segmentMutex);
            m_pendingSegments.push_back(std::move(sdata));
        }
        m_pcmReady = true;
        pluginLog("[声浪] 首段就绪 (0-10s), 开始声浪分析\n");
    } else {
        pluginLog("[声浪] 首段 PCM 为空\n");
    }

    // ---- Phase 2: 解码剩余分段 (复用同一 mpv 实例) ----
    for (int seg = 1; seg < totalSegments; seg++) {
        if (m_decodeCancel.load()) {
            pluginLog("[声浪] 解码在第%d段被取消\n", seg);
            break;
        }

        double segStart = seg * SEGMENT_SEC;
        double segEnd = std::min(segStart + SEGMENT_SEC, duration);

        // 段解码重试: 最多尝试3次, 防止 PCM 空洞导致声浪永久平直
        bool segOK = false;
        constexpr int MAX_RETRY = 3;
        for (int retry = 0; retry < MAX_RETRY && !m_decodeCancel.load(); retry++) {
            DeleteFileA(pcmFile.c_str());

            char startStr[64], endStr[64];
            snprintf(startStr, sizeof(startStr), "%.3f", segStart);
            snprintf(endStr, sizeof(endStr), "%.3f", segEnd);
            mpv_set_property_string(decMpv, "start", startStr);
            mpv_set_property_string(decMpv, "end", endStr);

            const char* cmd[] = {"loadfile", path.c_str(), NULL};
            if (mpv_command(decMpv, cmd) < 0) {
                pluginLog("[声浪] 第%d段 loadfile 失败 (尝试 %d/%d)\n", seg, retry + 1, MAX_RETRY);
                continue;
            }

            bool segError = false;
            while (!m_decodeCancel.load()) {
                mpv_event* event = mpv_wait_event(decMpv, 0.5);
                if (event->event_id == MPV_EVENT_END_FILE) {
                    auto* ef = (mpv_event_end_file*)event->data;
                    if (ef->reason == MPV_END_FILE_REASON_ERROR) segError = true;
                    break;
                }
                if (event->event_id == MPV_EVENT_SHUTDOWN) break;
            }

            if (m_decodeCancel.load()) break;
            if (segError) {
                pluginLog("[声浪] 第%d段解码失败 (尝试 %d/%d)\n", seg, retry + 1, MAX_RETRY);
                continue;
            }

            std::vector<float> segPCM;
            if (readPCMFile(pcmFile.c_str(), segPCM) && !segPCM.empty()) {
                int64_t offsetSamples = (int64_t)(segStart * SAMPLE_RATE * CHANNELS);
                size_t segSampleCount = segPCM.size();
                SegmentData sdata;
                sdata.pcm = std::move(segPCM);
                sdata.offsetSamples = offsetSamples;
                {
                    std::lock_guard<std::mutex> lock(m_segmentMutex);
                    m_pendingSegments.push_back(std::move(sdata));
                }
                pluginLog("[声浪] 第%d/%d段 (%.0f-%.0fs) %lld samples @ %lld\n",
                          seg + 1, totalSegments, segStart, segEnd,
                          (long long)segSampleCount, (long long)offsetSamples);
                segOK = true;
                break;  // 成功, 退出重试循环
            } else {
                pluginLog("[声浪] 第%d段 PCM 为空 (尝试 %d/%d)\n", seg, retry + 1, MAX_RETRY);
            }
        }

        if (!segOK && !m_decodeCancel.load()) {
            pluginLog("[声浪] 第%d段 %d次重试均失败, 跳过 (存在PCM空洞)\n", seg, MAX_RETRY);
        }
    }

    // 清理 mpv
    mpv_set_property_string(decMpv, "start", "0");
    mpv_set_property_string(decMpv, "end", "0");
    mpv_terminate_destroy(decMpv);
    DeleteFileA(pcmFile.c_str());

    m_decoding = false;
    if (!m_decodeCancel.load()) {
        pluginLog("[声浪] 全部分段解码完成\n");
    }
}


void AirWaveSystem::loadMusic(const std::string& path) {
    // MIDI 文件直接解析音符事件（不经过PCM解码）
    if (midi::isMidiFile(path)) {
        midi::MidiFile file = midi::parseMidiFile(path);
        loadMidi(std::move(file));
        return;
    }

    if (path == m_currentPath && m_pcmReady) return;

    // 取消之前的解码
    m_decodeCancel.store(true);
    if (m_decodeThread.joinable()) m_decodeThread.join();
    m_decodeCancel.store(false);

    m_currentPath = path;
    m_pcmReady = false;
    m_gpuAllocPending = false;
    m_gpuAllocSamples = 0;
    m_gpuUploadedSamples = 0;
    m_contiguousSamples = 0;
    m_pcmFrameCount = 0;

    // 清除待上传分段
    {
        std::lock_guard<std::mutex> lock(m_segmentMutex);
        m_pendingSegments.clear();
    }

    // 清除分析结果和历史
    m_analysis = AnalysisResult{};
    memset(m_bassHistory, 0, sizeof(m_bassHistory));
    memset(m_energyHistory, 0, sizeof(m_energyHistory));
    memset(m_bassHist, 0, sizeof(m_bassHist));
    memset(m_forceHist, 0, sizeof(m_forceHist));
    memset(m_intensityHist, 0, sizeof(m_intensityHist));
    m_histOffset = 0;
    m_histAccumulator = 0;
    m_historyIdx = 0;
    m_bassAvg = 0;
    m_energyAvg = 0;
    m_bassPrev = 0;
    m_totalPrev = 0;
    m_beatCooldown = 0;
    m_bassBurstCooldown = 0;
    m_bassDrivePushed = false;
    m_currentEvent = EventType::Idle;
    m_currentMult = m_idleMult;
    m_dirTimer = 0;
    m_aeroDirTimer = 0;
    m_beatAccumulator = 0;
    // 声场重置
    m_soundFieldImpacts.clear();
    memset(m_leftEnergy, 0, sizeof(m_leftEnergy));
    memset(m_rightEnergy, 0, sizeof(m_rightEnergy));
    memset(m_leftEnergyPrev, 0, sizeof(m_leftEnergyPrev));
    memset(m_rightEnergyPrev, 0, sizeof(m_rightEnergyPrev));
    memset(m_bandCooldown, 0, sizeof(m_bandCooldown));
    memset(m_bandAvg, 0, sizeof(m_bandAvg));
    m_sfAccumulator = 0;
    m_sfWarmupFrames = 0;
    // 释放旧 GPU PCM 缓冲
    if (m_pcmSRV) { m_pcmSRV->Release(); m_pcmSRV = nullptr; }
    if (m_pcmBuffer) { m_pcmBuffer->Release(); m_pcmBuffer = nullptr; }

    m_forceDecayX = 0;
    m_forceDecayY = 0;
    m_forceTargetX = 0;
    m_forceTargetY = 0;
    m_clothForceDecayX = 0;
    m_clothForceDecayY = 0;
    m_clothForceTargetX = 0;
    m_clothForceTargetY = 0;
    m_readbackHasData = false; // Reset async readback state

    // 启动后台分段解码线程
    m_isMidi = false;
    m_decodeThread = std::thread(&AirWaveSystem::decodeThreadFunc, this, path);
}

// ============================================================================
// 异步加载: 在独立线程中执行 loadMusic，避免阻塞主线程
// 核心原理: loadMusic 内部的 m_decodeThread.join() 和 parseMidiFile() 可能
// 阻塞数秒（等待旧 PCM 解码完成 / 大 MIDI 文件解析），必须移出主线程
// ============================================================================
void AirWaveSystem::requestLoadMusic(const std::string& path) {
    {
        std::lock_guard<std::mutex> lock(m_loadMutex);
        m_pendingLoadPath = path;
    }
    // 如果加载线程已在运行，它会在下一次循环检查 m_pendingLoadPath
    if (m_loadThread.joinable()) return;

    m_loadThread = std::thread([this]() {
#ifdef _WIN32
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
#endif
        while (true) {
            std::string loadPath;
            {
                std::lock_guard<std::mutex> lock(m_loadMutex);
                loadPath = m_pendingLoadPath;
                m_pendingLoadPath.clear();
            }
            if (loadPath.empty()) break;
            pluginLog("[声浪] 异步加载: %s\n", loadPath.c_str());
            loadMusic(loadPath);
        }
    });
}

// ============================================================================
// MIDI 模式 — 直接解析音符事件，无需PCM解码
// ============================================================================
void AirWaveSystem::loadMidi(midi::MidiFile file) {
    // 取消之前的解码
    m_decodeCancel.store(true);
    if (m_decodeThread.joinable()) m_decodeThread.join();
    m_decodeCancel.store(false);

    m_isMidi = file.valid;
    m_midiFile = std::move(file);
    m_midiSearchIdx = 0;
    m_midiSfSearchIdx = 0;
    m_currentPath = m_midiFile.valid ? m_currentPath : std::string();
    m_pcmReady = m_midiFile.valid;
    m_decoding = false;
    m_gpuAllocPending = false;
    m_gpuAllocSamples = 0;
    m_gpuUploadedSamples = 0;
    m_contiguousSamples = 0;
    m_pcmFrameCount = m_midiFile.valid ? (int64_t)(m_midiFile.duration * m_sampleRate) : 0;

    // 清除待上传分段
    {
        std::lock_guard<std::mutex> lock(m_segmentMutex);
        m_pendingSegments.clear();
    }

    // 清除分析结果和历史
    m_analysis = AnalysisResult{};
    memset(m_bassHistory, 0, sizeof(m_bassHistory));
    memset(m_energyHistory, 0, sizeof(m_energyHistory));
    memset(m_bassHist, 0, sizeof(m_bassHist));
    memset(m_forceHist, 0, sizeof(m_forceHist));
    memset(m_intensityHist, 0, sizeof(m_intensityHist));
    m_histOffset = 0;
    m_histAccumulator = 0;
    m_historyIdx = 0;
    m_bassAvg = 0;
    m_energyAvg = 0;
    m_bassPrev = 0;
    m_totalPrev = 0;
    m_beatCooldown = 0;
    m_bassBurstCooldown = 0;
    m_bassDrivePushed = false;
    m_currentEvent = EventType::Idle;
    m_currentMult = m_idleMult;
    m_dirTimer = 0;
    m_aeroDirTimer = 0;
    m_beatAccumulator = 0;
    // 声场重置
    m_soundFieldImpacts.clear();
    memset(m_leftEnergy, 0, sizeof(m_leftEnergy));
    memset(m_rightEnergy, 0, sizeof(m_rightEnergy));
    memset(m_leftEnergyPrev, 0, sizeof(m_leftEnergyPrev));
    memset(m_rightEnergyPrev, 0, sizeof(m_rightEnergyPrev));
    memset(m_bandCooldown, 0, sizeof(m_bandCooldown));
    memset(m_bandAvg, 0, sizeof(m_bandAvg));
    m_sfAccumulator = 0;
    m_sfWarmupFrames = 0;

    // 释放旧 GPU PCM 缓冲 (MIDI模式不需要GPU PCM)
    if (m_pcmSRV) { m_pcmSRV->Release(); m_pcmSRV = nullptr; }
    if (m_pcmBuffer) { m_pcmBuffer->Release(); m_pcmBuffer = nullptr; }

    m_forceDecayX = 0;
    m_forceDecayY = 0;
    m_forceTargetX = 0;
    m_forceTargetY = 0;
    m_clothForceDecayX = 0;
    m_clothForceDecayY = 0;
    m_clothForceTargetX = 0;
    m_clothForceTargetY = 0;
    m_readbackHasData = false;

    if (m_midiFile.valid) {
        pluginLog("[声浪] MIDI模式: %zu 音符, 时长 %.1f秒\n",
                  m_midiFile.notes.size(), m_midiFile.duration);
    } else {
        pluginLog("[声浪] MIDI解析失败\n");
    }
}

// ============================================================================
// MIDI 声浪分析 — 从音符事件计算频段能量
// 音符按音高映射到频段:
//   note  0-47  → bass  (低音区, 约C1~G3)
//   note 48-83  → mid   (中音区, 约G3~B5)
//   note 84-127 → treble(高音区, 约C6以上)
// 力度 (velocity) 作为能量权重。
// ============================================================================
void AirWaveSystem::runAnalysisMidi(double playbackPos) {
    if (m_midiFile.notes.empty()) {
        m_analysis.bassEnergy = 0;
        m_analysis.midEnergy = 0;
        m_analysis.trebleEnergy = 0;
        m_analysis.totalEnergy = 0;
        return;
    }

    // ====================================================================
    // ADSR 包络模拟 — 让 MIDI 能量具有与 PCM 频谱分析相似的动态特征
    //
    // PCM Goertzel 分析在 4096 样本窗口内对音频波形做频率分解, 产生:
    //   - 平滑连续的能量变化（波形 → 频域积分 → 平滑曲线）
    //   - 音符 attack 瞬间能量尖峰（因为波形振幅突变）
    //   - 音符持续期间能量逐渐衰减（因为 Hann 窗中心权重大）
    //
    // 旧版 MIDI 分析直接对 velocity 求和, 产生阶跃函数:
    //   音符开始 → 能量瞬时跳变 → 持续期间保持不变 → 音符结束 → 能量骤降
    // 这导致 bassRatio/totalRatio 在 MIDI 模式下无法产生足够的动态范围
    // 来触发 beat/bassBurst 检测。
    //
    // 解决方案: 对每个音符施加 ADSR 包络:
    //   - Attack: 音符开始时能量 = velocity × 2.0 (突出起音瞬间)
    //   - Decay:  ~50ms 内衰减到 velocity × 1.0
    //   - Sustain: 持续期间维持 velocity × 1.0
    //   - Release: 音符结束前 ~50ms 开始衰减
    // 同时使用更宽的 ±200ms 窗口来模拟 PCM 的频率分辨率平滑效果。
    // ====================================================================

    constexpr double WINDOW_HALF = 0.2;  // ±200ms (更宽, 模拟 PCM 平滑)
    constexpr float ATTACK_BOOST = 2.0f;  // 起音瞬间 2 倍放大
    constexpr float ATTACK_TIME = 0.05f;  // 50ms attack 衰减
    constexpr float RELEASE_TIME = 0.05f; // 50ms release 衰减

    double winStart = playbackPos - WINDOW_HALF;
    double winEnd = playbackPos + WINDOW_HALF;
    if (winStart < 0) winStart = 0;

    const auto& notes = m_midiFile.notes;
    const size_t n = notes.size();

    // 检测seek跳变: 如果播放位置向后跳了>2秒, 重置搜索游标
    if (m_lastPlayPos >= 0 && playbackPos < m_lastPlayPos - 2.0)
        m_midiSearchIdx = 0;
    m_lastPlayPos = playbackPos;

    // 线性扫描优化: 从上次位置继续向前找窗口起点
    size_t i = m_midiSearchIdx;
    while (i < n && notes[i].startTime < winStart)
        i++;
    m_midiSearchIdx = i;

    float bass = 0, mid = 0, treble = 0;
    float totalVel = 0;

    // 扫描窗口内的音符, 施加 ADSR 包络
    for (size_t j = i; j < n; j++) {
        const auto& nt = notes[j];
        if (nt.startTime > winEnd) break;
        if (nt.endTime < winStart) continue;
        if (nt.velocity <= 0) continue;

        float vel = (float)nt.velocity / 127.0f;

        // 计算音符在播放时刻的 ADSR 包络系数
        double timeSinceStart = playbackPos - nt.startTime;
        double timeUntilEnd = nt.endTime - playbackPos;
        float env = 1.0f;  // Sustain level

        // Attack + Decay: 音符开始后 ATTACK_TIME 内, 从 ATTACK_BOOST 衰减到 1.0
        if (timeSinceStart >= 0 && timeSinceStart < ATTACK_TIME) {
            float phase = (float)(timeSinceStart / ATTACK_TIME);
            env = 1.0f + (ATTACK_BOOST - 1.0f) * (1.0f - phase);
        }
        // 音符开始前的极短预触发（Hann窗泄漏效应模拟）
        else if (timeSinceStart < 0 && timeSinceStart > -ATTACK_TIME) {
            float phase = (float)((ATTACK_TIME + timeSinceStart) / ATTACK_TIME);
            env = phase * 0.3f;  // 微弱预触发
        }

        // Release: 音符结束前 RELEASE_TIME 内, 从 1.0 衰减
        if (timeUntilEnd >= 0 && timeUntilEnd < RELEASE_TIME) {
            float relPhase = (float)(timeUntilEnd / RELEASE_TIME);
            env *= relPhase;
        }

        // 窗口边缘渐变（模拟 Hann 窗在边缘的低权重）
        double distFromCenter = fabs(playbackPos - (nt.startTime + nt.endTime) * 0.5);
        if (distFromCenter > 0.1) {  // 距中心 >100ms
            float edgeFade = 1.0f - (float)((distFromCenter - 0.1) / (WINDOW_HALF - 0.1));
            if (edgeFade < 0.0f) edgeFade = 0.0f;
            if (edgeFade > 1.0f) edgeFade = 1.0f;
            env *= edgeFade;
        }

        float contribution = vel * env;
        totalVel += contribution;
        if (nt.note < 48) bass += contribution;
        else if (nt.note < 84) mid += contribution;
        else treble += contribution;
    }

    // 归一化: 与 PCM 能量量级对齐
    // ADSR attack 瞬间能量可达 velocity_sum × 2.0, 持续期间 × 1.0
    // 缩放使持续期间能量约 0.3~3.0, attack 瞬间 0.6~6.0 (提供足够动态范围)
    constexpr float MIDI_ENERGY_SCALE = 0.5f;
    constexpr float BASS_BOOST = 1.5f;
    m_analysis.bassEnergy = bass * MIDI_ENERGY_SCALE * BASS_BOOST;
    m_analysis.midEnergy = mid * MIDI_ENERGY_SCALE;
    m_analysis.trebleEnergy = treble * MIDI_ENERGY_SCALE;
    m_analysis.totalEnergy = totalVel * MIDI_ENERGY_SCALE;
    // 防御: 确保无 NaN/Inf 污染历史缓冲区
    if (!std::isfinite(m_analysis.bassEnergy)) m_analysis.bassEnergy = 0;
    if (!std::isfinite(m_analysis.midEnergy)) m_analysis.midEnergy = 0;
    if (!std::isfinite(m_analysis.trebleEnergy)) m_analysis.trebleEnergy = 0;
    if (!std::isfinite(m_analysis.totalEnergy)) m_analysis.totalEnergy = 0;
}

// ============================================================================
// GPU 资源管理
// ============================================================================
struct AnalysisCB {
    float sampleRate;
    float frameCount;
    float playPos;
    float windowSize;
};

bool AirWaveSystem::initGPU() {
#ifdef _WIN32
    if (!m_device) return false;

    HRESULT hr;
    ID3DBlob* shaderCode = nullptr;
    ID3DBlob* errorMsg = nullptr;
    hr = D3DCompile(s_analysisCS, strlen(s_analysisCS), "airwave_cs", nullptr, nullptr,
                    "main", "cs_5_0", 0, 0, &shaderCode, &errorMsg);
    if (FAILED(hr)) {
        if (errorMsg) {
            pluginLog("[声浪] Shader编译失败: %s\n", (char*)errorMsg->GetBufferPointer());
            errorMsg->Release();
        }
        return false;
    }

    hr = m_device->CreateComputeShader(shaderCode->GetBufferPointer(),
                                        shaderCode->GetBufferSize(),
                                        nullptr, &m_analysisShader);
    shaderCode->Release();
    if (FAILED(hr)) {
        pluginLog("[声浪] 创建ComputeShader失败: 0x%08X\n", hr);
        return false;
    }

    // Constant Buffer
    D3D11_BUFFER_DESC cbd = {};
    cbd.Usage = D3D11_USAGE_DYNAMIC;
    cbd.ByteWidth = sizeof(AnalysisCB);
    cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    hr = m_device->CreateBuffer(&cbd, nullptr, &m_constBuffer);
    if (FAILED(hr)) return false;

    // Result buffer (UAV)
    D3D11_BUFFER_DESC rbd = {};
    rbd.Usage = D3D11_USAGE_DEFAULT;
    rbd.ByteWidth = sizeof(float) * 4;
    rbd.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
    rbd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
    rbd.StructureByteStride = sizeof(float) * 4;
    hr = m_device->CreateBuffer(&rbd, nullptr, &m_resultBuffer);
    if (FAILED(hr)) return false;

    D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc = {};
    uavDesc.Format = DXGI_FORMAT_UNKNOWN;
    uavDesc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    uavDesc.Buffer.FirstElement = 0;
    uavDesc.Buffer.NumElements = 1;
    hr = m_device->CreateUnorderedAccessView(m_resultBuffer, &uavDesc, &m_resultUAV);
    if (FAILED(hr)) return false;

    // Double-buffered staging (async readback: frame N copies, frame N+1 maps)
    // This eliminates GPU-CPU synchronization stall that caused 10+ second hangs
    D3D11_BUFFER_DESC sbd = {};
    sbd.Usage = D3D11_USAGE_STAGING;
    sbd.ByteWidth = sizeof(float) * 4;
    sbd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    sbd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
    sbd.StructureByteStride = sizeof(float) * 4;
    hr = m_device->CreateBuffer(&sbd, nullptr, &m_readbackBuf[0]);
    if (FAILED(hr)) return false;
    hr = m_device->CreateBuffer(&sbd, nullptr, &m_readbackBuf[1]);
    if (FAILED(hr)) return false;

    m_gpuReady = true;
    pluginLog("[声浪] GPU 资源初始化成功\n");
    return true;
#else
    return false;
#endif
}

void AirWaveSystem::releaseGPU() {
#ifdef _WIN32
    #define SAFE_RELEASE(x) if(x) { (x)->Release(); x = nullptr; }
    SAFE_RELEASE(m_analysisShader);
    SAFE_RELEASE(m_constBuffer);
    SAFE_RELEASE(m_pcmBuffer);
    SAFE_RELEASE(m_pcmSRV);
    SAFE_RELEASE(m_resultBuffer);
    SAFE_RELEASE(m_resultUAV);
    SAFE_RELEASE(m_readbackBuf[0]);
    SAFE_RELEASE(m_readbackBuf[1]);
    #undef SAFE_RELEASE
#endif
}

void AirWaveSystem::allocatePCMGPUBuffer(int64_t totalSamples) {
#ifdef _WIN32
    if (totalSamples <= 0) return;

    // CPU端PCM镜像 (Goertzel分析用)。分析已改为纯CPU，不再分配 DX11
    // StructuredBuffer：整曲 UpdateSubresource 会与柔体 CS 抢同一 device context。
    m_cpuPCM.assign((size_t)totalSamples, 0.0f);

    if (m_pcmSRV) { m_pcmSRV->Release(); m_pcmSRV = nullptr; }
    if (m_pcmBuffer) { m_pcmBuffer->Release(); m_pcmBuffer = nullptr; }

    m_pcmFrameCount = totalSamples;
    m_gpuUploadedSamples = 0;
    m_contiguousSamples = 0;
    pluginLog("[声浪] CPU PCM缓冲: %lld samples (%.1fMB, 无GPU上传)\n",
              (long long)totalSamples, totalSamples * 4.0 / (1024 * 1024));
#endif
}

void AirWaveSystem::uploadSegmentToGPU(const float* pcm, int64_t sampleCount, int64_t offset) {
#ifdef _WIN32
    if (!pcm || sampleCount <= 0) return;

    // 仅写入CPU镜像供 Goertzel；不再 UpdateSubresource
    // 截断到缓冲区大小: 段边界mpv可能多输出几个样本
    int64_t bufSize = (int64_t)m_cpuPCM.size();
    if (offset >= bufSize) return;  // offset完全超出缓冲范围

    int64_t writable = sampleCount;
    if (offset + writable > bufSize)
        writable = bufSize - offset;  // 截断超出部分

    if (writable > 0) {
        // 逐样本拷贝并过滤 NaN/Inf (mpv解码损坏帧可能产生异常float值)
        // NaN/Inf 一旦进入Goertzel会污染整个能量历史, 导致声浪永久归零
        float* dst = m_cpuPCM.data() + offset;
        for (int64_t i = 0; i < writable; i++) {
            float v = pcm[i];
            if (std::isnan(v) || std::isinf(v)) v = 0.0f;
            dst[i] = v;
        }
    }

    // m_gpuUploadedSamples: 已上传的最大位置 (可能存在空洞)
    m_gpuUploadedSamples = std::max(m_gpuUploadedSamples, offset + writable);
    // m_contiguousSamples: 连续有效数据终点 (无空洞)
    // 仅当新数据段与已有连续区域紧密衔接时才推进
    if (offset <= m_contiguousSamples) {
        m_contiguousSamples = std::max(m_contiguousSamples, offset + writable);
    }
#endif
}

void AirWaveSystem::checkGPUAllocation() {
    if (!m_gpuAllocPending) return;
    // 不依赖 DX11 analysis 资源；PCM 仅 CPU
    allocatePCMGPUBuffer(m_gpuAllocSamples);
    m_gpuAllocPending = false;
    m_gpuAllocSamples = 0;
}

void AirWaveSystem::processPendingSegments() {
    if (m_cpuPCM.empty()) return;

    std::vector<SegmentData> segments;
    {
        std::lock_guard<std::mutex> lock(m_segmentMutex);
        if (m_pendingSegments.empty()) return;
        segments.swap(m_pendingSegments);
    }

    for (auto& seg : segments) {
        uploadSegmentToGPU(seg.pcm.data(), (int64_t)seg.pcm.size(), seg.offsetSamples);
        pluginLog("[声浪] 段写入CPU: %lld samples @ offset %lld (总 %lld/%lld, 时间=%.0fs)\n",
                  (long long)seg.pcm.size(), (long long)seg.offsetSamples,
                  (long long)m_gpuUploadedSamples, (long long)m_pcmFrameCount,
                  (double)seg.offsetSamples / (44100.0 * 2));
    }
}

void AirWaveSystem::runAnalysisShader(double playbackPos) {
#ifdef _WIN32
    if (!m_gpuReady || !m_context || !m_pcmSRV) return;
    if (m_gpuUploadedSamples <= 0) return;  // 还没有任何数据上传

    float samplePos = (float)(playbackPos * m_sampleRate);
    samplePos = std::clamp(samplePos, 0.0f, (float)(m_gpuUploadedSamples - 1));

    // 分析使用的 frameCount = 当前已上传的采样数 (而非总缓冲大小)
    // 这样避免 shader 读取尚未上传的未初始化区域
    D3D11_MAPPED_SUBRESOURCE mapped = {};
    if (SUCCEEDED(m_context->Map(m_constBuffer, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
        AnalysisCB* cb = (AnalysisCB*)mapped.pData;
        cb->sampleRate = (float)m_sampleRate;
        cb->frameCount = (float)m_gpuUploadedSamples;
        cb->playPos = samplePos;
        cb->windowSize = 4096.0f;
        m_context->Unmap(m_constBuffer, 0);
    }

    ID3D11ShaderResourceView* srvs[] = { m_pcmSRV };
    m_context->CSSetShaderResources(0, 1, srvs);
    ID3D11UnorderedAccessView* uavs[] = { m_resultUAV };
    m_context->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
    m_context->CSSetConstantBuffers(0, 1, &m_constBuffer);

    m_context->CSSetShader(m_analysisShader, nullptr, 0);
    m_context->Dispatch(1, 1, 1);

    // 清理绑定
    ID3D11ShaderResourceView* nullSRVs[] = { nullptr };
    m_context->CSSetShaderResources(0, 1, nullSRVs);
    ID3D11UnorderedAccessView* nullUAVs[] = { nullptr };
    m_context->CSSetUnorderedAccessViews(0, 1, nullUAVs, nullptr);
    ID3D11Buffer* nullCBs[] = { nullptr };
    m_context->CSSetConstantBuffers(0, 1, nullCBs);
    m_context->CSSetShader(nullptr, nullptr, 0);

    // Async double-buffered readback:
    //   Frame N:   copy result → staging[currentSlot]
    //              read staging[currentSlot ^ 1]  (written by frame N-1)
    //              flip slot
    //
    // 同步读回 (去掉DO_NOT_WAIT):
    //   CS Dispatch(1,1,1)极轻量, CopyResource只有4个float, 同步stall < 0.1ms
    //   原DO_NOT_WAIT在60fps下因GPU管线深度导致readback持续失败(前80帧全零),
    //   1300fps下GPU管线浅所以正常
    //   声浪固定60Hz调用, 每秒最多60次微stall, 不影响性能

    // Issue async copy for THIS frame's result to current slot
    m_context->CopyResource(m_readbackBuf[m_readbackSlot], m_resultBuffer);

    // Read PREVIOUS frame's result from the OTHER slot (synchronous)
    int readSlot = m_readbackSlot ^ 1;
    if (m_readbackHasData) {
        D3D11_MAPPED_SUBRESOURCE mappedResult = {};
        HRESULT hr = m_context->Map(m_readbackBuf[readSlot], 0,
                                     D3D11_MAP_READ,
                                     0,  // 同步等待: CS极轻量, stall可忽略
                                     &mappedResult);
        if (SUCCEEDED(hr)) {
            float* data = (float*)mappedResult.pData;
            m_analysis.bassEnergy = data[0];
            m_analysis.midEnergy = data[1];
            m_analysis.trebleEnergy = data[2];
            m_analysis.totalEnergy = data[3];
            m_context->Unmap(m_readbackBuf[readSlot], 0);
        }
    }
    m_readbackHasData = true;

    // Flip slot for next frame (AFTER copy+read, so read always targets
    // the slot written in the PREVIOUS frame, not the one just written to)
    m_readbackSlot ^= 1;
#endif
}

// ============================================================================
// runAnalysisCPU — CPU端Goertzel频谱分析
// 彻底替代GPU CS+readback方案, 消除fps依赖
// 算法: 32频段Goertzel, 16384样本窗口(分辨率2.69Hz, 支持5Hz超低音检测), Hann窗
// 立体声: PCM为交错float32 (L,R,L,R,...)，每帧=2个采样
// ============================================================================
void AirWaveSystem::runAnalysisCPU(double playbackPos) {
    if (m_cpuPCM.empty()) return;
    if (m_contiguousSamples <= 0) return;  // 使用连续有效数据终点(防空洞)

    constexpr int WINDOW_SIZE = 16384;
    constexpr int CHANNELS = 2;

    // 播放位置→音频帧索引
    float framePos = (float)(playbackPos * m_sampleRate);
    int totalFrames = (int)(m_contiguousSamples / CHANNELS);  // 连续有效帧数
    framePos = std::clamp(framePos, 0.0f, (float)(totalFrames - 1));

    int startFrame = (int)framePos - WINDOW_SIZE / 2;
    if (startFrame < 0) startFrame = 0;
    int maxStart = totalFrames - WINDOW_SIZE;
    if (startFrame > maxStart) startFrame = maxStart;
    if (maxStart < 0) {
        // PCM数据不足WINDOW_SIZE个音频帧
        m_analysis.bassEnergy = 0;
        m_analysis.midEnergy = 0;
        m_analysis.trebleEnergy = 0;
        m_analysis.totalEnergy = 0;
        return;
    }

    // 32个频段中心频率 (覆盖5Hz~20000Hz, 低频更密集)
    static const float freqs[32] = {
        5, 8, 12, 16, 20, 25, 30, 40, 50, 60, 80, 100,
        120, 160, 220, 300, 450, 650, 900, 1300, 1800, 2500, 3500,
        5000, 6500, 8000, 10000, 13000, 16000, 18000, 19000, 20000
    };

    // Hann 窗预计算一次
    static float s_hann[WINDOW_SIZE];
    static bool s_hannReady = false;
    if (!s_hannReady) {
        for (int i = 0; i < WINDOW_SIZE; i++)
            s_hann[i] = 0.5f - 0.5f * cosf(2.0f * 3.14159265358979f *
                                           (float)i / (float)(WINDOW_SIZE - 1));
        s_hannReady = true;
    }

    // 提取窗口: 声场模式需要L/R分离; 传统模式用mono=(L+R)/2
    // 使用static避免栈溢出 (16384*4*2 = 128KB)
    static float winL[WINDOW_SIZE], winR[WINDOW_SIZE];
    for (int i = 0; i < WINDOW_SIZE; i++) {
        int frameIdx = startFrame + i;
        int pcmIdx = frameIdx * CHANNELS;
        float l = (pcmIdx >= 0 && pcmIdx + 1 < (int)m_contiguousSamples)
                  ? m_cpuPCM[pcmIdx] : 0.0f;
        float r = (pcmIdx >= 0 && pcmIdx + 1 < (int)m_contiguousSamples)
                  ? m_cpuPCM[pcmIdx + 1] : 0.0f;
        winL[i] = l * s_hann[i];
        winR[i] = r * s_hann[i];
    }

    // 对每个通道跑32频段Goertzel
    auto goertzelBands = [&](const float* win, float* bands) {
        for (int b = 0; b < 32; b++) {
            int k = (int)(WINDOW_SIZE * freqs[b] / m_sampleRate + 0.5f); // 四舍五入
            if (k < 1) k = 1;  // 最低至少bin 1, 不跳过低频
            float omega = 2.0f * 3.14159265358979f * k / WINDOW_SIZE;
            float coeff = 2.0f * cosf(omega);
            float s1 = 0, s2 = 0;
            for (int i = 0; i < WINDOW_SIZE; i++) {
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
    float norm = 1.0f / (WINDOW_SIZE * WINDOW_SIZE * 0.25f);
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
}

// ============================================================================
// 系统音频模式: 从 WASAPI Loopback 捕获获取最新窗口做 Goertzel 分析
// 捕获窗口固定 50ms (需求: 去除捕获窗口设置)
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

    // 32个频段中心频率 (与 runAnalysisCPU 一致)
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
}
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
//   这与声浪系统computeIntensity使用完全相同的归一化方式, 保证数值范围一致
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

    // 归一化系数 (与 runAnalysisCPU 一致)
    constexpr int WINDOW_SIZE = 16384;
    float norm = 1.0f / (WINDOW_SIZE * WINDOW_SIZE * 0.25f);

    // 滑动平均更新系数: EMA α=0.05, 约20帧(~0.67s @30Hz分析率)收敛
    // 与 computeIntensity 的 HISTORY_SIZE=256 滑动窗口类似的平滑度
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

        // 绝对能量部分: sqrt(归一化能量) 反映实际音量
        // 典型值: 强音monoCur≈1e-4→sqrt≈0.01, 中等≈1e-6→0.001, 微弱≈1e-8→0.0001
        // 用对数映射使力度范围更平滑: log10(monoCur) 从 -4(强) 到 -10(极弱)
        // 映射到 0~1: energyScale = clamp((log10(monoCur)+10)/6, 0, 1)
        float energyScale = 0.0f;
        if (monoCur > 1e-15f) {
            float lg = log10f(monoCur);
            // lg=-4(1e-4,强音)→1.0, lg=-7(1e-7,中等)→0.5, lg=-10(1e-10,极弱)→0
            energyScale = std::clamp((lg + 10.0f) / 6.0f, 0.0f, 1.0f);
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
// 声场模式: MIDI 音符 onset detection
// MIDI每个新音符的起始 = onset事件
// 定位:
//   x: MIDI音符没有立体声信息, 使用 note 值在中音区附近的微弱偏移
//      或使用 pan CC (如果有)。简单方案: x=0 (居中)
//      更好: 利用 note 范围在 -0.3~+0.3 微微随机
//   y: note 0(最低) → -1 (底部), note 127 → +1 (顶部)
//   f: velocity / 127
// ============================================================================
void AirWaveSystem::runSoundFieldAnalysisMidi(double playbackPos) {
    if (!m_soundFieldEnabled) return;
    if (m_midiFile.notes.empty()) return;

    // 检测在当前帧窗口内开始的新音符 (onset)
    // 窗口: ±16ms (约1帧 @60fps)
    constexpr double WINDOW_HALF = 0.016;

    const auto& notes = m_midiFile.notes;
    const size_t n = notes.size();

    // seek检测 (独立游标)
    if (m_lastPlayPos >= 0 && playbackPos < m_lastPlayPos - 2.0)
        m_midiSfSearchIdx = 0;

    // 线性扫描到窗口起点
    size_t i = m_midiSfSearchIdx;
    double winStart = playbackPos - WINDOW_HALF;
    while (i < n && notes[i].startTime < winStart)
        i++;
    m_midiSfSearchIdx = (i > 0) ? i - 1 : 0;  // 保留一个用于回溯

    double winEnd = playbackPos + WINDOW_HALF;

    for (size_t j = m_midiSfSearchIdx; j < n; j++) {
        const auto& nt = notes[j];
        if (nt.startTime > winEnd) break;
        if (nt.startTime < winStart) continue;
        if (nt.velocity <= 0) continue;

        // 这是一个新音符onset
        float vel = (float)nt.velocity / 127.0f;
        if (vel < 0.05f) continue;

        // 频率定位: note 0 → -1, note 127 → +1
        float y = -1.0f + 2.0f * (float)nt.note / 127.0f;

        // 立体声: MIDI无声道信息, 居中微随机
        // 用note做确定性"伪声像": 不同音符固定在不同位置
        float x = sinf((float)nt.note * 0.7f) * 0.6f;

        // 力度: velocity × volume
        float force = vel * m_volume;

        SoundFieldImpact impact;
        impact.x = x;
        impact.y = y;
        impact.force = force;
        m_soundFieldImpacts.push_back(impact);
    }
}

std::vector<SoundFieldImpact> AirWaveSystem::consumeSoundFieldImpacts() {
    std::vector<SoundFieldImpact> result;
    result.swap(m_soundFieldImpacts);
    return result;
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

    // ---- MIDI vs PCM 差异化阈值 ----
    // PCM: 连续频谱能量, 瞬态(鼓/贝斯)可产生 bassRatio 3~6, totalRatio 1.5~3
    // MIDI: 即使有 ADSR 包络, 持续音符的背景能量基线仍较高,
    //        bassRatio 典型 1.2~2.5, totalRatio 典型 1.1~2.0
    // 因此 MIDI 模式使用更低的阈值, 确保事件能正常触发
    const float beatThreshold   = m_isMidi ? 1.2f  : 1.44f;
    const float bassThreshold   = m_isMidi ? 1.6f  : 2.5f;
    const float intensityDiv    = m_isMidi ? 2.0f  : 3.0f;
    const float burstDriveBase  = m_isMidi ? 1.6f  : 2.5f; // set_bass_burst_drive 的 t 计算
    const float burstDriveRange = m_isMidi ? 3.0f  : 5.0f;

    // ---- 连续强度 (全频驱动) ----
    // intensity 由全频能量比值映射, 范围0~1
    // totalRatio/energyAvg 已在前面防护 NaN, 此处 clamp 为终极保险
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

    // 粒子/水波驱动: 爆发窗口内按 live bassRatio → intensity01
    // t = clamp((bassRatio - burstDriveBase) / burstDriveRange, 0, 1)
    // PCM: t=(ratio-2.5)/5  MIDI: t=(ratio-1.6)/3 (更敏感)
    // 仅在窗口开着或需要清零时回调，避免每帧跨 DLL 写 0
    auto* host = (const FccHostApi*)m_hostApi;
    if (host && host->set_bass_burst_drive) {
        if (m_enabled && m_bassBurstCooldown > 0.0f) {
            float t = (bassRatio - burstDriveBase) / burstDriveRange;
            if (t < 0.0f) t = 0.0f;
            if (t > 1.0f) t = 1.0f;
            host->set_bass_burst_drive(t, m_bassBurstCooldown);
            m_bassDrivePushed = true;
        } else if (m_bassDrivePushed) {
            host->set_bass_burst_drive(0.0f, 0.0f);
            m_bassDrivePushed = false;
        }
    }
}

void AirWaveSystem::applyForces(float dt) {
    if (!m_hostApi) return;

    auto* host = (const FccHostApi*)m_hostApi;
    if (!host->physics_set_direct_wind) return;

    // ================================================================
    // 完全分离的双通道力度模型
    //   通道1 (曲线柔体): totalForce(含事件倍率) × 力度方向 → direct_wind
    //     GPU shader中仅曲线粒子(isCurveParticle)受此力影响
    //   通道2 (全图布料): totalForce × 气动方向 → cloth_wind
    //     GPU shader中仅布料粒子(!isCurveParticle)受此力影响
    // ================================================================
    float totalForce = m_baseWindForce * m_analysis.intensity * m_currentMult * m_volume;

    // ---- 力度方向 (曲线柔体通道) ----
    // 12=上, 3=右, 6=下, 9=左; 0=随机
    m_dirTimer -= dt;
    if (m_dirTimer <= 0) {
        m_dirTimer = 0.2f + (float)(rand() % 100) / 100.0f * 0.3f;
        if (m_direction < 0.5f) {
            float angle = (float)(rand() % 360) / 360.0f * 2.0f * 3.14159265f;
            m_dirX = sinf(angle);
            m_dirY = cosf(angle);
        } else {
            float angle = (m_direction / 12.0f) * 2.0f * 3.14159265f;
            angle += ((float)(rand() % 100) / 100.0f - 0.5f) * 0.52f;
            m_dirX = sinf(angle);
            m_dirY = -cosf(angle);
        }
    }

    // ---- 气动方向 (全图布料通道) ----
    m_aeroDirTimer -= dt;
    if (m_aeroDirTimer <= 0) {
        m_aeroDirTimer = 0.2f + (float)(rand() % 100) / 100.0f * 0.3f;
        if (m_aeroDirection < 0.5f) {
            float angle = (float)(rand() % 360) / 360.0f * 2.0f * 3.14159265f;
            m_aeroDirX = sinf(angle);
            m_aeroDirY = cosf(angle);
        } else {
            float angle = (m_aeroDirection / 12.0f) * 2.0f * 3.14159265f;
            angle += ((float)(rand() % 100) / 100.0f - 0.5f) * 0.52f;
            m_aeroDirX = sinf(angle);
            m_aeroDirY = -cosf(angle);
        }
    }

    // ---- 通道1: 曲线柔体力 (力度方向) ----
    m_forceTargetX = m_dirX * totalForce;
    m_forceTargetY = m_dirY * totalForce;

    float decayRate = 1.0f / m_duration;
    float attackRate = 20.0f;
    float rateX = (std::abs(m_forceTargetX) > std::abs(m_forceDecayX)) ? attackRate : decayRate;
    float rateY = (std::abs(m_forceTargetY) > std::abs(m_forceDecayY)) ? attackRate : decayRate;
    float alphaX = 1.0f - expf(-rateX * dt);
    float alphaY = 1.0f - expf(-rateY * dt);
    m_forceDecayX += (m_forceTargetX - m_forceDecayX) * alphaX;
    m_forceDecayY += (m_forceTargetY - m_forceDecayY) * alphaY;

    float finalMag = std::sqrt(m_forceDecayX * m_forceDecayX + m_forceDecayY * m_forceDecayY);
    if (m_enabled && finalMag > 1e-7f) {
        host->physics_set_direct_wind(true, m_forceDecayX, m_forceDecayY,
                                      m_wavelength, m_frequency);
    } else {
        host->physics_set_direct_wind(false, 0, 0, 0, 0);
    }

    // ---- 通道2: 全图布料力 (气动方向) ----
    // 布料力 = baseForce × intensity × eventMult × volume (包含事件倍率, 与曲线通道一致)
    // GPU shader中布料粒子额外乘以clothBoost(airwaveClothBoost×idleMult)放大
    float clothForce = m_baseWindForce * m_analysis.intensity * m_currentMult * m_volume;
    m_clothForceTargetX = m_aeroDirX * clothForce;
    m_clothForceTargetY = m_aeroDirY * clothForce;

    float crateX = (std::abs(m_clothForceTargetX) > std::abs(m_clothForceDecayX)) ? attackRate : decayRate;
    float crateY = (std::abs(m_clothForceTargetY) > std::abs(m_clothForceDecayY)) ? attackRate : decayRate;
    float calphaX = 1.0f - expf(-crateX * dt);
    float calphaY = 1.0f - expf(-crateY * dt);
    m_clothForceDecayX += (m_clothForceTargetX - m_clothForceDecayX) * calphaX;
    m_clothForceDecayY += (m_clothForceTargetY - m_clothForceDecayY) * calphaY;

    float clothMag = std::sqrt(m_clothForceDecayX * m_clothForceDecayX +
                               m_clothForceDecayY * m_clothForceDecayY);
    if (host->physics_set_cloth_wind) {
        if (m_enabled && clothMag > 1e-7f) {
            host->physics_set_cloth_wind(true, m_clothForceDecayX, m_clothForceDecayY);
        } else {
            host->physics_set_cloth_wind(false, 0, 0);
        }
    }
}

void AirWaveSystem::update(double playbackPos, float dt) {
    auto* host = (const FccHostApi*)m_hostApi;

    if (!m_enabled) {
        if (host) {
            if (host->physics_set_direct_wind)
                host->physics_set_direct_wind(false, 0, 0, 0, 0);
            if (host->physics_set_cloth_wind)
                host->physics_set_cloth_wind(false, 0, 0);
            if (m_bassDrivePushed && host->set_bass_burst_drive) {
                host->set_bass_burst_drive(0.0f, 0.0f);
                m_bassDrivePushed = false;
            }
            // 恢复布料override
            if (m_clothOverrideActive && host->physics_set_cloth_override) {
                host->physics_set_cloth_override(false);
                m_clothOverrideActive = false;
            }
            // 恢复force disable
            if (host->physics_set_cloth_force_disable)
                host->physics_set_cloth_force_disable(false);
        }
        return;
    }

    // idleMult>0: 强制启用全图布料(无线框时背景扰动需要)
    // idleMult=0: 强制禁用全图布料(有线框时冻结外层布料粒子)
    bool needOverride = (m_idleMult > 0.0f);
    if (needOverride != m_clothOverrideActive) {
        if (host && host->physics_set_cloth_override) {
            host->physics_set_cloth_override(needOverride);
            m_clothOverrideActive = needOverride;
        }
    }

    // ============================================================
    // 系统音频模式: 使用 WASAPI Loopback 实时捕获系统声音
    // 不依赖文件解码, 不依赖播放位置, 可在图片模式工作
    // ============================================================
    if (m_systemMode) {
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
        return;
    }

    // 主线程: GPU 预分配 + 增量上传已解码的分段
    // 必须在 m_pcmReady 检查之前执行, 否则死锁:
    //   解码线程等 GPU 预分配完成 → 但 update 因 m_pcmReady=false 直接 return
    checkGPUAllocation();
    processPendingSegments();

    // MIDI 模式: 直接分析音符事件 (无PCM)
    if (m_isMidi) {
        if (dt > 0.0f) {
            m_analysisAccumulator += dt;
            constexpr float ANALYSIS_INTERVAL = 1.0f / 30.0f;
            if (m_analysisAccumulator >= ANALYSIS_INTERVAL) {
                m_analysisAccumulator = std::fmod(m_analysisAccumulator, ANALYSIS_INTERVAL);
                runAnalysisMidi(playbackPos);
            }
            // 声场模式: MIDI onset detection
            m_sfAccumulator += dt;
            constexpr float SF_INTERVAL = 1.0f / 60.0f;
            if (m_sfAccumulator >= SF_INTERVAL) {
                m_sfAccumulator = std::fmod(m_sfAccumulator, SF_INTERVAL);
                runSoundFieldAnalysisMidi(playbackPos);
            }
        }
        computeIntensity(dt);
        applyForces(dt);
        // (声场MIDI onset检测已在 runSoundFieldAnalysisMidi 中完成)
        // 记录历史数据
        constexpr float HIST_SAMPLE_INTERVAL = 1.0f / 60.0f;
        while (m_histAccumulator >= HIST_SAMPLE_INTERVAL) {
            m_histAccumulator -= HIST_SAMPLE_INTERVAL;
            m_bassHist[m_histOffset] = m_analysis.bassEnergy;
            m_forceHist[m_histOffset] = getCurrentForceMag();
            m_intensityHist[m_histOffset] = m_analysis.intensity;
            m_histOffset = (m_histOffset + 1) % HISTORY_LEN;
        }
        return;
    }

    // 至少有首段PCM就绪才能分析
    if (!m_pcmReady) return;

    // dt<=0 表示暂停或无时间推进: 仅维护cloth override, 不分析不施力
    if (dt <= 0.0f) {
        if (host) {
            if (host->physics_set_direct_wind)
                host->physics_set_direct_wind(false, 0, 0, 0, 0);
            if (host->physics_set_cloth_wind)
                host->physics_set_cloth_wind(false, 0, 0);
            if (m_bassDrivePushed && host->set_bass_burst_drive) {
                host->set_bass_burst_drive(0.0f, 0.0f);
                m_bassDrivePushed = false;
            }
        }
        return;
    }

    if (m_contiguousSamples > 0) {
        // Goertzel ~1ms；力衰减仍 60Hz，分析 30Hz 足够驱动强度/律动
        m_analysisAccumulator += dt;
        constexpr float ANALYSIS_INTERVAL = 1.0f / 30.0f;
        if (m_analysisAccumulator >= ANALYSIS_INTERVAL) {
            m_analysisAccumulator = std::fmod(m_analysisAccumulator, ANALYSIS_INTERVAL);
            runAnalysisCPU(playbackPos);
            // 声场模式: 在每次频谱分析后检测 onset 事件
            if (m_soundFieldEnabled)
                detectSoundFieldEvents(dt);
        }
    }

    computeIntensity(dt);
    applyForces(dt);

    // 记录历史数据 (环形缓冲区) — 固定时间间隔采样, 与fps无关
    // 每1/60秒采样一次, 这样256点始终覆盖约4.3秒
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
    // 先清除待加载请求, 再join加载线程
    {
        std::lock_guard<std::mutex> lock(m_loadMutex);
        m_pendingLoadPath.clear();
    }
    if (m_loadThread.joinable()) m_loadThread.join();

    m_decodeCancel.store(true);
    if (m_decodeThread.joinable()) m_decodeThread.join();
    m_decodeCancel.store(false);

    // 恢复布料override
    restoreClothOverride();

    releaseGPU();
    {
        std::lock_guard<std::mutex> lock(m_segmentMutex);
        m_pendingSegments.clear();
    }
    m_pcmReady = false;
    m_isMidi = false;
    m_midiFile = midi::MidiFile{};
    m_midiSearchIdx = 0;
    m_midiSfSearchIdx = 0;

    // 停止系统音频捕获
    m_sysCapture.stop();
    m_systemMode = false;
}

void AirWaveSystem::restoreClothOverride() {
    auto* host = (const FccHostApi*)m_hostApi;
    if (m_clothOverrideActive && host && host->physics_set_cloth_override) {
        host->physics_set_cloth_override(false);
        m_clothOverrideActive = false;
    }
    // 同时恢复force disable
    if (host && host->physics_set_cloth_force_disable)
        host->physics_set_cloth_force_disable(false);
}

void AirWaveSystem::setEnabled(bool enabled) {
    m_enabled = enabled;
    if (!enabled) {
        m_forceDecayX = 0;
        m_forceDecayY = 0;
        m_clothForceDecayX = 0;
        m_clothForceDecayY = 0;
    }
}

void AirWaveSystem::setSystemMode(bool enabled) {
    if (m_systemMode == enabled) return;
    m_systemMode = enabled;
    if (enabled) {
        // 启动系统音频捕获
        if (!m_sysCapture.start()) {
            pluginLog("[声浪] 系统音频捕获启动失败\n");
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

AnalysisResult AirWaveSystem::getAnalysis() const {
    return m_analysis;
}

// 全局实例
AirWaveSystem g_airwave;

} // namespace airwave