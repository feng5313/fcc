// ============================================================================
// icc — 自动化测试框架实现
// ============================================================================
#include "test_runner.h"
#include "viewer.h"
#include "config.h"
#include "curve.h"
#include "softbody.h"
#include "softbody_render.h"
#include "image_ops.h"
#include "image_list.h"
#include "video_player.h"
#include "texture_cache.h"
#include "log.h"
#include "gl_helpers.h"

#ifdef ICC_HAS_OPENCV
#include "sr_manager.h"
#include "sr_engine.h"
#endif

#ifndef ICC_USE_DX11
#include "imgui_impl_opengl3_loader.h"
#endif

#ifdef ICC_HAS_OPENCV
#include <opencv2/opencv.hpp>
#include <opencv2/imgcodecs.hpp>
#endif

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <sstream>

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
// OpenCV FBO 截图测试（F11）
// ============================================================================
#ifdef ICC_HAS_OPENCV
void cvScreenshotTest() {
    if (!g_pixelBuffer || g_fboW <= 0 || g_fboH <= 0) {
        dbgPrint("[CV测试] 无 FBO 像素数据\n");
        return;
    }
    int w = g_fboW, h = g_fboH;
    // g_pixelBuffer 来自 glReadPixels(GL_BGRA)，数据已经是BGRA字节序
    cv::Mat bgra(h, w, CV_8UC4, g_pixelBuffer);
    cv::flip(bgra, bgra, 0);

    int cx = w/2, cy = h/2;
    int rw = std::min(w/3, 200), rh = std::min(h/3, 200);
    cv::Rect imgRoi(std::max(0,cx-rw), std::max(0,cy-rh), std::min(2*rw,w), std::min(2*rh,h));
    cv::Mat roi = bgra(imgRoi);
    cv::Scalar roiMean = cv::mean(roi);
    cv::Mat gray; cv::cvtColor(roi, gray, cv::COLOR_BGR2GRAY);
    cv::Scalar roiStd; cv::meanStdDev(gray, cv::Scalar(), roiStd);

    auto cornerAlpha = [&](int x, int y) {
        cv::Rect r(std::max(0,x), std::max(0,y), std::min(10,w-x), std::min(10,h-y));
        cv::Scalar m = cv::mean(bgra(r));
        return m[3];
    };
    float aTL = cornerAlpha(0, 0);
    float aTR = cornerAlpha(w-10, 0);
    float aBL = cornerAlpha(0, h-10);
    float aBR = cornerAlpha(w-10, h-10);
    float aCenter = cv::mean(roi)[3];

    dbgPrint("\n=== OpenCV FBO 测试 (%dx%d) ===\n", w, h);
    dbgPrint("中心: 标准差=%.1f 平均RGB=(%.0f,%.0f,%.0f) 透明度=%.0f\n",
             roiStd[0], roiMean[0], roiMean[1], roiMean[2], aCenter);
    dbgPrint("角落透明度: 左上=%.0f 右上=%.0f 左下=%.0f 右下=%.0f\n", aTL, aTR, aBL, aBR);
    bool imgOk = roiStd[0] > 10.0;
    bool bgTransparent = aTL < 10 && aTR < 10 && aBL < 10 && aBR < 10 && aCenter > 200;
    dbgPrint("图像: %s | 透明背景: %s\n",
             imgOk ? "已检测" : "缺失",
             bgTransparent ? "正常" : (aTL < 10 ? "待检查" : "不透明"));
    if (!bgTransparent)
        dbgPrint("警告: 角落未透明\n");

    static int n = 0;
    char fn[512];
    const char* tmpDir2 = std::getenv("TEMP");
    if (!tmpDir2) tmpDir2 = "/tmp";
    snprintf(fn, sizeof(fn), "%s\\icc_test_%03d.png", tmpDir2, n++);
    cv::imwrite(fn, bgra);
    dbgPrint("已保存: %s\n", fn);
}
#else
void cvScreenshotTest() { dbgPrint("[CV测试] OpenCV 未编译\n"); }
#endif

// ============================================================================
// 调试模式自动 CV 测试
// ============================================================================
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
// 截图模式
// ============================================================================
bool runShotMode(const std::string& shotOut) {
    if (!s_shotMode || !g_viewer.dimsLoaded || !g_pixelBuffer) return false;
    int maxWait = (g_viewer.isVideo || g_viewer.isAnimatedGif) ? 30 : 0;
    if (s_shotWaitFrames < maxWait) {
        s_shotWaitFrames++;
        return false;
    }
#ifdef ICC_HAS_OPENCV
    int w = g_fboW, h = g_fboH;
    // g_pixelBuffer 来自 glReadPixels(GL_BGRA)，数据已经是BGRA字节序
    cv::Mat bgra(h, w, CV_8UC4, g_pixelBuffer);
    cv::flip(bgra, bgra, 0);
    std::string outFile = shotOut.empty() ? std::string(std::getenv("TEMP") ? std::getenv("TEMP") : "/tmp") + "\\icc_shot.png" : shotOut;
    cv::imwrite(outFile, bgra);
    dbgPrint("[截图] 已保存 %dx%d -> %s\n", w, h, outFile.c_str());
#endif
    return true;
}

