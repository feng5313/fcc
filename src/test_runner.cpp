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
    // 柔体测试
    bool sbPassed = false;
    double sbMaxDelta = 0;
    double sbAvgDelta = 0;
    int sbFrameCount = 0;
    double sbTotalDiff = 0;  // 原图vs渲染色差
};

static TestState s_ts;
static double s_sbLastPoke = -1;
static float s_savedGravity = 0, s_savedBulge = 0, s_savedDomeRatio = 0;
static float s_savedDamping = 0, s_savedRestoreStrength = 0, s_savedStiffness = 0;
static int s_savedIterations = 0;
#ifdef ICC_HAS_OPENCV
static cv::Mat s_sbPrevGray;
static cv::Mat s_sbOriginalImage;  // 原始图片（用于对比）
#endif

// ============================================================================
// 辅助：向图片目录写入 .icc.json 曲线数据
// ============================================================================
static void writeTestIccJson(const std::string& imagePath) {
    namespace fs = std::filesystem;
    fs::path p(imagePath);
    std::string dir = p.parent_path().string();
    std::string fname = p.filename().string();
    fs::path jsonPath = fs::path(dir) / ".icc.json";

    // 归一化路径分隔符
    for (auto& c : dir) if (c == '\\') c = '/';

    // 圆形曲线：中心 (0.5, 0.5)，半径 0.2，12 个锚点
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(6);
    oss << "{\n  \"images\": {\n";
    oss << "    \"" << fname << "\": {\n";
    oss << "      \"curves\": [\n";
    oss << "        { \"anchors\": [";
    int numAnchors = 12;
    float radius = 0.2f;
    for (int i = 0; i < numAnchors; i++) {
        float angle = (float)i / numAnchors * 2.0f * 3.14159265358979f;
        float x = 0.5f + cosf(angle) * radius;
        float y = 0.5f + sinf(angle) * radius;
        if (i > 0) oss << ", ";
        oss << "[" << x << ", " << y << "]";
    }
    oss << "] }\n";
    oss << "      ]\n";
    oss << "    }\n";
    oss << "  }\n}\n";

    std::ofstream f(fs::u8path(jsonPath.string()));
    if (f) {
        f << oss.str();
        dbgPrint("[测试] 柔体: 已写入 %s\n", jsonPath.string().c_str());
    }
}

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
                // 直接进入柔体测试
                s_ts.phase = TestState::SOFTBODY;
                s_ts.phaseStart = curTime;
                s_ts.sbFrameCount = 0;
                s_ts.sbMaxDelta = 0;
                s_ts.sbAvgDelta = 0;

                // 设置高柔软度 + 重力下垂参数
                s_savedGravity = g_config.sbGravity;
                s_savedBulge = g_config.sbBulge;
                s_savedDomeRatio = g_config.sbDomeRatio;
                s_savedDamping = g_config.sbDamping;
                s_savedRestoreStrength = g_config.sbRestoreStrength;
                s_savedStiffness = g_config.sbStiffness;
                s_savedIterations = g_config.sbIterations;
                // 高柔软度测试参数：适度重力→半球下垂振荡
                g_config.sbGravity = 3.0f;        // 适度重力下垂
                g_config.sbBulge = 0.8f;          // 强透视凸起
                g_config.sbDomeRatio = 0.5f;      // 较高半球
                g_config.sbDamping = 0.95f;       // 中等弹性
                g_config.sbRestoreStrength = 100.0f; // 强回弹(防压塌)
                g_config.sbStiffness = 0.3f;      // 中等约束刚度
                g_config.sbIterations = 4;        // PBD迭代

                // 加载原始图片到 OpenCV Mat（用于后续对比）
#ifdef ICC_HAS_OPENCV
                s_sbOriginalImage = cv::imread(g_viewer.currentSource, cv::IMREAD_UNCHANGED);
                if (!s_sbOriginalImage.empty()) {
                    dbgPrint("[测试] 柔体: 原图已加载 %dx%d ch=%d\n",
                             s_sbOriginalImage.cols, s_sbOriginalImage.rows, s_sbOriginalImage.channels());
                }
