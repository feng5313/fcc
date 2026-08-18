#pragma once
// ============================================================================
// audio_codec.h — 音频解码/编码封装 (#1567)
//
// 1. decodeAudioToStereo48k: 任意音频文件字节(mp3/flac/wav/ogg/m4a...) →
//    48kHz 立体声 16bit 交错 PCM (Media Foundation SourceReader)
//    — WebM 音轨导出用(Opus 标准采样率 48k)
// 2. encodePcmToOpus: PCM16 立体声 → Opus 包序列 (libopus, 20ms/包)
// 3. buildOpusHead: Matroska A_OPUS CodecPrivate (OpusHead 19字节)
//
// 编译开关 FCC_HAS_OPUS: libopus 缺失时 Opus 编码接口返回失败(不阻断构建)
// ============================================================================
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace audioc {

// ============================================================================
// 音频解码: 音频文件字节 → 48kHz/2ch/16bit 交错 PCM
// 失败返回 false (err 填充诊断)。仅 Windows(Media Foundation); 其他平台恒 false
// nameHint: 元数据原文件名(可空) — 回退临时文件路径按扩展名选 MF handler
// ============================================================================
bool decodeAudioToStereo48k(const uint8_t* data, size_t size,
                            std::vector<int16_t>& outPcm, std::string* err = nullptr,
                            const char* nameHint = nullptr);

// ============================================================================
// Opus 编码: 48kHz/2ch/16bit PCM → Opus 包序列
// - 20ms/包 (960 samples @48k, WebM 标准)
// - bitrateBps: 0=默认(96k stereo); 有效范围 6k~510k
// - 输出 packets[i] = 第 i 个 Opus 包(字节);
//   preSkipSamples 填充 libopus 报告的预跳过样本数(OpusHead PreSkip字段)
// 失败返回 false
// ============================================================================
bool encodePcmToOpus(const int16_t* pcm, size_t frameCount, int bitrateBps,
                     std::vector<std::vector<uint8_t>>& packets,
                     uint16_t* preSkipSamples = nullptr,
                     std::string* err = nullptr);

// Matroska A_OPUS CodecPrivate = OpusHead (19字节)
// inputSampleRate=48000; preSkip 来自 encoder delay (通常 312 @ 48k)
std::vector<uint8_t> buildOpusHead(uint16_t preSkip);

// Opus 包时长(秒) — 20ms 固定
constexpr double kOpusPacketDurSec = 0.020;

} // namespace audioc
