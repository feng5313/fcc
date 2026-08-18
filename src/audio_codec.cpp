// ============================================================================
// audio_codec.cpp — 音频解码/编码实现 (#1567)
//
// decodeAudioToStereo48k: Media Foundation SourceReader (内存 ByteStream →
//   48kHz 立体声 16bit PCM); 与 firework_sfx.cpp 同模式但零临时文件
// encodePcmToOpus: libopus_encoder (FCC_HAS_OPUS 时可用)
// ============================================================================
#include "audio_codec.h"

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
static bool ensureMfStarted(std::string& err) {
    static LONG s_mfState = 0; // 0=未启动 2=OK 3=失败
    static std::string s_mfErr;
    if (s_mfState == 2) return true;
    if (s_mfState == 3) {
        err = s_mfErr;
        return false;
    }
    HRESULT hr = MFStartup(MF_VERSION, MFSTARTUP_LITE);
    if (FAILED(hr)) {
        s_mfState = 3;
        s_mfErr = "MFStartup 失败";
        err = s_mfErr;
        return false;
    }
    s_mfState = 2;
    return true;
}

bool decodeAudioToStereo48k(const uint8_t* data, size_t size,
                            std::vector<int16_t>& outPcm, std::string* err) {
    outPcm.clear();
    auto setError = [&](const char* msg) {
        if (err) *err = msg;
        return false;
    };
    if (!data || size < 64) return setError("音频数据无效");

    {
        std::string mfErr;
        if (!ensureMfStarted(mfErr)) return setError(mfErr.c_str());
    }

    using Microsoft::WRL::ComPtr;
    // COM: SourceReader 需要初始化过 COM 的线程; 已初始化(任意模式)则复用
    HRESULT hrCo = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    bool needCoUninit = SUCCEEDED(hrCo);

    ComPtr<IMFByteStream> stream(new MemByteStream(data, size));
    ComPtr<IMFSourceReader> reader;
    HRESULT hr = MFCreateSourceReaderFromByteStream(stream.Get(), nullptr, &reader);
    bool ok = false;
    if (FAILED(hr) || !reader) {
        setError("无法创建 SourceReader (格式不支持?)");
    } else {
        // 目标格式: PCM 16bit / 48kHz / 立体声
        ComPtr<IMFMediaType> outType;
        hr = MFCreateMediaType(&outType);
        if (FAILED(hr)) {
            setError("MFCreateMediaType 失败");
        } else {
            outType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
            outType->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
            outType->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
            outType->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, 48000);
            outType->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2);
            hr = reader->SetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM,
                                             nullptr, outType.Get());
            if (FAILED(hr)) {
                setError("音频流转码为 48k/2ch/16bit 失败");
            } else {
                for (;;) {
                    DWORD streamIdx = 0, flags = 0;
                    LONGLONG ts = 0;
                    ComPtr<IMFSample> sample;
                    hr = reader->ReadSample((DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, 0,
                                            &streamIdx, &flags, &ts, &sample);
                    if (FAILED(hr)) break;
                    if (flags & MF_SOURCE_READERF_ENDOFSTREAM) break;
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
                ok = !outPcm.empty();
                if (!ok) setError("解码结果为空");
            }
        }
    }
    reader.Reset();
    stream.Reset();
    if (needCoUninit) CoUninitialize();
    return ok;
}
#else // !_WIN32
bool decodeAudioToStereo48k(const uint8_t*, size_t,
                            std::vector<int16_t>&, std::string* err) {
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

} // namespace audioc
