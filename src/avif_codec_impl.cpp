// ============================================================================
// avif_codec_impl.cpp — AVIF/AV1 编解码封装实现(插件侧本体, #1624)
// 原主体实现已剥离: 仅 fcc_webm_plugin.dll 编译本文件;
// 主体侧门面见 avif_codec.cpp(同接口转发插件).
//
// 软件路径: libavif + 本地 libaom (encode/decode)
// 硬件检测: Windows Media Foundation AV1 MFT 枚举 + DXVA/D3D11 模式查询
// ============================================================================
#include "avif_codec.h"
#include "avif_hw_mf.h"   // #7268: AV1硬件解码管线(MF MFT)
#include "avif/avif.h"
#include "log.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>
#include <thread>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <mfapi.h>
#include <mftransform.h>
#include <mfidl.h>
#endif

#ifdef _WIN32
#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfuuid.lib")
#endif

namespace avifc {

// #7310: 解码线程数 — hardware_concurrency含SMT(EPYC 48逻辑核),
// libaom每tile一线程满核解码会饿死主线程D3D11渲染(首帧卡4.4s实测).
// 取物理核一半(下限4): 单帧解码并行度足够, 给主线程/驱动留充足调度空间
static int decodeThreadCount() {
    unsigned hw = std::thread::hardware_concurrency();
    int n = (int)(hw / 2);
    return std::max(4, n);
}

// ============================================================================
// 硬件检测 (Windows Media Foundation)
// ============================================================================
#ifdef _WIN32

struct HwState {
    std::atomic<int> decodeState{ (int)HwAvail::Unknown };
    std::atomic<int> encodeState{ (int)HwAvail::Unknown };
    char detector[128] = "";
    std::once_flag once;
    std::once_flag bgOnce;   // #7285: 后台预热检测(MFTEnumEx加载驱动耗时~2s,
                             // 不能挡在首帧解码关键路径上)
};
static HwState s_hw;

// MFTEnumEx 按输入 subtype 枚举 AV1 解码器
// flags: 硬件MFT(GPU驱动, 0x4)+Store扩展(微软AV1 Video Extension的dav1d
// 解码器注册为FIELDOFUSE类别, 0x8!)+同步/异步 — 不含FIELDOFUSE时装了
// 扩展也枚举不到(#7291硬解检测漏报根因)
static bool detectMfDecoder() {
    // MFVideoFormat_AV1 = 'AV01' 四字符码 (不存在系统头常量则手工构造)
    // GUID: 00000000-0000-0010-8000-00AA00389B71 前缀 + FourCC AV01
    GUID av1Subtype = { 0x31305641, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71 } };
    MFT_REGISTER_TYPE_INFO inInfo = {};
    inInfo.guidMajorType = MFMediaType_Video;
    inInfo.guidSubtype = av1Subtype;
    IMFActivate** activates = nullptr;
    UINT32 count = 0;
    // MFT_ENUM_FLAG_SYNCMFT=1 | FIELDOFUSE=8 | HARDWARE=4 (同步MFT only —
    // dav1d/硬件解码MFT均为同步; 异步MFT需事件驱动流程, 枚举到也不兼容)
    constexpr UINT32 kMftEnumDec = 0x0001 | 0x0008 | 0x0004;
    HRESULT hr = MFTEnumEx(MFT_CATEGORY_VIDEO_DECODER, kMftEnumDec,
                           &inInfo, nullptr, &activates, &count);
    bool found = SUCCEEDED(hr) && count > 0;
    if (found) {
        // 记录解码器名 (诊断)
        if (activates && activates[0]) {
            WCHAR name[256] = {};
            UINT32 len = 0;
            if (SUCCEEDED(activates[0]->GetString(MFT_FRIENDLY_NAME_Attribute, name, 256, &len))) {
                char narrow[128] = {};
                WideCharToMultiByte(CP_UTF8, 0, name, -1, narrow, sizeof(narrow), nullptr, nullptr);
                snprintf(s_hw.detector, sizeof(s_hw.detector), "MF decode: %s", narrow);
            }
        }
    }
    if (activates) {
        for (UINT32 i = 0; i < count; i++) activates[i]->Release();
        CoTaskMemFree(activates);
    }
    return found;
}

