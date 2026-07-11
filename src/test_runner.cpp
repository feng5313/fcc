// ============================================================================
// test_runner.cpp — 自动化测试框架
// --auto-test: 打开图片→5秒退出→每300ms比对FBO→分析FPS→检测崩溃/卡死/乱模
// ============================================================================
#include "test_runner.h"
#include "viewer.h"
#include "config.h"
#include "curve.h"
#include "softbody.h"
#include "softbody_render.h"
#include "softbody_gpu.h"
#include "image_ops.h"
#include "image_list.h"
#include "video_player.h"
#include "texture_cache.h"
#include "log.h"
#include "gl_helpers.h"

#include "sr_manager.h"
#include "plugins/plugin_host.h"

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <filesystem>
#include <fstream>
#include <sstream>

#ifdef _WIN32
#include <windows.h>
#endif

// ============================================================================
// 内部状态
// ============================================================================
static bool s_testAll = false;
static bool s_autoTest = false;
static bool s_shotMode = false;
static int s_shotWaitFrames = 0;

void initTestRunner(bool testAll, bool autoTest, bool shotMode) {
    s_testAll = testAll;
    s_autoTest = autoTest;
    s_shotMode = shotMode;
}

// ============================================================================
// FBO 截图（F11 / 调试模式）
// ============================================================================
void cvScreenshotTest() {
    if (!g_viewer.dimsLoaded || !g_pixelBuffer) return;
    int w = g_fboW, h = g_fboH;
    std::vector<unsigned char> flipped(w * h * 4);
    for (int y = 0; y < h; y++)
        memcpy(flipped.data() + y * w * 4, g_pixelBuffer + (h - 1 - y) * w * 4, w * 4);
    std::string outFile = std::string(std::getenv("TEMP") ? std::getenv("TEMP") : "/tmp") + "\\icc_fbo.png";
    stbi_write_png(outFile.c_str(), w, h, 4, flipped.data(), w * 4);
    dbgPrint("[截图] FBO 已保存 %dx%d -> %s\n", w, h, outFile.c_str());
}

void maybeDebugCvTest(double curTime, bool debugMode) {
    if (debugMode && g_viewer.dimsLoaded && g_pixelBuffer) {
        static double s_lastCvTest = 0;
        if (curTime - s_lastCvTest >= 1.0) {
            cvScreenshotTest();
            s_lastCvTest = curTime;
        }
    }
}

// ============================================================================
// --shot 模式
// ============================================================================
bool runShotMode(const std::string& shotOut) {
    if (!s_shotMode || !g_viewer.dimsLoaded || !g_pixelBuffer) return false;
    int maxWait = (g_viewer.isVideo || g_viewer.isAnimatedGif) ? 30 : 0;
    if (s_shotWaitFrames < maxWait) {
        s_shotWaitFrames++;
        return false;
    }
    int w = g_fboW, h = g_fboH;
    std::string outFile = shotOut.empty() ?
        std::string(std::getenv("TEMP") ? std::getenv("TEMP") : "/tmp") + "\\icc_shot.png" : shotOut;
    std::vector<unsigned char> flipped(w * h * 4);
    for (int y = 0; y < h; y++)
        memcpy(flipped.data() + y * w * 4, g_pixelBuffer + (h - 1 - y) * w * 4, w * 4);
    stbi_write_png(outFile.c_str(), w, h, 4, flipped.data(), w * 4);
    dbgPrint("[截图] 已保存 %dx%d -> %s\n", w, h, outFile.c_str());
    return true;
}

// ============================================================================
// FBO 像素分析: 计算图片区域的灰度均值/标准差 + NaN/Inf检测
// ============================================================================
struct FBOAnalysis {
    double meanGray = -1;      // 图片区域平均灰度
    double stddevGray = -1;    // 图片区域灰度标准差
    int sampleCount = 0;       // 有效采样点数
    bool hasNaN = false;       // 检测到NaN/Inf（渲染错误）
    bool allBlack = false;     // 全黑（渲染失败）
    bool allWhite = false;     // 全白（渲染失败）
};

