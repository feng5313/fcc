// ============================================================================
// webm_facade.cpp — 主体侧 webm 门面实现
// 懒加载 plugins/fcc_webm_plugin.dll → FccWebmApi 转发;
// 插件缺失时全部安全降级(见头文件注释)。
// ============================================================================
#include "webm_facade.h"
#include "plugins/fcc_webm_api.h"
#include "log.h"
#include "self_installer.h"  // 安装程序版插件目录钩子
#include "str_convert.h"     // fcc::utf8ToWide

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace fs = std::filesystem;

// ============================================================================
// 插件加载
// ============================================================================
static const FccWebmApi* s_api = nullptr;
static bool s_tried = false;
static std::once_flag s_once;

static const FccWebmApi* loadWebmPlugin() {
#ifdef _WIN32
    // exe路径 → [plugins/fcc_webm_plugin.dll, ./fcc_webm_plugin.dll]
    wchar_t exeW[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exeW, MAX_PATH);
    fs::path exeDir = fs::path(exeW).parent_path();
    std::vector<fs::path> candidates = {
        exeDir / "plugins" / "fcc_webm_plugin.dll",
        exeDir / "fcc_webm_plugin.dll",
    };
    // 安装程序版: 尾部提取目录(%TEMP%\fcc_self\plugins) 纳入候选 —
    // 提取目录内含 AVIF 图层解码依赖, 缺失会导致 fcp 文件无法显示。
    {
        std::string hooked = selfinst::hookPluginsDir();
        if (!hooked.empty())
            candidates.insert(candidates.begin(),
                              fs::path(fcc::utf8ToWide(hooked)) /
                                  L"plugins" / L"fcc_webm_plugin.dll");
    }
    for (auto& p : candidates) {
        if (!fs::exists(p)) continue;
        HMODULE h = LoadLibraryW(p.wstring().c_str());
        if (!h) {
            dbgPrint("[webm] 插件加载失败: %s (GetLastError=%lu)\n",
                     p.string().c_str(), (unsigned long)GetLastError());
            continue;
        }
        auto getApi = (const FccWebmApi * (*)()) GetProcAddress(h, "fcc_webm_get_api");
        if (!getApi) {
            dbgPrint("[webm] 插件缺少 fcc_webm_get_api 导出: %s\n",
                     p.string().c_str());
            FreeLibrary(h);
            continue;
        }
        const FccWebmApi* api = getApi();
        if (!api || api->version != FCC_WEBM_API_VERSION) {
            dbgPrint("[webm] 插件ABI版本不符(v=%u 期望=%u): %s\n",
                     api ? api->version : 0, FCC_WEBM_API_VERSION,
                     p.string().c_str());
            FreeLibrary(h);
            continue;
        }
        // 依赖解析目录: 提取目录含 libmpv-2.dll 等
        SetDllDirectoryW(p.parent_path().wstring().c_str());
        dbgPrint("[webm] 插件已加载: %s\n", p.string().c_str());
        return api;
    }
#endif
    return nullptr;
}

static const FccWebmApi* api() {
    std::call_once(s_once, [] {
        s_api = loadWebmPlugin();
        s_tried = true;
        if (!s_api)
            dbgPrint("[webm] fcc_webm_plugin.dll 未找到 — webm功能降级"
                     "(播放走MPV, 编码不可用)\n");
    });
    return s_api;
}

// webm_player.cpp 播放器句柄转发用(懒加载入口)
const FccWebmApi* webmPluginApi() { return api(); }

// avif 门面(avif_codec.cpp)共享同一插件实例 — 单次 LoadLibrary,
// webm/avif 同一 DLL; 缺插件双方各自安全降级
const FccWebmApi* webmPluginApiShared() { return api(); }