// 枚举 AV1 硬件编码 MFT
static bool detectMfEncoder() {
    GUID av1Subtype = { 0x31305641, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71 } };
    MFT_REGISTER_TYPE_INFO outInfo = {};
    outInfo.guidMajorType = MFMediaType_Video;
    outInfo.guidSubtype = av1Subtype;
    IMFActivate** activates = nullptr;
    UINT32 count = 0;
    constexpr UINT32 kMftEnumHardware = 0x00000004;
    HRESULT hr = MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER, kMftEnumHardware,
                           nullptr, &outInfo, &activates, &count);
    bool found = SUCCEEDED(hr) && count > 0;
    if (found && activates && activates[0]) {
        WCHAR name[256] = {};
        UINT32 len = 0;
        if (SUCCEEDED(activates[0]->GetString(MFT_FRIENDLY_NAME_Attribute, name, 256, &len))) {
            char narrow[128] = {};
            WideCharToMultiByte(CP_UTF8, 0, name, -1, narrow, sizeof(narrow), nullptr, nullptr);
            snprintf(s_hw.detector + strlen(s_hw.detector),
                     sizeof(s_hw.detector) - strlen(s_hw.detector), " | MF encode: %s", narrow);
        }
    }
    if (activates) {
        for (UINT32 i = 0; i < count; i++) activates[i]->Release();
        CoTaskMemFree(activates);
    }
    return found;
}

static void detectHwImpl() {
    s_hw.detector[0] = 0;
    // COM套间: MFT的COM环境在ActivateObject时绑定 — 未初始化COM的线程上
    // 激活异步MFT会导致事件派发线程模型损坏(NeedInput事件不来)。
    // CLI --convert路径本函数可能是进程内首个COM使用者 → 强制MTA
    // (RPC_E_CHANGED_MODE=GUI线程已STA, 属正常, MTA组件仍可用)
    HRESULT hrCo = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool needUninit = SUCCEEDED(hrCo);
    bool mfReady = SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_FULL));
    bool dec = mfReady && detectMfDecoder();
    bool enc = mfReady && detectMfEncoder();
    // 注意: 不MFShutdown — 编码管线后续复用平台(Shutdown会杀事件工作线程)
    s_hw.decodeState.store((int)(dec ? HwAvail::Yes : HwAvail::No));
    s_hw.encodeState.store((int)(enc ? HwAvail::Yes : HwAvail::No));
    dbgPrint("[avif] AV1硬件检测: decode=%s encode=%s (%s)\n",
             dec ? "YES" : "no", enc ? "YES" : "no",
             s_hw.detector[0] ? s_hw.detector : "none");
    (void)needUninit; // 保持COM初始化(MTA引用计数, 进程生命周期内有效)
}

static void detectHwOnce() {
    std::call_once(s_hw.once, detectHwImpl);
}

// #7285: 后台线程预热检测 — MFTEnumEx加载显卡驱动耗时~2s,
// 同步挡在首帧解码路径上会拖慢fcp动画秒开; 启动后异步跑, 就绪前
// 调用方按Unknown处理(直接走软解, 不等待)
void hwDetectPrewarmAsync() {
    std::call_once(s_hw.bgOnce, [] {
        std::thread([] { detectHwImpl(); }).detach();
    });
}

HwAvail hwDecodeAvail() { return (HwAvail)s_hw.decodeState.load(); } // Unknown=未就绪(不阻塞)
HwAvail hwEncodeAvail() { return (HwAvail)s_hw.encodeState.load(); }
const char* hwDetectorName() { detectHwOnce(); return s_hw.detector; }
void hwDetectRefresh() {
    detectHwImpl();
}

// #7291: GPU具备AV1硬件能力(硬件编码MFT存在)但解码MFT缺失(扩展未装)
// → 提示用户安装AV1 Video Extension后可激活硬解
bool hwAv1ExtMissing() {
    // 两态都已就绪(非Unknown)才可判定; 编码MFT是硬件类别枚举(GPU驱动注册),
    // 不依赖扩展 — 编码YES+解码No = 典型"扩展未装"组合
    int dec = s_hw.decodeState.load();
    int enc = s_hw.encodeState.load();
    if (dec == (int)HwAvail::Unknown || enc == (int)HwAvail::Unknown)
        detectHwOnce(); // 需要判定时同步检测一次(保存场景非首帧关键路径)
    dec = s_hw.decodeState.load();
    enc = s_hw.encodeState.load();
    return enc == (int)HwAvail::Yes && dec == (int)HwAvail::No;
}

