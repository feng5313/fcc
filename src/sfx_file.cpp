// sfx_file.cpp — 通用文件音频播放实现 (audio域)
// WAV: RIFF PCM16直解析(含WAVE_FORMAT_EXTENSIBLE还原);
// OGG: stb_vorbis worker异步解码(单TU实现, /GS-, 参照image_decoder先例);
// MID: SMF→midiOut(GS Wavetable)worker按时序发送(#9602); XAudio2设备懒创建
// (独立于firework_sfx, 多实例官方支持)。
#include "sfx_file.h"
#include "worker_pool.h"   // #3115 命名线程生命周期（XAudio2 MTA常驻init线程入注册表，wake=置g_initQuit）

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <xaudio2.h>
#include <mmsystem.h>

#include "plugins/midi_parser.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <algorithm>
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
#pragma comment(lib, "winmm.lib")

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
float g_masterVol = 1.0f;   // 引擎总闸(滑块类音量在各功能域/扩展层
                             // 自乘, 引擎默认1; #2077默认0误伤全部音量已回退)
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
    // std::function 要求可拷贝 → promise 包 shared_ptr 传递（move-only 不能直接捕获）
    auto prPtr = std::make_shared<std::promise<bool>>(std::move(pr));
    // #3115: 命名注册（MTA 常驻 init 线程；wake=置 g_initQuit+notify → 线程退出，
    // 退出屏障有界 join，不再让无主线程活到进程终止）
    fcc::threads::spawn("audio/xaudio-init", [prPtr] {
        xaudioInitThread(std::move(*prPtr));
    }, [] {
        { std::lock_guard<std::mutex> li(g_initMu); g_initQuit = true; }
        g_initCv.notify_all();
    });
    lk.unlock();          // init线程需拿g_mu写g_xa — 解锁等待防死锁
    bool ok = fut.get();
    lk.lock();
    return ok;
}

// ============================================================================
// MIDI播放(#9602, 风主: 扩展BGM=月光奏鸣曲.mid): SMF→midiOut(GS Wavetable)
// 时序发送/静音收尾模型对齐video_player.cpp(本机长年实证); 差异:
//  - 设备独占仲裁: 命名互斥量 Local\\fcc_midi_out — GS Wavetable同时只允许
//    一个midiOut句柄(打开第二句柄必然失败), 与媒体播放器MIDI互斥;
//    被占=本次播放优雅放弃(调用方降级无声, 不崩不卡)
//  - loop=到末尾整曲重播; 无seek/pause(audio域语义=播/停/音量)
// ============================================================================
namespace midiplay {

struct Ev { double t; uint32_t msg; };

class Player {
public:
    ~Player() { quit(); }   // 进程退出兜底: joinable线程析构=terminate, 必须先quit
    struct Status {
        bool playing = false;
        double pos = 0, dur = 0;
        int pct = 0;
        std::string path;
        bool loop = false;
        int id = 0;
    };
    bool start(const std::string& pathUtf8, float vol, bool loop);
    void stopAll();                      // 静音+关设备+释放设备互斥量
    void setVolumePct(int pct);          // 音量0..100(调用方算好的最终值)
    Status status() const;               // 持锁快照(channels查询用)
    void quit();                         // shutdown: 线程退出+关设备
private:
    void threadLoop();
    std::pair<HMIDIOUT, HANDLE> openDevice();   // 失败返回(null,null)(占用/无设备)
    void closeLocked();                  // 持锁: 静音+close+release互斥量
    bool waitStoppedLocked(std::unique_lock<std::mutex>& lk);  // 解锁等线程停(≤400ms)
    void applyVolLocked();               // 持锁: midiOutSetVolume(base×master)