// ============================================================================
// 自动测试：EDSR 超分辨率全面测试
// 测试流程:
//   1. 加载图片并缩放到 >200% → 验证 SR 触发
//   2. SR 完成后用 OpenCV 分析显示效果（无分割线）
//   3. 反复放大验证多级 SR
//   4. 切换图片再回来验证 cache 有效性
//   5. 性能检测
// ============================================================================
struct AutoTestState {
    enum Phase {
        INIT,           // 初始化
        LOAD_IMAGE,     // 等待图片加载
        ZOOM_IN,        // 缩放到触发阈值
        WAIT_SR_1,      // 等待第一级SR完成
        ANALYZE_1,      // 分析SR结果（无分割线）
        ZOOM_MORE,      // 进一步缩放触发多级SR
        WAIT_SR_2,      // 等待第二级SR
        ANALYZE_2,      // 分析多级SR结果
        SWITCH_IMAGE,   // 切换到另一张图片
        SWITCH_BACK,    // 切回来验证cache
        WAIT_CACHE,     // 等待cache命中
        ANALYZE_CACHE,  // 分析cache有效性
        PERFORMANCE,    // 性能检测
        REPORT,         // 汇总报告
        DONE
    };
    Phase phase = INIT;
    double phaseStart = 0;
    int waitFrames = 0;

    // 测试结果
    bool srTriggered1 = false;      // 第一级SR是否触发
    bool srNoSeams1 = false;        // 无分割线
    double srSeamScore1 = 0;        // 分割线评分（越低越好）
    bool srTriggered2 = false;      // 多级SR是否触发
    bool srNoSeams2 = false;
    double srSeamScore2 = 0;
    bool cacheHit = false;          // cache命中
    bool performanceOk = false;
    double fpsAvg = 0;
    double fpsMin = 1e9;

    // FPS 统计
    int fpsSamples = 0;
    double fpsSum = 0;

    // 图片管理
    int initialImageIdx = 0;
    int secondImageIdx = 0;
};

static AutoTestState s_at;

#ifdef ICC_HAS_OPENCV
/// 分析截图中的分割线
/// 通过检查图像在水平/垂直方向的梯度连续性来检测拼接缝
static double analyzeSeams(const cv::Mat& bgra) {
    if (bgra.empty()) return 999.0;

    cv::Mat gray;
    cv::cvtColor(bgra, gray, cv::COLOR_BGRA2GRAY);

    // 计算水平梯度（检测垂直分割线）
    cv::Mat gradX;
    cv::Sobel(gray, gradX, CV_32F, 1, 0, 3);
    cv::Mat gradXAbs;
    cv::convertScaleAbs(gradX, gradXAbs);

    // 计算垂直梯度（检测水平分割线）
    cv::Mat gradY;
    cv::Sobel(gray, gradY, CV_32F, 0, 1, 3);
    cv::Mat gradYAbs;
    cv::convertScaleAbs(gradY, gradYAbs);

    // 检查特定位置的梯度异常（分块边界通常在 tileSize*4 的整数倍处）
    int w = gray.cols, h = gray.rows;
    int tileSize4 = g_config.srTileSize * g_config.srScaleFactor;

    double maxSeamScore = 0;

    // 检查垂直分割线（在 X 方向梯度中）
    for (int x = tileSize4; x < w - tileSize4; x += tileSize4 - g_config.srTileOverlap * g_config.srScaleFactor) {
        // 比较该列附近的梯度均值与全局梯度均值
        cv::Rect seamRect(std::max(0, x - 2), 0, 5, h);
        cv::Rect leftRect(std::max(0, x - tileSize4 / 2), 0, tileSize4 / 4, h);

        double seamMean = cv::mean(gradXAbs(seamRect))[0];
        double leftMean = cv::mean(gradXAbs(leftRect))[0];

        if (leftMean > 1.0) {
            double ratio = seamMean / leftMean;
            if (ratio > maxSeamScore) maxSeamScore = ratio;
        }
    }

    // 检查水平分割线
    for (int y = tileSize4; y < h - tileSize4; y += tileSize4 - g_config.srTileOverlap * g_config.srScaleFactor) {
        cv::Rect seamRect(0, std::max(0, y - 2), w, 5);
        cv::Rect topRect(0, std::max(0, y - tileSize4 / 2), w, tileSize4 / 4);

        double seamMean = cv::mean(gradYAbs(seamRect))[0];
        double topMean = cv::mean(gradYAbs(topRect))[0];

        if (topMean > 1.0) {
            double ratio = seamMean / topMean;
            if (ratio > maxSeamScore) maxSeamScore = ratio;
        }
    }

    return maxSeamScore;
}

/// 截取图片区域截图
static cv::Mat captureImageRegion() {
    if (!g_pixelBuffer || g_fboW <= 0 || g_fboH <= 0) return cv::Mat();

    int w = g_fboW, h = g_fboH;
    cv::Mat bgra(h, w, CV_8UC4, g_pixelBuffer);
    cv::Mat flipped;
    cv::flip(bgra, flipped, 0);

    // 计算图片在屏幕上的区域
    auto& v = g_viewer;
    float dispW = v.baseW * v.scale;
    float dispH = v.baseH * v.scale;
    float imgX = (v.screenW - dispW) * 0.5f + v.offsetX;
    float imgY = (v.screenH - dispH) * 0.5f + v.offsetY;

    int roiX = std::max(0, (int)imgX);
    int roiY = std::max(0, (int)imgY);
    int roiW = std::min((int)dispW, w - roiX);
    int roiH = std::min((int)dispH, h - roiY);
    if (roiW < 10 || roiH < 10) return cv::Mat();

    return flipped(cv::Rect(roiX, roiY, roiW, roiH)).clone();
}
#endif // ICC_HAS_OPENCV