#else // !_WIN32

static std::atomic<int> s_hwDec{ (int)HwAvail::No };
static std::atomic<int> s_hwEnc{ (int)HwAvail::No };
HwAvail hwDecodeAvail() { return HwAvail::No; }
HwAvail hwEncodeAvail() { return HwAvail::No; }
const char* hwDetectorName() { return "none"; }
void hwDetectRefresh() {}

#endif

// ============================================================================
// 容器探测
// ============================================================================
bool isAvifData(const uint8_t* data, size_t size) {
    if (!data || size < 12) return false;
    // ISOBMFF: size(4) + 'ftyp'(4) + majorBrand(4)
    if (memcmp(data + 4, "ftyp", 4) != 0) return false;
    // 品牌表: majorBrand + compatibleBrands[] 直到 box 尾
    uint32_t boxSize = ((uint32_t)data[0] << 24) | ((uint32_t)data[1] << 16) |
                       ((uint32_t)data[2] << 8) | (uint32_t)data[3];
    size_t brandEnd = std::min((size_t)boxSize, size);
    if (brandEnd < 12) return false;
    size_t brandCount = (brandEnd - 8) / 4;
    if (brandCount > 64) brandCount = 64; // 防御: 异常 box
    for (size_t i = 0; i < brandCount; i++) {
        size_t off = 8 + i * 4;
        if (off + 4 > brandEnd) break;
        const uint8_t* b = data + off;
        if (memcmp(b, "avif", 4) == 0 || memcmp(b, "avis", 4) == 0 ||
            memcmp(b, "avio", 4) == 0)
            return true;
    }
    return false;
}

bool probeSize(const uint8_t* data, size_t size, int& outW, int& outH, uint32_t* outFrameCount) {
    outW = outH = 0;
    if (outFrameCount) *outFrameCount = 0;
    if (!isAvifData(data, size)) return false;
    avifDecoder* dec = avifDecoderCreate();
    if (!dec) return false;
    dec->maxThreads = decodeThreadCount();
    avifResult r = avifDecoderSetIOMemory(dec, data, size);
    if (r == AVIF_RESULT_OK) r = avifDecoderParse(dec);
    bool ok = false;
    if (r == AVIF_RESULT_OK) {
        outW = (int)dec->image->width;
        outH = (int)dec->image->height;
        if (outFrameCount) *outFrameCount = dec->imageCount;
        ok = outW > 0 && outH > 0;
    }
    avifDecoderDestroy(dec);
    return ok;
}

// ============================================================================
// 静态解码
// ============================================================================
bool decodeRGBA(const uint8_t* data, size_t size,
                std::vector<uint8_t>& outRGBA, int& outW, int& outH,
                std::string* err) {
    outRGBA.clear();
    outW = outH = 0;
    if (!data || size == 0) { if (err) *err = "empty input"; return false; }

    avifDecoder* dec = avifDecoderCreate();
    if (!dec) { if (err) *err = "avifDecoderCreate failed"; return false; }
    dec->maxThreads = decodeThreadCount();

    avifImage* image = avifImageCreateEmpty();
    avifResult r = avifDecoderReadMemory(dec, image, data, size);
    if (r != AVIF_RESULT_OK) {
        if (err) *err = std::string("avifDecoderReadMemory: ") + avifResultToString(r);
        avifImageDestroy(image);
        avifDecoderDestroy(dec);
        return false;
    }

    avifRGBImage rgb;
    avifRGBImageSetDefaults(&rgb, image);
    rgb.format = AVIF_RGB_FORMAT_RGBA;
    rgb.chromaUpsampling = AVIF_CHROMA_UPSAMPLING_AUTOMATIC;
    rgb.maxThreads = dec->maxThreads;
    avifResult rr = avifRGBImageAllocatePixels(&rgb);
    if (rr == AVIF_RESULT_OK)
        rr = avifImageYUVToRGB(image, &rgb);
    if (rr != AVIF_RESULT_OK) {
        if (err) *err = std::string("YUVToRGB: ") + avifResultToString(rr);
        avifRGBImageFreePixels(&rgb);
        avifImageDestroy(image);
        avifDecoderDestroy(dec);
        return false;
    }
    outRGBA.assign(rgb.pixels, rgb.pixels + (size_t)rgb.width * rgb.height * 4);
    outW = (int)rgb.width;
    outH = (int)rgb.height;
    avifRGBImageFreePixels(&rgb);
    avifImageDestroy(image);
    avifDecoderDestroy(dec);
    return true;
}

