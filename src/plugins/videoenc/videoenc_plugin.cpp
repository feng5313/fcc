// ============================================================================
// videoenc_plugin.cpp — fcc_videoenc_plugin.dll 入口
//
// 双通道(仿 fcc_webm_plugin.dll):
// 1) 标准 fcc 插件 API (fcc_plugin_get_api): FCC_CAT_FILE_FORMAT 壳,
//    can_handle 恒 false — 仅用于插件宿主装载/列表展示
// 2) 专属 FccVideoEncApi (fcc_videoenc_get_api): 硬件视频编码(H.264/HEVC)
//    + 进程音频采集 + AAC + MP4 — 主体 CaptureRecorder 直连
// ============================================================================
#include "crt_safe.h"
#include "../fcc_plugin_api.h"
#include "../fcc_videoenc_api.h"
#include "mf_video_encoder.h"
#include "offline_encode.h"
#include "recorder_session.h"

#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <string>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <mfapi.h>
#include <mftransform.h>

#include "../../log.h"

namespace videoenc {
// recorder_session.cpp 内部定义(创建失败错误串)
const char* fcc_videoenc_last_error(void);
}  // namespace videoenc

namespace {

// ── 编码器探测(缓存; 硬件 MFTEnumEx 仅 HW flag; H264 硬件为空时回退
// 系统软件编码 MFT 探测 — 与实际编码路径 mf_video_encoder 一致;
// HEVC/AV1 无系统软编, 仅硬件) ──
constexpr int kCodecCount = 3;

struct HwProbe {
    bool done[kCodecCount] = {};
    bool avail[kCodecCount] = {};
    std::string name[kCodecCount];
};

static HwProbe& hwProbe() {
    static HwProbe p;
    return p;
}

static void probeOnce(int codec) {
    HwProbe& p = hwProbe();
    if (p.done[codec]) return;
    p.done[codec] = true;

    MFT_REGISTER_TYPE_INFO inInfo = {};
    inInfo.guidMajorType = MFMediaType_Video;
    inInfo.guidSubtype = MFVideoFormat_NV12;
    MFT_REGISTER_TYPE_INFO outInfo = {};
    outInfo.guidMajorType = MFMediaType_Video;
    // AV1 子类型 MFVideoFormat_AV1 = FCC('AV01')(与 mf_video_encoder 一致)
    static const GUID kAv1Subtype = {0x31305641, 0x0000, 0x0010,
                                     {0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71}};
    outInfo.guidSubtype = codec == 1 ? MFVideoFormat_HEVC
                                     : (codec == 2 ? kAv1Subtype
                                                   : MFVideoFormat_H264);
    IMFActivate** acts = nullptr;
    UINT32 n = 0;
    constexpr UINT32 kHw = 0x0004;   // MFT_ENUM_FLAG_HARDWARE(不加 SORTANDFILTER,
                                     // 与实际编码路径 mf_video_encoder 一致)
    constexpr UINT32 kSoft = 0x0011;  // SYNCMFT|LOCALMFT(系统软件编码 MFT)
    HRESULT hrEnum = MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER, kHw, &inInfo,
                               &outInfo, &acts, &n);
    bool soft = false;
    // H264 硬件为空(国产卡等) → 软件编码 MFT 回退探测(录制可用性优先,
    // 2026-11-01 风主令·事务#2544 放宽 #2304 "仅硬件编码"; HEVC 无系统软编)
    if ((FAILED(hrEnum) || !acts || n == 0) && codec == 0) {
        if (acts) { CoTaskMemFree(acts); acts = nullptr; }
        hrEnum = MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER, kSoft, &inInfo,
                           &outInfo, &acts, &n);
        soft = SUCCEEDED(hrEnum) && acts && n > 0;
        if (soft) dbgPrint("[videoenc] H264软件编码MFT回退 (n=%u, CPU编码)\n", n);
    }
    if (FAILED(hrEnum) || !acts || n == 0) {
        if (acts) CoTaskMemFree(acts);
        return;
    }
    p.avail[codec] = true;
    // 友好名称(MF_TRANSCODE_CONTAINERTYPE 无关; 用 MF_MT_FRIENDLY_NAME 或
    // 名称属性)
    UINT32 sz = 0;
    wchar_t* wname = nullptr;
    if (SUCCEEDED(acts[0]->GetAllocatedString(
            MFT_FRIENDLY_NAME_Attribute, &wname, &sz)) &&
        wname) {
        int bl = WideCharToMultiByte(CP_UTF8, 0, wname, (int)sz, nullptr, 0,
                                     nullptr, nullptr);
        std::string s(bl > 0 ? bl : 1, '\0');
        WideCharToMultiByte(CP_UTF8, 0, wname, (int)sz, s.data(), bl, nullptr,
                            nullptr);
        p.name[codec] = s;
        CoTaskMemFree(wname);
    }
    if (soft && p.name[codec].empty()) p.name[codec] = "H264 软件编码(系统)";
    for (UINT32 i = 0; i < n; i++) acts[i]->Release();
    CoTaskMemFree(acts);
    dbgPrint("[videoenc] %s%s编码器: %s\n",
             soft ? "软件" : "硬件",
             codec == 1 ? "HEVC" : (codec == 2 ? "AV1" : "H264"),
             p.name[codec].empty() ? "(默认设备)" : p.name[codec].c_str());
}

