#pragma once
// ============================================================================
// videoenc_facade.h — 主体侧视频编码门面 (#3001)
//
// 硬件视频编码(H.264/HEVC/AV1, MF MFT) + MP4/WebM 封装由
// plugins/fcc_videoenc_plugin.dll 提供(录屏 capture_recorder 同源)。
// 本门面懒加载同一 DLL 并转发离线帧序列编码; 插件缺失时返回 false + 诊断,
// 由调用方提示(不猜测、不兜底)。
// ============================================================================
#include <cstdint>
#include <string>
#include <vector>

namespace venc {

bool pluginAvailable();

// 编码器可用性探测(codec: 0=H.264 1=HEVC 2=AV1); name 输出编码器友好名(可空)
bool encoderAvailable(int codec, std::string* name = nullptr);

// RGBA 帧序列 → MP4(H.264/HEVC, alpha 丢弃→黑底)。
// frames: 每帧 w*h*4 紧凑 RGBA; durationsSec: 逐帧时长(秒, >0)。
// pcmFloat: 可选音轨(float 立体声交织, sampleRate>0), MP4 内封装为 AAC。
// progress: 0~1 回报(调用线程内同步推进)。失败返回 false, err 填诊断。
bool encodeAnimFrames(const std::vector<const uint8_t*>& frames,
                      const std::vector<double>& durationsSec, int w, int h,
                      int quality, int codec,
                      const std::vector<float>& pcmFloat, int sampleRate,
                      const std::string& pathUtf8, std::string* err,
                      void (*progress)(float, void*) = nullptr,
                      void* progressUser = nullptr);

} // namespace venc