// ============================================================================
// 动画解码
// ============================================================================
bool decodeAnimFrames(const uint8_t* data, size_t size,
                      std::vector<AnimFrame>& outFrames, std::string* err) {
    return decodeAnimFramesLimited(data, size, 0, outFrames, err);
}

// 限定帧数解码: 只解前 maxFrames 帧(渐进式秒开: 首帧秒显+后台续解)
// #7268/#7285: AV1硬件解码自适应 — hwDecodeAvail()==Yes时优先MF AV1 MFT硬解,
// 失败自动回退libaom软解(日志标注路径)
bool decodeAnimFramesLimited(const uint8_t* data, size_t size, int maxFrames,
                             std::vector<AnimFrame>& outFrames, std::string* err,
                             bool (*onFrame)(int, const AnimFrame&, void*),
                             void* userData) {
    outFrames.clear();
    if (!data || size == 0) { if (err) *err = "empty input"; return false; }

#ifdef _WIN32
    // #1586: 含alpha的AVIF序列跳过硬解 — MF AV1 MFT输出NV12无alpha通道,
    // 硬解后全像素alpha=255(透明通道丢失)。"alph"标识检测(编码端已按需写入)。
    if (hwDecodeAvail() == HwAvail::Yes && !avifHasAlphaTag(data, size)) { // Unknown(预热中)=直接软解不阻塞
        std::vector<avifhw::HwFrame> hwf;
        std::string herr;
        // #7314: maxFrames透传硬解器 — 阶段1只解首帧(旧版解完28帧才截断)
        // onFrame桥接: 硬解逐帧回调→上层AnimFrame回调(渐进播放管线即时交付)
        struct HwCb { bool (*fn)(int, const AnimFrame&, void*); void* ud; };
        HwCb cb{ onFrame, userData };
        bool (*hwBridge)(int, const avifhw::HwFrame&, void*) = nullptr;
        if (onFrame) {
            hwBridge = [](int idx, const avifhw::HwFrame& hf, void* p) -> bool {
                auto* c = (HwCb*)p;
                AnimFrame af;
                af.rgba = hf.rgba; // 拷贝(outFrames持有原件)
                af.w = hf.w; af.h = hf.h;
                af.durationSec = hf.durationSec > 0 ? hf.durationSec : 0.1;
                return c->fn(idx, af, c->ud);
            };
        }
        if (avifhw::hwDecodeAv1Frames(data, size, hwf, &herr, maxFrames, hwBridge, &cb) &&
            !hwf.empty()) {
            int n = (maxFrames > 0) ? std::min((int)hwf.size(), maxFrames)
                                    : (int)hwf.size();
            for (int i = 0; i < n; i++) {
                AnimFrame f;
                f.rgba = std::move(hwf[i].rgba);
                f.w = hwf[i].w;
                f.h = hwf[i].h;
                f.durationSec = hwf[i].durationSec > 0 ? hwf[i].durationSec : 0.1;
                outFrames.push_back(std::move(f));
            }
            dbgPrint("[avif] 动画解码: 硬件(MF AV1) %d帧\n", n);
            return true;
        }
        dbgPrint("[avif] 硬解失败回退软解: %s\n", herr.c_str());
    }
#endif

    avifDecoder* dec = avifDecoderCreate();
    if (!dec) { if (err) *err = "avifDecoderCreate failed"; return false; }
    dec->maxThreads = decodeThreadCount();
    avifResult r = avifDecoderSetIOMemory(dec, data, size);
    if (r == AVIF_RESULT_OK) r = avifDecoderParse(dec);
    if (r != AVIF_RESULT_OK) {
        if (err) *err = std::string("parse: ") + avifResultToString(r) +
                        " | diag: " + dec->diag.error;
        avifDecoderDestroy(dec);
        return false;
    }

    int n = 0;
    while ((r = avifDecoderNextImage(dec)) == AVIF_RESULT_OK) {
        avifImage* image = dec->image;
        avifRGBImage rgb;
        avifRGBImageSetDefaults(&rgb, image);
        rgb.format = AVIF_RGB_FORMAT_RGBA;
        rgb.chromaUpsampling = AVIF_CHROMA_UPSAMPLING_AUTOMATIC;
        rgb.maxThreads = dec->maxThreads;
        if (avifRGBImageAllocatePixels(&rgb) == AVIF_RESULT_OK &&
            avifImageYUVToRGB(image, &rgb) == AVIF_RESULT_OK) {
            AnimFrame f;
            f.rgba.assign(rgb.pixels, rgb.pixels + (size_t)rgb.width * rgb.height * 4);
            f.w = (int)rgb.width;
            f.h = (int)rgb.height;
            f.durationSec = dec->imageTiming.duration > 0 ? dec->imageTiming.duration : 0.1;
            // #1586: 软解路径逐帧回调(与硬解hwBridge语义一致) —
            // 含alpha序列强制走软解后, FcpAnimPlayer渐进播放依赖onFrame逐帧deliver,
            // 缺失回调会导致只收到首帧(阶段1), 后续帧无法播放(能读取但不播放)!
            bool cont = true;
            if (onFrame) cont = onFrame(n, f, userData);
            outFrames.push_back(std::move(f));
            n++;
            if (!cont) break; // 回调返回false=中止解码
        }
        avifRGBImageFreePixels(&rgb);
        // 达到限定帧数即停(渐进式: 剩余帧由后台继续)
        if (maxFrames > 0 && n >= maxFrames) break;
        if (n >= 4096) break; // 防御: 异常大序列
    }
    avifDecoderDestroy(dec);
    if (outFrames.empty()) {
        if (err) *err = std::string("no frames, last result: ") + avifResultToString(r);
        return false;
    }
    return true;
}

