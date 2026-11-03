#pragma once
// ============================================================================
// webm_codec.h — WebM(AV1) 编解码封装 (libwebm + libaom + MF AV1硬编)
//
// 功能:
// - RGBA 帧序列 → WebM 容器 (AV1 码流; 硬编优先 MF AV1 Encoder MFT,
//   回退 libaom 软编 — 符号来自 avif_static 合并库, 零新增依赖)
// - WebM(AV1) → RGBA 帧序列解码 (mkvparser demux + libaom 软解)
// - WebM 容器探测 (EBML 头 + DocType=webm)
//
// 容器规格: WebM (EBML DocType "webm"), V_AV1 track:
// - CodecPrivate = AV1 sequence header OBU (Matroska AV1 mapping 必需)
// - Colour 标签: BT.709 matrix/primaries/transfer + limited/full range
// - 逐帧 BlockDuration (SimpleBlock→BlockGroup 变长帧时长)
// ============================================================================
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace webmc {

// ============================================================================
// 探测: 字节是否为 WebM 容器 (EBML 头 + DocType "webm"/"matroska")
// ============================================================================
bool isWebMData(const uint8_t* data, size_t size);

// 探测容器内视频轨尺寸/帧数 (轻量parse; 返回false=非webm/无视频轨)
bool probeSize(const uint8_t* data, size_t size, int& outW, int& outH,
               uint32_t* outFrameCount = nullptr);

// 探测容器是否含音频轨 (mkvparser遍历Tracks查kAudio; 非webm返回false)
// 用于智能路由: 有音轨→MPV完整音视频, 无音轨→内置看图播放器
bool hasAudioTrack(const uint8_t* data, size_t size);

// ============================================================================
// WebM 音轨 (A_OPUS)
// packets: Opus 包序列(20ms/包, 48kHz stereo); opusHead: CodecPrivate(19B OpusHead)
// ============================================================================
struct WebMAudioPackets {
    std::vector<std::vector<uint8_t>> packets;  // Opus 包(字节)
    std::vector<uint8_t> opusHead;              // OpusHead (CodecPrivate)
    double startOffsetSec = 0.0;                // 首包时间轴偏移(≥0)
};

// ============================================================================
// 循环展开 — 编码器只编码基础帧序列(1个周期), muxer按周期复用已编码
// TU展开时间轴到 totalDurationSec (尾帧截齐); 437周期只编码28帧(26分钟→秒级)
// ============================================================================
struct WebMEncodeLoop {
    double totalDurationSec = 0.0; // 展开总时长(秒); 0/≤基础时长=不循环
};

// ============================================================================
// 动画编码: 多帧 RGBA → WebM(AV1)
// frames/durations 帧数必须一致; durations 单位秒 (>0)
// quality: 1-100 (映射到码率; 与 avifc::encodeAnimFrames 同启发式)
// audio: 可选 Opus 音轨; 非 null 时编码失败返回 false(不静默丢音轨)
// loop: 可选循环展开; 非 null 且 totalDurationSec>基础时长时生效:
//       只编码基础帧序列, muxer复用TU周期展开(视觉等价, 编码量N倍降)
// progress: 可选进度回调(0~1, 编码阶段映射到[0,0.9], mux由本函数补0.95)
// 返回 false = 编码失败 (err 填充诊断)
// 路径: hwEncodeAvail()==Yes → MF AV1硬编(NV12) → 失败回退 libaom 软编
// ============================================================================
bool encodeAnimFramesToWebM(const std::vector<const uint8_t*>& frames,
                            const std::vector<double>& durationsSec,
                            int w, int h, int quality,
                            std::vector<uint8_t>& out, std::string* err = nullptr,
                            const WebMAudioPackets* audio = nullptr,
                            const WebMEncodeLoop* loop = nullptr,
                            void (*progress)(float, void*) = nullptr,
                            void* progressUser = nullptr);

// 单帧(静态图) → WebM: 1帧AV1视频
bool encodeStaticToWebM(const uint8_t* rgba, int w, int h, int quality,
                        std::vector<uint8_t>& out, std::string* err = nullptr);

// ============================================================================
// 低层: 已编码 AV1 OBU temporal unit 序列 → WebM 容器 (muxer)
// TU = 一个 temporal unit (可含 seq header/frame/tile group OBU)
// fullRange: 色彩范围标签 (软编full-range YUV=true, 硬编NV12 limited=false)
// ============================================================================
struct Av1TempUnit {
    const uint8_t* data = nullptr;
    size_t size = 0;
    bool isKey = false;
    double durationSec = 0.1;
};

bool muxAv1ObusToWebM(const std::vector<Av1TempUnit>& tus,
                      int w, int h, bool fullRange,
                      std::vector<uint8_t>& out, std::string* err = nullptr);

// AV1 TU 序列 + Opus 包序列 → WebM(视频+音频双轨, 时间戳归并写cluster)
// 音频失败(如 libopus 缺失)返回 false — 不静默丢音轨
bool muxAv1OpusToWebM(const std::vector<Av1TempUnit>& tus,
                      int w, int h, bool fullRange,
                      const WebMAudioPackets& audio,
                      std::vector<uint8_t>& out, std::string* err = nullptr);

// ============================================================================
// 解码: WebM(AV1) → RGBA 帧序列 (mkvparser + libaom 软解)
// ============================================================================
struct WebMFrame {
    std::vector<uint8_t> rgba;   // 合成RGBA帧
    double durationSec = 0.1;    // 本帧时长(秒)
    int w = 0, h = 0;            // 帧尺寸(=视频轨尺寸)
};

bool decodeWebMFrames(const uint8_t* data, size_t size,
                      std::vector<WebMFrame>& outFrames,
                      std::string* err = nullptr);

// 渐进式解码(#2567): 逐帧回调 sink(frameIdx 从 0 起)。sink 返回 false
// 中止剩余解码(播放器首帧即显后由后台按需续解)。被 sink 中止不算失败,
// 返回 true; 解析/解码失败返回 false(err 填充)。
bool decodeWebMFramesProgressive(
    const uint8_t* data, size_t size,
    const std::function<bool(WebMFrame&&, int frameIdx)>& sink,
    std::string* err = nullptr);

// 最近一次编码使用的后端描述 (诊断日志/自测: "hw-mf-av1" / "aom-sw")
const char* lastEncoderName();

} // namespace webmc
