#pragma once
#include <string>
#include <cstdint>

struct GLFWwindow;

void initTestRunner(bool autoTest);
void setTestRunnerGLContext(GLFWwindow* ctx);
void runAutoTest(double curTime);
void runAutoTestPostRender(double curTime);
bool runShotMode(const std::string& shotOut);

// auto-test诊断接口: 设置粒子FBO回读buffer供分析
void setParticleDiagBuffer(const uint8_t* buf, int w, int h);