static int32_t hwAvailable(int codec) {
    if (codec < 0 || codec >= kCodecCount) return 0;
    probeOnce(codec);
    return hwProbe().avail[codec] ? 1 : 0;
}

static const char* g_encNameBuf[kCodecCount] = {};
static std::string g_encName[kCodecCount];
static const char* hwEncoderName(int codec) {
    if (codec < 0 || codec >= kCodecCount) return "";
    probeOnce(codec);
    if (!hwProbe().avail[codec]) return "";
    if (g_encName[codec].empty()) {
        const std::string& n = hwProbe().name[codec];
        const char* dflt = codec == 1 ? "HEVC HW Encoder"
                                      : (codec == 2 ? "AV1 HW Encoder"
                                                    : "H264 HW Encoder");
        g_encName[codec] = n.empty() ? dflt : n;
    }
    return g_encName[codec].c_str();
}

static std::string g_lastSessionError;

static void* sessionCreate(const FccVideoEncConfig* cfg) {
    auto* s = videoenc::RecorderSession::create(cfg);
    if (!s) {
        g_lastSessionError = videoenc::fcc_videoenc_last_error();
        dbgPrint("[videoenc] 会话创建失败: %s\n", g_lastSessionError.c_str());
    }
    return s;
}

static int32_t submitVideoFrame(void* sess, const uint8_t* bgra, int32_t w,
                                int32_t h, double tsSec) {
    auto* s = (videoenc::RecorderSession*)sess;
    return s && s->submitVideo(bgra, w, h, tsSec) ? 1 : 0;
}

static int32_t stopSession(void* h) {
    auto* s = (videoenc::RecorderSession*)h;
    if (!s) return 0;
    bool ok = s->stop();
    if (!ok) g_lastSessionError = s->error();
    return ok ? 1 : 0;
}

static const char* sessionError(void* h) {
    auto* s = (videoenc::RecorderSession*)h;
    if (s && !s->error().empty()) {
        g_lastSessionError = s->error();
        return g_lastSessionError.c_str();
    }
    return videoenc::fcc_videoenc_last_error();
}

static int64_t sessionStats(void* h, int32_t which) {
    auto* s = (videoenc::RecorderSession*)h;
    return s ? s->stats(which) : -1;
}

static void sessionDestroy(void* h) {
    delete (videoenc::RecorderSession*)h;
}

// #10886 GPU直通: 宿主D3D11设备传入(MF DXGIDeviceManager共享, 多线程保护)
static int32_t setD3dDevice(void* device) {
    return videoenc::RecorderSession::setD3dDevice(
               (IUnknown*)device) ? 1 : 0;
}

// #10886 GPU直通: NV12纹理直投(零CPU回读)
static int32_t submitVideoTexture(void* sess, void* tex,
                                  int32_t subresource, int32_t w, int32_t h,
                                  double tsSec) {
    auto* s = (videoenc::RecorderSession*)sess;
    return s && s->submitVideoTexture((ID3D11Texture2D*)tex, subresource, w, h,
                                      tsSec) ? 1 : 0;
}