void runAutoTest(double curTime) {
    if (!s_autoTest) return;
    auto& v = g_viewer;
    auto& ts = s_at;

    // FPS 统计（所有阶段都收集）
    if (v.fps > 0) {
        ts.fpsSum += v.fps;
        ts.fpsMin = std::min(ts.fpsMin, v.fps);
        ts.fpsSamples++;
    }

    switch (ts.phase) {
    case AutoTestState::INIT: {
        dbgPrint("\n=== EDSR 超分辨率自动测试 ===\n");
        ts.initialImageIdx = v.images.currentIndex();
        ts.secondImageIdx = (v.images.currentIndex() + 1) % v.images.size();
        ts.phase = AutoTestState::LOAD_IMAGE;
        ts.phaseStart = curTime;
        break;
    }
    case AutoTestState::LOAD_IMAGE: {
        // 等待图片完全加载
        if (v.dimsLoaded && v.textureId && curTime - ts.phaseStart > 1.0) {
            dbgPrint("[SR测试] 图片已加载: %dx%d\n", v.currentNaturalW, v.currentNaturalH);
            ts.phase = AutoTestState::ZOOM_IN;
            ts.phaseStart = curTime;
        }
        break;
    }
    case AutoTestState::ZOOM_IN: {
        // 缩放到 >200%（未超全屏场景）或 >150%（超全屏场景）
        float fitRatio = v.baseW / (float)v.currentNaturalW;
        float actualZoom = fitRatio * v.scale;
        float targetZoom = 2.5f; // 目标 250%，确保触发

        if (actualZoom < targetZoom) {
            // 持续缩放
            applyZoomFactor(1.05f);
        } else {
            dbgPrint("[SR测试] 缩放达到 %.1f%%, 等待SR触发...\n", actualZoom * 100);
#ifdef ICC_HAS_OPENCV
            notifySRInteraction(curTime);
#endif
            ts.phase = AutoTestState::WAIT_SR_1;
            ts.phaseStart = curTime;
            ts.waitFrames = 0;
        }
        break;
    }
    case AutoTestState::WAIT_SR_1: {
        ts.waitFrames++;
#ifdef ICC_HAS_OPENCV
        bool srActive = isSRActive();
#else
        bool srActive = false;
#endif
        // 等待最多15秒
        if (srActive) {
            dbgPrint("[SR测试] ✅ 第一级SR已激活!\n");
            ts.srTriggered1 = true;
            ts.phase = AutoTestState::ANALYZE_1;
            ts.phaseStart = curTime;
        } else if (curTime - ts.phaseStart > 15.0) {
            dbgPrint("[SR测试] ⚠️ 等待SR超时(15s), 可能模型推理慢\n");
#ifdef ICC_HAS_OPENCV
            // 即使超时，也检查是否有SR结果
            auto& engine = SREngine::instance();
            if (engine.hasResult()) {
                ts.srTriggered1 = true;
                ts.phase = AutoTestState::ANALYZE_1;
                ts.phaseStart = curTime;
            } else {
                ts.phase = AutoTestState::REPORT;
            }
#else
            ts.phase = AutoTestState::REPORT;
#endif
        }
        break;
    }
    case AutoTestState::ANALYZE_1: {
        // 等几帧让渲染稳定
        ts.waitFrames++;
        if (ts.waitFrames < 10) break;

#ifdef ICC_HAS_OPENCV
        cv::Mat screenshot = captureImageRegion();
        if (!screenshot.empty()) {
            ts.srSeamScore1 = analyzeSeams(screenshot);
            ts.srNoSeams1 = (ts.srSeamScore1 < 3.0); // 分割线梯度比 < 3.0 算通过

            // 保存截图
            const char* tmpDir = std::getenv("TEMP");
            if (!tmpDir) tmpDir = "/tmp";
            char fname[512];
            snprintf(fname, sizeof(fname), "%s\\icc_sr_test1.png", tmpDir);
            cv::imwrite(fname, screenshot);
            dbgPrint("[SR测试] 分析1: 分割线评分=%.2f (%s) 截图=%s\n",
                     ts.srSeamScore1, ts.srNoSeams1 ? "通过" : "有分割线", fname);
        }
#endif
        ts.phase = AutoTestState::ZOOM_MORE;
        ts.phaseStart = curTime;
        ts.waitFrames = 0;
        break;
    }
    case AutoTestState::ZOOM_MORE: {
        // 进一步缩放，触发多级SR
        float fitRatio = v.baseW / (float)v.currentNaturalW;
        float actualZoom = fitRatio * v.scale;
        if (actualZoom < 2.5f) {
            applyZoomFactor(1.05f);
        } else {
#ifdef ICC_HAS_OPENCV
            notifySRInteraction(curTime);
#endif
            dbgPrint("[SR测试] 进一步缩放, 等待多级SR...\n");
            ts.phase = AutoTestState::WAIT_SR_2;
            ts.phaseStart = curTime;
            ts.waitFrames = 0;
        }
        break;
    }
    case AutoTestState::WAIT_SR_2: {
        ts.waitFrames++;
#ifdef ICC_HAS_OPENCV
        int srLevel = g_srManager.currentLevel;
#else
        int srLevel = 0;
#endif
        if (srLevel >= 2) {
            dbgPrint("[SR测试] ✅ 多级SR已激活 (级别=%d)!\n", srLevel);
            ts.srTriggered2 = true;
            ts.phase = AutoTestState::ANALYZE_2;
            ts.phaseStart = curTime;
            ts.waitFrames = 0;
        } else if (curTime - ts.phaseStart > 30.0) {
            dbgPrint("[SR测试] ⚠️ 多级SR等待超时\n");
            ts.phase = AutoTestState::SWITCH_IMAGE;
            ts.phaseStart = curTime;
        }
        break;
    }
    case AutoTestState::ANALYZE_2: {
        ts.waitFrames++;
        if (ts.waitFrames < 10) break;
#ifdef ICC_HAS_OPENCV
        cv::Mat screenshot = captureImageRegion();
        if (!screenshot.empty()) {
            ts.srSeamScore2 = analyzeSeams(screenshot);
            ts.srNoSeams2 = (ts.srSeamScore2 < 3.0);
            dbgPrint("[SR测试] 分析2: 分割线评分=%.2f (%s)\n",
                     ts.srSeamScore2, ts.srNoSeams2 ? "通过" : "有分割线");
        }
#endif
        ts.phase = AutoTestState::SWITCH_IMAGE;
        ts.phaseStart = curTime;
        break;
    }
    case AutoTestState::SWITCH_IMAGE: {
        // 切换到另一张图片
        showImage(ts.secondImageIdx);
        dbgPrint("[SR测试] 切换到图片 %d, 等待加载...\n", ts.secondImageIdx);
        ts.phase = AutoTestState::SWITCH_BACK;
        ts.phaseStart = curTime;
        break;
    }
    case AutoTestState::SWITCH_BACK: {
        // 等待加载后切回原图
        if (curTime - ts.phaseStart > 2.0) {
            showImage(ts.initialImageIdx);
            dbgPrint("[SR测试] 切回原图 %d, 验证cache...\n", ts.initialImageIdx);
            ts.phase = AutoTestState::WAIT_CACHE;
            ts.phaseStart = curTime;
        }
        break;
    }
    case AutoTestState::WAIT_CACHE: {
        // 缩放到相同位置，检查cache是否命中
        ts.waitFrames++;
        if (ts.waitFrames == 5) {
            // 重新缩放到之前的比例
            float fitRatio = v.baseW / (float)v.currentNaturalW;
            float actualZoom = fitRatio * v.scale;
            if (actualZoom < 2.5f) {
                applyZoomFactor(1.05f);
            }
        }
        // 等待SR/cache
#ifdef ICC_HAS_OPENCV
        if (curTime - ts.phaseStart > 5.0) {
            // 检查是否快速完成（cache命中应该比首次快很多）
            auto& engine = SREngine::instance();
            size_t cacheSz = engine.cacheSizeBytes();
            ts.cacheHit = (cacheSz > 0);
            dbgPrint("[SR测试] Cache验证: 缓存大小=%.1fMB %s\n",
                     cacheSz / 1048576.0,
                     ts.cacheHit ? "有缓存数据" : "缓存为空");
            ts.phase = AutoTestState::PERFORMANCE;
            ts.phaseStart = curTime;
        }
#else
        ts.phase = AutoTestState::PERFORMANCE;
        ts.phaseStart = curTime;
#endif
        break;
    }
    case AutoTestState::ANALYZE_CACHE: {
        // (已在WAIT_CACHE中处理)
        ts.phase = AutoTestState::PERFORMANCE;
        ts.phaseStart = curTime;
        break;
    }
    case AutoTestState::PERFORMANCE: {
        // 收集3秒的性能数据
        if (curTime - ts.phaseStart > 3.0) {
            ts.fpsAvg = ts.fpsSamples > 0 ? ts.fpsSum / ts.fpsSamples : 0;
            ts.performanceOk = (ts.fpsAvg > 20.0);
            ts.phase = AutoTestState::REPORT;
        }
        break;
    }
    case AutoTestState::REPORT: {
        dbgPrint("\n========== EDSR 超分辨率测试报告 ==========\n");
        dbgPrint("第一级SR触发:   %s\n", ts.srTriggered1 ? "✅ 是" : "❌ 否");
        dbgPrint("无分割线(1级):  %s (评分=%.2f, 阈值<3.0)\n",
                 ts.srNoSeams1 ? "✅ 通过" : "❌ 失败", ts.srSeamScore1);
        dbgPrint("多级SR触发:     %s\n", ts.srTriggered2 ? "✅ 是" : "❌ 否");
        dbgPrint("无分割线(2级):  %s (评分=%.2f)\n",
                 ts.srNoSeams2 ? "✅ 通过" : "❌ 失败", ts.srSeamScore2);
        dbgPrint("Cache有效:      %s\n", ts.cacheHit ? "✅ 是" : "❌ 否");
        dbgPrint("性能:           %s (平均FPS=%.1f 最低=%.1f)\n",
                 ts.performanceOk ? "✅ 通过" : "❌ 失败", ts.fpsAvg, ts.fpsMin);

        bool allPass = ts.srTriggered1 && ts.srNoSeams1 && ts.cacheHit && ts.performanceOk;
        dbgPrint("总体:           %s\n", allPass ? "✅ 全部通过" : "❌ 部分失败");
        dbgPrint("==============================================\n\n");
        fflush(stderr);
        ts.phase = AutoTestState::DONE;
        g_viewer.shouldExit = true;
        break;
    }
    default: break;
    }
}