    mutable std::mutex m_mu;   // const方法(status)需加锁
    std::condition_variable m_cv;
    std::thread m_th;
    bool m_hasThread = false;
    std::atomic<bool> m_quit{false};     // 持锁写, 线程无锁读
    std::atomic<bool> m_stopReq{true};   // 同上(播放循环无锁轮询)
    std::atomic<uint64_t> m_epoch{0};
    std::atomic<double> m_posAt{0};      // 播放线程无锁写, status读
    HANDLE m_mtx = nullptr;              // Local\fcc_midi_out 持有
    HMIDIOUT m_h = nullptr;
    std::shared_ptr<std::vector<Ev>> m_evs;   // 播放期不可变(换曲/停先停线程)
    std::string m_path;
    double m_dur = 0;
    size_t m_idx = 0;
    double m_seekOff = 0;
    int m_pct = 100;          // 生效音量(0..100): volume即最终值, 与XAudio通道同规则
    // MIDI音量软件实现(风主#9605实测): midiOutSetVolume对GS Wavetable软合成器
    // 无效(静默失败=调滑块音量不变根因) → CC7+velocity双通道真音量:
    // CC7实时调制持续音( GS标准), volScale缩放新NoteOn激励(线性)
    std::atomic<float> m_volScale{1.0f};
    std::atomic<bool> m_loop{false};   // 播放线程无锁读
    bool m_playReq = false, m_stopped = true;   // cv/m_mu保护
    int m_id = 0;
public:
    int idOf() const { return m_id; }   // 无锁读(status().id同源)
};

std::pair<HMIDIOUT, HANDLE> Player::openDevice() {
    HANDLE mtx = CreateMutexW(nullptr, FALSE, L"Local\\fcc_midi_out");
    if (!mtx) return {nullptr, nullptr};
    if (GetLastError() == ERROR_ALREADY_EXISTS) {   // 媒体播放器MIDI占用
        CloseHandle(mtx);
        dbgPrint("[audio][midi] device busy (media player), play declined\n");
        return {nullptr, nullptr};
    }
    HMIDIOUT h = nullptr;
    UINT n = midiOutGetNumDevs();
    MMRESULT mmr = MMSYSERR_ERROR;
    for (UINT i = 0; i < n; i++) {
        mmr = midiOutOpen(&h, i, 0, 0, CALLBACK_NULL);
        if (mmr == MMSYSERR_NOERROR) break;
    }
    if (mmr != MMSYSERR_NOERROR) {
        ReleaseMutex(mtx);
        CloseHandle(mtx);
        dbgPrint("[audio][midi] midiOutOpen all failed (n=%u)\n", n);
        return {nullptr, nullptr};
    }
    return {h, mtx};
}

void Player::closeLocked() {   // 调用方持m_mu; 播放线程须已确认停止
    if (m_h) {
        if (!m_stopped) {   // 未确认停: 句柄绝不close(防线程use-after-close),
                            // 仲裁量同步保持(设备仍被本通道占用, 日志可查)
            dbgPrint("[audio][midi] close deferred: play thread not stopped\n");
            return;
        }
        for (int ch = 0; ch < 16; ch++) {
            midiOutShortMsg(m_h, (0xB0 | ch) | (120 << 8));   // All Sound Off
            midiOutShortMsg(m_h, (0xB0 | ch) | (123 << 8));   // All Notes Off
            midiOutShortMsg(m_h, (0xB0 | ch) | (64 << 8));    // Sustain Off
        }
        midiOutReset(m_h);
        midiOutClose(m_h);
        m_h = nullptr;
    }
    if (m_mtx) { ReleaseMutex(m_mtx); CloseHandle(m_mtx); m_mtx = nullptr; }
}

bool Player::waitStoppedLocked(std::unique_lock<std::mutex>& lk) {
    // 调用方持m_mu(unique_lock): 解锁→等线程确认停→重锁返回(保持调用方持锁)
    for (int i = 0; i < 80; i++) {
        lk.unlock();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        lk.lock();
        if (m_stopped) return true;
    }
    return false;   // 400ms未确认: closeLocked将推迟(句柄不误关)
}

// 音量语义与XAudio通道一致: volume=调用方算好的最终值。
// MIDI真音量=CC7(0..127)×16通道实时调制持续音(GS标准, GS Wavetable支持;
// midiOutSetVolume对软合成器无效仅作双保险) + volScale缩放后续NoteOn velocity
void Player::applyVolLocked() {   // 调用方持m_mu
    if (!m_h) return;
    m_volScale.store(m_pct / 100.0f);
    int c7 = (int)(m_pct * 1.27f + 0.5f);
    if (c7 > 127) c7 = 127;
    for (int ch = 0; ch < 16; ch++)
        midiOutShortMsg(m_h, (0xB0 | ch) | (7 << 8) | (c7 << 16));   // CC7
    DWORD vv = (DWORD)(m_pct * 655.35);
    midiOutSetVolume(m_h, (vv << 16) | vv);   // 设备音量(硬件波表才有效)
}

bool Player::start(const std::string& pathUtf8, float vol, bool loop) {
    bool wasActive;
    {
        std::lock_guard<std::mutex> lk(m_mu);
        if (m_quit) return false;
        if (m_h && m_path == pathUtf8 && !m_stopReq) return true;   // 同曲播放中
        wasActive = (m_h != nullptr) || !m_path.empty();
    }
    // 锁外: 停旧播放(线程+设备; 含close被推迟的残留句柄)
    if (wasActive) stopAll();

    // 锁外: 解析SMF(文件IO慢路径) + 开设备(命名互斥量仲裁)
    midi::MidiFile mf = midi::parseMidiFile(pathUtf8);
    std::shared_ptr<std::vector<Ev>> evs = std::make_shared<std::vector<Ev>>();
    // MIDI响度加倍(风主#9605): GS Wavetable响度∝NoteOn velocity, 设备音量
    // 满格(0xFFFF)无法再增; 古典曲(月光)velocity偏低(pp/pm=40~80)才是音量
    // 偏低根因 → NoteOn力度×2饱和127(激励强度翻倍, 不受设备音量上限约束)。
    // NoteOff(status&0xF0==0x80 或 0x90 vel=0)不改。
    for (const auto& e : mf.events) {
        if (!e.isChannel) continue;
        uint32_t msg = e.msg;
        uint32_t st = msg & 0xFF;
        if ((st & 0xF0) == 0x90) {            // NoteOn
            uint32_t vel = (msg >> 16) & 0xFF;
            if (vel > 0) {
                vel = vel * 2;
                if (vel > 127) vel = 127;
                msg = (msg & 0x00FFFFu) | (vel << 16);
            }
        }
        evs->push_back({e.timeSec, msg});
    }
    if (!mf.valid || evs->empty()) {
        dbgPrint("[audio][midi] parse FAIL %s(valid=%d evs=%zu)\n",
                 pathUtf8.c_str(), (int)mf.valid, evs->size());
        return false;
    }
    auto hd = openDevice();
    if (!hd.first) return false;

    {
        std::lock_guard<std::mutex> lk(m_mu);
        m_h = hd.first;
        m_mtx = hd.second;
        m_evs = evs;
        m_path = pathUtf8;
        m_dur = mf.duration > 0 ? mf.duration : evs->back().t;
        m_pct = std::max(0, std::min(100, (int)(vol * 100.0f + 0.5f)));
        m_loop = loop;
        m_idx = 0; m_seekOff = 0; m_posAt = 0.0;
        m_stopReq = false; m_stopped = false; m_playReq = true;
        m_epoch++;
        m_id++;
        for (int ch = 0; ch < 16; ch++) {
            midiOutShortMsg(m_h, (0xB0 | ch) | (123 << 8));   // All Notes Off
            midiOutShortMsg(m_h, (0xB0 | ch) | (121 << 8));   // Reset Controllers
        }
        // CC7音量必须在Reset Controllers之后(CC121会复位CC7回默认100)
        applyVolLocked();
        if (!m_hasThread && !m_quit) {
            m_hasThread = true;
            m_th = std::thread([this] { threadLoop(); });
        }
    }
    m_cv.notify_all();
    dbgPrint("[audio][midi] play start: %s evs=%zu dur=%.1fs vol=%d%% loop=%d\n",
             pathUtf8.c_str(), evs->size(), mf.duration, m_pct, (int)loop);
    return true;
}

void Player::stopAll() {
    {
        std::unique_lock<std::mutex> lk(m_mu);
        m_stopReq = true;
        m_playReq = false;
        m_epoch++;
        m_cv.notify_all();
        if (!m_h) return;
        waitStoppedLocked(lk);   // 线程确认停后持锁返回(lk所有权归还)
        closeLocked();
        m_evs.reset();
        m_path.clear();
        m_posAt = 0.0; m_dur = 0; m_idx = 0; m_seekOff = 0;
    }
}

void Player::setVolumePct(int pct) {
    std::lock_guard<std::mutex> lk(m_mu);
    m_pct = std::max(0, std::min(100, pct));
    applyVolLocked();
}

void Player::quit() {
    {
        std::lock_guard<std::mutex> lk(m_mu);
        m_quit = true;
        m_stopReq = true;
        m_playReq = false;
        m_epoch++;
    }
    m_cv.notify_all();
    if (m_hasThread && m_th.joinable()) m_th.join();
    std::lock_guard<std::mutex> lk(m_mu);
    m_stopped = true;   // 线程已终止, 强制close安全(含deferred句柄回收)
    closeLocked();
}

Player::Status Player::status() const {   // 持锁快照(播放线程持无锁只读evs)
    std::lock_guard<std::mutex> lk(m_mu);
    Status s;
    s.playing = m_h != nullptr && !m_stopReq;
    s.pos = m_posAt.load();
    s.dur = m_dur;
    s.pct = m_pct;
    s.path = m_path;
    s.loop = m_loop;
    s.id = m_id;
    return s;
}

void Player::threadLoop() {
    for (;;) {
        std::unique_lock<std::mutex> lk(m_mu);
        m_cv.wait(lk, [this] { return m_quit || m_playReq; });
        if (m_quit) return;
        if (!m_playReq) continue;
        m_playReq = false;
        HMIDIOUT h = m_h;
        auto evs = m_evs;
        if (!h || !evs) { m_stopped = true; m_cv.notify_all(); continue; }

        uint64_t myEpoch = m_epoch;
        size_t idx = m_idx;
        double seekOff = m_seekOff;
        auto playStart = std::chrono::high_resolution_clock::now();
        lk.unlock();     // 播放循环全程无锁(状态在局部变量, 共享只读evs)

        bool finished = false;
        while (!m_quit && !m_stopReq && m_epoch == myEpoch) {
            auto now = std::chrono::high_resolution_clock::now();
            double cur = seekOff + std::chrono::duration<double>(now - playStart).count();
            m_posAt.store(cur);
            size_t n = evs->size();
            // 音量每轮实时读(风主#9605三修): 旧版循环外快照一次→调滑块
            // 永不生效; GS Wavetable对CC7也不响应(风主实测), velocity缩放
            // 是唯一有效通道(静态×2加倍已被听感实锤)
            float vs = m_volScale.load();
            while (idx < n && (*evs)[idx].t <= cur) {
                uint32_t msg = (*evs)[idx].msg;
                // 软件音量(风主#9605): NoteOn velocity×volScale(CC7管持续音,
                // 这里管新音激励; NoteOff/CC不受缩放)
                uint32_t st = msg & 0xFF;
                if (vs < 0.999f && (st & 0xF0) == 0x90) {
                    uint32_t vel = (msg >> 16) & 0xFF;
                    if (vel > 0) {
                        vel = (uint32_t)(vel * vs);
                        if (vel > 127) vel = 127;
                        msg = (msg & 0x00FFFFu) | (vel << 16);
                    }
                }
                midiOutShortMsg(h, msg);
                idx++;
            }
            if (idx >= n) {
                if (m_loop && !m_stopReq && m_epoch == myEpoch) {
                    idx = 0; seekOff = 0;
                    playStart = std::chrono::high_resolution_clock::now();
                    m_posAt.store(0.0);
                    continue;
                }
                finished = true;
                break;
            }
            double wait = (*evs)[idx].t - cur;
            if (wait > 0.001) {
                std::this_thread::sleep_for(
                    std::chrono::microseconds((int64_t)(wait * 1e6)));
            }
        }

        lk.lock();
        if (m_epoch == myEpoch) { m_idx = idx; m_seekOff = seekOff; }
        if (m_h == h && (finished || m_stopReq || m_epoch == myEpoch)) {
            // 收尾静音(悬挂音符/踏板延音): 到末尾或停止请求
            for (int ch = 0; ch < 16; ch++) {
                midiOutShortMsg(h, (0xB0 | ch) | (120 << 8));
                midiOutShortMsg(h, (0xB0 | ch) | (123 << 8));
                midiOutShortMsg(h, (0xB0 | ch) | (64 << 8));
            }
        }
        m_stopped = true;
        m_cv.notify_all();
    }
}

} // namespace midiplay

