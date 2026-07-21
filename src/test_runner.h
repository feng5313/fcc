#pragma once
#include <string>

void initTestRunner(bool testAll, bool autoTest, bool shotMode);
void runAutoTest(double curTime);
void runAutoTestPostRender(double curTime); // DX11渲染后调用，检测GPU顶点
bool runShotMode(const std::string& shotOut);
