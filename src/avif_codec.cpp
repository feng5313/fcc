// ============================================================================
// avif_codec.cpp — AVIF/AV1 编解码封装实现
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

// ============================================================================
// 硬件检测 (Windows Media Foundation)
// ============================================================================
#ifdef _WIN32

struct HwState {
    std::atomic<int> decodeState{ (int)HwAvail::Unknown };
    std::atomic<int> encodeState{ (int)HwAvail::Unknown };
    char detector[128] = "";
    std::once_flag once;
};
static HwState s_hw;

// MFTEnumEx 按输入 subtype 枚举硬件 AV1 解码器
static bool detectMfDecoder() {
    // MFVideoFormat_AV1 = 'AV01' 四字符码 (不存在系统头常量则手工构造)
    // GUID: 00000000-0000-0010-8000-00AA00389B71 前缀 + FourCC AV01
    GUID av1Subtype = { 0x31305641, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71 } };
    MFT_REGISTER_TYPE_INFO inInfo = {};
    inInfo.guidMajorType = MFMediaType_Video;
    inInfo.guidSubtype = av1Subtype;
    IMFActivate** activates = nullptr;
    UINT32 count = 0;
    // MFT_ENUM_FLAG_HARDWARE = 4, MFT_ENUM_FLAG_SYNCMFT=1, ALL=0x3F... 仅硬件
    constexpr UINT32 kMftEnumHardware = 0x00000004;
    HRESULT hr = MFTEnumEx(MFT_CATEGORY_VIDEO_DECODER, kMftEnumHardware,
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

static void detectHwOnce() {
    std::call_once(s_hw.once, [] {
        s_hw.detector[0] = 0;
        bool mfReady = SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_LITE));
        bool dec = mfReady && detectMfDecoder();
        bool enc = mfReady && detectMfEncoder();
        if (mfReady) MFShutdown();
        s_hw.decodeState.store((int)(dec ? HwAvail::Yes : HwAvail::No));
        s_hw.encodeState.store((int)(enc ? HwAvail::Yes : HwAvail::No));
        dbgPrint("[avif] AV1硬件检测: decode=%s encode=%s (%s)\n",
                 dec ? "YES" : "no", enc ? "YES" : "no",
                 s_hw.detector[0] ? s_hw.detector : "none");
    });
}

HwAvail hwDecodeAvail() { detectHwOnce(); return (HwAvail)s_hw.decodeState.load(); }
HwAvail hwEncodeAvail() { detectHwOnce(); return (HwAvail)s_hw.encodeState.load(); }
const char* hwDetectorName() { detectHwOnce(); return s_hw.detector; }
void hwDetectRefresh() {
    s_hw.decodeState.store((int)HwAvail::Unknown);
    s_hw.encodeState.store((int)HwAvail::Unknown);
    // once_flag 不可重置 — 刷新通过进程内标记重跑（简单做法: 全新状态对象）
    // 实际实现: 直接重新检测并覆盖
    bool mfReady = SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_LITE));
    bool dec = mfReady && detectMfDecoder();
    bool enc = mfReady && detectMfEncoder();
    if (mfReady) MFShutdown();
    s_hw.decodeState.store((int)(dec ? HwAvail::Yes : HwAvail::No));
    s_hw.encodeState.store((int)(enc ? HwAvail::Yes : HwAvail::No));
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
    dec->maxThreads = (int)std::max(1u, std::thread::hardware_concurrency());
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
    dec->maxThreads = (int)std::max(1u, std::thread::hardware_concurrency());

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
                             std::vector<AnimFrame>& outFrames, std::string* err) {
    outFrames.clear();
    if (!data || size == 0) { if (err) *err = "empty input"; return false; }

#ifdef _WIN32
    if (hwDecodeAvail() == HwAvail::Yes) {
        std::vector<avifhw::HwFrame> hwf;
        std::string herr;
        if (avifhw::hwDecodeAv1Frames(data, size, hwf, &herr) && !hwf.empty()) {
            int n = (maxFrames > 0) ? std::min((int)hwf.size(), maxFrames)
                                    : (int)hwf.size();
            for (int i = 0; i < n; i++) {
                AnimFrame f;
                f.rgba = std::move(hwf[i].rgba);
                f.w = hwf[i].w;
                f.h = hwf[i].h;
                f.durationSec = 0.1; // 帧时长由fcp层stack.xml指定(硬解路径统一默认)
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
    dec->maxThreads = (int)std::max(1u, std::thread::hardware_concurrency());
    avifResult r = avifDecoderSetIOMemory(dec, data, size);
    if (r == AVIF_RESULT_OK) r = avifDecoderParse(dec);
    if (r != AVIF_RESULT_OK) {
        if (err) *err = std::string("parse: ") + avifResultToString(r);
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
            outFrames.push_back(std::move(f));
            n++;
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
static avifImage* rgbaToAvifImage(const uint8_t* rgba, int w, int h, bool lossless) {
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
    if (avifImageAllocatePlanes(image, AVIF_PLANES_YUV | AVIF_PLANES_A) != AVIF_RESULT_OK) {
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

#ifdef _WIN32
    // #7268/#7285: AV1硬件编码自适应 — 硬编MFT优先(NVIDIA/Intel/AMD AV1 Encoder)
    // 无损模式不用硬编(硬编为有损NV12); 失败自动回退软编
    if (!lossless && hwEncodeAvail() == HwAvail::Yes) {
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
        avifImage* image = rgbaToAvifImage(frames[i], w, h, lossless);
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

} // namespace avifc