// ============================================================================
// 编码公共: RGBA → avifImage (YUV444 保留色彩; lossless 用 YCGCo? aom 推荐恒等/444)
// ============================================================================
// #1586: 检测RGBA输入是否含非不透明像素(任一alpha<255)
static bool rgbaHasAlpha(const uint8_t* rgba, int w, int h) {
    const uint8_t* a = rgba + 3; // first pixel's alpha byte
    for (size_t i = 0; i < (size_t)w * h; i++, a += 4) {
        if (a[0] != 255) return true;
    }
    return false;
}

static avifImage* rgbaToAvifImage(const uint8_t* rgba, int w, int h, bool lossless,
                                   bool forceAlpha = false) {
    // 有损: YUV420 (10bit 提升带内质量); 无损: YUV444 8bit + IDENTITY matrix
    avifImage* image = avifImageCreate((uint32_t)w, (uint32_t)h, 8,
                                       lossless ? AVIF_PIXEL_FORMAT_YUV444 : AVIF_PIXEL_FORMAT_YUV420);
    if (!image) return nullptr;
    if (lossless) {
        image->matrixCoefficients = AVIF_MATRIX_COEFFICIENTS_IDENTITY;
    } else {
        image->matrixCoefficients = AVIF_MATRIX_COEFFICIENTS_BT601;
        image->yuvRange = AVIF_RANGE_FULL;
    }

    // #1586: 仅当输入含透明/半透明像素(或forceAlpha)时分配alpha平面 —
    // 全不透明时省略alpha项: 解码端默认alpha=255(HEIF规范), 
    // 且使文件不含"alph"标识 → 硬解路径可安全使用(MF AV1 NV12无alpha通道)
    // forceAlpha: 动画序列中任一帧有alpha时全部帧强制分配(保证序列一致性)
    uint32_t planes = AVIF_PLANES_YUV;
    if (forceAlpha || rgbaHasAlpha(rgba, w, h)) planes |= AVIF_PLANES_A;

    if (avifImageAllocatePlanes(image, planes) != AVIF_RESULT_OK) {
        avifImageDestroy(image);
        return nullptr;
    }

    avifRGBImage rgb;
    avifRGBImageSetDefaults(&rgb, image);
    rgb.format = AVIF_RGB_FORMAT_RGBA;
    rgb.pixels = (uint8_t*)rgba;
    rgb.rowBytes = (uint32_t)(w * 4);
    if (avifImageRGBToYUV(image, &rgb) != AVIF_RESULT_OK) {
        avifImageDestroy(image);
        return nullptr;
    }
    return image;
}

