// ============================================================================
// fcc auto-test runner — --auto-test 主循环测试状态机
// #1797 A3(#1788报告P0-1): 原 main_dx11.cpp main() 内联 ~2050 行测试状态机
// (watchdog / phase0 粒子就绪等待 / phase1 渲染+分析+退出)整体移出为独立
// 翻译单元。main 主循环每帧调用 autoTestRunner::frame() (仅 --auto-test 时);
// 全部用例完成后自行 fccForceExitNow(0)。
// ============================================================================
#pragma once

struct GLFWwindow;

namespace autoTestRunner {

// 每帧上下文(主循环侧填充; 零成员成本, 按值传递)
struct FrameCtx {
  bool particleReady = false;   // 粒子系统就绪(s_particleInitDone && s_partFinishStage>=4 && glParticleCtx && g_particleUI)
  GLFWwindow *glParticleCtx = nullptr; // GL 粒子上下文(渲染需要 make current)
  int timeoutSec = 5;           // --auto-test-timeout (watchdog 秒数)
};

// 主循环每帧调用(仅 autoTest 时); 内部静态状态机驱动全部测试用例
void frame(const FrameCtx &ctx);

} // namespace autoTestRunner
