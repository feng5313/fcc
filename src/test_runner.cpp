// ============================================================================
// test_runner.cpp — Auto-upscale test (plugin self-contained)
//
// Test flow:
//   1. Open image (e.g. d:\downloads\coins2.png, 128x128)
//   2. Wait for Python plugin to auto-upscale via display override
//   3. Verify display override is active (image was upscaled)
//   4. Exit within 3 seconds
//
// Usage: icc --auto-test d:\downloads\coins2.png
// ============================================================================
#include "test_runner.h"
#include "viewer.h"
#include "image_ops.h"
#include "gl_helpers.h"
#include "plugins/plugin_host.h"
#include "log.h"

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

// ============================================================================
// Internal state
// ============================================================================
static bool s_autoTest = false;
static bool s_shotMode = false;
static int  s_shotWaitFrames = 0;

void initTestRunner(bool /*testAll*/, bool autoTest, bool shotMode) {
    s_autoTest = autoTest;
    s_shotMode = shotMode;
}

// ============================================================================
// --shot mode (screenshot, not a test)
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
// --auto-test: verify display override activates (plugin auto-upscale)
// ============================================================================
static const double TIMEOUT = 3.0;

static int    s_phase = 0;
static double s_startTime = 0;
static int    s_pass = 0, s_fail = 0;
static int    s_origW = 0, s_origH = 0;

#define CHECK(cond, name) do { \
    if (cond) { s_pass++;  dbgPrint("[测试] OK   %s\n", name); } \
    else      { s_fail++;  dbgPrint("[测试] FAIL %s\n", name); } \
} while(0)

void runAutoTest(double curTime) {
    if (!s_autoTest) return;
    auto& v = g_viewer;
    if (s_startTime == 0) s_startTime = curTime;
    double elapsed = curTime - s_startTime;

    // Global timeout
    if (elapsed > TIMEOUT) {
        dbgPrint("\n[测试] === 超时退出 phase=%d pass:%d fail:%d (%.1fs)\n",
                 s_phase, s_pass, s_fail, elapsed);
        fflush(stderr);
        v.shouldExit = true;
        return;
    }

    // ---- Phase 0: Wait for image to load ----
    if (s_phase == 0) {
        if (!v.dimsLoaded || v.currentTexW == 0) return;

        dbgPrint("\n========== Auto-Upscale 测试 ==========\n");
        dbgPrint("[测试] 图片: %s\n", v.currentSource.c_str());
        dbgPrint("[测试] 尺寸: %dx%d\n", v.currentNaturalW, v.currentNaturalH);

        s_origW = v.currentNaturalW;
        s_origH = v.currentNaturalH;

        bool isSmall = (s_origW < 256 || s_origH < 256);
        CHECK(isSmall, "图片尺寸 < 256x256");

        s_phase = 1;
        return;
    }

    // ---- Phase 1: Wait for display override (plugin processes image) ----
    if (s_phase == 1) {
        bool overridden = plugins().isDisplayOverridden();
        if (overridden) {
            int ovrW = 0, ovrH = 0;
            auto* px = plugins().displayOverridePixels(&ovrW, &ovrH);
            dbgPrint("[测试] Display override 激活! %dx%d (原始 %dx%d)\n",
                     ovrW, ovrH, s_origW, s_origH);

            CHECK(ovrW >= 256 && ovrH >= 256, "放大后尺寸 >= 256x256");
            CHECK(ovrW > s_origW, "放大后宽度 > 原始");
            CHECK(ovrH > s_origH, "放大后高度 > 原始");

            s_phase = 99;
            return;
        }
        return;  // still waiting
    }

    // ---- Phase 99: Results and exit ----
    if (s_phase == 99) {
        int total = s_pass + s_fail;
        dbgPrint("\n========== 测试结果 ==========\n");
        dbgPrint("通过: %d/%d  失败: %d/%d  %s (%.1fs)\n",
                 s_pass, total, s_fail, total,
                 s_fail == 0 ? "ALL PASS" : "HAS FAILURES", elapsed);
        dbgPrint("==============================\n\n");
        fflush(stderr);
        v.shouldExit = true;
        s_phase = 100;
    }
}