#endif
                // 向图片目录写入 .icc.json 曲线数据
                writeTestIccJson(g_viewer.currentSource);

                // 重新加载 overlay（强制从 JSON 重新加载）
                g_overlay.resetInteraction();
                g_overlay.imageCurves.clear();
                g_overlay.currentImage.clear();  // 强制 setCurrentImage 重新加载
                g_overlay.setCurrentImage(g_viewer.currentSource);
                g_overlay.visible = true;
                g_viewer.needsUpdate = true;

                dbgPrint("[测试] 柔体: 从 .icc.json 加载到 %zu 条曲线\n",
                         g_overlay.currentCurves().size());
            }
        }
        break;
    }
    case TestState::SOFTBODY: {
        double elapsed = curTime - s_ts.phaseStart;

        // 帧间像素差（使用 OpenCV）—— 只检测图片区域内曲线区域的变化
#ifdef ICC_HAS_OPENCV
        if (!g_overlay.currentCurves().empty() && g_pixelBuffer && g_fboW > 10 && elapsed > 0.1) {
            int w = g_fboW, h = g_fboH;
            // 只截取图片中心区域（曲线在中心附近）
            float dispW = g_viewer.baseW * g_viewer.scale;
            float dispH = g_viewer.baseH * g_viewer.scale;
            float imgX = (g_viewer.screenW - dispW) * 0.5f + g_viewer.offsetX;
            float imgY = (g_viewer.screenH - dispH) * 0.5f + g_viewer.offsetY;
            // 曲线区域 ~[0.25,0.75]² of image
            int rx = std::max(0, (int)(imgX + 0.25f * dispW));
            int ry = std::max(0, (int)(imgY + 0.25f * dispH));
            int rw = std::min((int)(0.5f * dispW), w - rx);
            int rh = std::min((int)(0.5f * dispH), h - ry);
            if (rw > 10 && rh > 10) {
                cv::Mat rgba(h, w, CV_8UC4, g_pixelBuffer);
                cv::Mat roi = rgba(cv::Rect(rx, ry, rw, rh));
                cv::Mat gray;
                cv::cvtColor(roi, gray, cv::COLOR_RGBA2GRAY);
                if (!s_sbPrevGray.empty() && s_sbPrevGray.size() == gray.size()) {
                    cv::Mat diff;
                    cv::absdiff(gray, s_sbPrevGray, diff);
                    cv::Scalar m = cv::mean(diff);
                    double delta = m[0];
                    s_ts.sbMaxDelta = std::max(s_ts.sbMaxDelta, delta);
                    s_ts.sbAvgDelta += delta;
                    s_ts.sbFrameCount++;
                }
                s_sbPrevGray = gray.clone();
            }
        }
#endif

        // 在振荡活跃期截图保存（多个时间点）
        if (g_pixelBuffer && g_fboW > 10) {
            static bool s_shot1 = false, s_shot2 = false, s_shot3 = false;
            if (!s_shot1 && elapsed > 0.03 && elapsed < 0.35) {
                s_shot1 = true;
#ifdef ICC_HAS_OPENCV
                float dispW = g_viewer.baseW * g_viewer.scale;
                float dispH = g_viewer.baseH * g_viewer.scale;
                float imgX = (g_viewer.screenW - dispW) * 0.5f + g_viewer.offsetX;
                float imgY = (g_viewer.screenH - dispH) * 0.5f + g_viewer.offsetY;
                int rx = std::max(0, (int)imgX), ry = std::max(0, (int)imgY);
                int rw = std::min((int)dispW, g_fboW - rx), rh = std::min((int)dispH, g_fboH - ry);
                if (rw > 10 && rh > 10) {
                    cv::Mat rgba(g_fboH, g_fboW, CV_8UC4, g_pixelBuffer);
                    cv::Mat bgra; cv::cvtColor(rgba, bgra, cv::COLOR_RGBA2BGRA);
                    cv::Mat flip; cv::flip(bgra, flip, 0);
                    cv::imwrite("icc_softbody_wobble.png", flip(cv::Rect(rx,ry,rw,rh)).clone());
                    dbgPrint("[测试] 柔体: 振荡截图1(t=%.2f)已保存\n", elapsed);
                }
#endif
            }
            if (!s_shot2 && elapsed > 0.3 && elapsed < 0.4) {
                s_shot2 = true;
#ifdef ICC_HAS_OPENCV
                float dispW = g_viewer.baseW * g_viewer.scale;
                float dispH = g_viewer.baseH * g_viewer.scale;
                float imgX = (g_viewer.screenW - dispW) * 0.5f + g_viewer.offsetX;
                float imgY = (g_viewer.screenH - dispH) * 0.5f + g_viewer.offsetY;
                int rx = std::max(0, (int)imgX), ry = std::max(0, (int)imgY);
                int rw = std::min((int)dispW, g_fboW - rx), rh = std::min((int)dispH, g_fboH - ry);
                if (rw > 10 && rh > 10) {
                    cv::Mat rgba(g_fboH, g_fboW, CV_8UC4, g_pixelBuffer);
                    cv::Mat bgra; cv::cvtColor(rgba, bgra, cv::COLOR_RGBA2BGRA);
                    cv::Mat flip; cv::flip(bgra, flip, 0);
                    cv::imwrite("icc_softbody_wobble2.png", flip(cv::Rect(rx,ry,rw,rh)).clone());
                    dbgPrint("[测试] 柔体: 振荡截图2(t=%.2f)已保存\n", elapsed);
                }
#endif
            }
            if (!s_shot3 && elapsed > 0.6 && elapsed < 0.7) {
                s_shot3 = true;
#ifdef ICC_HAS_OPENCV
                float dispW = g_viewer.baseW * g_viewer.scale;
                float dispH = g_viewer.baseH * g_viewer.scale;
                float imgX = (g_viewer.screenW - dispW) * 0.5f + g_viewer.offsetX;
                float imgY = (g_viewer.screenH - dispH) * 0.5f + g_viewer.offsetY;
                int rx = std::max(0, (int)imgX), ry = std::max(0, (int)imgY);
                int rw = std::min((int)dispW, g_fboW - rx), rh = std::min((int)dispH, g_fboH - ry);
                if (rw > 10 && rh > 10) {
                    cv::Mat rgba(g_fboH, g_fboW, CV_8UC4, g_pixelBuffer);
                    cv::Mat bgra; cv::cvtColor(rgba, bgra, cv::COLOR_RGBA2BGRA);
                    cv::Mat flip; cv::flip(bgra, flip, 0);
                    cv::imwrite("icc_softbody_wobble3.png", flip(cv::Rect(rx,ry,rw,rh)).clone());
                    dbgPrint("[测试] 柔体: 振荡截图3(t=%.2f)已保存\n", elapsed);
                }
#endif
            }
        }

        if (elapsed > 3.0) {
            // ---- 最终分析：渲染截图 vs 原图对比 ----
#ifdef ICC_HAS_OPENCV
            if (g_pixelBuffer && g_fboW > 10 && !s_sbOriginalImage.empty()) {
                int w = g_fboW, h = g_fboH;
                cv::Mat rgba(h, w, CV_8UC4, g_pixelBuffer);
                cv::Mat bgra;
                cv::cvtColor(rgba, bgra, cv::COLOR_RGBA2BGRA);
                cv::Mat fullRendered;
                cv::flip(bgra, fullRendered, 0);

                // 计算图像在FBO中的屏幕区域
                float dispW = g_viewer.baseW * g_viewer.scale;
                float dispH = g_viewer.baseH * g_viewer.scale;
                float imgX = (g_viewer.screenW - dispW) * 0.5f + g_viewer.offsetX;
                float imgY = (g_viewer.screenH - dispH) * 0.5f + g_viewer.offsetY;

                // 只截取图片区域（不含阴影）
                int imgRoiX = std::max(0, (int)imgX);
                int imgRoiY = std::max(0, (int)imgY);
                int imgRoiW = std::min((int)dispW, w - imgRoiX);
                int imgRoiH = std::min((int)dispH, h - imgRoiY);

                if (imgRoiW > 10 && imgRoiH > 10) {
                    cv::Rect imgRect(imgRoiX, imgRoiY, imgRoiW, imgRoiH);
                    cv::Mat renderedMat = fullRendered(imgRect).clone();
                    cv::imwrite("icc_softbody_rendered.png", renderedMat);
                    dbgPrint("[测试] 柔体: 图片区域截图(%dx%d)已保存 icc_softbody_rendered.png\n",
                             imgRoiW, imgRoiH);

                    // 与原图对比（整张图片区域）
                    cv::Mat origResized;
                    int origW = s_sbOriginalImage.cols, origH = s_sbOriginalImage.rows;
                    cv::resize(s_sbOriginalImage, origResized, cv::Size(imgRoiW, imgRoiH));

                    // 统一通道为BGR
                    cv::Mat renderedResized = renderedMat;
                    if (origResized.channels() == 4)
                        cv::cvtColor(origResized, origResized, cv::COLOR_BGRA2BGR);
                    else if (origResized.channels() == 1)
                        cv::cvtColor(origResized, origResized, cv::COLOR_GRAY2BGR);
                    if (renderedResized.channels() == 4)
                        cv::cvtColor(renderedResized, renderedResized, cv::COLOR_BGRA2BGR);

                    cv::Mat diff;
                    cv::absdiff(origResized, renderedResized, diff);
                    cv::Scalar diffMean = cv::mean(diff);
                    double totalDiff = (diffMean[0] + diffMean[1] + diffMean[2]) / 3.0;

                    dbgPrint("[测试] 柔体: 原图vs渲染 整图对比(%dx%d) 平均色差=%.2f\n",
                             imgRoiW, imgRoiH, totalDiff);
                    s_ts.sbTotalDiff = totalDiff;

                    // 区域分析：区分局部变形 vs 整体位移
                    // 曲线区域: 中心(0.5,0.5)半径0.2 → [0.3,0.7]²
                    // 注意: 网格测试图是高频图案, 即使无变形, mesh插值也会产生非零外部色差
                    int cw = imgRoiW, ch = imgRoiH;
                    int curveX1 = (int)(0.3f * cw), curveY1 = (int)(0.3f * ch);
                    int curveX2 = (int)(0.7f * cw), curveY2 = (int)(0.7f * ch);
                    cv::Rect curveRect(curveX1, curveY1, curveX2 - curveX1, curveY2 - curveY1);
                    cv::Scalar curveDiffS = cv::mean(diff(curveRect));
                    double curveDiffVal = (curveDiffS[0] + curveDiffS[1] + curveDiffS[2]) / 3.0;

                    // 外部区域: 四角各取一小块
                    int cornerW = std::max(1, cw / 6), cornerH = std::max(1, ch / 6);
                    double extSum = 0; int extCount = 0;
                    for (auto& cr : {cv::Rect(0, 0, cornerW, cornerH),
                                     cv::Rect(cw - cornerW, 0, cornerW, cornerH),
                                     cv::Rect(0, ch - cornerH, cornerW, cornerH),
                                     cv::Rect(cw - cornerW, ch - cornerH, cornerW, cornerH)}) {
                        cv::Scalar dm = cv::mean(diff(cr));
                        extSum += (dm[0] + dm[1] + dm[2]) / 3.0;
                        extCount++;
                    }
                    double extDiffVal = extCount > 0 ? extSum / extCount : 0;
                    double ratio = extDiffVal > 0.1 ? curveDiffVal / extDiffVal : 0;

                    dbgPrint("[测试] 柔体: 区域分析 曲线内色差=%.2f 外部色差=%.2f 比率=%.2fx\n",
                             curveDiffVal, extDiffVal, ratio);
                    if (ratio > 1.0) {
                        dbgPrint("[测试] 柔体:   → 曲线区域变形量 > 外部(含插值噪声), 确认局部变形\n");
                    } else {
                        dbgPrint("[测试] 柔体:   → 注意: 高频网格图案导致外部色差偏高, 参考帧差+色差判定\n");
                    }

                    // 保存对比图（左原图 / 右渲染）
                    cv::Mat compare;
                    cv::hconcat(origResized, renderedResized, compare);
                    cv::imwrite("icc_softbody_compare.png", compare);
                    dbgPrint("[测试] 柔体: 对比图已保存 icc_softbody_compare.png\n");
                } else {
                    dbgPrint("[测试] 柔体: 图像区域无效 (%d,%d,%d,%d)\n", imgRoiX, imgRoiY, imgRoiW, imgRoiH);
                }
            }
#endif
            if (s_ts.sbFrameCount > 0) s_ts.sbAvgDelta /= s_ts.sbFrameCount;
            // 帧差+色差双重判定
            s_ts.sbPassed = s_ts.sbMaxDelta > 0.05 || s_ts.sbTotalDiff > 10.0;
            dbgPrint("[测试] 柔体: 帧差(最大=%.2f 平均=%.2f 帧数=%d) 色差=%.2f => %s\n",
                     s_ts.sbMaxDelta, s_ts.sbAvgDelta, s_ts.sbFrameCount,
                     s_ts.sbTotalDiff, s_ts.sbPassed ? "通过" : "失败");

            // 恢复配置
            g_config.sbGravity = s_savedGravity;
            g_config.sbBulge = s_savedBulge;
            g_config.sbDomeRatio = s_savedDomeRatio;
            g_config.sbDamping = s_savedDamping;
            g_config.sbRestoreStrength = s_savedRestoreStrength;
            g_config.sbStiffness = s_savedStiffness;
            g_config.sbIterations = s_savedIterations;

            // 清理
            g_overlay.deleteCurrentCurves();
            g_softbody.clear();
#ifdef ICC_HAS_OPENCV
            s_sbPrevGray.release();
            s_sbOriginalImage.release();
#endif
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
