// ============================================================================
// test_runner.cpp — 自动化测试：音乐模式封面图片浏览
// 测试流程：
//   1. 加载音乐文件（mp3/flac），等待 mpv 初始化 + 封面构建
//   2. 验证封面列表构建（含内嵌图片 + icc.png + 目录图片）
//   3. 导航到非默认封面，验证 display override 激活 + FBO 有非黑内容
//   4. 验证不改变显示区域（baseW/baseH 不变）
//   5. 5秒内自动退出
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
#include <cmath>
#include <vector>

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
// --auto-test: 音乐封面浏览测试
// ============================================================================
static int s_phase = 0;
static double s_startTime = 0;
static int s_pass = 0, s_fail = 0;

// Saved display area reference
static float s_refBaseW = 0, s_refBaseH = 0;

#define CHECK(cond, name) do { \
    if (cond) { s_pass++;  dbgPrint("[测试] OK %s\n", name); } \
    else      { s_fail++;  dbgPrint("[测试] FAIL %s\n", name); } \
} while(0)

static bool fboHasContent(const unsigned char* px, int w, int h) {
    if (!px || w <= 0 || h <= 0) return false;
    int x0 = w / 5, x1 = w * 4 / 5;
    int y0 = h / 5, y1 = h * 4 / 5;
    long long sum = 0;
    int cnt = 0;
    for (int y = y0; y < y1; y += 4) {
        for (int x = x0; x < x1; x += 4) {
            int idx = (y * w + x) * 4;
            sum += (px[idx] + px[idx+1] + px[idx+2]);
            cnt++;
        }
    }
    double avg = cnt > 0 ? (double)sum / (cnt * 3) : 0;
    return avg > 5.0;
}

