// firework_sfx.cpp — 内嵌 MP3 only; 首次使用前异步解码 → XAudio2
#include "firework_sfx.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <xaudio2.h>
#include <wrl/client.h>

#include <atomic>
#include <cstring>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "log.h"
#include "fpk.h"
#include "sfx_file.h"   // fccaudio::playPcm — 烟花3D空间播放(#2077)

#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfreadwrite.lib")
#pragma comment(lib, "mfuuid.lib")

namespace particles {
namespace {

using Microsoft::WRL::ComPtr;

struct WavBuf {
    WAVEFORMATEX fmt{};
    std::vector<BYTE> pcm;
};

struct Bank {
    std::vector<WavBuf> clips;
};

IXAudio2* g_xa = nullptr;                 // 退役(#2077: 播放改经fccaudio,
IXAudio2MasteringVoice* g_master = nullptr; // 保留字段仅为最小diff)
Bank g_mortar, g_light, g_heavy, g_crackle;

enum class InitState : int { Idle = 0, Starting = 1, Ready = 2, Failed = 3 };
std::atomic<int> g_state{(int)InitState::Idle};
std::mutex g_bankMu;
std::thread g_initThread;
std::atomic<bool> g_shutdown{false};
std::atomic<bool> g_mfUp{false};   // MF 已启动未关闭 (#3294 MFShutdown 幂等防护)

// #3294 refine3 项7: MFShutdown 幂等 — worker 失败路径与 shutdownFireworkSfx
// 双调路径经 CAS 去重 (仅首个 true→false 者真调)
void mfShutdownOnce() {
    bool expected = true;
    if (g_mfUp.compare_exchange_strong(expected, false))
        MFShutdown();
}

std::mt19937 g_rng{std::random_device{}()};
// voice池退役(#2077: 播放经fccaudio::playPcm, 生命周期归audio域)

// 写临时文件再 MF 解码 — 比内存 ByteStream 可靠 (需 content-type/容器探测)
bool decodeMp3ToPcm(const unsigned char* mp3, size_t mp3Size, WavBuf& out) {
    if (!mp3 || mp3Size < 64) return false;

    char tempDir[MAX_PATH] = {};
    char tempPath[MAX_PATH] = {};
    if (GetTempPathA(MAX_PATH, tempDir) == 0) return false;
    if (GetTempFileNameA(tempDir, "fwm", 0, tempPath) == 0) return false;
    // GetTempFileName 生成的是无扩展名空文件; 追加 .mp3 供 SourceReader 容器探测
    std::string mp3Path = std::string(tempPath) + ".mp3";
    DeleteFileA(tempPath);

    HANDLE h = CreateFileA(mp3Path.c_str(), GENERIC_WRITE, 0, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD wr = 0;
    BOOL ok = WriteFile(h, mp3, (DWORD)mp3Size, &wr, nullptr);
    CloseHandle(h);
    if (!ok || wr != mp3Size) {
        DeleteFileA(mp3Path.c_str());
        return false;
    }

    wchar_t wpath[MAX_PATH] = {};
    MultiByteToWideChar(CP_ACP, 0, mp3Path.c_str(), -1, wpath, MAX_PATH);

    ComPtr<IMFSourceReader> reader;
    HRESULT hr = MFCreateSourceReaderFromURL(wpath, nullptr, &reader);
    if (FAILED(hr) || !reader) {
        DeleteFileA(mp3Path.c_str());
        return false;
    }

    ComPtr<IMFMediaType> outType;
    hr = MFCreateMediaType(&outType);
    if (FAILED(hr)) { DeleteFileA(mp3Path.c_str()); return false; }
    outType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    outType->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
    outType->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
    hr = reader->SetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, nullptr, outType.Get());
    if (FAILED(hr)) { DeleteFileA(mp3Path.c_str()); return false; }

    ComPtr<IMFMediaType> actual;
    hr = reader->GetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, &actual);
    if (FAILED(hr) || !actual) { DeleteFileA(mp3Path.c_str()); return false; }

