// ============================================================================
// videoenc_facade.cpp — 主体侧视频编码门面实现 (#3001)
// 懒加载 plugins/fcc_videoenc_plugin.dll → FccVideoEncApi 转发;
// 缺插件/缺编码器时安全降级(返回 false + 诊断, 调用方提示)。
// ============================================================================
#include "videoenc_facade.h"
#include "plugins/fcc_videoenc_api.h"
#include "log.h"
#include "self_installer.h"  // 安装程序版插件目录钩子
#include "str_convert.h"     // fcc::utf8ToWide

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
// 插件加载(与 capture_recorder 同源 DLL; LoadLibrary 计数共享同一模块实例)
// ============================================================================
static const FccVideoEncApi* s_api = nullptr;
static std::once_flag s_once;

static const FccVideoEncApi* loadVideoencPlugin() {
#ifdef _WIN32
    wchar_t exeW[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exeW, MAX_PATH);
    fs::path exeDir = fs::path(exeW).parent_path();
    std::vector<fs::path> candidates = {
        exeDir / "plugins" / "fcc_videoenc_plugin.dll",
        exeDir / "fcc_videoenc_plugin.dll",
    };
    std::string hooked = selfinst::hookPluginsDir();
    if (!hooked.empty())
        candidates.insert(candidates.begin(),
                          fs::path(fcc::utf8ToWide(hooked)) / L"plugins" /
                              L"fcc_videoenc_plugin.dll");
    for (auto& p : candidates) {
        if (!fs::exists(p)) continue;
        HMODULE h = LoadLibraryW(p.wstring().c_str());
        if (!h) {
            dbgPrint("[venc] 插件加载失败: %s (GetLastError=%lu)\n",
                     p.string().c_str(), (unsigned long)GetLastError());
            continue;
        }
        auto getApi = (const FccVideoEncApi * (*)())GetProcAddress(
            h, "fcc_videoenc_get_api");
        if (!getApi) {
            dbgPrint("[venc] 插件缺少 fcc_videoenc_get_api 导出: %s\n",
                     p.string().c_str());
            FreeLibrary(h);
            continue;
        }
        const FccVideoEncApi* a = getApi();
        if (!a || a->version != FCC_VIDEOENC_API_VERSION) {
            dbgPrint("[venc] 插件ABI版本不符(v=%u 期望=%u): %s\n",
                     a ? a->version : 0, FCC_VIDEOENC_API_VERSION,
                     p.string().c_str());
            FreeLibrary(h);
            continue;
        }
        s_api = a;  // 常驻不 FreeLibrary(编码调用期模块须有效)
        dbgPrint("[venc] 插件已加载: %s\n", p.string().c_str());
        return a;
    }
#endif
    return nullptr;
}

static const FccVideoEncApi* api() {
    std::call_once(s_once, [] {
        s_api = loadVideoencPlugin();
        if (!s_api)
            dbgPrint("[venc] fcc_videoenc_plugin.dll 未找到 — 视频编码导出不可用\n");
    });
    return s_api;
}

namespace venc {

bool pluginAvailable() { return api() != nullptr; }

bool encoderAvailable(int codec, std::string* name) {
    const FccVideoEncApi* a = api();
    if (!a || !a->hw_available) return false;
    if (!a->hw_available(codec)) return false;
    if (name && a->hw_encoder_name) name->assign(a->hw_encoder_name(codec));
    return true;
}

bool encodeAnimFrames(const std::vector<const uint8_t*>& frames,
                      const std::vector<double>& durationsSec, int w, int h,
                      int quality, int codec,
                      const std::vector<float>& pcmFloat, int sampleRate,
                      const std::string& pathUtf8, std::string* err,
                      void (*progress)(float, void*), void* progressUser) {
    if (frames.empty()) {
        if (err) *err = "没有帧可编码";
        return false;
    }
    const FccVideoEncApi* a = api();
    if (!a || !a->encode_frames) {
        if (err) *err = "视频编码插件未安装或不支持离线编码(fcc_videoenc_plugin.dll v3)";
        return false;
    }
    FccVideoEncOfflineCfg cfg = {};
    cfg.structSize = sizeof(cfg);
    cfg.codec = codec;
    cfg.srcW = w;
    cfg.srcH = h;
    cfg.outW = 0;  // 插件按源取偶(不等时信箱缩放补黑)
    cfg.outH = 0;
    cfg.fps = 0;   // 由帧序列时长推导名义帧率
    cfg.quality = quality;
    cfg.bitrateKbps = 0;  // 由 quality 推导码率
    cfg.gopFrames = 0;    // 2 秒 GOP
    cfg.pcmFloat = pcmFloat.empty() ? nullptr : pcmFloat.data();
    cfg.pcmFrames = pcmFloat.size() / 2;
    cfg.sampleRate = pcmFloat.empty() ? 0 : sampleRate;
    cfg.audioBitrateKbps = 192;
    cfg.outputPath = pathUtf8.c_str();

    char ebuf[512] = {};
    if (!a->encode_frames(&cfg, frames.data(), (uint32_t)frames.size(),
                          durationsSec.data(), progress, progressUser, ebuf,
                          (int)sizeof(ebuf))) {
        if (err) *err = ebuf[0] ? ebuf : "视频编码失败";
        return false;
    }
    return true;
}

} // namespace venc