// #1586: HEIF/AVIF容器alpha辅助项检测 — ipco auxC属性"alph"4CC(ISO 14496-12 §8.10.7)
// MF AV1 MFT硬解输出NV12无alpha通道, 含alpha的序列必须走libavif软解保留透明通道。
// libavif编码含alpha平面时必写"alph"标识; 无alpha平面时不写 → 可靠判别。
bool avifHasAlphaTag(const uint8_t* data, size_t size) {
    if (!data || size < 8) return false;
    for (size_t i = 0; i + 4 <= size; i++) {
        if (data[i] == 'a' && data[i+1] == 'l' && data[i+2] == 'p' && data[i+3] == 'h')
            return true;
    }
    return false;
}

static void setupEncoderQuality(avifEncoder* enc, int quality, bool lossless) {
    if (lossless) {
        enc->quality = AVIF_QUALITY_LOSSLESS;   // 100
        enc->qualityAlpha = AVIF_QUALITY_LOSSLESS;
    } else {
        enc->quality = std::clamp(quality, 1, 100);
        enc->qualityAlpha = std::clamp(quality, 1, 100);
    }
}

std::vector<uint8_t> encodeRGBA(const uint8_t* rgba, int w, int h,
                                int quality, bool lossless, int speed) {
    std::vector<uint8_t> out;
    if (!rgba || w <= 0 || h <= 0) return out;

    avifImage* image = rgbaToAvifImage(rgba, w, h, lossless);
    if (!image) return out;

    avifEncoder* enc = avifEncoderCreate();
    if (!enc) { avifImageDestroy(image); return out; }
    enc->maxThreads = (int)std::max(1u, std::thread::hardware_concurrency());
    enc->speed = std::clamp(speed, 1, 10);
    setupEncoderQuality(enc, quality, lossless);

    avifRWData data = AVIF_DATA_EMPTY;
    avifResult r = avifEncoderWrite(enc, image, &data);
    if (r == AVIF_RESULT_OK && data.data && data.size > 0)
        out.assign(data.data, data.data + data.size);
    else
        dbgPrint("[avif] encodeRGBA 失败: %s\n", avifResultToString(r));
    avifRWDataFree(&data);
    avifEncoderDestroy(enc);
    avifImageDestroy(image);
    return out;
}

