#pragma once
#include <string>

struct GLFWwindow;

void initTestRunner(bool testAll, bool autoTest, bool shotMode);
void setTestRunnerGLContext(GLFWwindow* ctx);
void runAutoTest(double curTime);
bool runShotMode(const std::string& shotOut);
