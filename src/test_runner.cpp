// ============================================================================
// test_runner.cpp — 自动化测试：音乐模式内嵌封面加载可靠性
// 测试流程：
//   1. 加载音乐文件，等待mpv初始化+封面列表构建
//   2. 验证默认显示的是内嵌封面而非icc.png（通过宽高比/像素对比）
//   3. FBO内部验证显示正确性
//   4. 5秒内自动退出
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
// --auto-test: 音乐内嵌封面加载测试
// ============================================================================
static int s_phase = 0;
static double s_startTime = 0;
static int s_pass = 0, s_fail = 0;

#define CHECK(cond, name) do { \
    if (cond) { s_pass++;  dbgPrint("[测试] OK %s\n", name); } \
    else      { s_fail++;  dbgPrint("[测试] FAIL %s\n", name); } \
} while(0)

static bool fboHasContent(const unsigned char* px, int w, int h) {
    if (!px || w <= 0 || h <= 0) return false;
    auto& v = g_viewer;
    int cx = w / 2, cy = h / 2;
    int halfW = w / 5, halfH = h / 5;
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

// 检查FBO是否不是icc.png（icc.png是432x432正方形，AR=1.000）
// 如果当前纹理尺寸不是432x432，或者宽高比不等于1.0，则不是icc.png
static bool isNotIccPng() {
    auto& v = g_viewer;
    // icc.png is 432x432
    if (v.currentTexW == 432 && v.currentTexH == 432) return false;
    // Also check aspect ratio != 1.0
    if (v.currentTexW > 0 && v.currentTexH > 0) {
        float ar = (float)v.currentTexW / (float)v.currentTexH;
        if (std::abs(ar - 1.0f) > 0.01f) return true;  // non-square = definitely not icc.png
        // Square but not 432x432 — likely a different square cover
        if (v.currentTexW != 432) return true;
    }
    return false;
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
            // 不依赖duration（某些FLAC的duration获取很慢）
            // 改为等待封面列表构建完成（musicCoverCount > 0）
            bool coverReady = v.videoPlayer && v.videoPlayer->musicCoverAvailable()
                              && v.videoPlayer->musicCoverCount() > 0;
            // 也接受duration就绪作为备选条件
            bool durReady = v.videoPlayer && v.videoPlayer->duration() > 0;
            if (!coverReady && !durReady) {
                if (elapsed > 4.5) {
                    CHECK(false, "music loaded");
                    s_phase = 99;
                }
                return;
            }
            dbgPrint("\n========== Music Embedded Cover Test ==========\n");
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
            dbgPrint("\n========== Image Display Test ==========\n");
            v.needsUpdate = true;
            s_phase = 2;
            s_startTime = curTime;
            return;
        }
        return;
    }

    // Phase 1: 等待封面列表构建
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

        v.needsUpdate = true;
        s_phase = 2;
        s_startTime = curTime;
        return;
    }

    // Phase 2: 验证默认封面是内嵌图片而非icc.png
    if (s_phase == 2) {
        if (elapsed < 0.8) return;  // 等待override渲染

        if (!v.isMusic) {
            if (g_pixelBuffer && g_fboW > 0 && g_fboH > 0) {
                CHECK(fboHasContent(g_pixelBuffer, g_fboW, g_fboH), "FBO content");
            } else {
                CHECK(false, "FBO pixels");
            }
            s_phase = 99;
            return;
        }

        // 音乐模式：验证默认显示
        CHECK(v.baseW > 0 && v.baseH > 0, "has display size");

        // FBO内容验证
        if (g_pixelBuffer && g_fboW > 0) {
            CHECK(fboHasContent(g_pixelBuffer, g_fboW, g_fboH), "FBO content default");
        } else {
            CHECK(false, "FBO pixels default");
        }

        // 核心验证：不是icc.png
        bool notIcc = isNotIccPng();
        dbgPrint("[test] default texW=%d texH=%d isNotIccPng=%d\n",
                 v.currentTexW, v.currentTexH, (int)notIcc);
        CHECK(notIcc, "default is embedded (not icc.png)");

        // 宽高比验证
        if (v.currentTexW > 0 && v.currentTexH > 0 && v.baseW > 0 && v.baseH > 0) {
            float texAR = (float)v.currentTexW / (float)v.currentTexH;
            float baseAR = v.baseW / v.baseH;
            float arDiff = std::abs(texAR - baseAR) / std::max(texAR, baseAR);
            char arMsg[256];
            snprintf(arMsg, sizeof(arMsg),
                     "default AR OK (tex %.3f vs base %.3f, diff=%.4f) %dx%d",
                     texAR, baseAR, arDiff, v.currentTexW, v.currentTexH);
            CHECK(arDiff < 0.02f, arMsg);
        }

        // override应处于激活状态（所有封面都通过override显示）
        CHECK(plugins().isDisplayOverridden(), "override active at default");

        dbgPrint("[test] default: baseW=%.1f baseH=%.1f texW=%d texH=%d\n",
                 v.baseW, v.baseH, v.currentTexW, v.currentTexH);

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
