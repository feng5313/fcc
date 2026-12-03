#pragma once
// ============================================================================
// webm_facade.h — 主体侧 webm 功能门面
//
// webm 编解码/播放/音轨 由 plugins/fcc_webm_plugin.dll 提供。
// 本门面懒加载插件(exe旁 plugins/ 目录 + exe 同级), 成功后转发调用;
// 插件缺失时:
//   - 探测/解码返回 false → .webm 回落 MPV 视频路径(完整音视频)
//   - 编码返回 false(err="WebM插件未安装") → 保存/转换报错提示
//   - 播放器句柄方法安全空操作(isLoaded=false)
//
// 接口保持 webmc/audioc 命名空间形状(webm_player.cpp 等调用方直接使用),
// AudioTrig 收集(editor/image_save)保持原结构。
// ============================================================================
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace webmc {

bool isWebMData(const uint8_t* data, size_t size);
bool probeSize(const uint8_t* data, size_t size, int& outW, int& outH,
               uint32_t* outFrameCount = nullptr);
bool hasAudioTrack(const uint8_t* data, size_t size);

struct WebMAudioPackets {
    std::vector<std::vector<uint8_t>> packets;
    std::vector<uint8_t> opusHead;
    double startOffsetSec = 0.0;
};

struct WebMEncodeLoop {
    double totalDurationSec = 0.0;
};

bool encodeAnimFramesToWebM(const std::vector<const uint8_t*>& frames,
                            const std::vector<double>& durationsSec,
                            int w, int h, int quality,
                            std::vector<uint8_t>& out, std::string* err = nullptr,
                            const WebMAudioPackets* audio = nullptr,
                            const WebMEncodeLoop* loop = nullptr,
                            void (*progress)(float, void*) = nullptr,
                            void* progressUser = nullptr);

struct Av1TempUnit {
    const uint8_t* data = nullptr;
    size_t size = 0;
    bool isKey = false;
    double durationSec = 0.1;
};
// (muxAv1ObusToWebM/muxAv1OpusToWebM 为插件内部API, 主体无调用点, 不转发)

struct WebMFrame {
    std::vector<uint8_t> rgba;
    double durationSec = 0.1;
    int w = 0, h = 0;
};

bool decodeWebMFrames(const uint8_t* data, size_t size,
                      std::vector<WebMFrame>& outFrames,
                      std::string* err = nullptr);

const char* lastEncoderName();

// 插件可用性(懒加载探测; 探测本身一次)
bool pluginAvailable();

} // namespace webmc

namespace audioc {

// 主体侧仅保留混音触发收集结构 + 混音转发(实际解码/Opus编码在插件内)
struct AudioTrig {
    double startSec = 0.0;
    std::vector<uint8_t> data;
    std::string name;
    bool frameLevel = false;
    bool loopDefining = false;
    std::vector<int16_t> pcm48k; // 插件内部使用(主体恒空)
};

bool mixAudioToOpusTrack(std::vector<AudioTrig>& trigs, double animEndSec,
                         std::vector<std::vector<uint8_t>>& outPackets,
                         std::vector<uint8_t>& outOpusHead,
                         double& outTotalSec, std::string* err = nullptr);

// 同一时间轴规则混音, 直出 48kHz/2ch/16bit 交织 PCM(不编码) — MP4(AAC)导出用
// (#3001; 需插件 v3 mix_audio_pcm)
bool mixAudioToPcmTrack(std::vector<AudioTrig>& trigs, double animEndSec,
                        std::vector<int16_t>& outPcm48k, double& outTotalSec,
                        std::string* err = nullptr);

} // namespace audioc
