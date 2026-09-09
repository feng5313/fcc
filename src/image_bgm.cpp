// image_bgm.cpp — 图片背景音乐播放器实现 (#8523)
// Media Foundation SourceReader 流式解码 → XAudio2 SourceVoice 循环播放。
// 线程模型: play/stop/setVolume 仅主线程调用; 解码工作线程持有全部 COM/MF/
// XAudio2 对象。跨线程共享状态仅: 请求路径(std::string+mutex)、停止标志与
// 音量(atomic)。
#include "image_bgm.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h> // #8523: IMFMediaSource/IMFAttributes (mfreadwrite.h依赖)
#include <mfreadwrite.h>
#include <xaudio2.h>
#include <wrl/client.h>

#include <atomic>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "log.h"
#include "str_convert.h" // utf8ToWide

#pragma comment(lib, "xaudio2.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfreadwrite.lib")
#pragma comment(lib, "mfuuid.lib")

namespace bgm {
namespace {

using Microsoft::WRL::ComPtr;

// ---- 跨线程共享状态(主线程写/读, 工作线程读) ----
std::mutex g_mu;
std::thread g_worker;              // 当前工作线程
std::string g_reqPath;             // 本线程要播的路径(worker私有, start时拷贝)
std::string g_curPath;             // 正在播放的路径(供currentPath查询)
std::atomic<bool> g_stopFlag{false};
std::atomic<float> g_volume{0.6f};

// ---- 解码块缓冲(工作线程私有) ----
struct PcmChunk {
    std::vector<BYTE> pcm;
};
constexpr size_t kMaxChunks = 12; // ≈2.4s 音频, 上限内存防长曲无限增长

// 打开 SourceReader 并配置为 16bit PCM 输出; 成功时填写输出格式
bool openReader(const std::wstring &wpath, ComPtr<IMFSourceReader> &reader,
                WAVEFORMATEX &fmt) {
    ComPtr<IMFSourceReader> rd;
    HRESULT hr = MFCreateSourceReaderFromURL(wpath.c_str(), nullptr, &rd);
    if (FAILED(hr) || !rd)
        return false;

    ComPtr<IMFMediaType> outType;
    hr = MFCreateMediaType(&outType);
    if (FAILED(hr))
        return false;
    outType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    outType->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
    outType->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
    hr = rd->SetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM,
                                 nullptr, outType.Get());
    if (FAILED(hr))
        return false;

    ComPtr<IMFMediaType> actual;
    hr = rd->GetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM,
                                 &actual);
    if (FAILED(hr) || !actual)
        return false;

    UINT32 channels = 0, rate = 0, bits = 16, blockAlign = 0;
    actual->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &channels);
    actual->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &rate);
    actual->GetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, &bits);
    actual->GetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, &blockAlign);
    if (channels < 1 || channels > 2 || rate < 8000 || rate > 192000 ||
        bits != 16)
        return false;
    if (blockAlign == 0)
        blockAlign = channels * 2;

    memset(&fmt, 0, sizeof(fmt));
    fmt.wFormatTag = WAVE_FORMAT_PCM;
    fmt.nChannels = (WORD)channels;
    fmt.nSamplesPerSec = rate;
    fmt.wBitsPerSample = 16;
    fmt.nBlockAlign = (WORD)blockAlign;
    fmt.nAvgBytesPerSec = rate * blockAlign;

    reader = std::move(rd);
    return true;
}

// 从 reader 读一块PCM; 返回false=EOF或错误(应重建reader循环)
bool readChunk(IMFSourceReader *reader, std::vector<BYTE> &outPcm) {
    outPcm.clear();
    for (;;) {
        if (g_stopFlag.load(std::memory_order_relaxed))
            return false;
        DWORD streamIndex = 0, flags = 0;
        LONGLONG ts = 0;
        ComPtr<IMFSample> sample;
        HRESULT hr = reader->ReadSample((DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM,
                                        0, &streamIndex, &flags, &ts, &sample);
        if (FAILED(hr))
            return false;
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM)
            return false;
        if (!sample)
            continue; // 无数据标志位组合, 继续读
        ComPtr<IMFMediaBuffer> buffer;
        if (FAILED(sample->ConvertToContiguousBuffer(&buffer)) || !buffer)
            continue;
        BYTE *ptr = nullptr;
        DWORD maxLen = 0, curLen = 0;
        if (FAILED(buffer->Lock(&ptr, &maxLen, &curLen)) || !ptr || curLen == 0) {
            if (ptr)
                buffer->Unlock();
            continue;
        }
        outPcm.assign(ptr, ptr + curLen);
        buffer->Unlock();
        return true;
    }
}