namespace webmc {

bool pluginAvailable() { return api() != nullptr; }

bool isWebMData(const uint8_t* data, size_t size) {
    const FccWebmApi* a = api();
    return a && a->is_webm && a->is_webm(data, size) != 0;
}

bool probeSize(const uint8_t* data, size_t size, int& outW, int& outH,
               uint32_t* outFrameCount) {
    const FccWebmApi* a = api();
    return a && a->probe_size &&
           a->probe_size(data, size, &outW, &outH, outFrameCount) != 0;
}

bool hasAudioTrack(const uint8_t* data, size_t size) {
    const FccWebmApi* a = api();
    return a && a->has_audio_track && a->has_audio_track(data, size) != 0;
}

bool encodeAnimFramesToWebM(const std::vector<const uint8_t*>& frames,
                            const std::vector<double>& durationsSec,
                            int w, int h, int quality,
                            std::vector<uint8_t>& out, std::string* err,
                            const WebMAudioPackets* audio,
                            const WebMEncodeLoop* loop,
                            void (*progress)(float, void*), void* progressUser) {
    out.clear();
    const FccWebmApi* a = api();
    if (!a || !a->encode_anim) {
        if (err) *err = "WebM插件未安装 (fcc_webm_plugin.dll)";
        return false;
    }
    const uint8_t* const* audioPkts = nullptr;
    const size_t* audioLens = nullptr;
    uint32_t audioCount = 0;
    std::vector<const uint8_t*> pktPtrs;
    std::vector<size_t> pktLens;
    if (audio && !audio->packets.empty()) {
        pktPtrs.reserve(audio->packets.size());
        pktLens.reserve(audio->packets.size());
        for (auto& p : audio->packets) {
            pktPtrs.push_back(p.data());
            pktLens.push_back(p.size());
        }
        audioPkts = pktPtrs.data();
        audioLens = pktLens.data();
        audioCount = (uint32_t)audio->packets.size();
    }
    uint8_t* buf = nullptr;
    size_t bufSize = 0;
    char ebuf[256] = {};
    int ok = a->encode_anim(frames.data(), durationsSec.data(),
                            (uint32_t)frames.size(), w, h, quality,
                            audioPkts, audioLens, audioCount,
                            audio ? audio->opusHead.data() : nullptr,
                            audio ? audio->opusHead.size() : 0,
                            audio ? audio->startOffsetSec : 0.0,
                            loop ? loop->totalDurationSec : 0.0,
                            progress, progressUser, &buf, &bufSize, ebuf,
                            sizeof(ebuf));
    if (!ok) {
        if (err) *err = ebuf[0] ? ebuf : "编码失败";
        return false;
    }
    out.assign(buf, buf + bufSize);
    a->free_buffer(buf);
    return true;
}

bool decodeWebMFrames(const uint8_t* data, size_t size,
                      std::vector<WebMFrame>& outFrames, std::string* err) {
    outFrames.clear();
    const FccWebmApi* a = api();
    if (!a || !a->decode_frames) {
        if (err) *err = "WebM插件未安装 (fcc_webm_plugin.dll)";
        return false;
    }
    uint8_t** frames = nullptr;
    double* durs = nullptr;
    uint32_t count = 0;
    int w = 0, h = 0;
    char ebuf[256] = {};
    int ok = a->decode_frames(data, size, &frames, &durs, &count, &w, &h,
                              ebuf, sizeof(ebuf));
    if (!ok) {
        if (err) *err = ebuf[0] ? ebuf : "解码失败";
        return false;
    }
    outFrames.resize(count);
    for (uint32_t i = 0; i < count; i++) {
        size_t n = (size_t)w * h * 4;
        outFrames[i].rgba.assign(frames[i], frames[i] + n);
        a->free_buffer(frames[i]);
        outFrames[i].durationSec = durs[i];
        outFrames[i].w = w;
        outFrames[i].h = h;
    }
    a->free_buffer((uint8_t*)frames);
    a->free_buffer((uint8_t*)durs);
    return true;
}

const char* lastEncoderName() {
    const FccWebmApi* a = api();
    return (a && a->last_encoder) ? a->last_encoder() : "unavailable";
}

} // namespace webmc

