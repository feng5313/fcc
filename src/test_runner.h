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

// auto-test渲染请求: test_runner设置, main_dx11在GL上下文中执行
struct AutoTestRenderRequest {
    bool valid = false;
    int type = 0;
    int texIdx = 0;
    float hue = 0;
    float lit = 0.5f;
    float size = 20.0f;
};
AutoTestRenderRequest autoTestGetRenderRequest();
void autoTestNotifyRendered();

