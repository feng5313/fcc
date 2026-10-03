// sfx_file.cpp — 通用文件音频播放实现 (audio域)
// WAV: RIFF PCM16直解析(含WAVE_FORMAT_EXTENSIBLE还原);
// OGG: stb_vorbis worker异步解码(单TU实现, /GS-, 参照image_decoder先例);
// XAudio2设备懒创建(独立于firework_sfx, 多实例官方支持)。
#include "sfx_file.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <xaudio2.h>

#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <thread>

#include "log.h"

// stb_vorbis 单TU实现(仅本文件包含; C++编译可用, /GS-见CMakeLists)
#include "stb_vorbis.c"

#pragma comment(lib, "xaudio2.lib")
#pragma comment(lib, "ole32.lib")

namespace fccaudio {
namespace {

struct Clip {
    WAVEFORMATEX fmt{};
    std::vector<int16_t> pcm;
};

struct Channel {
    int id = 0;
    std::string path;
    float volume = 1.0f;
    bool loop = false;
    bool alive = true;          // stop后false, 等回收
    IXAudio2SourceVoice* voice = nullptr;   // null=解码中
    std::shared_ptr<Clip> clip;             // 持有PCM生命周期(同path重复入队
                                            // 解码完成cache替换后旧Clip释放,
                                            // voice的pAudioData悬空→SRC越界崩,
                                            // #2077触发器B)
    // 空间化(spatial=true时volume=baseVol*衰减, 声像经output matrix)
    bool spatial = false;
    float x = 0, y = 0;
    float baseVol = 1.0f;
    int srcCh = 0;              // 源通道数(matrix形状)
};

std::mutex g_mu;                       // 保护以下全部状态
IXAudio2* g_xa = nullptr;
IXAudio2MasteringVoice* g_master = nullptr;
float g_masterVol = 0.0f;   // audio域总音量默认0(静音, 风主#2077:
                             // 测试声打扰; 用户经audio.master调高)
bool g_xaTried = false;
SpatialListener g_listener;             // 空间化听者(默认原点/100/1/400)
std::map<std::string, std::shared_ptr<Clip>> g_cache;   // 解码缓存(path→PCM)
std::map<std::string, bool> g_failed;                   // 解码失败记录(不重试)
std::vector<std::unique_ptr<Channel>> g_chs;
std::atomic<int> g_nextId{1};

// ---- worker解码队列 ----
std::deque<std::string> g_jobs;
std::condition_variable g_cv;
bool g_quit = false;
std::thread g_worker;

std::string exeDir() {
    static std::string s_dir = [] {
        char buf[MAX_PATH] = {};
        GetModuleFileNameA(nullptr, buf, MAX_PATH);
        std::string p = buf;
        size_t k = p.find_last_of("\\/");
        return (k == std::string::npos) ? std::string(".") : p.substr(0, k);
    }();
    return s_dir;
}

std::string resolvePath(const std::string& in) {
    if (in.empty()) return in;
    if (in.size() > 2 && ((in[1] == ':' && (in[2] == '\\' || in[2] == '/')) ||
                          (in[0] == '\\' && in[1] == '\\')))
        return in;                       // 绝对路径
    std::string rel = in;
    for (auto& c : rel)
        if (c == '/') c = '\\';
    return exeDir() + "\\" + rel;        // 相对路径基于exe目录(扩展资产布局)
}

bool readFile(const std::string& path, std::vector<uint8_t>& out) {
    HANDLE h = CreateFileA(path.c_str(), GENERIC_READ, FILE_SHARE_READ,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL,
                           nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz{};
    GetFileSizeEx(h, &sz);
    if (sz.QuadPart <= 0 || sz.QuadPart > 256 * 1024 * 1024) {
        CloseHandle(h);
        return false;
    }
    out.resize((size_t)sz.QuadPart);
    DWORD rd = 0;
    BOOL ok = ReadFile(h, out.data(), (DWORD)out.size(), &rd, nullptr);
    CloseHandle(h);
    if (!ok || rd != out.size()) { out.clear(); return false; }
    return true;
}

uint32_t rdU32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
uint16_t rdU16(const uint8_t* p) { return (uint16_t)(p[0] | (p[1] << 8)); }

bool parseWav(const uint8_t* p, size_t n, Clip& c) {
    if (n < 44 || memcmp(p, "RIFF", 4) || memcmp(p + 8, "WAVE", 4))
        return false;
    const uint8_t* fmt = nullptr;
    size_t fmtLen = 0;
    const uint8_t* data = nullptr;
    size_t dataLen = 0;
    size_t i = 12;
    while (i + 8 <= n) {
        uint32_t sz = rdU32(p + i + 4);
        size_t body = i + 8;
        size_t avail = (n - body < sz) ? (n - body) : sz;
        if (!memcmp(p + i, "fmt ", 4) && !fmt) { fmt = p + body; fmtLen = avail; }
        else if (!memcmp(p + i, "data", 4) && !data) { data = p + body; dataLen = avail; }
        i = body + sz + (sz & 1);
    }
    if (!fmt || fmtLen < 16 || !data || dataLen < 2) return false;
    uint16_t tag = rdU16(fmt);
    uint16_t ch = rdU16(fmt + 2);
    uint32_t rate = rdU32(fmt + 4);
    uint16_t bits = rdU16(fmt + 14);
    if (tag == 0xFFFE && fmtLen >= 40)      // EXTENSIBLE: SubFormat前2字节=真tag
        tag = rdU16(fmt + 24);
    if (tag != 1 || bits != 16 || ch < 1 || ch > 2 || rate < 4000 || rate > 192000)
        return false;
    memset(&c.fmt, 0, sizeof(c.fmt));
    c.fmt.wFormatTag = WAVE_FORMAT_PCM;
    c.fmt.nChannels = ch;
    c.fmt.nSamplesPerSec = rate;
    c.fmt.wBitsPerSample = 16;
    c.fmt.nBlockAlign = (WORD)(ch * 2);
    c.fmt.nAvgBytesPerSec = rate * c.fmt.nBlockAlign;
    dataLen &= ~(size_t)1;                  // 半样本截断
    c.pcm.resize(dataLen / 2);
    memcpy(c.pcm.data(), data, dataLen);
    return !c.pcm.empty();
}

bool decodeOgg(const uint8_t* p, size_t n, Clip& c) {
    int err = 0;
    stb_vorbis* v = stb_vorbis_open_memory(p, (int)n, &err, nullptr);
    if (!v) return false;
    stb_vorbis_info info = stb_vorbis_get_info(v);
    int nch = (int)info.channels;
    if (nch < 1 || nch > 2) { stb_vorbis_close(v); return false; }
    int rate = (int)info.sample_rate;
    int64_t total = stb_vorbis_stream_length_in_samples(v);
    if (total > 0 && total < 4000000000LL) {
        c.pcm.resize((size_t)total * nch);
        int64_t got = 0;
        while (got < total) {
            int64_t want = total - got;
            if (want > 4096) want = 4096;
            int n2 = stb_vorbis_get_samples_short_interleaved(
                v, nch, (short*)(c.pcm.data() + got * nch),
                (int)(want * nch));
            if (n2 <= 0) break;
            got += n2;
        }
        c.pcm.resize((size_t)got * nch);
    } else {
        c.pcm.clear();
        static const int kChunk = 4096;
        short buf[kChunk * 2];
        for (;;) {
            int n2 = stb_vorbis_get_samples_short_interleaved(
                v, nch, buf, kChunk * nch);
            if (n2 <= 0) break;
            size_t old = c.pcm.size();
            c.pcm.resize(old + (size_t)n2 * nch);
            memcpy(c.pcm.data() + old, buf, (size_t)n2 * nch * 2);
        }
    }
    stb_vorbis_close(v);
    if (c.pcm.empty()) return false;
    memset(&c.fmt, 0, sizeof(c.fmt));
    c.fmt.wFormatTag = WAVE_FORMAT_PCM;
    c.fmt.nChannels = (WORD)nch;
    c.fmt.nSamplesPerSec = rate;
    c.fmt.wBitsPerSample = 16;
    c.fmt.nBlockAlign = (WORD)(nch * 2);
    c.fmt.nAvgBytesPerSec = rate * c.fmt.nBlockAlign;
    return true;
}

// 空间化应用(定义于startVoice后; 调用方持g_mu)
void applySpatialLocked(Channel& ch);

// 非锁区辅助: 让通道开播(cache已就绪; 调用方持g_mu)
// 生命周期完全对齐firework_sfx(本机长年稳定实证): Create → SetVolume →
// Submit → Start; Start后不再调任何Set*(动态更新除外, 见下)。
bool startVoice(Channel& ch, const Clip& clip) {
    if (!g_xa) return false;
    IXAudio2SourceVoice* v = nullptr;
    if (FAILED(g_xa->CreateSourceVoice(&v, &clip.fmt))) return false;
    ch.srcCh = clip.fmt.nChannels;
    ch.voice = v;
    if (ch.spatial) applySpatialLocked(ch);   // Start前算好衰减并SetVolume
    else v->SetVolume(ch.volume);
    XAUDIO2_BUFFER buf{};
    buf.AudioBytes = (UINT32)(clip.pcm.size() * 2);
    buf.pAudioData = (const BYTE*)clip.pcm.data();
    if (ch.loop) {
        buf.LoopBegin = 0;
        buf.LoopLength = (UINT32)(clip.pcm.size() / clip.fmt.nChannels);
        buf.LoopCount = XAUDIO2_LOOP_INFINITE;
    } else {
        buf.Flags = XAUDIO2_END_OF_STREAM;
    }
    if (FAILED(v->SubmitSourceBuffer(&buf)) || FAILED(v->Start(0))) {
        v->DestroyVoice();
        ch.voice = nullptr;
        return false;
    }
    return true;
}

// 空间化应用(调用方持g_mu; ch.voice可能null=解码中, 值缓存开播时生效)
// ⚠仅用SetVoiceVolume: 实测本机XAudio2 2.9运行中voice的per-channel API
// (SetOutputMatrix/SetChannelVolumes)均触发内部线程崩溃(0xC0000005
// xaudio2_9.dll+158ef, MTA常驻/静态矩阵/显式master全试过仍崩; SetVolume
// 经矩阵A-G+pos×8实证稳定)。pan退化为能量近似(侧向整体弱化), 距离
// 衰减(3D音效主要感知)完整保留。
void applySpatialLocked(Channel& ch) {
    if (!ch.spatial) return;
    float dx = ch.x - g_listener.x;
    float dy = ch.y - g_listener.y;
    float dist = std::sqrt(dx * dx + dy * dy);
    float ref = std::max(g_listener.refDist, 1e-3f);
    float att = ref / (ref + std::max(0.0f, dist - ref) *
                                  std::max(g_listener.rolloff, 0.0f));
    att = std::min(att, 1.0f);
    float pan = std::max(-1.0f, std::min(1.0f,
        dx / std::max(g_listener.panRange, 1e-3f)));
    // 能量近似: 声像偏移→听者侧能量降低(等功率曲线均值), 正前方=满音量
    float a = (pan + 1.0f) * 0.7853981633974483f;
    float mono = (std::cos(a) + std::sin(a)) * 0.5f;
    ch.volume = ch.baseVol * att * (0.65f + 0.35f * mono);
    if (!ch.voice) return;   // 解码中: volume已缓存, 开播时应用
    ch.voice->SetVolume(ch.volume);
}

void destroyVoice(Channel& ch) {
    if (ch.voice) {
        ch.voice->Stop(0);
        ch.voice->FlushSourceBuffers();
        ch.voice->DestroyVoice();
        ch.voice = nullptr;
    }
}

void reapLocked() {   // 回收已播完的非循环通道
    for (size_t i = 0; i < g_chs.size();) {
        Channel& ch = *g_chs[i];
        bool done = !ch.alive ||
                    (ch.voice && !ch.loop && [&] {
                        XAUDIO2_VOICE_STATE st{};
                        ch.voice->GetState(&st);
                        return st.BuffersQueued == 0;
                    }());
        if (done) {
            destroyVoice(ch);
            g_chs.erase(g_chs.begin() + (long)i);
        } else {
            ++i;
        }
    }
}

void loadWorker() {
    std::string path;
    for (;;) {
        {
            std::unique_lock<std::mutex> lk(g_mu);
            g_cv.wait(lk, [] { return g_quit || !g_jobs.empty(); });
            if (g_quit) return;
            path = std::move(g_jobs.front());
            g_jobs.pop_front();
        }
        // 解码(锁外, 慢路径); 重复入队的job(首解码未完成时并发的play)直接
        // 复用cache结果, 避免二次解码+cache替换
        std::vector<uint8_t> raw;
        std::shared_ptr<Clip> clip = std::make_shared<Clip>();
        bool ok = false;
        {
            std::lock_guard<std::mutex> lk(g_mu);
            auto it = g_cache.find(path);
            if (it != g_cache.end()) { clip = it->second; ok = true; }
        }
        if (!ok)
            ok = readFile(path, raw) && !raw.empty() &&
                 (parseWav(raw.data(), raw.size(), *clip) ||
                  decodeOgg(raw.data(), raw.size(), *clip));
        std::lock_guard<std::mutex> lk(g_mu);
        if (!ok) {
            g_failed[path] = true;
            dbgPrint("[audio] decode FAIL %s\n", path.c_str());
            // 占位通道回收(标死由reap收)
            for (auto& ch : g_chs)
                if (ch->alive && ch->path == path && !ch->voice) ch->alive = false;
        } else {
            g_cache[path] = clip;
            dbgPrint("[audio] decoded %s (%d samples/ch=%d rate=%d)\n",
                     path.c_str(), (int)(clip->pcm.size()),
                     (int)clip->fmt.nChannels, (int)clip->fmt.nSamplesPerSec);
            for (auto& ch : g_chs)
                if (ch->alive && !ch->voice && ch->path == path) {
                    ch->clip = clip;   // 通道持有, cache被后到重复解码
                                        // 替换也不释放正在用的PCM
                    startVoice(*ch, *clip);
                }
        }
        reapLocked();
    }
}

// XAudio2 专用MTA常驻线程(#2077崩溃根治):
// XAudio2Create 所在/apartment 决定内部线程池生命周期 — 在临时线程
// (HTTP/解码worker)创建, 线程退出隐式 CoUninitialize 拆MTA → XAudio2
// 内部线程随扣崩(0xC0000005 xaudio2_9.dll+158ef, 实测play后2~4s必崩);
// 在主线程(STA, RPC_E_CHANGED_MODE被吞)创建同样崩。唯一稳态: 专用线程
// CoInitializeEx(MTA,S_OK) → 创建XAudio2 → 常驻至进程退出。
std::mutex g_initMu;
std::condition_variable g_initCv;
bool g_initQuit = false;

void xaudioInitThread(std::promise<bool> donePr) {
    // FCC_AUDIO_DEBUG=1 → XAUDIO2_DEBUG_ENGINE + DBWIN钩子(ODS诊断转dbgPrint)
    bool dbg = GetEnvironmentVariableA("FCC_AUDIO_DEBUG", nullptr, 0) > 0;
    HANDLE odsEvt = nullptr, odsMap = nullptr;
    std::thread odsTh;
    if (dbg) {
        odsEvt = CreateEventA(nullptr, FALSE, FALSE, "DBWIN_DATA_READY");
        odsMap = CreateFileMappingA(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
                                    0, 4096, "DBWIN_BUFFER");
        if (odsEvt && odsMap) {
            if (void* view = MapViewOfFile(odsMap, FILE_MAP_READ, 0, 0, 0)) {
                struct DBWinBuf { DWORD pid; char text[4092]; };
                auto* buf = (DBWinBuf*)view;
                DWORD myPid = GetCurrentProcessId();
                odsTh = std::thread([evt = odsEvt, buf, myPid] {
                    for (;;)
                        if (WaitForSingleObject(evt, 50) == WAIT_OBJECT_0 &&
                            buf->pid == myPid)
                            dbgPrint("[xa2dbg] %s", buf->text);
                });
            }
        }
    }
    HRESULT hrCo = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    // 主线程/别处已STA则本线程MTA失败——不该发生(专用线程); 失败照常上报
    bool comOk = SUCCEEDED(hrCo) || hrCo == RPC_E_CHANGED_MODE;
    IXAudio2* xa = nullptr;
    IXAudio2MasteringVoice* master = nullptr;
    UINT32 xaFlags = dbg ? XAUDIO2_DEBUG_ENGINE : 0;
    bool ok = comOk &&
              SUCCEEDED(XAudio2Create(&xa, xaFlags, XAUDIO2_DEFAULT_PROCESSOR)) &&
              SUCCEEDED(xa->CreateMasteringVoice(&master));  // 默认参数,
              // 与firework_sfx完全一致(强制2ch在环绕声设备上走通道下混
              // 路径, 实测本机该路径崩溃; 本实现无SetOutputMatrix,
              // master通道数不影响任何调用)
    if (!ok) {
        if (master) master->DestroyVoice();
        if (xa) xa->Release();
        dbgPrint("[audio] XAudio2 init FAILED (com=0x%08lx)\n",
                 (unsigned long)hrCo);
        donePr.set_value(false);
        return;
    }
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_xa = xa;
        g_master = master;
        master->SetVolume(g_masterVol);
        g_quit = false;
        g_worker = std::thread(loadWorker);
    }
    dbgPrint("[audio] XAudio2 ready (MTA resident thread)\n");
    donePr.set_value(true);
    // 常驻: 保MTA与XAudio2内部线程活至进程结束(shutdown时唤醒退出)
    {
        std::unique_lock<std::mutex> lk(g_initMu);
        g_initCv.wait(lk, [] { return g_initQuit; });
    }
}

bool ensureLocked(std::unique_lock<std::mutex>& lk) {   // lk持有g_mu
    if (g_xa) return true;
    if (g_xaTried) return false;
    g_xaTried = true;
    std::promise<bool> pr;
    auto fut = pr.get_future();
    std::thread(xaudioInitThread, std::move(pr)).detach();
    lk.unlock();          // init线程需拿g_mu写g_xa — 解锁等待防死锁
    bool ok = fut.get();
    lk.lock();
    return ok;
}

} // namespace

bool ensure() {
    std::unique_lock<std::mutex> lk(g_mu);
    return ensureLocked(lk);
}

int play(const char* path, float volume, bool loop) {
    if (!path || !*path) return 0;
    std::string full = resolvePath(path);
    std::unique_lock<std::mutex> lk(g_mu);
    if (!ensureLocked(lk)) return 0;
    if (g_failed.count(full)) return 0;

    auto ch = std::make_unique<Channel>();
    ch->id = g_nextId.fetch_add(1);
    ch->path = full;
    ch->volume = volume < 0 ? 0 : (volume > 4 ? 4 : volume);
    ch->loop = loop;
    int id = ch->id;

    auto it = g_cache.find(full);
    if (it != g_cache.end()) {
        std::shared_ptr<Clip> clip = it->second;
        ch->clip = clip;
        startVoice(*ch, *clip);
    } else {
        g_jobs.push_back(full);
        g_cv.notify_one();
    }
    g_chs.push_back(std::move(ch));
    reapLocked();
    return id;
}

int playAt(const char* path, float volume, bool loop, float x, float y) {
    // 定位播放=play同链路+spatial标记(解码完成开播时应用衰减/声像)
    if (!path || !*path) return 0;
    std::string full = resolvePath(path);
    std::unique_lock<std::mutex> lk(g_mu);
    if (!ensureLocked(lk)) return 0;
    if (g_failed.count(full)) return 0;
    auto ch = std::make_unique<Channel>();
    ch->id = g_nextId.fetch_add(1);
    ch->path = full;
    ch->baseVol = volume < 0 ? 0 : (volume > 4 ? 4 : volume);
    ch->volume = ch->baseVol;
    ch->loop = loop;
    ch->spatial = true;
    ch->x = x; ch->y = y;
    int id = ch->id;
    auto it = g_cache.find(full);
    if (it != g_cache.end()) {
        std::shared_ptr<Clip> clip = it->second;
        ch->clip = clip;
        startVoice(*ch, *clip);
    } else {
        g_jobs.push_back(full);
        g_cv.notify_one();
    }
    g_chs.push_back(std::move(ch));
    reapLocked();
    return id;
}

int playPcm(const int16_t* pcm, size_t nSamples, int channels, int sampleRate,
            float volume, bool loop, float x, float y) {
    // 内存PCM定位播放(#2077): 同playAt链路但clip不进缓存(调用方保证pcm
    // 播放期间有效), 无重复解码/替换悬空问题(ch.clip留空)
    if (!pcm || nSamples < 16 || (channels != 1 && channels != 2) ||
        sampleRate < 4000 || sampleRate > 192000)
        return 0;
    std::unique_lock<std::mutex> lk(g_mu);
    if (!ensureLocked(lk)) return 0;
    auto clip = std::make_shared<Clip>();
    clip->fmt.wFormatTag = WAVE_FORMAT_PCM;
    clip->fmt.nChannels = (WORD)channels;
    clip->fmt.nSamplesPerSec = sampleRate;
    clip->fmt.wBitsPerSample = 16;
    clip->fmt.nBlockAlign = (WORD)(channels * 2);
    clip->fmt.nAvgBytesPerSec = sampleRate * channels * 2;
    // 拷贝一份: 调用方缓冲可能在播放期回收(如动态生成), 拷贝语义最安全
    clip->pcm.assign(pcm, pcm + nSamples);
    auto ch = std::make_unique<Channel>();
    ch->id = g_nextId.fetch_add(1);
    ch->path = "<pcm>";
    ch->baseVol = volume < 0 ? 0 : (volume > 4 ? 4 : volume);
    ch->volume = ch->baseVol;
    ch->loop = loop;
    ch->spatial = true;
    ch->x = x; ch->y = y;
    ch->clip = clip;                 // 通道持有自拷贝(不进g_cache)
    int id = ch->id;
    startVoice(*ch, *clip);
    g_chs.push_back(std::move(ch));
    reapLocked();
    return id;
}

bool updatePos(int id, float x, float y) {
    std::lock_guard<std::mutex> lk(g_mu);
    for (auto& ch : g_chs)
        if (ch->alive && ch->spatial && ch->id == id) {
            ch->x = x; ch->y = y;
            applySpatialLocked(*ch);
            return true;
        }
    return false;
}

void setListener(const SpatialListener& sl) {
    std::lock_guard<std::mutex> lk(g_mu);
    g_listener = sl;
    for (auto& ch : g_chs)
        if (ch->alive && ch->spatial) applySpatialLocked(*ch);
}

SpatialListener listener() {
    std::lock_guard<std::mutex> lk(g_mu);
    return g_listener;
}

void stop(int id) {
    std::lock_guard<std::mutex> lk(g_mu);
    for (auto& ch : g_chs)
        if (id <= 0 || ch->id == id) {
            ch->alive = false;
            destroyVoice(*ch);
        }
    reapLocked();
}

void stopAll() { stop(0); }

bool setVolume(int id, float volume) {
    if (volume < 0) volume = 0;
    if (volume > 4) volume = 4;
    std::lock_guard<std::mutex> lk(g_mu);
    bool any = false;
    for (auto& ch : g_chs)
        if (ch->alive && (id <= 0 || ch->id == id)) {
            // 空间化通道: volume语义=基础音量(衰减由位置重算叠加)
            if (ch->spatial) {
                ch->baseVol = volume;
                applySpatialLocked(*ch);
            } else {
                ch->volume = volume;
                if (ch->voice) ch->voice->SetVolume(volume);
            }
            any = true;
        }
    return any;
}

void setMasterVolume(float v) {
    if (v < 0) v = 0;
    if (v > 1) v = 1;
    std::lock_guard<std::mutex> lk(g_mu);
    g_masterVol = v;
    if (g_master) g_master->SetVolume(v);
}

float masterVolume() {
    std::lock_guard<std::mutex> lk(g_mu);
    return g_masterVol;
}

std::vector<ChannelInfo> channels() {
    std::lock_guard<std::mutex> lk(g_mu);
    reapLocked();
    std::vector<ChannelInfo> out;
    out.reserve(g_chs.size());
    for (auto& ch : g_chs) {
        if (!ch->alive) continue;
        ChannelInfo ci;
        ci.id = ch->id;
        ci.path = ch->path;
        ci.volume = ch->volume;
        ci.loop = ch->loop;
        ci.playing = ch->voice != nullptr;
        out.push_back(std::move(ci));
    }
    return out;
}

bool ready() {
    std::lock_guard<std::mutex> lk(g_mu);
    return g_xa != nullptr;
}

void shutdown() {
    std::unique_lock<std::mutex> lk(g_mu);
    if (g_worker.joinable()) {
        g_quit = true;
        g_cv.notify_all();
        lk.unlock();
        g_worker.join();
        lk.lock();
    }
    for (auto& ch : g_chs) destroyVoice(*ch);
    g_chs.clear();
    g_cache.clear();
    g_failed.clear();
    g_jobs.clear();
    if (g_master) { g_master->DestroyVoice(); g_master = nullptr; }
    if (g_xa) { g_xa->Release(); g_xa = nullptr; }
    g_xaTried = false;
    lk.unlock();
    // 放行MTA常驻init线程(进程退出路径; 常规运行期不达此处)
    {
        std::lock_guard<std::mutex> li(g_initMu);
        g_initQuit = true;
    }
    g_initCv.notify_all();
}

} // namespace fccaudio
