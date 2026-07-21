#pragma once
#include <string>

struct GLFWwindow;

void initTestRunner(bool autoTest);
void setTestRunnerGLContext(GLFWwindow* ctx);
void runAutoTest(double curTime);
void runAutoTestPostRender(double curTime); // DX11渲染后调用，检测GPU顶点
bool runShotMode(const std::string& shotOut);