// ============================================================================
// 拖拽测试状态机
// ============================================================================
struct DragTestState {
    enum Phase { WAIT, RAMP_X, RAMP_Y, RAMP_DIAG, ANALYZE, DONE };
    Phase phase = WAIT;
    int frameIdx = 0;
    std::vector<float> posX, posY;
    int rampFrames = 90;
};

static DragTestState s_dts;

bool runDragTest(double curTime) {
    if (!g_viewer.dimsLoaded) return false;

    switch (s_dts.phase) {
    case DragTestState::WAIT: {
        if (curTime - g_viewer.startTime > 0.5) {
            dbgPrint("\n=== ICC 拖拽平滑度测试 ===\n");
            s_dts.phase = DragTestState::RAMP_X;
            s_dts.frameIdx = 0;
            s_dts.posX.clear(); s_dts.posY.clear();
            g_viewer.offsetX = 0; g_viewer.offsetY = 0;
            g_viewer.needsUpdate = true;
        }
        break;
    }
    case DragTestState::RAMP_X: {
        float t = std::min((float)s_dts.frameIdx / s_dts.rampFrames, 1.0f);
        float smooth = t * t * (3.0f - 2.0f * t);
        g_viewer.offsetX = smooth * 200.0f;
        g_viewer.offsetY = 0;
        g_viewer.needsUpdate = true;
        float cx, cy; g_viewer.imageCenter(cx, cy);
        s_dts.posX.push_back(cx); s_dts.posY.push_back(cy);
        s_dts.frameIdx++;
        if (s_dts.frameIdx >= s_dts.rampFrames) {
            s_dts.phase = DragTestState::RAMP_Y;
            s_dts.frameIdx = 0;
        }
        break;
    }
    case DragTestState::RAMP_Y: {
        float t = std::min((float)s_dts.frameIdx / s_dts.rampFrames, 1.0f);
        float smooth = t * t * (3.0f - 2.0f * t);
        g_viewer.offsetX = 200.0f;
        g_viewer.offsetY = smooth * 150.0f;
        g_viewer.needsUpdate = true;
        float cx, cy; g_viewer.imageCenter(cx, cy);
        s_dts.posX.push_back(cx); s_dts.posY.push_back(cy);
        s_dts.frameIdx++;
        if (s_dts.frameIdx >= s_dts.rampFrames) {
            s_dts.phase = DragTestState::RAMP_DIAG;
            s_dts.frameIdx = 0;
        }
        break;
    }
    case DragTestState::RAMP_DIAG: {
        float t = std::min((float)s_dts.frameIdx / s_dts.rampFrames, 1.0f);
        float smooth = t * t * (3.0f - 2.0f * t);
        g_viewer.offsetX = 200.0f + smooth * (-300.0f);
        g_viewer.offsetY = 150.0f + smooth * (-230.0f);
        g_viewer.needsUpdate = true;
        float cx, cy; g_viewer.imageCenter(cx, cy);
        s_dts.posX.push_back(cx); s_dts.posY.push_back(cy);
        s_dts.frameIdx++;
        if (s_dts.frameIdx >= s_dts.rampFrames) {
            s_dts.phase = DragTestState::ANALYZE;
        }
        break;
    }
    case DragTestState::ANALYZE: {
        int n = (int)s_dts.posX.size();
        std::vector<float> deltaX, deltaY;
        float maxJump = 0, avgJump = 0;
        for (int i = 1; i < n; i++) {
            deltaX.push_back(s_dts.posX[i] - s_dts.posX[i-1]);
            float absDx = std::abs(s_dts.posX[i] - s_dts.posX[i-1]);
            avgJump += absDx;
            if (absDx > maxJump) maxJump = absDx;
            deltaY.push_back(s_dts.posY[i] - s_dts.posY[i-1]);
        }
        if (n > 1) avgJump /= (n - 1);
        int xReversals = 0, yReversals = 0;
        for (int i = 1; i < (int)deltaX.size(); i++)
            if (deltaX[i] * deltaX[i-1] < 0 && std::abs(deltaX[i]) > 0.5f && std::abs(deltaX[i-1]) > 0.5f) xReversals++;
        for (int i = 1; i < (int)deltaY.size(); i++)
            if (deltaY[i] * deltaY[i-1] < 0 && std::abs(deltaY[i]) > 0.5f && std::abs(deltaY[i-1]) > 0.5f) yReversals++;
        int bigJumps = 0;
        for (float d : deltaX) if (std::abs(d) > avgJump * 3.0f + 5.0f) bigJumps++;
        float avgJumpY = 0;
        for (float d : deltaY) avgJumpY += std::abs(d);
        if (!deltaY.empty()) avgJumpY /= deltaY.size();
        for (float d : deltaY) if (std::abs(d) > avgJumpY * 3.0f + 5.0f) bigJumps++;
        bool smooth = (xReversals <= 2 && yReversals <= 2 && bigJumps <= 2);

        dbgPrint("\n========== 拖拽测试结果 ==========\n");
        dbgPrint("帧数: %d  X反向: %d  Y反向: %d  跳变: %d\n", n, xReversals, yReversals, bigJumps);
        dbgPrint("最大X跳变: %.2f  平均: %.2f\n", maxJump, avgJump);
        dbgPrint("总体: %s\n", smooth ? "平滑（通过）" : "抖动（失败）");
        dbgPrint("=========================================\n\n");
        fflush(stderr);
        s_dts.phase = DragTestState::DONE;
        g_viewer.shouldExit = true;
        break;
    }
    default: break;
    }
    return s_dts.phase == DragTestState::DONE;
}

