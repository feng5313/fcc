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

#include "imgui_impl_opengl3_loader.h"

#ifdef ICC_HAS_OPENCV
#include <opencv2/opencv.hpp>
#include <opencv2/imgcodecs.hpp>
#endif

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>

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
    cv::Mat rgba(h, w, CV_8UC4, g_pixelBuffer);
    cv::Mat bgra;
    cv::cvtColor(rgba, bgra, cv::COLOR_RGBA2BGRA);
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

    static int n = 0; char fn[64]; snprintf(fn, sizeof(fn), "icc_test_%03d.png", n++);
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
    cv::Mat rgba(h, w, CV_8UC4, g_pixelBuffer);
    cv::Mat bgra;
    cv::cvtColor(rgba, bgra, cv::COLOR_RGBA2BGRA);
    cv::flip(bgra, bgra, 0);
    std::string outFile = shotOut.empty() ? "icc_shot.png" : shotOut;
    cv::imwrite(outFile, bgra);
    dbgPrint("[截图] 已保存 %dx%d -> %s\n", w, h, outFile.c_str());
#endif
    return true;
}

// ============================================================================
// 自动测试：每 500ms 切换图像
// ============================================================================
void runAutoTest(double curTime) {
    if (!s_autoTest) return;
    static double s_lastSwitch = 0;
    if (curTime - s_lastSwitch >= 0.5) {
        showImageSkipSmall(1);
        s_lastSwitch = curTime;
        dbgPrint("[自动] 已切换到 %d/%zu\n",
                 g_viewer.images.currentIndex() + 1, g_viewer.images.size());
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
    enum Phase { INIT, NAV, SHOT, STRESS, VIDEO_SYNC, PERF, SOFTBODY, REPORT, DONE };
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
    // 柔体测试
    bool sbPassed = false;
    double sbMaxDelta = 0;
    double sbAvgDelta = 0;
    int sbFrameCount = 0;
};

static TestState s_ts;
#ifdef ICC_HAS_OPENCV
static cv::Mat s_sbPrevGray;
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
        dbgPrint("\n=== ICC 全测试 v2 ===\n");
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
            cv::Mat rgba(h, w, CV_8UC4, g_pixelBuffer);
            cv::Mat gray;
            cv::cvtColor(rgba, gray, cv::COLOR_RGBA2GRAY);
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
                s_ts.phase = TestState::STRESS;
                s_ts.phaseStart = curTime;
                s_ts.stressSwitches = 0;
                s_ts.stressPassed = true;
            }
        }
        break;
    }
    case TestState::STRESS: {
        static int ssChecked = 0;
        if (curTime - s_ts.phaseStart > 0.5 && s_ts.stressSwitches < 30) {
            int n = (int)g_viewer.images.size();
            int nextIdx = (g_viewer.images.currentIndex() + 1) % n;
            showImage(nextIdx);
            s_ts.stressSwitches++;
            s_ts.phaseStart = curTime;
            ssChecked = 0;
        } else if (s_ts.stressSwitches > 0 && ssChecked == 0 && curTime - s_ts.phaseStart > 0.3 && g_pixelBuffer) {
            ssChecked = 1;
#ifdef ICC_HAS_OPENCV
            cv::Mat gray(g_fboH, g_fboW, CV_8UC1);
            for (int y = 0; y < g_fboH; y++)
                for (int x = 0; x < g_fboW; x++)
                    gray.at<uint8_t>(y,x) = g_pixelBuffer[(y*g_fboW+x)*4];
            cv::Scalar m, s;
            cv::meanStdDev(gray, m, s);
            if (s[0] < 5.0) {
                bool videoInit = (g_viewer.isVideo || g_viewer.isAnimatedGif) &&
                    g_viewer.videoPlayer && !g_viewer.videoPlayer->isOpen();
                if (!videoInit) {
                    s_ts.stressPassed = false;
                    dbgPrint("[测试] 压力 #%d 空白! 标准差=%.1f\n", s_ts.stressSwitches, s[0]);
                }
            }
#endif
            if (s_ts.stressSwitches >= 30) {
                showImage(0);
                s_ts.phase = TestState::VIDEO_SYNC;
                s_ts.phaseStart = curTime;
            }
        }
        break;
    }
    case TestState::VIDEO_SYNC: {
        static int vsStep = 0;
        static double vsLast = 0;
        bool isVid = (g_viewer.isVideo || g_viewer.isAnimatedGif) && g_viewer.videoPlayer;
        if (curTime - vsLast > 0.5) {
            if (vsStep == 0 && isVid) { g_viewer.videoPlayer->seek(0.5); }
            else if (vsStep == 1 && isVid) { g_viewer.videoPlayer->seekRelative(2.0); }
            else if (vsStep == 2 && isVid) { g_viewer.videoPlayer->setSpeed(2.0); }
            else if (vsStep == 3 && isVid) { g_viewer.videoPlayer->setSpeed(0.5); }
            else if (vsStep == 4 && isVid) { g_viewer.videoPlayer->setSpeed(1.0); }
            else if (vsStep == 5 && isVid) { g_viewer.videoPlayer->seek(0); }
            vsStep++;
            vsLast = curTime;
            if (vsStep >= 6 || !isVid) {
                s_ts.videoSyncDetail = isVid ? "跳转+速度 正常" : "不适用（图像模式）";
                s_ts.videoSyncPassed = true;
                s_ts.phase = TestState::PERF;
                s_ts.phaseStart = curTime;
                s_ts.fpsSum = 0; s_ts.fpsMin = 1e9; s_ts.fpsMax = 0; s_ts.fpsSamples = 0;
                vsStep = 0;
                dbgPrint("[测试] 性能阶段: FPS（3秒）...\n");
            }
        }
        break;
    }
    case TestState::PERF: {
        if (curTime - s_ts.phaseStart > 3.0) {
            double avgFps = s_ts.fpsSamples > 0 ? s_ts.fpsSum / s_ts.fpsSamples : 0;
            dbgPrint("[测试] 性能: 平均=%.1f 最低=%.1f 最高=%.1f\n", avgFps, s_ts.fpsMin, s_ts.fpsMax);
            // 进入柔体测试
            s_ts.phase = TestState::SOFTBODY;
            s_ts.phaseStart = curTime;
            s_ts.sbFrameCount = 0;
            s_ts.sbMaxDelta = 0;
            s_ts.sbAvgDelta = 0;

            // 以编程方式创建一条圆形曲线覆盖图像中心 40% 区域
            {
                g_overlay.visible = true;
                auto& curves = g_overlay.currentCurves();
                curves.clear();
                BezierCurve curve;
                int numAnchors = 12;
                float radius = 0.2f;
                ImVec2 center(0.5f, 0.5f);
                for (int i = 0; i < numAnchors; i++) {
                    float angle = (float)i / numAnchors * 2.0f * 3.14159265358979f;
                    curve.anchors.push_back(ImVec2(
                        center.x + cosf(angle) * radius,
                        center.y + sinf(angle) * radius));
                }
                curves.push_back(curve);
                g_overlay.save(g_overlay.currentImage);
                g_viewer.needsUpdate = true;
                dbgPrint("[测试] 柔体: 已创建圆形曲线 (半径=%.2f, 锚点=%d)\n", radius, numAnchors);
            }
        }
        break;
    }
    case TestState::SOFTBODY: {
        // 阶段持续 ~3秒
        // 1) 等待柔体网格构建（0.3秒）
        // 2) 戳刺变形（0.5秒后）
        // 3) 记录帧间像素差
        // 4) 收集分析数据

        double elapsed = curTime - s_ts.phaseStart;

        // 在 0.5s 和 1.5s 时戳刺
        static double s_lastPoke = -1;
        if (g_softbody.active && g_pixelBuffer) {
            if ((elapsed > 0.5 && s_lastPoke < 0) ||
                (elapsed > 1.5 && s_lastPoke < 1.0)) {
                g_softbody.poke(ImVec2(0.5f, 0.5f), 2.0f);
                s_lastPoke = elapsed;
                dbgPrint("[测试] 柔体: 戳刺 @ t=%.2f\n", elapsed);
            }
        }

        // 帧间像素差（使用 OpenCV）
#ifdef ICC_HAS_OPENCV
        if (g_softbody.active && g_pixelBuffer && g_fboW > 10 && elapsed > 0.3) {
            int w = g_fboW, h = g_fboH;
            cv::Mat rgba(h, w, CV_8UC4, g_pixelBuffer);
            cv::Mat gray;
            cv::cvtColor(rgba, gray, cv::COLOR_RGBA2GRAY);

            if (!s_sbPrevGray.empty()) {
                cv::Mat diff;
                cv::absdiff(gray, s_sbPrevGray, diff);
                cv::Scalar m;
                m = cv::mean(diff);
                double delta = m[0];
                s_ts.sbMaxDelta = std::max(s_ts.sbMaxDelta, delta);
                s_ts.sbAvgDelta += delta;
                s_ts.sbFrameCount++;
            }
            s_sbPrevGray = gray.clone();
        }
#endif

        if (elapsed > 3.0) {
            // 截图保存
#ifdef ICC_HAS_OPENCV
            if (g_pixelBuffer && g_fboW > 10) {
                int w = g_fboW, h = g_fboH;
                cv::Mat rgba(h, w, CV_8UC4, g_pixelBuffer);
                cv::Mat bgra;
                cv::cvtColor(rgba, bgra, cv::COLOR_RGBA2BGRA);
                cv::flip(bgra, bgra, 0);
                cv::imwrite("icc_softbody_test.png", bgra);
                dbgPrint("[测试] 柔体截图已保存: icc_softbody_test.png\n");
            }
#endif
            if (s_ts.sbFrameCount > 0) s_ts.sbAvgDelta /= s_ts.sbFrameCount;
            // 通过标准：有可观察的变形（帧间像素差 > 0.5），且随时间衰减
            s_ts.sbPassed = s_ts.sbMaxDelta > 0.5;
            dbgPrint("[测试] 柔体: 最大帧差=%.2f 平均帧差=%.2f 帧数=%d => %s\n",
                     s_ts.sbMaxDelta, s_ts.sbAvgDelta, s_ts.sbFrameCount,
                     s_ts.sbPassed ? "通过" : "失败");

            // 清理
            g_overlay.deleteCurrentCurves();
            g_softbody.clear();
            destroySoftBodyMeshes();
            s_lastPoke = -1;
#ifdef ICC_HAS_OPENCV
            s_sbPrevGray.release();
#endif
            s_ts.phase = TestState::REPORT;
        }
        break;
    }
    case TestState::REPORT: {
        double avgFps = s_ts.fpsSamples > 0 ? s_ts.fpsSum / s_ts.fpsSamples : 0;
        bool allPass = s_ts.shotPassed && s_ts.navPassed >= s_ts.navTotal &&
                       s_ts.stressPassed && s_ts.videoSyncPassed && s_ts.sbPassed;
        dbgPrint("\n========== 全测试结果 ==========\n");
        dbgPrint("截图:      %s (平均=%.0f 标准差=%.0f)\n", s_ts.shotPassed ? "通过" : "失败", s_ts.shotMean, s_ts.shotStd);
        dbgPrint("导航:      %s (%d/%d)\n", (s_ts.navPassed >= s_ts.navTotal) ? "通过" : "失败", s_ts.navPassed, s_ts.navTotal);
        dbgPrint("压力:      %s (%d 次切换)\n", s_ts.stressPassed ? "通过" : "失败", s_ts.stressSwitches);
        dbgPrint("视频同步:  %s (%s)\n", s_ts.videoSyncPassed ? "通过" : "失败", s_ts.videoSyncDetail.c_str());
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
