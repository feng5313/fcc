#pragma once
#include <string>

struct GLFWwindow;

void initTestRunner(bool autoTest);
void setTestRunnerGLContext(GLFWwindow* ctx);
void runAutoTest(double curTime);
void runAutoTestPostRender(double curTime);
bool runShotMode(const std::string& shotOut);