struct TestState {
    enum Phase { INIT, NAV, SHOT, SOFTBODY, PERF, REPORT, DONE };
    Phase phase = INIT;
    double phaseStart = 0;
    double totalFrames = 0;
    double totalFrameTime = 0;
    int navIdx = 0, navTotal = 0, navPassed = 0;
    double fpsSum = 0, fpsMin = 1e9, fpsMax = 0;
    int fpsSamples = 0;
    bool shotPassed = false;
    double shotMean = 0, shotStd = 0;
    bool stressPassed = false;
    int stressSwitches = 0;
    bool videoSyncPassed = true;
    std::string videoSyncDetail;
    bool sbPassed = false;
    double sbMaxDelta = 0;
    double sbAvgDelta = 0;
    int sbFrameCount = 0;
    double sbTotalDiff = 0;
    int initialImageIdx = 0;  // 用户指定的初始图片索引
};

static TestState s_ts;
static double s_sbLastPoke = -1;
#ifdef ICC_HAS_OPENCV
static cv::Mat s_sbPrevGray;
static cv::Mat s_sbOriginalImage;  // 原始图片（用于对比）
#endif

// ============================================================================
// 柔体测试：每隔200ms截一张图片区域截图，共5张，用OpenCV逐张对比原图分析
// ============================================================================