    UINT32 channels = 0, rate = 0, bits = 16, blockAlign = 0;
    actual->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &channels);
    actual->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &rate);
    actual->GetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, &bits);
    actual->GetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, &blockAlign);
    if (channels < 1 || channels > 2 || rate < 8000 || bits != 16) {
        DeleteFileA(mp3Path.c_str());
        return false;
    }
    if (blockAlign == 0) blockAlign = channels * 2;

    memset(&out.fmt, 0, sizeof(out.fmt));
    out.fmt.wFormatTag = WAVE_FORMAT_PCM;
    out.fmt.nChannels = (WORD)channels;
    out.fmt.nSamplesPerSec = rate;
    out.fmt.wBitsPerSample = 16;
    out.fmt.nBlockAlign = (WORD)blockAlign;
    out.fmt.nAvgBytesPerSec = rate * blockAlign;
    out.pcm.clear();

    for (;;) {
        if (g_shutdown.load(std::memory_order_relaxed)) break;
        DWORD streamIndex = 0, flags = 0;
        LONGLONG ts = 0;
        ComPtr<IMFSample> sample;
        hr = reader->ReadSample((DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, 0,
                                &streamIndex, &flags, &ts, &sample);
        if (FAILED(hr)) break;
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) break;
        if (!sample) continue;
        ComPtr<IMFMediaBuffer> buffer;
        if (FAILED(sample->ConvertToContiguousBuffer(&buffer)) || !buffer) continue;
        BYTE* ptr = nullptr;
        DWORD maxLen = 0, curLen = 0;
        if (FAILED(buffer->Lock(&ptr, &maxLen, &curLen)) || !ptr || curLen == 0) {
            if (ptr) buffer->Unlock();
            continue;
        }
        size_t old = out.pcm.size();
        out.pcm.resize(old + curLen);
        memcpy(out.pcm.data() + old, ptr, curLen);
        buffer->Unlock();
    }

    reader.Reset();
    DeleteFileA(mp3Path.c_str());
    return !out.pcm.empty();
}

void loadBanksFromEmbeddedMp3() {
    static const struct {
        const char* virt;
        const char* bank;
    } kClips[] = {
        {"res/sounds/firework/up1.mp3", "up"},
        {"res/sounds/firework/up2.mp3", "up"},
        {"res/sounds/firework/up3.mp3", "up"},
        {"res/sounds/firework/light_boom1.mp3", "light_boom"},
        {"res/sounds/firework/light_boom2.mp3", "light_boom"},
        {"res/sounds/firework/light_boom3.mp3", "light_boom"},
        {"res/sounds/firework/heavy_boom1.mp3", "heavy_boom"},
        {"res/sounds/firework/heavy_boom2.mp3", "heavy_boom"},
        {"res/sounds/firework/crackle1.mp3", "crackle"},
        {"res/sounds/firework/crackle2.mp3", "crackle"},
    };
    Bank mortar, light, heavy, crackle;
    int okN = 0, failN = 0;
    for (auto& e : kClips) {
        if (g_shutdown.load(std::memory_order_relaxed)) return;
        std::vector<uint8_t> mp3;
        if (!fpk::vfsRead(e.virt, mp3) || mp3.size() < 64) {
            failN++;
            dbgPrint("[fw_sfx] read FAIL %s\n", e.virt);
            continue;
        }
        WavBuf w;
        if (!decodeMp3ToPcm(mp3.data(), mp3.size(), w)) {
            failN++;
            dbgPrint("[fw_sfx] decode FAIL %s\n", e.virt);
            continue;
        }
        okN++;
        if (strcmp(e.bank, "up") == 0) mortar.clips.push_back(std::move(w));
        else if (strcmp(e.bank, "light_boom") == 0) light.clips.push_back(std::move(w));
        else if (strcmp(e.bank, "heavy_boom") == 0) heavy.clips.push_back(std::move(w));
        else if (strcmp(e.bank, "crackle") == 0) crackle.clips.push_back(std::move(w));
    }
    {
        std::lock_guard<std::mutex> lock(g_bankMu);
        g_mortar = std::move(mortar);
        g_light = std::move(light);
        g_heavy = std::move(heavy);
        g_crackle = std::move(crackle);
    }
    dbgPrint("[fw_sfx] async decode done ok=%d fail=%d banks m=%d l=%d h=%d c=%d\n",
             okN, failN,
             (int)g_mortar.clips.size(), (int)g_light.clips.size(),
             (int)g_heavy.clips.size(), (int)g_crackle.clips.size());
}

void reapFinishedVoices() {   // 退役: voice生命周期归fccaudio(#2077)
}

std::atomic<float> g_masterVol{0.0f}; // 默认静音, 由UI设置覆盖

// 播放(#2077: 经fccaudio::playPcm 3D空间化 — 声像/衰减随发射器位置;
// WavBuf.pcm进程常驻, 播放期有效性天然满足)
void playClip(Bank& bank, float volume, float x, float y) {
    if (g_state.load(std::memory_order_acquire) != (int)InitState::Ready) return;
    volume *= g_masterVol.load(std::memory_order_relaxed);
    if (volume < 0.f) volume = 0.f;
    if (volume > 1.f) volume = 1.f;

    WavBuf* clipPtr = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_bankMu);
        if (bank.clips.empty()) return;
        std::uniform_int_distribution<size_t> dist(0, bank.clips.size() - 1);
        clipPtr = &bank.clips[dist(g_rng)];
        if (clipPtr->pcm.empty()) return;
    }
    fccaudio::playPcm((const int16_t*)clipPtr->pcm.data(),
                      clipPtr->pcm.size() / 2,
                      clipPtr->fmt.nChannels, clipPtr->fmt.nSamplesPerSec,
                      volume, false, x, y);
}

