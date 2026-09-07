// ============================================================================
// fcc filmstrip-test — 预览条/设为封面端到端自测状态机
// #1797 E1: 原 main_dx11.cpp main() 内联状态机(240行)移出为独立翻译单元。
// 用法: fcc <视频目录> --filmstrip-test [--exit-sec N]
// ============================================================================
#pragma once

namespace filmstrip {

// 主循环每帧调用(仅 --filmstrip-test 时 enabled=true); 内部静态状态机,
// 全部检查完成后自行 fccForceExitNow
void frame(bool enabled, double curTime);

} // namespace filmstrip