// #10886 多GPU: 编码器所在GPU与宿主设备不同adapter时返回1(宿主走CPU回读+
// submit_video_frame系统内存提交; 同GPU=0走零拷贝直投)
// #2311: NV12 staging回读不可用(canary失败)时返回1 → 宿主走BGRA CPU回读
// + submit_video_frame系统内存提交(同GPU=0走GPU合成+NV12回读路径)
static int32_t encoderCrossAdapter(void* sess) {
    auto* s = (videoenc::RecorderSession*)sess;
    return s && s->crossAdapter() ? 1 : 0;
}

// #3001 离线帧序列编码(宿主动画导出: MP4 H.264/HEVC, WebM AV1)
static int32_t encodeFrames(const FccVideoEncOfflineCfg* cfg,
                            const uint8_t* const* frames, uint32_t frameCount,
                            const double* durationsSec,
                            void (*progress)(float, void*), void* progressUser,
                            char* err, int errBufSize) {
    if (err && errBufSize > 0) err[0] = 0;
    std::string e;
    if (!videoenc::encodeOfflineFrames(cfg, frames, frameCount, durationsSec,
                                       progress, progressUser, &e)) {
        g_lastSessionError = e;
        if (err) snprintf(err, errBufSize, "%s", e.c_str());
        return 0;
    }
    return 1;
}

static const FccVideoEncApi kVideoEncApi = {
    FCC_VIDEOENC_API_VERSION,
    hwAvailable,
    hwEncoderName,
    sessionCreate,
    submitVideoFrame,
    stopSession,
    sessionError,
    sessionStats,
    sessionDestroy,
    setD3dDevice,
    submitVideoTexture,
    encoderCrossAdapter,
    encodeFrames,  // #3001 v3: 离线帧序列编码
};

}  // namespace

// 本模块日志诊断开关: 环境变量 FCC_VIDEOENC_DEBUG=1 时启用(独立进程探针/
// 排障用; log.cpp 已编入本 DLL, 直接开自身开关写 %TEMP%\fcc_log.txt)
static void probeDebugOn() {
    static bool done = false;
    if (done) return;
    done = true;
    const char* e = fcc::envGet("FCC_VIDEOENC_DEBUG");
    if (e && *e && *e != '0') setDebugEnabled(true, std::string());
}

extern "C" const FccVideoEncApi* fcc_videoenc_get_api(void) {
    probeDebugOn();
    return &kVideoEncApi;
}
// 导出: 头文件声明在 FCC_VIDEOENC_PLUGIN_BUILD 下携带 dllexport;
// 若宏未定义则由下方 /export 链接器指令兜底(与 webm 插件机制一致)
#pragma comment(linker, "/export:fcc_videoenc_get_api")

// ============================================================================
// 标准 fcc 插件 API 壳 (FCC_CAT_FILE_FORMAT; can_handle 恒 false)
// ============================================================================

static bool vePluginInit(const FccHostApi* host) {
    (void)host;
    return true;
}
static void vePluginShutdown() {}
static bool veCanHandle(const char* ext) {
    (void)ext;
    return false;
}

static const FccFileFormatPluginFuncs kFileFormatFuncs = {
    veCanHandle, nullptr, nullptr, nullptr, nullptr, nullptr,
    nullptr,     nullptr, nullptr, nullptr, nullptr,
};

static const FccPluginApi kPluginApi = {
    FCC_PLUGIN_API_VERSION,
    FCC_CAT_FILE_FORMAT,
    "videoenc",
    "H.264/HEVC/AV1 hardware encoder + MP4/WebM recorder",
    vePluginInit,
    vePluginShutdown,
    nullptr /*update*/,
    &kFileFormatFuncs,
    nullptr /*handle_command*/,
    {nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr},
};

extern "C" const FccPluginApi* fcc_plugin_get_api(void) { return &kPluginApi; }
#pragma comment(linker, "/export:fcc_plugin_get_api")