// ---- 播放工作线程主体 ----
void workerMain(std::string path, float startVol) {
    HRESULT hrCo = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(MFStartup(MF_VERSION))) {
        dbgPrint("[image_bgm] MFStartup FAILED\n");
        if (SUCCEEDED(hrCo))
            CoUninitialize();
        std::lock_guard<std::mutex> lk(g_mu);
        g_curPath.clear();
        return;
    }

    IXAudio2 *xa = nullptr;
    IXAudio2MasteringVoice *master = nullptr;
    IXAudio2SourceVoice *voice = nullptr;
    std::deque<std::shared_ptr<PcmChunk>> liveChunks;
    ComPtr<IMFSourceReader> reader;
    WAVEFORMATEX fmt{};

    std::wstring wpath = fcc::utf8ToWide(path);
    bool ok = false;
    if (SUCCEEDED(XAudio2Create(&xa, 0, XAUDIO2_DEFAULT_PROCESSOR)) &&
        SUCCEEDED(xa->CreateMasteringVoice(&master)) &&
        openReader(wpath, reader, fmt) &&
        SUCCEEDED(xa->CreateSourceVoice(&voice, &fmt))) {
        voice->SetVolume(startVol);
        ok = true;
    }
    if (!ok) {
        dbgPrint("[image_bgm] init FAILED: %s\n", path.c_str());
        if (voice) voice->DestroyVoice();
        if (master) master->DestroyVoice();
        if (xa) xa->Release();
        MFShutdown();
        if (SUCCEEDED(hrCo))
            CoUninitialize();
        std::lock_guard<std::mutex> lk(g_mu);
        g_curPath.clear();
        return;
    }
    dbgPrint("[image_bgm] playing(loop): %s vol=%.2f fmt=%uch/%uHz\n",
             path.c_str(), startVol, (unsigned)fmt.nChannels,
             (unsigned)fmt.nSamplesPerSec);

    // 关键: 启动发声语音(提交的缓冲只有Start后才会播放; #8527 曾遗漏致无声)
    if (FAILED(voice->Start(0))) {
        dbgPrint("[image_bgm] voice->Start FAILED\n");
        voice->DestroyVoice();
        master->DestroyVoice();
        xa->Release();
        MFShutdown();
        if (SUCCEEDED(hrCo))
            CoUninitialize();
        std::lock_guard<std::mutex> lk(g_mu);
        g_curPath.clear();
        return;
    }

    // 流式循环: 队列<4块时持续解码提交; EOF → 重建reader从头继续(循环)。
    // 队列跑道>1s, 重建期间音频不间断。stopFlag置位 → 立即退出。
    while (!g_stopFlag.load(std::memory_order_relaxed)) {
        voice->SetVolume(g_volume.load(std::memory_order_relaxed));

        XAUDIO2_VOICE_STATE st{};
        voice->GetState(&st);
        if (st.BuffersQueued < 4) {
            auto chunk = std::make_shared<PcmChunk>();
            if (readChunk(reader.Get(), chunk->pcm)) {
                XAUDIO2_BUFFER buf{};
                buf.AudioBytes = (UINT32)chunk->pcm.size();
                buf.pAudioData = chunk->pcm.data();
                buf.Flags = 0;
                if (SUCCEEDED(voice->SubmitSourceBuffer(&buf))) {
                    liveChunks.push_back(std::move(chunk));
                    if (liveChunks.size() > kMaxChunks)
                        liveChunks.pop_front(); // 早已播完的旧块
                }
            } else {
                // EOF/读取失败 → 循环: 重建reader回到文件头
                reader.Reset();
                if (!openReader(wpath, reader, fmt)) {
                    dbgPrint("[image_bgm] loop reopen FAILED: %s\n",
                             path.c_str());
                    break;
                }
            }
            continue;
        }
        Sleep(25); // 队列满, 等待消费
    }

    voice->Stop(0);
    voice->DestroyVoice();
    master->DestroyVoice();
    xa->Release();
    reader.Reset();
    liveChunks.clear();
    MFShutdown();
    if (SUCCEEDED(hrCo))
        CoUninitialize();

    std::lock_guard<std::mutex> lk(g_mu);
    g_curPath.clear();
    dbgPrint("[image_bgm] stopped: %s\n", path.c_str());
}

} // namespace

void play(const std::string &utf8Path, float volume01) {
    if (volume01 < 0.f) volume01 = 0.f;
    if (volume01 > 1.f) volume01 = 1.f;
    g_volume.store(volume01, std::memory_order_relaxed);

    std::unique_lock<std::mutex> lk(g_mu);
    if (!g_curPath.empty() && g_curPath == utf8Path &&
        g_worker.joinable()) {
        return; // 已在播同一路径, 仅音量已实时更新
    }
    // 停掉旧会话
    if (g_worker.joinable()) {
        g_stopFlag.store(true, std::memory_order_relaxed);
        lk.unlock();
        g_worker.join();
        lk.lock();
        g_stopFlag.store(false, std::memory_order_relaxed);
    }
    if (utf8Path.empty()) {
        g_curPath.clear();
        return;
    }
    g_curPath = utf8Path;
    float v = g_volume.load(std::memory_order_relaxed);
    std::string p = utf8Path;
    lk.unlock();
    g_worker = std::thread(workerMain, std::move(p), v);
    lk.lock();
}

void stop() {
    std::unique_lock<std::mutex> lk(g_mu);
    if (g_worker.joinable()) {
        g_stopFlag.store(true, std::memory_order_relaxed);
        lk.unlock();
        g_worker.join();
        lk.lock();
        g_stopFlag.store(false, std::memory_order_relaxed);
    }
    g_curPath.clear();
}

void setVolume(float volume01) {
    if (volume01 < 0.f) volume01 = 0.f;
    if (volume01 > 1.f) volume01 = 1.f;
    g_volume.store(volume01, std::memory_order_relaxed); // 工作线程每轮应用
}

std::string currentPath() {
    std::lock_guard<std::mutex> lk(g_mu);
    return g_curPath;
}

} // namespace bgm