midiplay::Player g_midi;   // 进程唯一MIDI通道(设备独占)

} // anonymous namespace

bool ensure() {
    std::unique_lock<std::mutex> lk(g_mu);
    return ensureLocked(lk);
}

int play(const char* path, float volume, bool loop) {
    if (!path || !*path) return 0;
    std::string full = resolvePath(path);
    if (midi::isMidiFile(full)) return playMidi(full.c_str(), volume, loop);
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

int playMidi(const char* path, float volume, bool loop) {
    if (!path || !*path) return 0;
    std::string full = resolvePath(path);
    float v = volume < 0 ? 0 : (volume > 1 ? 1 : volume);
    if (!g_midi.start(full, v, loop)) return 0;
    // MIDI通道id=负数: 与XAudio通道(g_nextId正数)天然隔离 — 正数会碰撞
    // (风主实测: 调音乐滑条音效音量同变 = id=1的MIDI与首个SFX同id双命中)
    return -g_midi.idOf();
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
    // MIDI通道(负id匹配或id<=0全停): Player自带锁, 锁外调用
    int mid = -g_midi.idOf();
    if (id <= 0 || (mid < 0 && id == mid)) g_midi.stopAll();
    std::lock_guard<std::mutex> lk(g_mu);
    for (auto& ch : g_chs)
        if (id <= 0 || ch->id == id) {
            ch->alive = false;
            destroyVoice(*ch);
        }
    reapLocked();
}

void stopAll() {
    g_midi.stopAll();
    stop(0);
}

bool setVolume(int id, float volume) {
    if (volume < 0) volume = 0;
    if (volume > 4) volume = 4;
    bool any = false;
    int mid = -g_midi.idOf();   // MIDI通道=负数id(与XAudio正数空间隔离)
    if (id == mid && g_midi.status().playing) {
        g_midi.setVolumePct((int)(volume * 100.0f + 0.5f));
        return true;
    }
    if (id > 0) {   // 正数id只属XAudio通道(id<=0全停在下面处理)
        std::lock_guard<std::mutex> lk(g_mu);
        for (auto& ch : g_chs)
            if (ch->alive && ch->id == id) {
                if (ch->spatial) { ch->baseVol = volume; applySpatialLocked(*ch); }
                else { ch->volume = volume; if (ch->voice) ch->voice->SetVolume(volume); }
                return true;
            }
        return false;
    }
    g_midi.setVolumePct((int)(volume * 100.0f + 0.5f));   // id<=0=全部含MIDI
    std::lock_guard<std::mutex> lk(g_mu);
    for (auto& ch : g_chs)
        if (ch->alive) {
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
    return any || g_midi.status().playing;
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
    auto ms = g_midi.status();   // Player自带锁(与g_mu无交叉依赖)
    std::lock_guard<std::mutex> lk(g_mu);
    reapLocked();
    std::vector<ChannelInfo> out;
    out.reserve(g_chs.size() + 1);
    if (ms.playing) {
        ChannelInfo mi;
        mi.id = -ms.id;   // 负数id与playMidi返回值一致(stop/volume同源)
        mi.path = ms.path;
        mi.volume = ms.pct / 100.0f;
        mi.loop = ms.loop;
        mi.playing = true;
        mi.midi = true;
        mi.pos = ms.pos;
        mi.duration = ms.dur;
        out.push_back(std::move(mi));
    }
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
    g_midi.quit();   // MIDI线程退出+关设备(静音收尾)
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