std::vector<uint8_t> encodeAnimFrames(const std::vector<const uint8_t*>& frames,
                                      const std::vector<double>& durationsSec,
                                      int w, int h,
                                      int quality, bool lossless, int speed,
                                      int keyframeInterval) {
    std::vector<uint8_t> out;
    if (frames.empty() || frames.size() != durationsSec.size() || w <= 0 || h <= 0)
        return out;

    // #1586: 序列级alpha检测 — 任一帧含透明则全部帧强制分配alpha平面(序列一致性)
    bool seqHasAlpha = false;
    for (const uint8_t* f : frames) {
        const uint8_t* a = f + 3;
        for (size_t i = 0; i < (size_t)w * h; i++, a += 4) {
            if (a[0] != 255) { seqHasAlpha = true; break; }
        }
        if (seqHasAlpha) break;
    }

#ifdef _WIN32
    // #7268/#7285: AV1硬件编码自适应 — 硬编MFT优先(NVIDIA/Intel/AMD AV1 Encoder)
    // 无损模式不用硬编(硬编为有损NV12); Unknown(预热中)跳过不阻塞; 失败回退软编
    // #7431alpha: 硬编路径NV12无alpha通道(muxAvif无alpha辅助项) —
    // 帧含透明像素(任一alpha<255)时跳过硬编走软编, 否则透明通道丢失
    // (wagtail.ani光标动画保存fcp透明背景变黑即此因)
    if (!lossless && !seqHasAlpha && hwEncodeAvail() == HwAvail::Yes) {
        std::vector<uint8_t> hwOut;
        std::string herr;
        if (avifhw::hwEncodeAv1Frames(frames, durationsSec, w, h, quality, hwOut, &herr)) {
            dbgPrint("[avif] 动画编码: 硬件(MF AV1) %zu字节\n", hwOut.size());
            return hwOut;
        }
        dbgPrint("[avif] 硬编失败回退软编: %s\n", herr.c_str());
    }
#endif

    avifEncoder* enc = avifEncoderCreate();
    if (!enc) return out;
    enc->maxThreads = (int)std::max(1u, std::thread::hardware_concurrency());
    enc->speed = std::clamp(speed, 1, 10);
    enc->keyframeInterval = std::max(0, keyframeInterval);
    enc->timescale = 1000; // ms
    setupEncoderQuality(enc, quality, lossless);

    bool fail = false;
    for (size_t i = 0; i < frames.size() && !fail; i++) {
        // #1586: 序列一致性 — 任一帧有alpha则全部帧强制分配alpha平面
        avifImage* image = rgbaToAvifImage(frames[i], w, h, lossless, seqHasAlpha);
        if (!image) { fail = true; break; }
        uint64_t dur = (uint64_t)std::max(1.0, durationsSec[i] * 1000.0 + 0.5);
        // 序列编码: 全部帧用 AVIF_ADD_IMAGE_FLAG_NONE
        // (SINGLE 仅适用于单帧静态图, 序列尾帧使用会导致 Invalid argument)
        avifResult r = avifEncoderAddImage(enc, image, dur, AVIF_ADD_IMAGE_FLAG_NONE);
        avifImageDestroy(image);
        if (r != AVIF_RESULT_OK) {
            dbgPrint("[avif] encodeAnim 帧%zu失败: %s\n", i, avifResultToString(r));
            fail = true;
        }
    }
    if (!fail) {
        avifRWData data = AVIF_DATA_EMPTY;
        avifResult r = avifEncoderFinish(enc, &data);
        if (r == AVIF_RESULT_OK && data.data && data.size > 0)
            out.assign(data.data, data.data + data.size);
        else
            dbgPrint("[avif] encodeAnim finish 失败: %s\n", avifResultToString(r));
        avifRWDataFree(&data);
    }
    avifEncoderDestroy(enc);
    return out;
}

const char* versionString() {
    static const char* v = avifVersion();
    return v;
}

// ============================================================================
// #7314: AnimFrameStream — 流式逐帧解码(渐进播放管线)
// ============================================================================
struct AnimFrameStream::Impl {
    // 软解: libavif解码器驻留
    avifDecoder* dec = nullptr;
    // 硬解: MF AV1 MFT驻留 + 样本序列
#ifdef _WIN32
    bool useHw = false;
    bool hwInited = false;
    std::vector<std::pair<const uint8_t*, size_t>> frameSrcs; // 指向外部数据
    std::vector<double> frameDurs;
    size_t hwNext = 0;
    // Impl不拥有解码器实例的RAII复杂度 — 直接内嵌指针由open/析构管理
    void* hwDec = nullptr;      // MfAv1Decoder(前向隐藏)
    void* hwAlphaDec = nullptr; // MfAv1Decoder(alpha)
    int hwW = 0, hwH = 0;
    bool hwHasAlpha = false;
    std::vector<std::pair<const uint8_t*, size_t>> alphaSrcs;
#endif
    int count = 0;
    int delivered = 0;
    const uint8_t* data = nullptr; // 外部数据引用(生命周期由调用方保证)
    size_t size = 0;
};

AnimFrameStream::AnimFrameStream() = default;
AnimFrameStream::~AnimFrameStream() {
    if (m_impl) {
        if (m_impl->dec) avifDecoderDestroy(m_impl->dec);
#ifdef _WIN32
        // MfAv1Decoder析构(hidden类型, 调用释放函数)
        if (m_impl->hwDec) avifhw::releaseStreamDecoder(m_impl->hwDec);
        if (m_impl->hwAlphaDec) avifhw::releaseStreamDecoder(m_impl->hwAlphaDec);
#endif
        delete m_impl;
    }
}