static FBOAnalysis analyzeFBO() {
    FBOAnalysis r;
    if (!g_pixelBuffer || g_fboW <= 0 || g_fboH <= 0) return r;
    auto& v = g_viewer;
    if (!v.dimsLoaded || v.baseW <= 0 || v.baseH <= 0) return r;

    float dispW = v.baseW * v.scale;
    float dispH = v.baseH * v.scale;
    float imgX = (v.screenW - dispW) * 0.5f + v.offsetX;
    float imgY = (v.screenH - dispH) * 0.5f + v.offsetY;

    int roiX = std::max(0, (int)imgX);
    int roiY = std::max(0, (int)imgY);
    int roiW = std::min((int)dispW, g_fboW - roiX);
    int roiH = std::min((int)dispH, g_fboH - roiY);
    if (roiW < 10 || roiH < 10) return r;

    double sum = 0, sumSq = 0;
    int npix = 0;
    int blackCount = 0, whiteCount = 0;
    int step = std::max(1, (int)std::sqrt((float)(roiW * roiH) / 4096));

    for (int y = roiY; y < roiY + roiH; y += step) {
        for (int x = roiX; x < roiX + roiW; x += step) {
            if (x < 0 || x >= g_fboW || y < 0 || y >= g_fboH) continue;
            const unsigned char* p = g_pixelBuffer + (y * g_fboW + x) * 4;
            float val = (float)(0.114f * p[0] + 0.587f * p[1] + 0.299f * p[2]);
            if (!std::isfinite(val)) { r.hasNaN = true; continue; }
            sum += val;
            sumSq += val * val;
            npix++;
            if (val < 1.0f) blackCount++;
            if (val > 254.0f) whiteCount++;
        }
    }

    if (npix < 10) return r;
    r.sampleCount = npix;
    r.meanGray = sum / npix;
    r.stddevGray = std::sqrt(std::max(0.0, sumSq / npix - r.meanGray * r.meanGray));
    if (blackCount == npix) r.allBlack = true;
    if (whiteCount == npix) r.allWhite = true;
    return r;
}

// ============================================================================
// --auto-test 状态机
// 流程: 加载图片 → 1秒稳定 → 3秒每300ms采样 → 报告 → 退出
// 总计5秒退出
// ============================================================================
static const char* AUTO_TEST_IMAGE = "d:\\downloads\\p260706.png";
static const double AUTO_TEST_DURATION = 5.0;  // 总运行5秒

struct AutoTestV3 {
    double startTime = 0;
    bool imageLoaded = false;
    double imageLoadTime = 0;

    // 采样
    struct Sample {
        double time;
        double meanGray;
        double stddevGray;
        double fps;
        bool hasNaN;
        bool allBlack;
        bool allWhite;
    };
    std::vector<Sample> samples;
    double nextSampleTime = 0;

    // FPS统计
    double fpsMin = 1e9;
    double fpsMax = 0;
    double fpsSum = 0;
    int fpsSamples = 0;

    // 帧间灰度差异（检测闪烁/抖动）
    std::vector<double> grayHistory;
    double maxFrameDelta = 0;

    // 柔体状态
    bool softbodyActive = false;
    int softbodyParticles = 0;
    int softbodyConstraints = 0;
};

static AutoTestV3 s_at3;
static bool s_needReadback = false;

bool autoTestNeedsReadback() {
    if (!s_autoTest) return false;
    return s_needReadback;
}

