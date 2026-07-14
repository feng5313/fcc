// ============================================================================
// test_runner.cpp — 测试框架
// ============================================================================
#include "test_runner.h"
#include "viewer.h"
#include "config.h"
#include "image_ops.h"
#include "image_list.h"
#include "video_player.h"
#include "texture_cache.h"
#include "log.h"
#include "gl_helpers.h"
#include "plugins/plugin_host.h"

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"

#include <cstdio>
#include <cstring>
#include <string>

#ifdef _WIN32
#include <windows.h>
#endif

// ============================================================================
// 内部状态
// ============================================================================
static bool s_autoTest = false;
static bool s_shotMode = false;
static int  s_shotWaitFrames = 0;

void initTestRunner(bool /*testAll*/, bool autoTest, bool shotMode) {
    s_autoTest = autoTest;
    s_shotMode = shotMode;
}

// ============================================================================
// --shot 模式
// ============================================================================
static std::string tempDir() {
    return std::string(std::getenv("TEMP") ? std::getenv("TEMP") : "/tmp");
}

bool runShotMode(const std::string& shotOut) {
    if (!s_shotMode || !g_viewer.dimsLoaded || !g_pixelBuffer) return false;
    int maxWait = (g_viewer.isVideo || g_viewer.isAnimatedGif) ? 30 : 0;
    if (s_shotWaitFrames < maxWait) { s_shotWaitFrames++; return false; }
    int w = g_fboW, h = g_fboH;
    std::string outFile = shotOut.empty() ? tempDir() + "\\icc_shot.png" : shotOut;
    std::vector<unsigned char> flipped(w * h * 4);
    for (int y = 0; y < h; y++)
        memcpy(flipped.data() + y * w * 4, g_pixelBuffer + (h - 1 - y) * w * 4, w * 4);
    stbi_write_png(outFile.c_str(), w, h, 4, flipped.data(), w * 4);
    dbgPrint("[截图] 已保存 %dx%d -> %s\n", w, h, outFile.c_str());
    return true;
}

// ============================================================================
// --auto-test: 插件加载验证
// ============================================================================
static int s_phase = 0;
static double s_startTime = 0;
static int s_pass = 0, s_fail = 0;

#define CHECK(cond, name) do { \
    if (cond) { s_pass++;  dbgPrint("[测试] ✅ %s\n", name); } \
    else      { s_fail++;  dbgPrint("[测试] ❌ %s\n", name); } \
} while(0)

void runAutoTest(double curTime) {
    if (!s_autoTest) return;
    auto& v = g_viewer;
    if (s_startTime == 0) s_startTime = curTime;
    double elapsed = curTime - s_startTime;

    if (elapsed > 30.0) {
        dbgPrint("\n[测试] 超时 通过:%d 失败:%d\n", s_pass, s_fail);
        v.shouldExit = true;
        return;
    }

    if (s_phase == 0) {
        dbgPrint("\n========== 插件测试 ==========\n");
        if (plugins().plugins().empty()) {
            if (elapsed > 10.0) { CHECK(false, "插件加载超时"); s_phase = 2; }
            return;
        }
        for (auto& p : plugins().plugins())
            dbgPrint("[测试] %s [%d] %s\n", p.name.c_str(), (int)p.category, p.initialized ? "OK" : "FAIL");
        CHECK(!plugins().plugins().empty(), "插件已加载");

        const auto* host = plugins().hostApi();
        CHECK(host != nullptr, "Host API可用");

        s_phase = 2;
    }

    if (s_phase == 2) {
        int total = s_pass + s_fail;
        dbgPrint("\n--- 测试结果 ---\n通过: %d/%d  失败: %d/%d  %s (%.1fs)\n",
                 s_pass, total, s_fail, total,
                 s_fail == 0 ? "✅" : "❌", elapsed);
        fflush(stderr);
        v.shouldExit = true;
    }
}

// ============================================================================
// 空实现
// ============================================================================
static bool s_testVideo = false;
void setTestVideoMode(bool enabled) { s_testVideo = enabled; }
bool runTestVideo(double) { return false; }

static bool s_testPng = false;
void setTestPngMode(bool enabled) { s_testPng = enabled; }
void runTestPng(double) {}
