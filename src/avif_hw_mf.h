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
// err: 诊断信息(可选)
bool hwDecodeAv1Frames(const uint8_t* data, size_t size,
                       std::vector<HwFrame>& outFrames,
                       std::string* err = nullptr);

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

} // namespace avifhw
