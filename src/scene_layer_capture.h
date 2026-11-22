// ============================================================================
// scene_layer_capture.h — 进入图片编辑模式时的场景效果图层捕获 (#2826)
// ----------------------------------------------------------------------------
// 用户触发"编辑图片"后, 在 DX 场景渲染段末尾(Present前)做一轮分离渲染:
// 天空 / 2D水面 / 海洋 / 各粒子发射器(含FS全屏系统) 逐元素单独渲染并回读,
// 差分提取元素贡献像素(直通RGBA), 交由编辑器按渲染深度建独立图层:
//   底→顶: 天空 → 水面 → 海洋 → 主系统粒子(发射器posZ降序) → FS粒子
// 图层命名: 天空/海洋/水面/<粒子面板同款i18n名>; 已有重名图层由编辑器覆盖。
// 时序: renderer.cpp 消费 g_pendingEnterEditor 时 requestCapture() 推迟
// enterEditor; 本帧渲染段末尾 runCaptureIfRequested() 完成捕获+恢复主RT
// 后 enterEditor(下一帧 renderFrame 渲染编辑器UI, 无闪烁)。
// ============================================================================
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace scenelayer {

// 单个捕获图层: 屏幕域(RT尺寸)直通RGBA8, 顶行在前
struct CapturedLayer {
    std::string name;            // 天空/海洋/水面/<粒子名>
    std::vector<uint8_t> rgba;   // 直通RGBA8 (RT宽×高×4)
};

// 渲染线程请求(renderer.cpp 消费 g_pendingEnterEditor 时调用):
// 记录编辑器源路径, 本帧渲染段末尾执行捕获
void requestCapture(const std::string& editorPath);

bool hasPendingCapture();

// DX 场景渲染段末尾(Present前, 主线程渲染上下文)调用:
// 执行分离渲染+回读 → editor::setPendingSceneLayers() → enterEditor(path)。
// 无任何效果层时直接 enterEditor(保持旧行为)。
void runCaptureIfRequested();

}  // namespace scenelayer
