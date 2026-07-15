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
    // Sample center region proportional to displayed image area
    // to handle small covers (e.g. 432x432 icc.png on 4K screen)
    auto& v = g_viewer;
    int cx = w / 2, cy = h / 2;
    int halfW = w / 5, halfH = h / 5; // default: center 60%
    if (v.baseW > 0 && v.baseH > 0 && v.scale > 0) {
        float dispW = v.baseW * v.scale;
        float dispH = v.baseH * v.scale;
        halfW = (int)std::min((float)w / 5, dispW * 0.4f);
        halfH = (int)std::min((float)h / 5, dispH * 0.4f);
        if (halfW < 4) halfW = 4;
        if (halfH < 4) halfH = 4;
    }
    int x0 = cx - halfW, x1 = cx + halfW;
    int y0 = cy - halfH, y1 = cy + halfH;
    long long sum = 0;
    int cnt = 0;
    for (int y = y0; y < y1; y += 2) {
        for (int x = x0; x < x1; x += 2) {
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
        CHECK(!plugins().isDisplayOverridden(), "no override at default");
        if (g_pixelBuffer && g_fboW > 0) {
            CHECK(fboHasContent(g_pixelBuffer, g_fboW, g_fboH), "FBO content at default");
        }

        // Verify: width=1280, height follows cover aspect ratio
        CHECK(v.baseW > 0 && v.baseH > 0, "has display size");
        if (v.currentTexW > 0 && v.currentTexH > 0 && v.baseW > 0 && v.baseH > 0) {
            float texAR = (float)v.currentTexW / (float)v.currentTexH;
            float baseAR = v.baseW / v.baseH;
            float arDiff = std::abs(texAR - baseAR) / std::max(texAR, baseAR);
            char arMsg[256];
            snprintf(arMsg, sizeof(arMsg),
                     "default aspect ratio OK (tex %.3f vs base %.3f, diff=%.4f)",
                     texAR, baseAR, arDiff);
            CHECK(arDiff < 0.02f, arMsg);
        }
        dbgPrint("[test] default texW=%d texH=%d baseW=%.1f baseH=%.1f\n",
                 v.currentTexW, v.currentTexH, v.baseW, v.baseH);
        // Record width (must not change on cover switch)
        s_refBaseW = v.baseW;

        // Navigate to cover #1
        dbgPrint("\n[test] --- navigate to cover #1 ---\n");
        v.videoPlayer->musicCoverNavigate(1);
        v.needsUpdate = true;
        s_phase = 3;
        s_startTime = curTime;
        return;
    }

    // Phase 3: Verify override active + width unchanged + correct aspect ratio
    if (s_phase == 3) {
        if (elapsed < 0.5) return;

        CHECK(plugins().isDisplayOverridden(), "override active #1");
        if (g_pixelBuffer && g_fboW > 0) {
            CHECK(fboHasContent(g_pixelBuffer, g_fboW, g_fboH), "FBO content #1");
        } else {
            CHECK(false, "FBO pixels #1");
        }

        // Width must NOT change on cover switch
        CHECK(v.baseW == s_refBaseW, "width unchanged on switch");
        // Height follows new cover aspect ratio
        if (v.currentTexW > 0 && v.currentTexH > 0 && v.baseW > 0 && v.baseH > 0) {
            float texAR = (float)v.currentTexW / (float)v.currentTexH;
            float baseAR = v.baseW / v.baseH;
            float arDiff = std::abs(texAR - baseAR) / std::max(texAR, baseAR);
            char arMsg[256];
            snprintf(arMsg, sizeof(arMsg),
                     "cover#1 aspect ratio OK (tex %.3f vs base %.3f, diff=%.4f)",
                     texAR, baseAR, arDiff);
            CHECK(arDiff < 0.02f, arMsg);
        }
        dbgPrint("[test] cover#1 texW=%d texH=%d baseW=%.1f baseH=%.1f (refW=%.1f)\n",
                 v.currentTexW, v.currentTexH, v.baseW, v.baseH, s_refBaseW);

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