void asyncInitWorkerBody() {
    HRESULT hrCo = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    (void)hrCo;

    if (FAILED(MFStartup(MF_VERSION))) {
        dbgPrint("[fw_sfx] MFStartup FAILED\n");
        g_state.store((int)InitState::Failed, std::memory_order_release);
        return;
    }
    g_mfUp.store(true, std::memory_order_relaxed);
    // 播放引擎退役为fccaudio(#2077): 本线程只负责MP3解码成bank

    loadBanksFromEmbeddedMp3();

    bool any = false;
    {
        std::lock_guard<std::mutex> lock(g_bankMu);
        any = !g_mortar.clips.empty() || !g_light.clips.empty()
           || !g_heavy.clips.empty() || !g_crackle.clips.empty();
    }
    if (!any || g_shutdown.load(std::memory_order_relaxed)) {
        if (g_master) { g_master->DestroyVoice(); g_master = nullptr; }
        if (g_xa) { g_xa->Release(); g_xa = nullptr; }
        mfShutdownOnce();
        g_state.store((int)InitState::Failed, std::memory_order_release);
        dbgPrint("[fw_sfx] async init FAILED (no clips)\n");
        return;
    }
    g_state.store((int)InitState::Ready, std::memory_order_release);
    dbgPrint("[fw_sfx] async init READY\n");
}

// #3294 refine3 项3: 线程顶层异常装甲 — 逃逸异常=terminate (参照
// debug_server handleClient 模式); catch 内仅 LOGW+状态落 Failed
void asyncInitWorker() {
    try {
        asyncInitWorkerBody();
    } catch (const std::exception& e) {
        LOGW("[fw_sfx] asyncInitWorker exception: %s\n", e.what());
        g_state.store((int)InitState::Failed, std::memory_order_release);
    } catch (...) {
        LOGW("[fw_sfx] asyncInitWorker unknown exception\n");
        g_state.store((int)InitState::Failed, std::memory_order_release);
    }
}

} // namespace

void fireworkSfxEnsureAsync() {
    int expected = (int)InitState::Idle;
    if (!g_state.compare_exchange_strong(expected, (int)InitState::Starting,
                                         std::memory_order_acq_rel)) {
        return; // already starting / ready / failed
    }
    g_shutdown.store(false, std::memory_order_relaxed);
    if (g_initThread.joinable()) g_initThread.join();
    g_initThread = std::thread(asyncInitWorker);
}

bool initFireworkSfx() {
    // 兼容旧调用: 仅踢异步, 不阻塞
    fireworkSfxEnsureAsync();
    return true;
}

void shutdownFireworkSfx() {
    g_shutdown.store(true, std::memory_order_relaxed);
    if (g_initThread.joinable()) g_initThread.join();

    // voice生命周期已归fccaudio(#2077); 此处只清解码bank
    {
        std::lock_guard<std::mutex> lock(g_bankMu);
        g_mortar.clips.clear();
        g_light.clips.clear();
        g_heavy.clips.clear();
        g_crackle.clips.clear();
    }

    int st = g_state.load(std::memory_order_acquire);
    if (st == (int)InitState::Ready || st == (int)InitState::Failed)
        mfShutdownOnce();   // #3294: worker 失败路径已调则 CAS 跳过, 免双调
    g_state.store((int)InitState::Idle, std::memory_order_release);
}

void fireworkSfxSetMasterVolume(float volume) {
    if (volume < 0.f) volume = 0.f;
    if (volume > 1.f) volume = 1.f;
    g_masterVol.store(volume, std::memory_order_relaxed);
}

float fireworkSfxGetMasterVolume() {
    return g_masterVol.load(std::memory_order_relaxed);
}

void fireworkSfxPlayMortar(float volume, float x, float y) { playClip(g_mortar, volume, x, y); }
void fireworkSfxPlayLightBoom(float volume, float x, float y) { playClip(g_light, volume, x, y); }
void fireworkSfxPlayHeavyBoom(float volume, float x, float y) { playClip(g_heavy, volume, x, y); }
void fireworkSfxPlayCrackle(float volume, float x, float y) { playClip(g_crackle, volume, x, y); }

void fireworkSfxConsumeEvents(unsigned mortar, unsigned lightBoom,
                              unsigned heavyBoom, unsigned crackle,
                              float x, float y) {
    // (x,y)=声源世界坐标(粒子系, 原点=画面中心) — 3D空间播放(#2077)
    if (!(mortar | lightBoom | heavyBoom | crackle)) return;
    // 首次有事件 → 异步初始化; 未就绪则丢弃本帧音 (不卡主线程)
    fireworkSfxEnsureAsync();
    if (g_state.load(std::memory_order_acquire) != (int)InitState::Ready) return;
    if (g_masterVol.load(std::memory_order_relaxed) <= 0.0001f) return; // 静音
    if (mortar) fireworkSfxPlayMortar(1.0f, x, y);
    if (heavyBoom) fireworkSfxPlayHeavyBoom(1.0f, x, y);
    else if (lightBoom) fireworkSfxPlayLightBoom(1.0f, x, y);
    if (crackle) fireworkSfxPlayCrackle(0.35f, x, y);
}

} // namespace particles
