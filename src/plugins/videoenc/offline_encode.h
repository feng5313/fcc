// ============================================================================
// offline_encode.h — 离线帧序列编码 (#3001: 编辑模式动画导出 MP4/H.264)
//
// 与录制会话(recorder_session)的区别:
//   - 无实时队列: 逐帧同步投递(等 NeedInput 许可), 零丢帧
//   - 音轨由宿主混音后传入(float 立体声交织), 不走 WASAPI
//   - 逐帧时长可变(时间轴 = durationsSec 累计), 阻塞一次性完成
// MF 管线在专用 MTA 线程内执行(宿主主线程是 STA, 与录制一致)。
// ============================================================================
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string>

#include "../fcc_videoenc_api.h"

namespace videoenc {

bool encodeOfflineFrames(const FccVideoEncOfflineCfg* cfg,
                         const uint8_t* const* frames, uint32_t frameCount,
                         const double* durationsSec,
                         void (*progress)(float, void*), void* progressUser,
                         std::string* err);

}  // namespace videoenc
