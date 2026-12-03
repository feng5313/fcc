// ============================================================================
// audio_codec.cpp — 音频解码/编码实现
//
// decodeAudioToStereo48k: Media Foundation SourceReader (内存 ByteStream →
//   48kHz 立体声 16bit PCM); 与 firework_sfx.cpp 同模式但零临时文件
// encodePcmToOpus: libopus_encoder (FCC_HAS_OPUS 时可用)
// ============================================================================
#include "audio_codec.h"

#include <algorithm>
#include <cstring>

#include "log.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <wrl/client.h>
#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfreadwrite.lib")
#pragma comment(lib, "mfuuid.lib")
#endif

#ifdef FCC_HAS_OPUS
#include "opus.h"
#endif

namespace audioc {

#ifdef _WIN32
// ============================================================================
// MF 内存流: 把音频字节暴露为 IMFByteStream (零临时文件)
// ============================================================================
class MemByteStream : public IMFByteStream {
public:
    MemByteStream(const uint8_t* data, size_t size) : m_data(data), m_size(size) {}
    virtual ~MemByteStream() = default;

    // IUnknown
    ULONG STDMETHODCALLTYPE AddRef() override { return ++m_refs; }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG r = --m_refs;
        if (r == 0) delete this;
        return r;
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IMFByteStream) {
            *ppv = static_cast<IMFByteStream*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    // IMFByteStream
    HRESULT STDMETHODCALLTYPE GetCapabilities(DWORD* pdwCapabilities) override {
        if (!pdwCapabilities) return E_POINTER;
        *pdwCapabilities = MFBYTESTREAM_IS_READABLE | MFBYTESTREAM_IS_SEEKABLE;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetLength(QWORD* pqLength) override {
        if (!pqLength) return E_POINTER;
        *pqLength = m_size;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetLength(QWORD) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetCurrentPosition(QWORD* pqPosition) override {
        if (!pqPosition) return E_POINTER;
        *pqPosition = m_pos;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetCurrentPosition(QWORD qwPosition) override {
        m_pos = qwPosition > m_size ? m_size : qwPosition;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE IsEndOfStream(BOOL* pfEndOfStream) override {
        if (!pfEndOfStream) return E_POINTER;
        *pfEndOfStream = (m_pos >= m_size) ? TRUE : FALSE;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Read(BYTE* pb, ULONG cb, ULONG* pcbRead) override {
        if (!pb || !pcbRead) return E_POINTER;
        QWORD avail = m_pos < m_size ? m_size - m_pos : 0;
        ULONG n = (ULONG)(avail < cb ? avail : cb);
        if (n) memcpy(pb, m_data + m_pos, n);
        m_pos += n;
        *pcbRead = n;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE BeginRead(BYTE*, ULONG, IMFAsyncCallback*, IUnknown*) override {
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE EndRead(IMFAsyncResult*, ULONG*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE Write(const BYTE*, ULONG, ULONG*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE BeginWrite(const BYTE*, ULONG, IMFAsyncCallback*, IUnknown*) override {
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE EndWrite(IMFAsyncResult*, ULONG*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE Seek(MFBYTESTREAM_SEEK_ORIGIN SeekOrigin, LONGLONG llSeekOffset,
                                   DWORD, QWORD* pqCurrentPosition) override {
        if (!pqCurrentPosition) return E_POINTER;
        QWORD base = (SeekOrigin == msoBegin) ? 0 : m_pos;
        if (llSeekOffset < 0 && (QWORD)(-llSeekOffset) > base) {
            m_pos = 0;
        } else {
            QWORD np = base + (QWORD)llSeekOffset;
            m_pos = np > m_size ? m_size : np;
        }
        *pqCurrentPosition = m_pos;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Flush() override { return S_OK; }
    HRESULT STDMETHODCALLTYPE Close() override { return S_OK; }

private:
    const uint8_t* m_data = nullptr;
    size_t m_size = 0;
    QWORD m_pos = 0;
    ULONG m_refs = 1;
};

// MF 单次初始化(懒加载, 进程级一次)
// 注: MFSTARTUP_LITE 不启动 MF 工作队列, SourceReader 内部依赖之会失败
// (firework_sfx 同用 NORMAL 模式, 已验证) — 必须 MFStartup(MF_VERSION)=NORMAL
static bool ensureMfStarted(std::string& err) {
    static LONG s_mfState = 0; // 0=未启动 2=OK 3=失败
    static std::string s_mfErr;
    if (s_mfState == 2) return true;
    if (s_mfState == 3) {
        err = s_mfErr;
        return false;
    }
    HRESULT hr = MFStartup(MF_VERSION); // MFSTARTUP_NORMAL: 含工作队列
    if (FAILED(hr)) {
        char buf[64];
        snprintf(buf, sizeof(buf), "MFStartup 失败 hr=0x%08lX", (unsigned long)hr);
        s_mfState = 3;
        s_mfErr = buf;
        err = s_mfErr;
        return false;
    }
    s_mfState = 2;
    return true;
}

bool decodeAudioToStereo48k(const uint8_t* data, size_t size,
                            std::vector<int16_t>& outPcm, std::string* err,
                            const char* nameHint) {
    outPcm.clear();
    auto setError = [&](const std::string& msg) {
        if (err) *err = msg;
        return false;
    };
    auto hresultStr = [](HRESULT hr) {
        char buf[32];
        snprintf(buf, sizeof(buf), "hr=0x%08lX", (unsigned long)hr);
        return std::string(buf);
    };
    if (!data || size < 64) return setError("音频数据无效");

    {
        std::string mfErr;
        if (!ensureMfStarted(mfErr)) return setError(mfErr);
    }

    using Microsoft::WRL::ComPtr;
    // COM: SourceReader 需要初始化过 COM 的线程; 已初始化(任意模式)则复用
    // (firework_sfx 用 MULTITHREADED, 已验证)
    HRESULT hrCo = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool needCoUninit = SUCCEEDED(hrCo);

    auto readAllPcm = [&](IMFSourceReader* reader, std::string& rerr) {
        for (;;) {
            DWORD streamIdx = 0, flags = 0;
            LONGLONG ts = 0;
            ComPtr<IMFSample> sample;
            HRESULT hr = reader->ReadSample((DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, 0,
                                            &streamIdx, &flags, &ts, &sample);
            if (FAILED(hr)) {
                rerr = "ReadSample 失败 " + hresultStr(hr);
                return false;
            }
            if (flags & MF_SOURCE_READERF_ENDOFSTREAM) return true;
            if (!sample) continue;
            ComPtr<IMFMediaBuffer> buffer;
            if (FAILED(sample->ConvertToContiguousBuffer(&buffer)) || !buffer)
                continue;
            BYTE* ptr = nullptr;
            DWORD maxLen = 0, curLen = 0;
            if (FAILED(buffer->Lock(&ptr, &maxLen, &curLen)) || !ptr || curLen == 0) {
                if (ptr) buffer->Unlock();
                continue;
            }
            size_t old = outPcm.size();
            outPcm.resize(old + curLen / 2);
            memcpy(outPcm.data() + old, ptr, curLen);
            buffer->Unlock();
        }
    };

    auto decodeViaReader = [&](IMFSourceReader* reader, std::string& rerr) {
        // 目标格式: PCM 16bit / 48kHz / 立体声
        ComPtr<IMFMediaType> outType;
        HRESULT hr = MFCreateMediaType(&outType);
        if (FAILED(hr)) {
            rerr = "MFCreateMediaType 失败 " + hresultStr(hr);
            return false;
        }
        outType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        outType->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
        outType->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
        outType->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, 48000);
        outType->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2);
        hr = reader->SetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM,
                                         nullptr, outType.Get());
        if (FAILED(hr)) {
            rerr = "音频流转码为 48k/2ch/16bit 失败 " + hresultStr(hr);
            return false;
        }
        // 校验实际格式(通道/采样率按需回退处理)
        ComPtr<IMFMediaType> actual;
        if (SUCCEEDED(reader->GetCurrentMediaType(
                (DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, &actual)) && actual) {
            UINT32 ch = 0, sr = 0;
            actual->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &ch);
            actual->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &sr);
            if (ch != 2 || sr != 48000) {
                rerr = "SourceReader 未提供 48k/2ch 输出 (实际 " +
                       std::to_string(sr) + "Hz/" + std::to_string(ch) + "ch)";
                return false;
            }
        }
        return readAllPcm(reader, rerr);
    };

    // ---- 路径1: 内存 ByteStream (零临时文件) ----
    bool ok = false;
    std::string lastErr;
    {
        ComPtr<IMFByteStream> stream(new MemByteStream(data, size));
        ComPtr<IMFSourceReader> reader;
        HRESULT hr = MFCreateSourceReaderFromByteStream(stream.Get(), nullptr, &reader);
        if (SUCCEEDED(hr) && reader) {
            ok = decodeViaReader(reader.Get(), lastErr);
            if (ok && outPcm.empty()) {
                ok = false;
                lastErr = "解码结果为空";
            }
        } else {
            lastErr = "MFCreateSourceReaderFromByteStream 失败 " + hresultStr(hr);
        }
    }

    // ---- 路径2(回退): 临时文件 + 扩展名探测 (firework_sfx 已验证模式) ----
    // SourceReader 按扩展名/content-type 选 byte-stream handler; 内存流无文件名,
    // 某些 handler(WAV/mp3 部分 SKU)注册为仅 URL 源 — 回退保证兼容
    if (!ok) {
        char tempDir[MAX_PATH + 1] = {};
        char tempPath[MAX_PATH + 1] = {};
        if (GetTempPathA(MAX_PATH, tempDir) != 0 &&
            GetTempFileNameA(tempDir, "fca", 0, tempPath) != 0) {
            // 扩展名: 优先 nameHint(元数据原名), 无提示时魔数嗅探, 默认 .wav
            // (MF 按扩展名选 byte-stream handler; 错误扩展名直接解析失败)
            const char* ext = ".wav";
            {
                const char* hintExt = nullptr;
                if (nameHint && *nameHint) {
                    const char* dot = strrchr(nameHint, '.');
                    if (dot && dot[1]) hintExt = dot + 1;
                }
                auto hasExt = [&](const char* want) {
                    return hintExt && _stricmp(hintExt, want) == 0;
                };
                if (hasExt("mp3") || (size > 3 && data[0] == 'I' && data[1] == 'D' &&
                                      data[2] == '3')) {
                    ext = ".mp3";
                } else if (hasExt("m4a") || hasExt("mp4") || hasExt("aac") ||
                           (size > 11 && data[4] == 'f' && data[5] == 't' &&
                            data[6] == 'y' && data[7] == 'p')) {
                    ext = ".m4a";
                } else if (hasExt("flac") || (size > 4 && data[0] == 'f' &&
                                              data[1] == 'L' && data[2] == 'a' &&
                                              data[3] == 'C')) {
                    ext = ".flac";
                } else if (hasExt("ogg") || hasExt("oga") || hasExt("opus") ||
                           (size > 4 && data[0] == 'O' && data[1] == 'g' &&
                            data[2] == 'g' && data[3] == 'S')) {
                    ext = ".ogg";
                } else if (hintExt) {
                    ext = ""; // 未知类型: 无扩展名(MF 全 handler 探测)
                }
            }
            std::string auPath = std::string(tempPath) + ext;
            DeleteFileA(tempPath);
            HANDLE h = CreateFileA(auPath.c_str(), GENERIC_WRITE, 0, nullptr,
                                   CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY, nullptr);
            if (h != INVALID_HANDLE_VALUE) {
                DWORD wr = 0;
                BOOL wok = WriteFile(h, data, (DWORD)size, &wr, nullptr);
                CloseHandle(h);
                if (wok && wr == size) {
                    wchar_t wpath[MAX_PATH + 8] = {};
                    MultiByteToWideChar(CP_ACP, 0, auPath.c_str(), -1, wpath, MAX_PATH + 7);
                    ComPtr<IMFSourceReader> reader;
                    HRESULT hr = MFCreateSourceReaderFromURL(wpath, nullptr, &reader);
                    if (SUCCEEDED(hr) && reader) {
                        std::string ferr;
                        ok = decodeViaReader(reader.Get(), ferr);
                        if (ok && outPcm.empty()) {
                            ok = false;
                            ferr = "解码结果为空";
                        }
                        if (!ok) lastErr = ferr; // 临时文件路径也失败→保留其诊断
                    } else {
                        lastErr = "MFCreateSourceReaderFromURL 失败 " + hresultStr(hr);
                    }
                } else {
                    lastErr = "临时文件写入失败";
                }
                DeleteFileA(auPath.c_str());
            }
        }
        if (ok) dbgPrint("[audio_codec] 内存流失败, 临时文件路径成功\n");
    }

    if (!ok) return setError(lastErr);
    return true;
}
#else // !_WIN32
bool decodeAudioToStereo48k(const uint8_t*, size_t,
                            std::vector<int16_t>&, std::string* err,
                            const char*) {
    if (err) *err = "仅 Windows(Media Foundation) 支持音频解码";
    return false;
}
#endif

// ============================================================================
// Opus 编码
// ============================================================================
#ifdef FCC_HAS_OPUS
bool encodePcmToOpus(const int16_t* pcm, size_t frameCount, int bitrateBps,
                     std::vector<std::vector<uint8_t>>& packets,
                     uint16_t* preSkipSamples, std::string* err) {
    packets.clear();
    if (preSkipSamples) *preSkipSamples = 0;
    auto setError = [&](const char* msg) {
        if (err) *err = msg;
        return false;
    };
    if (!pcm || frameCount == 0) return setError("PCM数据无效");

    int errCode = OPUS_OK;
    OpusEncoder* enc = opus_encoder_create(48000, 2,
                                           OPUS_APPLICATION_AUDIO, &errCode);
    if (errCode != OPUS_OK || !enc) return setError("opus_encoder_create 失败");

    if (bitrateBps > 0)
        opus_encoder_ctl(enc, OPUS_SET_BITRATE(bitrateBps));
    opus_encoder_ctl(enc, OPUS_SET_COMPLEXITY(10));          // 音质优先
    opus_encoder_ctl(enc, OPUS_SET_SIGNAL(OPUS_SIGNAL_MUSIC));
    opus_encoder_ctl(enc, OPUS_SET_VBR(1));                  // VBR

    opus_int32 skip = 0;
    opus_encoder_ctl(enc, OPUS_GET_LOOKAHEAD(&skip));
    if (preSkipSamples) *preSkipSamples = (uint16_t)skip;

    constexpr int kFrameSize = 960; // 20ms @ 48k
    std::vector<uint8_t> buf(4000);
    for (size_t off = 0; off < frameCount; off += kFrameSize) {
        size_t n = frameCount - off;
        if (n > (size_t)kFrameSize) n = kFrameSize;
        // 末尾零填充到整 20ms 包 (Opus 包长固定 20ms; 尾部静音被编码为极小包)
        int16_t tmp[2 * kFrameSize];
        if (n == (size_t)kFrameSize) {
            memcpy(tmp, pcm + off * 2, sizeof(tmp));
        } else {
            memset(tmp, 0, sizeof(tmp));
            memcpy(tmp, pcm + off * 2, n * 2 * sizeof(int16_t));
        }
        opus_int32 len = opus_encode(enc, tmp, kFrameSize, buf.data(),
                                     (opus_int32)buf.size());
        if (len < 0) {
            opus_encoder_destroy(enc);
            packets.clear();
            return setError("opus_encode 失败");
        }
        packets.emplace_back(buf.begin(), buf.begin() + len);
    }
    opus_encoder_destroy(enc);
    return true;
}
#else
bool encodePcmToOpus(const int16_t*, size_t, int,
                     std::vector<std::vector<uint8_t>>& packets,
                     uint16_t*, std::string* err) {
    packets.clear();
    if (err) *err = "libopus 未编译 (运行 build.bat 克隆 3rd/opus)";
    return false;
}
#endif

std::vector<uint8_t> buildOpusHead(uint16_t preSkip) {
    // RFC 7845 OpusHead: magic(8) + version(1)=1 + channels(1) + preSkip(2LE)
    // + inputSampleRate(4LE) + outputGain(2LE) + mappingFamily(1)=0
    std::vector<uint8_t> head(19, 0);
    memcpy(head.data(), "OpusHead", 8);
    head[8] = 1;                          // Version
    head[9] = 2;                          // Channels (stereo)
    head[10] = (uint8_t)(preSkip & 0xFF); // PreSkip LSB
    head[11] = (uint8_t)(preSkip >> 8);   // PreSkip MSB
    uint32_t rate = 48000;
    head[12] = (uint8_t)(rate & 0xFF);
    head[13] = (uint8_t)((rate >> 8) & 0xFF);
    head[14] = (uint8_t)((rate >> 16) & 0xFF);
    head[15] = (uint8_t)((rate >> 24) & 0xFF);
    head[16] = 0; head[17] = 0;           // OutputGain = 0
    head[18] = 0;                         // MappingFamily = 0 (stereo)
    return head;
}

// ============================================================================
// 音轨时间轴混音器 — 循环动画('*'文件级音频) / 截断音轨(默认)
// 输出 48kHz/2ch/16bit 交织 PCM; WebM(Opus)与 MP4(AAC)导出共用同一时长语义
// ============================================================================
static bool mixTrigsToPcm16(std::vector<AudioTrig>& trigs, double animEndSec,
                            std::vector<int16_t>& outPcm, double& outTotalSec,
                            std::string* err) {
    outPcm.clear();
    outTotalSec = 0.0;
    auto setError = [&](const std::string& msg) {
        if (err) *err = msg;
        return false;
    };

    // 有效条目过滤(空数据剔除)
    std::vector<AudioTrig*> live;
    for (auto& t : trigs)
        if (!t.data.empty() && t.startSec >= 0.0) live.push_back(&t);
    if (live.empty() || animEndSec <= 0.0) {
        outTotalSec = 0.0;
        return true; // 无有效音频 → 无音轨(调用方降级纯视频)
    }

    constexpr int kSR = 48000, kCh = 2;

    // 解码全部条目 → 48k stereo PCM (解码结果就地缓存回 trig, 同条目只解一次)
    struct Clip {
        std::vector<int16_t>* pcm = nullptr;
        double startSec = 0.0;
        AudioTrig* trig = nullptr;
    };
    std::vector<Clip> clips;
    clips.reserve(live.size());
    for (auto* t : live) {
        if (t->pcm48k.empty()) {
            std::string derr;
            if (!decodeAudioToStereo48k(t->data.data(), t->data.size(), t->pcm48k,
                                        &derr, t->name.c_str())) {
                return setError("音频元数据解码失败[" + t->name + "]: " + derr);
            }
            if (t->pcm48k.empty()) {
                return setError("音频元数据解码为空[" + t->name + "]");
            }
        }
        Clip c;
        c.pcm = &t->pcm48k;
        c.startSec = t->startSec;
        c.trig = t;
        clips.push_back(c);
    }
    auto clipDurSec = [&](const Clip& c) {
        return (double)(c.pcm->size() / kCh) / kSR;
    };

    // ---- 时长规则 ----
    bool anyLoop = false;
    for (auto* t : live)
        if (t->loopDefining) { anyLoop = true; break; }

    double totalSec;
    if (anyLoop) {
        // 循环模式: 以音轨时长为准('*'条目结束时刻), 动画按周期循环
        totalSec = animEndSec;
        for (auto& c : clips) {
            if (!c.trig->loopDefining) continue;
            double e = c.startSec + clipDurSec(c);
            if (e > totalSec) totalSec = e;
        }
    } else {
        // 截断模式: 以动画时长为准
        totalSec = animEndSec;
    }
    if (totalSec <= 0.0) {
        outTotalSec = 0.0;
        return true;
    }

    size_t totalFrames = (size_t)(totalSec * kSR + 0.5);
    if (totalFrames == 0) {
        outTotalSec = 0.0;
        return true;
    }

    // ---- 混音 ----
    // 截断模式: 每条clip只触发一次, 溢出部分丢弃(截断)
    // 循环模式: 帧级条目每周期重触发(startSec+K*animEnd); 文件级条目仅首周期
    std::vector<int32_t> mix(totalFrames * kCh, 0);
    auto addClip = [&](const std::vector<int16_t>& pcm, double startSec) {
        size_t sf = (size_t)(startSec * kSR + 0.5);
        if (sf >= totalFrames) return;
        size_t n = std::min(pcm.size() / kCh, totalFrames - sf);
        for (size_t i = 0; i < n * kCh; i++)
            mix[sf * kCh + i] += pcm[i];
    };
    for (auto& c : clips) {
        addClip(*c.pcm, c.startSec);
        if (anyLoop && c.trig->frameLevel) {
            // 帧级条目周期重触发, 直到总长末尾
            for (double s = c.startSec + animEndSec; s < totalSec; s += animEndSec)
                addClip(*c.pcm, s);
        }
    }
    // clamp → int16
    std::vector<int16_t> pcm16(totalFrames * kCh);
    for (size_t i = 0; i < pcm16.size(); i++) {
        int32_t v = mix[i];
        pcm16[i] = (int16_t)std::clamp(v, -32768, 32767);
    }

    outPcm = std::move(pcm16);
    outTotalSec = totalSec;
    return true;
}

bool mixAudioToOpusTrack(std::vector<AudioTrig>& trigs, double animEndSec,
                         std::vector<std::vector<uint8_t>>& outPackets,
                         std::vector<uint8_t>& outOpusHead,
                         double& outTotalSec, std::string* err) {
    outPackets.clear();
    outOpusHead.clear();
    outTotalSec = 0.0;
    constexpr int kCh = 2;
    std::vector<int16_t> pcm16;
    if (!mixTrigsToPcm16(trigs, animEndSec, pcm16, outTotalSec, err)) return false;
    if (pcm16.empty()) return true;  // 无有效音频 → 无音轨(调用方降级纯视频)
    // Opus 编码 (96kbps stereo; Opus有损但透明级)
    uint16_t preSkip = 0;
    std::string eerr;
    if (!encodePcmToOpus(pcm16.data(), pcm16.size() / kCh, 96000, outPackets,
                         &preSkip, &eerr)) {
        if (err) *err = "Opus编码失败: " + eerr;
        return false;
    }
    outOpusHead = buildOpusHead(preSkip);
    return true;
}

bool mixAudioToPcmTrack(std::vector<AudioTrig>& trigs, double animEndSec,
                        std::vector<int16_t>& outPcm48k, double& outTotalSec,
                        std::string* err) {
    return mixTrigsToPcm16(trigs, animEndSec, outPcm48k, outTotalSec, err);
}

} // namespace audioc