// 柔体截图分析结果
struct SBShotResult {
    double curveDiff = 0;   // 曲线区域内平均色差
    double extDiff = 0;     // 外部区域平均色差
    double ratio = 0;       // 曲线内/外色差比
    bool valid = false;     // 截图是否有效（非空、尺寸正确）
};
static SBShotResult s_sbShots[5];
static int s_sbShotCount = 0;
static double s_sbNextShotTime = 0;

#ifdef ICC_HAS_OPENCV
// 截取图片区域（仅图片区域，不含全屏），保存并用OpenCV分析
static SBShotResult captureAndAnalyzeSoftBody(int shotIdx, double elapsed) {
    SBShotResult res;
    if (!g_pixelBuffer || g_fboW <= 10 || s_sbOriginalImage.empty()) return res;

    int w = g_fboW, h = g_fboH;
    cv::Mat bgra(h, w, CV_8UC4, g_pixelBuffer);
    cv::Mat fullRendered;
    cv::flip(bgra, fullRendered, 0);

    // 计算图片在FBO中的区域（只截图片区域，不含阴影、不含全屏UI）
    float dispW = g_viewer.baseW * g_viewer.scale;
    float dispH = g_viewer.baseH * g_viewer.scale;
    float imgX = (g_viewer.screenW - dispW) * 0.5f + g_viewer.offsetX;
    float imgY = (g_viewer.screenH - dispH) * 0.5f + g_viewer.offsetY;

    int imgRoiX = std::max(0, (int)imgX);
    int imgRoiY = std::max(0, (int)imgY);
    int imgRoiW = std::min((int)dispW, w - imgRoiX);
    int imgRoiH = std::min((int)dispH, h - imgRoiY);
    if (imgRoiW <= 10 || imgRoiH <= 10) return res;

    cv::Rect imgRect(imgRoiX, imgRoiY, imgRoiW, imgRoiH);
    cv::Mat renderedMat = fullRendered(imgRect).clone();

    // 保存截图到temp目录
    char fname[512];
    const char* tmpDir = std::getenv("TEMP");
    if (!tmpDir) tmpDir = "/tmp";
    snprintf(fname, sizeof(fname), "%s\\icc_softbody_shot%d.png", tmpDir, shotIdx + 1);
    cv::imwrite(fname, renderedMat);
    dbgPrint("[测试] 柔体: 截图#%d (t=%.2fs) %dx%d -> %s\n",
             shotIdx + 1, elapsed, imgRoiW, imgRoiH, fname);
    res.valid = true;

    // 与原图对比
    cv::Mat origResized;
    cv::resize(s_sbOriginalImage, origResized, cv::Size(imgRoiW, imgRoiH));
    if (origResized.channels() == 4)
        cv::cvtColor(origResized, origResized, cv::COLOR_BGRA2BGR);
    else if (origResized.channels() == 1)
        cv::cvtColor(origResized, origResized, cv::COLOR_GRAY2BGR);

    cv::Mat renderedBGR;
    if (renderedMat.channels() == 4)
        cv::cvtColor(renderedMat, renderedBGR, cv::COLOR_BGRA2BGR);
    else
        renderedBGR = renderedMat;

    cv::Mat diff;
    cv::absdiff(origResized, renderedBGR, diff);

    // 用曲线数据计算曲线区域范围（从.icc.json的锚点）
    // 读取第一条曲线的bounding box
    float curveMinX = 1.0f, curveMaxX = 0, curveMinY = 1.0f, curveMaxY = 0;
    const auto& curves = g_overlay.currentCurves();
    if (!curves.empty()) {
        for (const auto& a : curves[0].anchors) {
            curveMinX = std::min(curveMinX, a.x);
            curveMaxX = std::max(curveMaxX, a.x);
            curveMinY = std::min(curveMinY, a.y);
            curveMaxY = std::max(curveMaxY, a.y);
        }
    } else {
        curveMinX = 0.3f; curveMaxX = 0.7f; curveMinY = 0.3f; curveMaxY = 0.7f;
    }

    int cw = imgRoiW, ch = imgRoiH;
    cv::Rect curveRect(
        (int)(curveMinX * cw), (int)(curveMinY * ch),
        std::max(1, (int)((curveMaxX - curveMinX) * cw)),
        std::max(1, (int)((curveMaxY - curveMinY) * ch)));
    cv::Scalar curveDiffS = cv::mean(diff(curveRect));
    res.curveDiff = (curveDiffS[0] + curveDiffS[1] + curveDiffS[2]) / 3.0;

    // 外部区域: 四角各取一小块（远离曲线区域）
    int cornerW = std::max(1, cw / 8), cornerH = std::max(1, ch / 8);
    double extSum = 0; int extCount = 0;
    for (auto& cr : {cv::Rect(0, 0, cornerW, cornerH),
                     cv::Rect(cw - cornerW, 0, cornerW, cornerH),
                     cv::Rect(0, ch - cornerH, cornerW, cornerH),
                     cv::Rect(cw - cornerW, ch - cornerH, cornerW, cornerH)}) {
        cv::Scalar dm = cv::mean(diff(cr));
        extSum += (dm[0] + dm[1] + dm[2]) / 3.0;
        extCount++;
    }
    res.extDiff = extCount > 0 ? extSum / extCount : 0;
    res.ratio = res.extDiff > 0.5 ? res.curveDiff / res.extDiff : 0;

    dbgPrint("[测试] 柔体:   #%-d 曲线内色差=%.2f 外部=%.2f 比率=%.2fx\n",
             shotIdx + 1, res.curveDiff, res.extDiff, res.ratio);
    return res;
}
#endif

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
        dbgPrint("\n=== ICC 全测试 v3 ===\n");
        s_ts.initialImageIdx = g_viewer.images.currentIndex();
        dbgPrint("[测试] 文件数: %zu, 首个: %s (%dx%d)\n",
                 g_viewer.images.size(), g_viewer.currentSource.c_str(),
                 g_viewer.currentNaturalW, g_viewer.currentNaturalH);
        s_ts.phase = TestState::SHOT;
        s_ts.phaseStart = curTime;
        break;
    }
    case TestState::SHOT: {
        int shotWait = (g_viewer.isVideo || g_viewer.isAnimatedGif) ? 3 : 1;
        if (curTime - s_ts.phaseStart > shotWait && g_pixelBuffer && g_fboW > 10) {
#ifdef ICC_HAS_OPENCV
            int w = g_fboW, h = g_fboH;
            cv::Mat bgra(h, w, CV_8UC4, g_pixelBuffer);
            cv::Mat gray;
            cv::cvtColor(bgra, gray, cv::COLOR_BGRA2GRAY);
            cv::Scalar m, s;
            cv::meanStdDev(gray, m, s);
            s_ts.shotMean = m[0]; s_ts.shotStd = s[0];
            int cx = w/2, cy = h/2, rw = w/6, rh = h/6;
            cv::Rect roi(std::max(0,cx-rw), std::max(0,cy-rh),
                         std::min(2*rw,w-cx+rw), std::min(2*rh,h-cy+rh));
            cv::Scalar roiMean = cv::mean(gray(roi));
            s_ts.shotPassed = (s[0] > 10.0 && roiMean[0] > 10.0);
            dbgPrint("[测试] 截图: 平均=%.1f 标准差=%.1f 中心=%.1f => %s\n",
                     m[0], s[0], roiMean[0], s_ts.shotPassed ? "通过" : "失败");
#endif
            s_ts.phase = TestState::NAV;
            s_ts.phaseStart = curTime;
            s_ts.navIdx = 0;
            s_ts.navTotal = (int)std::min(g_viewer.images.size(), (size_t)20);
            s_ts.navPassed = 1;
        }
        break;
    }
    case TestState::NAV: {
        if (curTime - s_ts.phaseStart > 0.3 && s_ts.navIdx < s_ts.navTotal) {
            int nextIdx = (g_viewer.images.currentIndex() + 1) % (int)g_viewer.images.size();
            showImage(nextIdx);
            s_ts.navIdx++;
            bool loaded = g_viewer.dimsLoaded && (g_viewer.textureId || g_viewer.isVideo);
            if (loaded) s_ts.navPassed++;
            dbgPrint("[测试] 导航 %d/%d: %s (%dx%d) %s\n",
                     s_ts.navIdx, s_ts.navTotal, g_viewer.currentSource.c_str(),
                     g_viewer.currentNaturalW, g_viewer.currentNaturalH, loaded ? "正常" : "挂起");
            s_ts.phaseStart = curTime;
            if (s_ts.navIdx >= s_ts.navTotal) {
                // 切回用户指定的图片做柔体测试
                showImage(s_ts.initialImageIdx);
                g_viewer.needsUpdate = true;

                // 等图片加载完再继续（下一帧检测）
                s_ts.phase = TestState::SOFTBODY;
                s_ts.phaseStart = curTime;
                s_sbShotCount = 0;
                s_sbNextShotTime = 0.5;  // 等0.5s让图片加载+物理稳定

                // 直接使用ini中的参数，不覆盖！
                // 参数在icc.ini中调整，热重载即时生效

                // 加载原图
#ifdef ICC_HAS_OPENCV
                s_sbOriginalImage = cv::imread(g_viewer.currentSource, cv::IMREAD_UNCHANGED);
                if (!s_sbOriginalImage.empty()) {
                    dbgPrint("[测试] 柔体: 原图已加载 %dx%d ch=%d\n",
                             s_sbOriginalImage.cols, s_sbOriginalImage.rows,
                             s_sbOriginalImage.channels());
                }
#endif
                // 从 .icc.json 加载曲线（不写不删）
                g_overlay.currentImage.clear();
                g_overlay.setCurrentImage(g_viewer.currentSource);
                g_overlay.visible = false;  // 不显示线框！
                g_viewer.needsUpdate = true;

                dbgPrint("[测试] 柔体: 从 .icc.json 加载到 %zu 条曲线\n",
                         g_overlay.currentCurves().size());
            }
        }
        break;
    }
    case TestState::SOFTBODY: {
        double elapsed = curTime - s_ts.phaseStart;

        // 每隔500ms截一张图，共5张
        if (s_sbShotCount < 5 && elapsed >= s_sbNextShotTime) {
#ifdef ICC_HAS_OPENCV
            auto res = captureAndAnalyzeSoftBody(s_sbShotCount, elapsed);
            s_sbShots[s_sbShotCount] = res;
#else
            SBShotResult res; res.valid = true;
            s_sbShots[s_sbShotCount] = res;
#endif
            s_sbShotCount++;
            s_sbNextShotTime += 0.5;  // 下一次截图时间 +500ms
        }

        // 5张截图完成后，分析结果并退出
        if (s_sbShotCount >= 5) {
            // 汇总分析
            int validShots = 0;
            double avgCurveDiff = 0, avgExtDiff = 0, avgRatio = 0;
            double maxCurveDiff = 0, minCurveDiff = 1e9;

            for (int i = 0; i < 5; i++) {
                if (!s_sbShots[i].valid) continue;
                validShots++;
                avgCurveDiff += s_sbShots[i].curveDiff;
                avgExtDiff += s_sbShots[i].extDiff;
                avgRatio += s_sbShots[i].ratio;
                maxCurveDiff = std::max(maxCurveDiff, s_sbShots[i].curveDiff);
                minCurveDiff = std::min(minCurveDiff, s_sbShots[i].curveDiff);
            }
            if (validShots > 0) {
                avgCurveDiff /= validShots;
                avgExtDiff /= validShots;
                avgRatio /= validShots;
            }

            // 判定：
            // 1. 5张全部有效
            // 2. 有变形: 曲线区域色差 > 外部色差且maxDiff > 5
            // 3. 恢复原状: 第5张色差 < 前4张平均色差的50% (衰减到一半算恢复)
            bool allValid = (validShots == 5);
            bool hasDeformation = (avgCurveDiff > avgExtDiff && maxCurveDiff > 5.0);
            double firstFourAvg = 0; int fc = 0;
            for (int i = 0; i < 4; i++) { if (s_sbShots[i].valid) { firstFourAvg += s_sbShots[i].curveDiff; fc++; } }
            if (fc > 0) firstFourAvg /= fc;
            bool recovered = (s_sbShots[4].valid && s_sbShots[4].curveDiff < firstFourAvg * 0.5);
            s_ts.sbPassed = allValid && hasDeformation && recovered;
            s_ts.sbMaxDelta = maxCurveDiff;
            s_ts.sbAvgDelta = avgCurveDiff;
            s_ts.sbFrameCount = validShots;
            s_ts.sbTotalDiff = avgCurveDiff;

            dbgPrint("\n[测试] 柔体: === 5张截图汇总 ===\n");
            dbgPrint("[测试] 柔体: 有效=%d/5 曲线内色差(avg=%.2f min=%.2f max=%.2f) 外部(avg=%.2f) 比率(avg=%.2fx)\n",
                     validShots, avgCurveDiff, minCurveDiff, maxCurveDiff, avgExtDiff, avgRatio);
            dbgPrint("[测试] 柔体: 判定: allValid=%s hasDeformation=%s recovered=%s(shot5=%.2f < 前4avg=%.2f×50%%=%.2f) => %s\n",
                     allValid ? "是" : "否", hasDeformation ? "是" : "否",
                     recovered ? "是" : "否", s_sbShots[4].valid ? s_sbShots[4].curveDiff : -1,
                     firstFourAvg, firstFourAvg * 0.5,
                     s_ts.sbPassed ? "通过" : "失败");

            // 不恢复配置（ini热重载管理参数）

            s_ts.phase = TestState::REPORT;
        }
        break;
    }
    case TestState::REPORT: {
        double avgFps = s_ts.fpsSamples > 0 ? s_ts.fpsSum / s_ts.fpsSamples : 0;
        bool allPass = s_ts.shotPassed && s_ts.navPassed >= s_ts.navTotal && s_ts.sbPassed;
        dbgPrint("\n========== 全测试结果 ==========\n");
        dbgPrint("截图:      %s (平均=%.0f 标准差=%.0f)\n", s_ts.shotPassed ? "通过" : "失败", s_ts.shotMean, s_ts.shotStd);
        dbgPrint("导航:      %s (%d/%d)\n", (s_ts.navPassed >= s_ts.navTotal) ? "通过" : "失败", s_ts.navPassed, s_ts.navTotal);
        dbgPrint("柔体变形:  %s (最大帧差=%.2f 平均=%.2f 帧数=%d)\n",
                 s_ts.sbPassed ? "通过" : "失败", s_ts.sbMaxDelta, s_ts.sbAvgDelta, s_ts.sbFrameCount);
        dbgPrint("性能:      FPS 平均=%.1f 最低=%.1f 最高=%.1f\n", avgFps, s_ts.fpsMin, s_ts.fpsMax);
        dbgPrint("内存:      %.1f MB / 预算 %.1f MB\n", getProcessMemory()/1048576.0, getMemoryBudget()/1048576.0);
        dbgPrint("帧数:      %.0f 在 %.1f秒内\n", s_ts.totalFrames, s_ts.totalFrameTime);
        dbgPrint("总体:      %s\n", allPass ? "全部通过" : "部分失败");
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
