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
// 音频解码 — 使用 mpv 实例 (ao=pcm) 后台异步解码
// ============================================================================
bool AirWaveSystem::decodeWithMPV(const std::string& path,
                                   std::vector<float>& outPCM,
                                   int& outSampleRate,
                                   int64_t& outFrameCount) {
    // 创建临时 PCM 文件路径
    char tempDir[MAX_PATH];
    GetTempPathA(MAX_PATH, tempDir);
    std::string pcmFile = std::string(tempDir) + "fcc_airwave_pcm.raw";

    // 删除可能残留的旧文件
    DeleteFileA(pcmFile.c_str());

    // 创建独立的 mpv 实例用于解码
    mpv_handle* decMpv = mpv_create();
    if (!decMpv) {
        pluginLog("[声浪] mpv_create 失败\n");
        return false;
    }

    // 配置 mpv: 仅解码音频到 PCM 文件
    mpv_set_option_string(decMpv, "vo", "null");
    mpv_set_option_string(decMpv, "ao", "pcm");
    mpv_set_option_string(decMpv, "ao-pcm-file", pcmFile.c_str());
    mpv_set_option_string(decMpv, "ao-pcm-waveheader", "no");
    mpv_set_option_string(decMpv, "audio-channels", "mono");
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

    int err = mpv_initialize(decMpv);
    if (err < 0) {
        pluginLog("[声浪] mpv_initialize 失败: %s\n", mpv_error_string(err));
        mpv_destroy(decMpv);
        return false;
    }

    outSampleRate = 44100;

    // 加载文件
    const char* cmd[] = {"loadfile", path.c_str(), NULL};
    err = mpv_command(decMpv, cmd);
    if (err < 0) {
        pluginLog("[声浪] loadfile 失败: %s\n", mpv_error_string(err));
        mpv_terminate_destroy(decMpv);
        return false;
    }

    // 等待播放结束 (EOF 或错误)
    bool eof = false;
    bool decodeError = false;
    while (!m_decodeCancel.load()) {
        mpv_event* event = mpv_wait_event(decMpv, 0.5);
        if (event->event_id == MPV_EVENT_END_FILE) {
            auto* ef = (mpv_event_end_file*)event->data;
            if (ef->reason == MPV_END_FILE_REASON_EOF) {
                eof = true;
            } else if (ef->reason == MPV_END_FILE_REASON_ERROR) {
                decodeError = true;
                pluginLog("[声浪] mpv解码错误: %s\n", mpv_error_string(ef->error));
            }
            break;
        }
        if (event->event_id == MPV_EVENT_SHUTDOWN) {
            break;
        }
    }

    mpv_terminate_destroy(decMpv);

    if (m_decodeCancel.load()) {
        DeleteFileA(pcmFile.c_str());
        pluginLog("[声浪] 解码已取消\n");
        return false;
    }

    if (decodeError || !eof) {
        DeleteFileA(pcmFile.c_str());
        return false;
    }

    // 读取 PCM 文件 (raw float32, mono, 44100Hz)
    HANDLE hFile = CreateFileA(pcmFile.c_str(), GENERIC_READ, FILE_SHARE_READ,
                               NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hFile == INVALID_HANDLE_VALUE) {
        pluginLog("[声浪] 无法打开PCM文件\n");
        return false;
    }

    LARGE_INTEGER fileSize;
    GetFileSizeEx(hFile, &fileSize);
    size_t totalBytes = (size_t)fileSize.QuadPart;
    size_t totalSamples = totalBytes / sizeof(float);

    if (totalSamples == 0) {
        CloseHandle(hFile);
        DeleteFileA(pcmFile.c_str());
        pluginLog("[声浪] PCM文件为空\n");
        return false;
    }

    outPCM.resize(totalSamples);
    DWORD bytesRead = 0;
    if (!ReadFile(hFile, outPCM.data(), (DWORD)totalBytes, &bytesRead, NULL) ||
        bytesRead != totalBytes) {
        CloseHandle(hFile);
        DeleteFileA(pcmFile.c_str());
        pluginLog("[声浪] 读取PCM文件失败\n");
        return false;
    }
    CloseHandle(hFile);
    DeleteFileA(pcmFile.c_str());

    outFrameCount = (int64_t)totalSamples;
    pluginLog("[声浪] mpv解码完成: %lld 采样, %.1f秒, %.1fMB\n",
              (long long)outFrameCount,
              (double)outFrameCount / outSampleRate,
              totalBytes / (1024.0 * 1024.0));

    return true;
}

