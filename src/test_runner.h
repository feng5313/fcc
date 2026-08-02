#pragma once
#include <string>
#include <cstdint>

struct GLFWwindow;

// ============================================================================
// --auto-test: 棉花白云粒子质量分析
//
// 测试目标:
//   1. 渲染棉花白云单粒子 (type=11, texIdx=117=CottonCloud)
//   2. 像素级分析粒子形状 (大团聚合 vs 椭球 vs 乱抹布)
//   3. 阴影分布分析 (横条纹检测、上边界硬度)
//   4. 参数敏感性测试 (密度/体积/变化速度/光照方向)
//   5. 输出详细log + 保存BMP
//
// 用法: fcc.exe --auto-test
// ============================================================================

void initTestRunner(bool autoTest);
void runAutoTest(double curTime);
void runAutoTestPostRender(double curTime);

// Screenshot mode: save FBO to BMP file
bool runShotMode(const std::string& shotOut);
