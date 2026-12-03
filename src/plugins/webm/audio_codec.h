#pragma once
// ============================================================================
// audio_codec.h — 音频解码/编码封装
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

// ============================================================================
// WebM 音轨时间轴混音器 — 统一"循环动画/截断音轨"语义
//
// AudioTrig: 一条音频触发(已解码的条目字节+触发时刻)
//   - frameLevel=true: 帧级条目 — 循环模式下每个动画周期重新触发
//   - loopDefining=true: 条目名以'*'开头的文件级条目 — 定义总时长(循环动画)
//
// 时长规则:
//   存在loopDefining条目 → 以音轨时长为准, 动画帧序列循环(周期=动画总长),
//     帧级条目每周期重触发, 文件级条目仅首周期触发一次
//   否则 → 以动画时长为准, 全部音频在动画末尾截断
// ============================================================================
struct AudioTrig {
    double startSec = 0.0;      // 首次触发时刻
    std::vector<uint8_t> data;  // 音频文件字节(解码用)
    std::string name;           // 原文件名(临时文件扩展名提示)
    bool frameLevel = false;    // 帧级条目(循环时每周期重触发)
    bool loopDefining = false;  // '*'前缀文件级条目(定义总时长=循环动画)
    // 内部解码缓存(mixAudioToOpusTrack就地填充; 调用方勿动)
    std::vector<int16_t> pcm48k;
};

// outPackets/outOpusHead 填充; 失败返回 false (err 填充诊断)
// animEndSec: 动画时长(秒, 一个循环周期)
bool mixAudioToOpusTrack(std::vector<AudioTrig>& trigs, double animEndSec,
                         std::vector<std::vector<uint8_t>>& outPackets,
                         std::vector<uint8_t>& outOpusHead,
                         double& outTotalSec, std::string* err = nullptr);

// 同一时间轴混音, 输出 48kHz/2ch/16bit 交织 PCM(不编码) — MP4(AAC)导出用,
// 编码由封装器(MF sink writer)完成; 时长规则与 Opus 路径完全一致。
bool mixAudioToPcmTrack(std::vector<AudioTrig>& trigs, double animEndSec,
                        std::vector<int16_t>& outPcm48k, double& outTotalSec,
                        std::string* err = nullptr);

// Opus 包时长(秒) — 20ms 固定
constexpr double kOpusPacketDurSec = 0.020;

} // namespace audioc