void AirWaveSystem::decodeThreadFunc(const std::string path) {
    m_decoding = true;
    pluginLog("[声浪] 开始解码: %s\n", path.c_str());

    std::vector<float> pcm;
    int sampleRate = 44100;
    int64_t frameCount = 0;

    if (decodeWithMPV(path, pcm, sampleRate, frameCount) && !m_decodeCancel.load()) {
        {
            std::lock_guard<std::mutex> lock(m_pcmMutex);
            m_pcmData = std::move(pcm);
            m_sampleRate = sampleRate;
            m_pcmFrameCount = frameCount;
        }
        // 不在解码线程中上传 GPU (DX11 context 非线程安全)
        // 标记为待上传, 主线程 update 时处理
        m_gpuUploadPending = true;
        m_pcmReady = true;
        pluginLog("[声浪] PCM 解码完成: %lld 帧 @ %dHz (等待GPU上传)\n",
                  (long long)m_pcmFrameCount, m_sampleRate);
    } else {
        pluginLog("[声浪] 解码失败\n");
    }

    m_decoding = false;
}

void AirWaveSystem::loadMusic(const std::string& path) {
    if (path == m_currentPath && m_pcmReady) return;

    // 取消之前的解码
    m_decodeCancel.store(true);
    if (m_decodeThread.joinable()) m_decodeThread.join();
    m_decodeCancel.store(false);

    m_currentPath = path;
    m_pcmReady = false;
    m_gpuUploadPending = false;
    m_forceDecayX = 0;
    m_forceDecayY = 0;
    m_forceTargetX = 0;
    m_forceTargetY = 0;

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
    m_climaxEnergy = 0;
    m_beatCooldown = 0;
    m_bassBurstCooldown = 0;
    m_currentEvent = EventType::Idle;
    m_currentMult = m_idleMult;
    m_dirTimer = 0;
    m_beatAccumulator = 0;

    // 启动后台解码线程
    m_decodeThread = std::thread(&AirWaveSystem::decodeThreadFunc, this, path);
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

    // Staging buffer (CPU readback)
    D3D11_BUFFER_DESC sbd = {};
    sbd.Usage = D3D11_USAGE_STAGING;
    sbd.ByteWidth = sizeof(float) * 4;
    sbd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    sbd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
    sbd.StructureByteStride = sizeof(float) * 4;
    hr = m_device->CreateBuffer(&sbd, nullptr, &m_readbackBuffer);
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
    SAFE_RELEASE(m_readbackBuffer);
    #undef SAFE_RELEASE
#endif
}

void AirWaveSystem::uploadPCMToGPU(const float* pcm, int64_t sampleCount) {
#ifdef _WIN32
    if (!m_device || !pcm || sampleCount <= 0) return;

    if (m_pcmSRV) { m_pcmSRV->Release(); m_pcmSRV = nullptr; }
    if (m_pcmBuffer) { m_pcmBuffer->Release(); m_pcmBuffer = nullptr; }

    D3D11_BUFFER_DESC bd = {};
    bd.Usage = D3D11_USAGE_IMMUTABLE;
    bd.ByteWidth = (UINT)(sampleCount * sizeof(float));
    bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
    bd.StructureByteStride = sizeof(float);

    D3D11_SUBRESOURCE_DATA initData = {};
    initData.pSysMem = pcm;

    HRESULT hr = m_device->CreateBuffer(&bd, &initData, &m_pcmBuffer);
    if (FAILED(hr)) {
        pluginLog("[声浪] 创建PCM缓冲失败: 0x%08X\n", hr);
        return;
    }

    D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
    srvDesc.Format = DXGI_FORMAT_UNKNOWN;
    srvDesc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
    srvDesc.Buffer.FirstElement = 0;
    srvDesc.Buffer.NumElements = (UINT)sampleCount;
    hr = m_device->CreateShaderResourceView(m_pcmBuffer, &srvDesc, &m_pcmSRV);
    if (FAILED(hr)) {
        pluginLog("[声浪] 创建PCM SRV失败\n");
        return;
    }

    pluginLog("[声浪] PCM上传GPU: %lld float (%.1fMB)\n",
              (long long)sampleCount, sampleCount * 4.0 / (1024*1024));
#endif
}