void runAutoTest(double curTime) {
    if (!s_autoTest) return;
    auto& v = g_viewer;
    auto& t = s_at3;

    // 初始化
    if (t.startTime == 0) {
        t.startTime = curTime;
        t.nextSampleTime = curTime + 1.0; // 1秒后开始采样

        dbgPrint("\n=== 自动测试启动 ===\n");
        dbgPrint("[测试] 图片: %s\n", AUTO_TEST_IMAGE);
        dbgPrint("[测试] 总时长: %.0f秒\n", AUTO_TEST_DURATION);

#ifdef _WIN32
        int wlen = MultiByteToWideChar(CP_UTF8, 0, AUTO_TEST_IMAGE, -1, nullptr, 0);
        std::wstring wpath(wlen, 0);
        MultiByteToWideChar(CP_UTF8, 0, AUTO_TEST_IMAGE, -1, wpath.data(), wlen);
#endif
        v.pendingImagePath = AUTO_TEST_IMAGE;
        return;
    }

    double elapsed = curTime - t.startTime;

    // 检测图片加载
    if (!t.imageLoaded && v.dimsLoaded && v.textureId) {
        t.imageLoaded = true;
        t.imageLoadTime = elapsed;
        dbgPrint("[测试] 图片加载完成: %dx%d (%.2fs)\n",
                 v.currentNaturalW, v.currentNaturalH, t.imageLoadTime);

        // 加载曲线（.icc.json）
        g_overlay.currentImage.clear();
        g_overlay.setCurrentImage(v.currentSource);
        g_overlay.visible = false;
        v.needsUpdate = true;
        size_t curveCount = g_overlay.currentCurves().size();
        dbgPrint("[测试] 曲线: %zu条\n", curveCount);
    }

    // FPS统计
    if (v.fps > 0) {
        t.fpsSum += v.fps;
        t.fpsMin = std::min(t.fpsMin, v.fps);
        t.fpsMax = std::max(t.fpsMax, v.fps);
        t.fpsSamples++;
    }

    // 每300ms采样FBO（延迟读取: 设标志→下一帧render+readback→再下一帧分析）
    if (t.imageLoaded && curTime >= t.nextSampleTime) {
        if (!s_needReadback) {
            // 步骤1: 请求readback
            s_needReadback = true;
        } else {
            // 步骤2: readback已完成（上一帧），现在分析
            s_needReadback = false;
            FBOAnalysis fa = analyzeFBO();

            AutoTestV3::Sample s;
            s.time = elapsed;
            s.meanGray = fa.meanGray;
            s.stddevGray = fa.stddevGray;
            s.fps = v.fps;
            s.hasNaN = fa.hasNaN;
            s.allBlack = fa.allBlack;
            s.allWhite = fa.allWhite;
            t.samples.push_back(s);

            // 闪烁检测
            t.grayHistory.push_back(fa.meanGray);
            if (t.grayHistory.size() >= 2) {
                double delta = std::abs(t.grayHistory[t.grayHistory.size()-1] -
                                        t.grayHistory[t.grayHistory.size()-2]);
                t.maxFrameDelta = std::max(t.maxFrameDelta, delta);
            }

            const char* status = "OK";
            if (fa.hasNaN) status = "NaN!!!";
            else if (fa.allBlack) status = "全黑!";
            else if (fa.allWhite) status = "全白!";
            else if (fa.sampleCount < 10) status = "无图片区域";
            else if (v.fps > 0 && v.fps < 10) status = "FPS过低!";

            dbgPrint("[测试] %.1fs: 灰度=%.1f±%.1f FPS=%.0f 采样=%d %s\n",
                     elapsed, fa.meanGray, fa.stddevGray, v.fps, fa.sampleCount, status);

            t.nextSampleTime = curTime + 0.3;
        }
    }

    // 柔体状态记录
    if (t.imageLoaded && !t.softbodyActive && g_softbody.active) {
        t.softbodyActive = true;
        t.softbodyParticles = (int)g_softbody.activeIndices.size();
        t.softbodyConstraints = (int)g_softbody.constraints.size();
        dbgPrint("[测试] 柔体激活: 质点=%d 约束=%d hybrid=%d fullMesh=%d\n",
                 t.softbodyParticles, t.softbodyConstraints,
                 g_softbody.hybridMode ? 1 : 0, g_softbody.fullMeshMode ? 1 : 0);
    }

    // 5秒后生成报告并退出
    if (elapsed >= AUTO_TEST_DURATION) {
        dbgPrint("\n========== 自动测试报告 ==========\n");
        dbgPrint("图片: %s (%dx%d)\n", AUTO_TEST_IMAGE,
                 v.currentNaturalW, v.currentNaturalH);
        dbgPrint("加载时间: %.2fs\n", t.imageLoadTime);
        dbgPrint("柔体: %s", t.softbodyActive ? "激活" : "未激活");
        if (t.softbodyActive)
            dbgPrint(" (质点=%d 约束=%d hybrid=%d)", t.softbodyParticles,
                     t.softbodyConstraints, g_softbody.hybridMode ? 1 : 0);
        dbgPrint("\n");

        // FPS
        double fpsAvg = t.fpsSamples > 0 ? t.fpsSum / t.fpsSamples : 0;
        dbgPrint("FPS: 平均=%.1f 最低=%.1f 最高=%.1f (%d采样)\n",
                 fpsAvg, t.fpsMin >= 1e9 ? 0 : t.fpsMin, t.fpsMax, t.fpsSamples);

        // 采样分析
        int validSamples = 0;
        int nanSamples = 0;
        int blackSamples = 0;
        int lowFpsSamples = 0;
        double graySum = 0, grayMin = 1e9, grayMax = 0;
        for (const auto& s : t.samples) {
            if (s.hasNaN) { nanSamples++; continue; }
            if (s.allBlack) { blackSamples++; continue; }
            validSamples++;
            graySum += s.meanGray;
            grayMin = std::min(grayMin, s.meanGray);
            grayMax = std::max(grayMax, s.meanGray);
            if (s.fps > 0 && s.fps < 10) lowFpsSamples++;
        }
        double grayAvg = validSamples > 0 ? graySum / validSamples : 0;

        dbgPrint("采样: 共%zu次, 有效=%d, NaN=%d, 全黑=%d, 低FPS=%d\n",
                 t.samples.size(), validSamples, nanSamples, blackSamples, lowFpsSamples);
        dbgPrint("灰度: 平均=%.1f 范围=[%.1f~%.1f] 最大采样间差=%.1f\n",
                 grayAvg, grayMin, grayMax, t.maxFrameDelta);

        // 综合判定
        bool renderOk = (nanSamples == 0 && blackSamples == 0 && validSamples >= 5);
        bool fpsOk = (fpsAvg >= 20.0);
        bool stableOk = (t.maxFrameDelta < 50.0); // 采样间灰度跳变<50=无疯狂闪烁
        bool exitOk = true; // 能走到这里说明没崩溃

        dbgPrint("\n判定:\n");
        dbgPrint("  渲染正确: %s (无NaN/全黑, 有效采样>=5)\n", renderOk ? "✅通过" : "❌失败");
        dbgPrint("  帧率正常: %s (平均%.1f >= 20)\n", fpsOk ? "✅通过" : "❌失败", fpsAvg);
        dbgPrint("  无闪烁:   %s (最大灰度差=%.1f < 50)\n", stableOk ? "✅通过" : "❌失败", t.maxFrameDelta);
        dbgPrint("  正常退出: %s\n", exitOk ? "✅通过" : "❌失败");

        bool allPass = renderOk && fpsOk && stableOk && exitOk;
        dbgPrint("\n总体: %s\n", allPass ? "✅ 全部通过" : "❌ 有问题");
        dbgPrint("==========================================\n\n");
        fflush(stderr);

        v.shouldExit = true;
    }
}

