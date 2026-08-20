#pragma once
// ============================================================================
// avif_hw_mf.h — AVIF AV1 硬件编解码 (Media Foundation MFT)
// 定义在 avif_hw_mf.cpp, 仅 Windows; 其他平台空实现(调用方回退软解)
// ============================================================================
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace avifhw {

struct HwFrame {
    std::vector<uint8_t> rgba; // 已含alpha
    int w = 0, h = 0;
    double durationSec = 0.0;  // 帧时长(动画moov stts; 0=未知由调用方默认)
};

struct NV12View {
    std::vector<uint8_t> y;  // stride*h
    std::vector<uint8_t> uv; // stride*h/2 交错
    int w = 0, h = 0, stride = 0;
};

// AVIF字节 → RGBA帧序列(硬解; 失败返回false, 调用方回退libaom软解)
// maxFrames: >0=只解前N帧(渐进首帧秒开); 0=全部
// err: 诊断信息(可选)
// onFrame: 逐帧回调(可选; 每帧硬解完成即回调, 渐进播放管线即时交付).
//   回调返回false=中止解码(调用方abort场景); 帧rgba所有权归outFrames
bool hwDecodeAv1Frames(const uint8_t* data, size_t size,
                       std::vector<HwFrame>& outFrames,
                       std::string* err = nullptr, int maxFrames = 0,
                       bool (*onFrame)(int idx, const HwFrame&, void*) = nullptr,
                       void* userData = nullptr);

// ============================================================================
// #7314: 流式硬解器 — MFT解码器实例驻留, 逐帧feed/drain(渐进播放管线)
// (hwDecodeAv1Frames每调用一次都重init MFT~百ms, 28帧×init浪费秒级)
// ============================================================================
// 打开流: demux+init MFT+记录样本源(指向data, 调用方保证生命周期)
// decOut/hwW/hwH/durs/srcs/alphaSrcs/hasAlpha/alphaDec 均为出参/状态槽,
// 由调用方保存并在 streamDecoderNext 传入; 返回false=硬解不可用(回退软解)
bool streamDecoderOpen(const uint8_t* data, size_t size,
                       void*& decOut, int& hwW, int& hwH,
                       std::vector<double>& durs,
                       std::vector<std::pair<const uint8_t*, size_t>>& srcs,
                       std::vector<std::pair<const uint8_t*, size_t>>& alphaSrcs,
                       bool& hasAlpha, void*& alphaDec);
// 取下一帧: false=结束/失败
bool streamDecoderNext(void* dec, void* alphaDec, int w, int h,
                       const std::vector<double>& durs,
                       const std::vector<std::pair<const uint8_t*, size_t>>& srcs,
                       const std::vector<std::pair<const uint8_t*, size_t>>& alphaSrcs,
                       bool hasAlpha, size_t& nextIdx,
                       std::vector<uint8_t>& outRgba, int& outW, int& outH,
                       double& outDur);
// 释放解码器实例
void releaseStreamDecoder(void* dec);

// ============================================================================
// AV1 硬件编码 (MF AV1 Encoder MFT, 如NVIDIA AV1 Encoder)
// RGBA帧序列 → AVIF容器字节(自研muxer: ftyp/meta/iloc/iinf/iref/mdat)
// quality: 1-100(映射到 MFT 码率控制); 失败返回false(调用方回退软编)
// ============================================================================
bool hwEncodeAv1Frames(const std::vector<const uint8_t*>& frames,
                         const std::vector<double>& durationsSec,
                         int w, int h, int quality,
                         std::vector<uint8_t>& outAvif,
                         std::string* err = nullptr);

// ============================================================================
// #1561: AV1 硬件编码 — OBU temporal unit 输出 (WebM 容器复用)
// 输出逐帧 AV1 temporal unit + keyframe 标志(MFT样本 MFSampleExtension_CleanPoint)
// 帧 i ↔ 输出[i] 一一对应; 返回false=硬编不可用(调用方回退软编)
// gopFrames: >0=每gop帧强制keyframe(循环展开的周期seek点; 0=编码器默认)
// ============================================================================
struct Av1ObuFrame {
    std::vector<uint8_t> data;  // AV1 temporal unit (OBU序列)
    bool isKey = false;
};
bool hwEncodeAv1ToObu(const std::vector<const uint8_t*>& frames,
                      int w, int h, int quality,
                      std::vector<Av1ObuFrame>& outObus,
                      std::string* err = nullptr, int gopFrames = 0,
                      void (*progress)(float, void*) = nullptr,
                      void* progressUser = nullptr);

} // namespace avifhw