void AirWaveSystem::checkPendingUpload() {
    if (!m_gpuUploadPending || !m_gpuReady) return;
    m_gpuUploadPending = false;
    std::lock_guard<std::mutex> lock(m_pcmMutex);
    if (m_pcmFrameCount > 0 && !m_pcmData.empty()) {
        uploadPCMToGPU(m_pcmData.data(), m_pcmFrameCount);
        // 上传GPU成功后释放RAM中的PCM副本(数据已在GPU ImmutableBuffer中)
        // 对于5分钟歌曲可释放~50MB, 1小时歌曲~635MB
        m_pcmData.clear();
        m_pcmData.shrink_to_fit();
        pluginLog("[声浪] PCM 已上传GPU, RAM副本已释放\n");
    }
}

void AirWaveSystem::runAnalysisShader(double playbackPos) {
#ifdef _WIN32
    if (!m_gpuReady || !m_context || !m_pcmSRV) return;

    float samplePos = (float)(playbackPos * m_sampleRate);
    samplePos = std::clamp(samplePos, 0.0f, (float)(m_pcmFrameCount - 1));

    D3D11_MAPPED_SUBRESOURCE mapped = {};
    if (SUCCEEDED(m_context->Map(m_constBuffer, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
        AnalysisCB* cb = (AnalysisCB*)mapped.pData;
        cb->sampleRate = (float)m_sampleRate;
        cb->frameCount = (float)m_pcmFrameCount;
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

    // Copy → staging → readback
    m_context->CopyResource(m_readbackBuffer, m_resultBuffer);
    D3D11_MAPPED_SUBRESOURCE mappedResult = {};
    if (SUCCEEDED(m_context->Map(m_readbackBuffer, 0, D3D11_MAP_READ, 0, &mappedResult))) {
        float* data = (float*)mappedResult.pData;
        m_analysis.bassEnergy = data[0];
        m_analysis.midEnergy = data[1];
        m_analysis.trebleEnergy = data[2];
        m_analysis.totalEnergy = data[3];
        m_context->Unmap(m_readbackBuffer, 0);
    }
#endif
}

// ============================================================================
// 分析逻辑: 节拍检测 + 力度计算
// ============================================================================
void AirWaveSystem::computeIntensity(float dt) {
    // 固定时间间隔采样能量历史 (与面板曲线一样, fps解耦)
    // 这样HISTORY_SIZE=256在任何fps下都覆盖相同的时间窗口(~4.3秒 @60采样/秒)
    m_beatAccumulator += dt;
    constexpr float BEAT_SAMPLE_INTERVAL = 1.0f / 60.0f;
    while (m_beatAccumulator >= BEAT_SAMPLE_INTERVAL) {
        m_beatAccumulator -= BEAT_SAMPLE_INTERVAL;
        m_historyIdx = (m_historyIdx + 1) % HISTORY_SIZE;
        m_bassHistory[m_historyIdx] = m_analysis.bassEnergy;
        m_energyHistory[m_historyIdx] = m_analysis.totalEnergy;
    }

    // 历史均值 (bass + total energy)
    float bassSum = 0, energySum = 0;
    for (int i = 0; i < HISTORY_SIZE; i++) {
        bassSum += m_bassHistory[i];
        energySum += m_energyHistory[i];
    }
    m_bassAvg = bassSum / HISTORY_SIZE;
    m_energyAvg = energySum / HISTORY_SIZE;

    // 能量变化率 (仅bass)
    m_analysis.bassDerivative = m_analysis.bassEnergy - m_bassPrev;
    m_bassPrev = m_analysis.bassEnergy;

    float bassRatio = (m_bassAvg > 1e-10f) ?
                      (m_analysis.bassEnergy / (m_bassAvg + 1e-10f)) : 0;

    // ---- 连续强度 (直接作为力度基础) ----
    // intensity 是 bassRatio 的连续映射, 范围0~1
    // 这就是声浪力度的核心驱动量, 始终连续不断
    m_analysis.intensity = std::clamp(bassRatio / 3.0f, 0.0f, 1.0f);

    // ---- 事件检测 (仅作为倍率放大器) ----
    // 高潮检测: bass和total energy同时显著高于各自历史均值
    // (区分: 仅bass高=鼓机/节拍, 全频段高=真正的高潮段落)
    bool bassHigh = bassRatio > 2.0f;
    float energyRatio = (m_energyAvg > 1e-10f) ?
                         (m_analysis.totalEnergy / (m_energyAvg + 1e-10f)) : 0;
    bool energyAlsoHigh = energyRatio > 1.5f;
    if (bassHigh && energyAlsoHigh) {
        m_climaxEnergy = std::min(m_climaxEnergy + dt * 1.5f, 4.0f);
    } else if (bassRatio < 1.5f) {
        m_climaxEnergy = std::max(m_climaxEnergy - dt * 2.0f, 0.0f);
    } else {
        m_climaxEnergy = std::max(m_climaxEnergy - dt * 1.0f, 0.0f);
    }
    m_analysis.climaxFlag = (m_climaxEnergy > 3.0f) ? 1 : 0;

    // 冷却
    m_beatCooldown = std::max(m_beatCooldown - dt, 0.0f);
    m_bassBurstCooldown = std::max(m_bassBurstCooldown - dt, 0.0f);

    // 节拍检测
    m_analysis.beatFlag = 0;
    m_analysis.bassBurstFlag = 0;

    if (bassRatio > 1.8f && m_analysis.bassDerivative > 0 && m_beatCooldown <= 0) {
        m_analysis.beatFlag = 1;
        m_beatCooldown = 0.15f;
        // 重低音爆发: 独立冷却门控 (不依赖beat cooldown)
        if (bassRatio > 4.0f && m_analysis.bassEnergy > m_bassAvg * 5.0f
            && m_bassBurstCooldown <= 0) {
            m_analysis.bassBurstFlag = 1;
            m_bassBurstCooldown = 0.4f;
        }
    }

    // ---- 连续力度倍率计算 ----
    // 基础力度 = intensity (连续, 始终有值)
    // 事件触发时叠加额外倍率 (平滑过渡, 不是阶跃)
    float eventBoost = 1.0f; // 默认: 仅idle倍率
    
    if (m_analysis.bassBurstFlag) {
        m_currentEvent = EventType::BassBurst;
        eventBoost = m_bassMult;
    } else if (m_analysis.beatFlag) {
        m_currentEvent = EventType::Beat;
        eventBoost = m_beatMult;
    } else if (m_analysis.climaxFlag) {
        m_currentEvent = EventType::Climax;
        eventBoost = m_climaxMult;
    } else {
        m_currentEvent = EventType::Idle;
        eventBoost = m_idleMult;
    }

    // 连续力度 = baseWindForce * intensity * eventBoost * volume
    // intensity保证连续性(0~1), eventBoost提供事件放大
    m_currentMult = eventBoost;
}

void AirWaveSystem::applyForces(float dt) {
    if (!m_hostApi) return;

    auto* host = (const FccHostApi*)m_hostApi;
    if (!host->physics_set_direct_wind) return;

    // ---- 连续力度模型 ----
    // 力度始终跟随 intensity (0~1), 乘以事件倍率
    // intensity 是连续的, 所以力度曲线连续波动(像综合强度曲线)
    float forceMag = m_baseWindForce * m_analysis.intensity * m_currentMult * m_volume;

    // 方向: 定期随机变化, 产生摆动效果
    // 重低音爆发: 固定方向(强冲击感), 持续时间稍长
    // 节拍: 倾向左右交替(模拟摇摆), 间隔较短
    // 背景/高潮: 随机方向(自然飘动感)
    m_dirTimer -= dt;
    if (m_dirTimer <= 0) {
        if (m_currentEvent == EventType::BassBurst) {
            // 重低音: 固定水平方向 + 小幅Y, 0.2~0.4秒持续(冲击感)
            m_dirTimer = 0.2f + (float)(rand() % 100) / 100.0f * 0.2f;
            float sign = (rand() % 2) ? 1.0f : -1.0f;
            m_dirX = sign * (0.85f + (float)(rand() % 100) / 100.0f * 0.15f);
            m_dirY = ((float)(rand() % 100) / 100.0f - 0.5f) * 0.3f;
        } else if (m_currentEvent == EventType::Beat) {
            // 节拍: 左右交替(摇摆感), 0.12~0.25秒间隔
            m_dirTimer = 0.12f + (float)(rand() % 100) / 100.0f * 0.13f;
            float sign = (rand() % 2) ? 1.0f : -1.0f;
            m_dirX = sign * (0.7f + (float)(rand() % 100) / 100.0f * 0.3f);
            m_dirY = ((float)(rand() % 100) / 100.0f - 0.5f) * 0.4f;
        } else {
            // 背景/高潮: 随机方向(自然飘动), 0.15~0.4秒间隔
            m_dirTimer = 0.15f + (float)(rand() % 100) / 100.0f * 0.25f;
            float baseAngle = ((rand() % 2) ? 0.0f : 3.14159265f) +
                              ((float)(rand() % 100) / 100.0f - 0.5f) * 0.8f;
            m_dirX = sinf(baseAngle);
            m_dirY = cosf(baseAngle) * 0.3f;
        }
    }

    m_forceTargetX = m_dirX * forceMag;
    m_forceTargetY = m_dirY * forceMag;

    // 平滑: 快速attack, 慢速decay (保留duration控制衰减感)
    float decayRate = 1.0f / m_duration;
    float attackRate = 20.0f;
    float rateX = (std::abs(m_forceTargetX) > std::abs(m_forceDecayX)) ? attackRate : decayRate;
    float rateY = (std::abs(m_forceTargetY) > std::abs(m_forceDecayY)) ? attackRate : decayRate;
    float alphaX = 1.0f - expf(-rateX * dt);
    float alphaY = 1.0f - expf(-rateY * dt);
    m_forceDecayX += (m_forceTargetX - m_forceDecayX) * alphaX;
    m_forceDecayY += (m_forceTargetY - m_forceDecayY) * alphaY;

    // 施加力 (力度>阈值时)
    float finalMag = std::sqrt(m_forceDecayX * m_forceDecayX + m_forceDecayY * m_forceDecayY);
    if (m_enabled && finalMag > 1e-7f) {
        host->physics_set_direct_wind(true, m_forceDecayX, m_forceDecayY,
                                      m_wavelength, m_frequency);
    } else {
        host->physics_set_direct_wind(false, 0, 0, 0, 0);
    }
}

void AirWaveSystem::update(double playbackPos, float dt) {
    auto* host = (const FccHostApi*)m_hostApi;

    if (!m_enabled) {
        if (host) {
            if (host->physics_set_direct_wind)
                host->physics_set_direct_wind(false, 0, 0, 0, 0);
            // 恢复布料override
            if (m_clothOverrideActive && host->physics_set_cloth_override) {
                host->physics_set_cloth_override(false);
                m_clothOverrideActive = false;
            }
        }
        return;
    }

    // 声浪启用且idleMult>0时: 强制启用全图布料(背景扰动需要)
    bool needOverride = (m_idleMult > 0.0f);
    if (needOverride != m_clothOverrideActive) {
        if (host && host->physics_set_cloth_override) {
            host->physics_set_cloth_override(needOverride);
            m_clothOverrideActive = needOverride;
        }
    }

    if (!m_pcmReady || m_decoding) return;

    // dt<=0 表示暂停或无时间推进: 仅维护cloth override, 不分析不施力
    if (dt <= 0.0f) {
        if (host && host->physics_set_direct_wind)
            host->physics_set_direct_wind(false, 0, 0, 0, 0);
        return;
    }

    // 主线程: 检查并上传待上传的 PCM 数据
    checkPendingUpload();

    if (m_gpuReady) {
        runAnalysisShader(playbackPos);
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
    m_decodeCancel.store(true);
    if (m_decodeThread.joinable()) m_decodeThread.join();
    m_decodeCancel.store(false);

    // 恢复布料override
    restoreClothOverride();

    releaseGPU();
    m_pcmData.clear();
    m_pcmReady = false;
}

void AirWaveSystem::restoreClothOverride() {
    if (m_clothOverrideActive && m_hostApi) {
        auto* host = (const FccHostApi*)m_hostApi;
        if (host->physics_set_cloth_override) {
            host->physics_set_cloth_override(false);
            m_clothOverrideActive = false;
        }
    }
}

void AirWaveSystem::setEnabled(bool enabled) {
    m_enabled = enabled;
    if (!enabled) {
        m_forceDecayX = 0;
        m_forceDecayY = 0;
    }
}

void AirWaveSystem::setMultipliers(float beat, float climax, float bass, float idle) {
    m_beatMult = beat;
    m_climaxMult = climax;
    m_bassMult = bass;
    m_idleMult = idle;
}

AnalysisResult AirWaveSystem::getAnalysis() const {
    return m_analysis;
}

// 全局实例
AirWaveSystem g_airwave;

} // namespace airwave