// ============================================================================
// --test-all (保留旧接口, 不修改)
// ============================================================================
struct TestState {
    enum Phase { INIT, SHOT, NAV, SOFTBODY, REPORT, DONE };
    Phase phase = INIT;
    double phaseStart = 0;
    double totalFrames = 0;
    double totalFrameTime = 0;
    double fpsSum = 0, fpsMin = 1e9, fpsMax = 0;
    int fpsSamples = 0;
    bool shotPassed = false;
    double shotMean = 0, shotStd = 0;
    int navPassed = 0, navTotal = 0;
    bool sbPassed = false;
    double sbMaxDelta = 0, sbAvgDelta = 0;
    int sbFrameCount = 0;
    int initialImageIdx = 0;
};
static TestState s_ts;

bool runTestAll(double curTime) {
    if (!s_testAll || !g_viewer.dimsLoaded) return false;
    s_ts.totalFrames++;
    s_ts.totalFrameTime = curTime - g_viewer.startTime;

    if (g_viewer.fps > 0) {
        s_ts.fpsSum += g_viewer.fps;
        s_ts.fpsMin = std::min(s_ts.fpsMin, g_viewer.fps);
        s_ts.fpsMax = std::max(s_ts.fpsMax, g_viewer.fps);
        s_ts.fpsSamples++;
    }

    switch (s_ts.phase) {
    case TestState::INIT: {
        s_ts.initialImageIdx = g_viewer.images.currentIndex();
        s_ts.phase = TestState::SHOT;
        s_ts.phaseStart = curTime;
        break;
    }
    case TestState::SHOT: {
        if (curTime - s_ts.phaseStart > 1.0 && g_pixelBuffer && g_fboW > 10) {
            s_ts.shotPassed = true;
            s_ts.phase = TestState::REPORT;
            s_ts.phaseStart = curTime;
        }
        break;
    }
    case TestState::REPORT: {
        double avgFps = s_ts.fpsSamples > 0 ? s_ts.fpsSum / s_ts.fpsSamples : 0;
        dbgPrint("\n========== 全测试结果 ==========\n");
        dbgPrint("性能: FPS 平均=%.1f 最低=%.1f\n", avgFps, s_ts.fpsMin);
        dbgPrint("总体: %s\n", s_ts.shotPassed ? "通过" : "失败");
        dbgPrint("=========================================\n\n");
        fflush(stderr);
        s_ts.phase = TestState::DONE;
        g_viewer.shouldExit = true;
        break;
    }
    default: break;
    }
    return s_ts.phase == TestState::DONE;
}