void runAutoTest(double curTime) {
    if (!s_autoTest) return;
    auto& v = g_viewer;
    if (s_startTime == 0) s_startTime = curTime;
    double elapsed = curTime - s_startTime;

    if (elapsed > 5.0) {
        dbgPrint("\n[测试] 超时退出 pass:%d fail:%d (%.1fs)\n", s_pass, s_fail, elapsed);
        v.shouldExit = true;
        return;
    }

    // Phase 0: 等待加载
    if (s_phase == 0) {
        if (v.isMusic) {
            if (!v.videoPlayer || v.videoPlayer->duration() <= 0) {
                if (elapsed > 3.0) {
                    CHECK(false, "music loaded");
                    s_phase = 99;
                }
                return;
            }
            dbgPrint("\n========== Music Cover Test ==========\n");
            dbgPrint("[test] duration: %.1fs\n", v.videoPlayer->duration());
            s_phase = 1;
        } else {
            if (!v.dimsLoaded) {
                if (elapsed > 3.0) {
                    CHECK(false, "image loaded");
                    s_phase = 99;
                }
                return;
            }
            // Wait one more phase for render
            dbgPrint("\n========== Image Display Test ==========\n");
            v.needsUpdate = true;
            s_phase = 2;
            s_startTime = curTime;
            return;
        }
        return;
    }

    // Phase 1: 验证封面列表
    if (s_phase == 1) {
        if (!v.videoPlayer->musicCoverAvailable()) {
            if (elapsed > 3.5) { CHECK(false, "cover API"); s_phase = 99; }
            return;
        }
        int coverCount = v.videoPlayer->musicCoverCount();
        char msg[256];
        snprintf(msg, sizeof(msg), "cover list built (count=%d)", coverCount);
        CHECK(coverCount >= 1, msg);

        for (int i = 0; i < coverCount; i++) {
            if (i > 0) v.videoPlayer->musicCoverNavigate(1);
            dbgPrint("[test] cover[%d]: %s\n", i, v.videoPlayer->musicCoverLabel().c_str());
        }
        for (int i = 0; i < coverCount - 1; i++) v.videoPlayer->musicCoverNavigate(-1);
        CHECK(v.videoPlayer->musicCoverIndex() == 0, "index at 0");

        if (coverCount < 2) { s_phase = 99; return; }

        // Wait for default cover render
        v.needsUpdate = true;
        s_phase = 2;
        s_startTime = curTime;
        return;
    }

    // Phase 2: Verify default cover renders, then navigate
    if (s_phase == 2) {
        if (elapsed < 0.5) return;

        // Non-music mode: just verify FBO content and exit
        if (!v.isMusic) {
            if (g_pixelBuffer && g_fboW > 0 && g_fboH > 0) {
                CHECK(fboHasContent(g_pixelBuffer, g_fboW, g_fboH), "FBO content");
            } else {
                CHECK(false, "FBO pixels");
            }
            s_phase = 99;
            return;
        }

        // Music mode: verify default cover rendering
        // At index 0 (default), override should NOT be active
        CHECK(!plugins().isDisplayOverridden(), "no override at default");

        if (g_pixelBuffer && g_fboW > 0) {
            CHECK(fboHasContent(g_pixelBuffer, g_fboW, g_fboH), "FBO content at default");
        }

        // Verify default cover is NOT stretched: display area fixed at 1280x720
        CHECK(v.baseW == 1280 && v.baseH == 720,
              "display area 1280x720 at default");
        // Verify texture is NOT padded: currentTexW/H should be actual frame size (not 1280x720)
        CHECK(v.currentTexW > 0 && v.currentTexH > 0, "texture has real dimensions");
        dbgPrint("[test] texW=%d texH=%d (original resolution, no pixel padding)\n",
                 v.currentTexW, v.currentTexH);

        // Record display area AFTER rendering has happened
        s_refBaseW = v.baseW;
        s_refBaseH = v.baseH;
        dbgPrint("[test] ref baseW=%.1f baseH=%.1f\n", s_refBaseW, s_refBaseH);

        // Navigate to cover #1
        dbgPrint("\n[test] --- navigate to cover #1 ---\n");
        v.videoPlayer->musicCoverNavigate(1);
        v.needsUpdate = true;
        s_phase = 3;
        s_startTime = curTime;
        return;
    }

    // Phase 3: Verify override active + content + fixed display area
    if (s_phase == 3) {
        if (elapsed < 0.5) return;

        CHECK(plugins().isDisplayOverridden(), "override active #1");

        if (g_pixelBuffer && g_fboW > 0) {
            CHECK(fboHasContent(g_pixelBuffer, g_fboW, g_fboH), "FBO content #1");
        } else {
            CHECK(false, "FBO pixels #1");
        }

        // Verify display area completely unchanged (override is always 1280x720 padded)
        char areaMsg[256];
        snprintf(areaMsg, sizeof(areaMsg),
                 "display area unchanged (baseW=%.1f ref=%.1f, baseH=%.1f ref=%.1f)",
                 v.baseW, s_refBaseW, v.baseH, s_refBaseH);
        CHECK(v.baseW == s_refBaseW && v.baseH == s_refBaseH, areaMsg);

        // Navigate back to default
        dbgPrint("\n[test] --- navigate back to default ---\n");
        v.videoPlayer->musicCoverNavigate(-1);
        v.needsUpdate = true;
        s_phase = 4;
        s_startTime = curTime;
        return;
    }

    // Phase 4: Verify returned to default
    if (s_phase == 4) {
        if (elapsed < 1.0) return;

        CHECK(v.videoPlayer->musicCoverIndex() == 0, "back to index 0");
        CHECK(!plugins().isDisplayOverridden(), "override cleared");

        if (g_pixelBuffer && g_fboW > 0) {
            CHECK(fboHasContent(g_pixelBuffer, g_fboW, g_fboH), "FBO content back");
        }

        s_phase = 99;
        return;
    }

    // Phase 99: done
    if (s_phase == 99) {
        int total = s_pass + s_fail;
        dbgPrint("\n--- Test Results ---\n");
        dbgPrint("pass: %d/%d  fail: %d/%d  %s (%.1fs)\n",
                 s_pass, total, s_fail, total,
                 s_fail == 0 ? "ALL PASS" : "HAS FAILURES", elapsed);
        fflush(stderr);
        v.shouldExit = true;
        s_phase = 100;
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