namespace audioc {

// AudioTrig → WvAudioTrig(插件 C 投影); names 持有字符串生命周期
static void buildWvTrigs(std::vector<AudioTrig>& trigs,
                         std::vector<WvAudioTrig>& cs,
                         std::vector<std::string>& names) {
    cs.reserve(trigs.size());
    names.reserve(trigs.size());
    for (auto& t : trigs) {
        if (t.data.empty() || t.startSec < 0.0) continue;
        WvAudioTrig c = {};
        c.startSec = t.startSec;
        c.data = t.data.data();
        c.dataSize = t.data.size();
        names.push_back(t.name);
        c.name = names.back().c_str();
        c.frameLevel = t.frameLevel ? 1 : 0;
        c.loopDefining = t.loopDefining ? 1 : 0;
        cs.push_back(c);
    }
}

bool mixAudioToOpusTrack(std::vector<AudioTrig>& trigs, double animEndSec,
                         std::vector<std::vector<uint8_t>>& outPackets,
                         std::vector<uint8_t>& outOpusHead,
                         double& outTotalSec, std::string* err) {
    outPackets.clear();
    outOpusHead.clear();
    outTotalSec = 0.0;
    const FccWebmApi* a = webmc::pluginAvailable() ? api() : nullptr;
    if (!a || !a->mix_audio) {
        if (err) *err = "WebM插件未安装 (fcc_webm_plugin.dll)";
        return false;
    }
    // 转 C 结构
    std::vector<WvAudioTrig> cs;
    std::vector<std::string> names; // 持有name内存
    buildWvTrigs(trigs, cs, names);
    uint8_t** pkts = nullptr;
    size_t* lens = nullptr;
    uint32_t count = 0;
    uint8_t head[19] = {};
    char ebuf[256] = {};
    int ok = a->mix_audio(cs.data(), (uint32_t)cs.size(), animEndSec,
                          &pkts, &lens, &count, head, &outTotalSec,
                          ebuf, sizeof(ebuf));
    if (!ok) {
        if (err) *err = ebuf[0] ? ebuf : "混音失败";
        return false;
    }
    if (count > 0 && pkts && lens) {
        outPackets.resize(count);
        for (uint32_t i = 0; i < count; i++) {
            outPackets[i].assign(pkts[i], pkts[i] + lens[i]);
            a->free_buffer(pkts[i]);
        }
        a->free_buffer((uint8_t*)pkts); // lens 与 pkts 同块分配
        outOpusHead.assign(head, head + 19);
    }
    return true;
}

bool mixAudioToPcmTrack(std::vector<AudioTrig>& trigs, double animEndSec,
                        std::vector<int16_t>& outPcm48k, double& outTotalSec,
                        std::string* err) {
    outPcm48k.clear();
    outTotalSec = 0.0;
    const FccWebmApi* a = webmc::pluginAvailable() ? api() : nullptr;
    if (!a || !a->mix_audio_pcm) {
        if (err) *err = "WebM插件不支持音频混音PCM(需 fcc_webm_plugin.dll v3)";
        return false;
    }
    std::vector<WvAudioTrig> cs;
    std::vector<std::string> names;
    buildWvTrigs(trigs, cs, names);
    uint8_t* buf = nullptr;
    size_t frames = 0;
    char ebuf[256] = {};
    if (!a->mix_audio_pcm(cs.data(), (uint32_t)cs.size(), animEndSec, &buf,
                          &frames, &outTotalSec, ebuf, sizeof(ebuf))) {
        if (err) *err = ebuf[0] ? ebuf : "混音失败";
        return false;
    }
    if (buf && frames > 0) {
        outPcm48k.resize(frames * 2);
        memcpy(outPcm48k.data(), buf, frames * sizeof(int16_t) * 2);
        a->free_buffer(buf);
    }
    return true;
}

} // namespace audioc