bool AnimFrameStream::open(const uint8_t* data, size_t size, std::string* err,
                           bool forceSoftware) {
    if (!data || size < 12) { if (err) *err = "empty"; return false; }
    if (!isAvifData(data, size)) { if (err) *err = "not avif"; return false; }
    delete m_impl;
    m_impl = new Impl();
    m_impl->data = data;
    m_impl->size = size;

    // 帧数探测(轻量parse)
    int w = 0, h = 0;
    uint32_t fc = 0;
    if (probeSize(data, size, w, h, &fc))
        m_impl->count = (int)fc;

    // 硬解路径: MF MFT驻留式流(硬解可用且未强制软解时)
    // #1586: 含alpha的序列跳过硬解(MF AV1 MFT NV12输出无alpha通道)
#ifdef _WIN32
    if (!forceSoftware && hwDecodeAvail() == HwAvail::Yes && fc > 1 &&
        !avifHasAlphaTag(data, size)) {
        if (avifhw::streamDecoderOpen(data, size, m_impl->hwDec, m_impl->hwW,
                                      m_impl->hwH, m_impl->frameDurs,
                                      m_impl->frameSrcs, m_impl->alphaSrcs,
                                      m_impl->hwHasAlpha, m_impl->hwAlphaDec)) {
            m_impl->useHw = true;
            m_impl->hwInited = true;
            if (m_impl->count <= 0) m_impl->count = (int)m_impl->frameSrcs.size();
            return true;
        }
        // 硬解流打开失败 → 回退软解
        if (m_impl->hwDec) { avifhw::releaseStreamDecoder(m_impl->hwDec); m_impl->hwDec = nullptr; }
    }
#endif

    // 软解路径
    avifDecoder* dec = avifDecoderCreate();
    if (!dec) { if (err) *err = "create failed"; return false; }
    dec->maxThreads = decodeThreadCount();
    avifResult r = avifDecoderSetIOMemory(dec, data, size);
    if (r == AVIF_RESULT_OK) r = avifDecoderParse(dec);
    if (r != AVIF_RESULT_OK) {
        if (err) *err = std::string("parse: ") + avifResultToString(r);
        avifDecoderDestroy(dec);
        return false;
    }
    if (m_impl->count <= 0) m_impl->count = (int)dec->imageCount;
    m_impl->dec = dec;
    return true;
}

bool AnimFrameStream::next(AnimFrame& out) {
    if (!m_impl) return false;
#ifdef _WIN32
    if (m_impl->useHw) {
        return avifhw::streamDecoderNext(m_impl->hwDec, m_impl->hwAlphaDec,
                                         m_impl->hwW, m_impl->hwH,
                                         m_impl->frameDurs, m_impl->frameSrcs,
                                         m_impl->alphaSrcs, m_impl->hwHasAlpha,
                                         m_impl->hwNext, out.rgba, out.w, out.h,
                                         out.durationSec);
    }
#endif
    avifDecoder* dec = m_impl->dec;
    if (!dec) return false;
    avifResult r = avifDecoderNextImage(dec);
    if (r != AVIF_RESULT_OK) return false;
    avifImage* image = dec->image;
    avifRGBImage rgb;
    avifRGBImageSetDefaults(&rgb, image);
    rgb.format = AVIF_RGB_FORMAT_RGBA;
    rgb.chromaUpsampling = AVIF_CHROMA_UPSAMPLING_AUTOMATIC;
    rgb.maxThreads = dec->maxThreads;
    if (avifRGBImageAllocatePixels(&rgb) != AVIF_RESULT_OK) return false;
    bool ok = avifImageYUVToRGB(image, &rgb) == AVIF_RESULT_OK;
    if (ok) {
        out.rgba.assign(rgb.pixels, rgb.pixels + (size_t)rgb.width * rgb.height * 4);
        out.w = (int)rgb.width;
        out.h = (int)rgb.height;
        out.durationSec = dec->imageTiming.duration > 0 ? dec->imageTiming.duration : 0.1;
        m_impl->delivered++;
    }
    avifRGBImageFreePixels(&rgb);
    return ok;
}

int AnimFrameStream::frameCount() const { return m_impl ? m_impl->count : 0; }

} // namespace avifc