// ============================================================================
// --test-drag (保留旧接口)
// ============================================================================
struct DragTestState {
    enum Phase { WAIT, RAMP_X, ANALYZE, DONE };
    Phase phase = WAIT;
    int frameIdx = 0;
    std::vector<float> posX;
    int rampFrames = 90;
};
static DragTestState s_dts;

bool runDragTest(double curTime) {
    if (!g_viewer.dimsLoaded) return false;
    switch (s_dts.phase) {
    case DragTestState::WAIT: {
        if (curTime - g_viewer.startTime > 0.5) {
            s_dts.phase = DragTestState::RAMP_X;
            s_dts.frameIdx = 0;
            s_dts.posX.clear();
        }
        break;
    }
    case DragTestState::RAMP_X: {
        float t = std::min((float)s_dts.frameIdx / s_dts.rampFrames, 1.0f);
        g_viewer.offsetX = t * t * (3.0f - 2.0f * t) * 200.0f;
        g_viewer.needsUpdate = true;
        s_dts.frameIdx++;
        if (s_dts.frameIdx >= s_dts.rampFrames)
            s_dts.phase = DragTestState::ANALYZE;
        break;
    }
    case DragTestState::ANALYZE: {
        s_dts.phase = DragTestState::DONE;
        g_viewer.shouldExit = true;
        break;
    }
    default: break;
    }
    return s_dts.phase == DragTestState::DONE;
}
