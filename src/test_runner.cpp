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
static float s_savedGravity = 0, s_savedBulge = 0, s_savedDomeRatio = 0;
static float s_savedDamping = 0, s_savedInitialImpulse = 0, s_savedStiffness = 0;
static float s_savedDragInfluence = 0, s_savedSpringK = 0;
static int s_savedIterations = 0;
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

                // 设置高柔软度参数
                s_savedGravity = g_config.sbGravity;
                s_savedBulge = g_config.sbBulge;
                s_savedDomeRatio = g_config.sbDomeRatio;
                s_savedDamping = g_config.sbDamping;
                s_savedInitialImpulse = g_config.sbInitialImpulse;
                s_savedStiffness = g_config.sbStiffness;
                s_savedDragInfluence = g_config.sbDragInfluence;
                s_savedSpringK = g_config.sbSpringK;
                s_savedIterations = g_config.sbIterations;

                g_config.sbGravity = 0.08f;
                g_config.sbBulge = 0.8f;
                g_config.sbDomeRatio = 1.0f;
                g_config.sbDamping = 0.88f;   // 更低衰减→更明显振荡
                g_config.sbInitialImpulse = 0.4f;  // 更大初始冲量
                g_config.sbStiffness = 0.15f;
                g_config.sbSpringK = 0.20f;   // 弹簧>重力, 维持dome
                g_config.sbDragInfluence = 0.15f;
                g_config.sbIterations = 4;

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

        // 每隔200ms截一张图，共5张
        if (s_sbShotCount < 5 && elapsed >= s_sbNextShotTime) {
#ifdef ICC_HAS_OPENCV
            auto res = captureAndAnalyzeSoftBody(s_sbShotCount, elapsed);
            s_sbShots[s_sbShotCount] = res;
#else
            SBShotResult res; res.valid = true;
            s_sbShots[s_sbShotCount] = res;
#endif
            s_sbShotCount++;
            s_sbNextShotTime += 0.2;  // 下一次截图时间 +200ms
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

            // 判定：5张全部有效 + 曲线区域色差 > 外部色差（有局部变形）
            bool allValid = (validShots == 5);
            bool hasDeformation = (avgCurveDiff > avgExtDiff && maxCurveDiff > 5.0);
            s_ts.sbPassed = allValid && hasDeformation;
            s_ts.sbMaxDelta = maxCurveDiff;
            s_ts.sbAvgDelta = avgCurveDiff;
            s_ts.sbFrameCount = validShots;
            s_ts.sbTotalDiff = avgCurveDiff;

            dbgPrint("\n[测试] 柔体: === 5张截图汇总 ===\n");
            dbgPrint("[测试] 柔体: 有效=%d/5 曲线内色差(avg=%.2f min=%.2f max=%.2f) 外部(avg=%.2f) 比率(avg=%.2fx)\n",
                     validShots, avgCurveDiff, minCurveDiff, maxCurveDiff, avgExtDiff, avgRatio);
            dbgPrint("[测试] 柔体: 判定: allValid=%s hasDeformation=%s => %s\n",
                     allValid ? "是" : "否", hasDeformation ? "是" : "否",
                     s_ts.sbPassed ? "通过" : "失败");

            // 恢复配置
            g_config.sbGravity = s_savedGravity;
            g_config.sbBulge = s_savedBulge;
            g_config.sbDomeRatio = s_savedDomeRatio;
            g_config.sbDamping = s_savedDamping;
            g_config.sbInitialImpulse = s_savedInitialImpulse;
            g_config.sbStiffness = s_savedStiffness;
            g_config.sbSpringK = s_savedSpringK;
            g_config.sbDragInfluence = s_savedDragInfluence;
            g_config.sbIterations = s_savedIterations;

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
