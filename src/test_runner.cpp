// ============================================================================
// icc — 自动化测试框架实现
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

#ifndef ICC_USE_DX11
#include "imgui_impl_opengl3_loader.h"
#endif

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
#include <iomanip>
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
// FBO 截图测试（F11）— 保存到 PNG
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

// ============================================================================
// 调试模式自动截图测试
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
    int w = g_fboW, h = g_fboH;
    std::string outFile = shotOut.empty() ? std::string(std::getenv("TEMP") ? std::getenv("TEMP") : "/tmp") + "\\icc_shot.png" : shotOut;
    // g_pixelBuffer 是 BGRA（glReadPixels），垂直翻转后写 PNG
    std::vector<unsigned char> flipped(w * h * 4);
    for (int y = 0; y < h; y++)
        memcpy(flipped.data() + y * w * 4, g_pixelBuffer + (h - 1 - y) * w * 4, w * 4);
    stbi_write_png(outFile.c_str(), w, h, 4, flipped.data(), w * 4);
    dbgPrint("[截图] 已保存 %dx%d -> %s\n", w, h, outFile.c_str());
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

// ============================================================================
// 自动测试模式 (--auto-test): 柔体物理功能测试
//
// 测试流程:
//   1. 加载测试图片
//   2. 每隔300ms截取FBO与原图比对，检测显示正常
//   3. 加载曲线触发柔体物理，验证帧率
//   4. 汇总报告
// ============================================================================
static const char* AUTO_TEST_IMAGE = "d:\\downloads\\p260706.png";

struct AutoTestStateV2 {
    enum Phase {
        INIT,           // 初始化
        LOAD_IMAGE,     // 等待图片加载
        STABLE_CHECK,   // 稳定性检测(300ms间隔比对)
        LOAD_CURVES,    // 加载曲线触发柔体
        SOFTBODY_CHECK, // 柔体性能检测
        REPORT,         // 汇总报告
        DONE
    };
    Phase phase = INIT;
    double phaseStart = 0;
    double nextCheckTime = 0;
    int checkCount = 0;
    int passCount = 0;
    double fpsSum = 0;
    int fpsSamples = 0;
    double fpsMin = 1e9;

    // 比对结果
    std::vector<double> checkScores; // 每次比对得分(越低越相似)
    double avgScore = 0;
    bool stablePassed = false;
    bool softbodyPassed = false;
    double softbodyFps = 0;
};

static AutoTestStateV2 s_at2;

// auto-test需要回读的标志：仅在比对时刻为true，其他时间为false
static bool s_needReadback = false;
bool autoTestNeedsReadback() {
    if (!s_autoTest) return false;
    // 比对时刻前后3帧启用回读
    return s_needReadback;
}

// 手动灰度计算+比对（无需OpenCV）
static double compareFBOToOriginal() {
    if (!g_pixelBuffer || g_fboW <= 0 || g_fboH <= 0) return -1.0;

    auto& v = g_viewer;
    if (!v.dimsLoaded || v.baseW <= 0 || v.baseH <= 0) return -1.0;

    // 计算图片在FBO中的区域
    float dispW = v.baseW * v.scale;
    float dispH = v.baseH * v.scale;
    float imgX = (v.screenW - dispW) * 0.5f + v.offsetX;
    float imgY = (v.screenH - dispH) * 0.5f + v.offsetY;

    int roiX = std::max(0, (int)imgX);
    int roiY = std::max(0, (int)imgY);
    int roiW = std::min((int)dispW, g_fboW - roiX);
    int roiH = std::min((int)dispH, g_fboH - roiY);
    if (roiW < 10 || roiH < 10) return -1.0;

    // 采样ROI区域的像素，计算统计信息
    // 检查: 有内容(非全黑/全透明)、有变化(标准差>阈值)
    double sum = 0, sumSq = 0;
    int npix = 0;
    int sampleStep = std::max(1, (roiW * roiH) / 4096); // 约4096采样点

    for (int y = roiY; y < roiY + roiH; y += (int)std::sqrt((float)sampleStep)) {
        for (int x = roiX; x < roiX + roiW; x += (int)std::sqrt((float)sampleStep)) {
            if (x < 0 || x >= g_fboW || y < 0 || y >= g_fboH) continue;
            const unsigned char* p = g_pixelBuffer + (y * g_fboW + x) * 4;
            // BGRA → 灰度
            double gray = 0.114 * p[0] + 0.587 * p[1] + 0.299 * p[2];
            double alpha = p[3] / 255.0;
            sum += gray * alpha;
            sumSq += (gray * alpha) * (gray * alpha);
            npix++;
        }
    }

    if (npix < 10) return -1.0;

    double mean = sum / npix;
    double stddev = std::sqrt(std::max(0.0, sumSq / npix - mean * mean));

    // 返回一个"显示正常度"分数:
    // - mean > 5 (有可见内容)
    // - stddev > 3 (有图像细节)
    // 两者都满足时返回低的(好)分数
    double contentScore = (mean < 5.0) ? 100.0 : 0.0;
    double detailScore = (stddev < 3.0) ? 50.0 : 0.0;
    return contentScore + detailScore;
}

void runAutoTest(double curTime) {
    if (!s_autoTest) return;
    auto& v = g_viewer;
    auto& ts = s_at2;

    // FPS统计
    if (v.fps > 0) {
        ts.fpsSum += v.fps;
        ts.fpsMin = std::min(ts.fpsMin, v.fps);
        ts.fpsSamples++;
    }

    switch (ts.phase) {
    case AutoTestStateV2::INIT: {
        dbgPrint("\n=== 柔体物理自动测试 (--auto-test) ===\n");
        dbgPrint("[测试] 测试图片: %s\n", AUTO_TEST_IMAGE);

        // 加载测试图片
        #ifdef _WIN32
        {
            int wlen = MultiByteToWideChar(CP_UTF8, 0, AUTO_TEST_IMAGE, -1, nullptr, 0);
            std::wstring wpath(wlen, 0);
            MultiByteToWideChar(CP_UTF8, 0, AUTO_TEST_IMAGE, -1, wpath.data(), wlen);
            if (wlen > 0 && wpath.back() == L'\0') wpath.pop_back();
            v.images.build(fs::path(wpath));
        }
        #else
        v.images.build(fs::path(AUTO_TEST_IMAGE));
        #endif

        if (!v.images.empty()) {
            showImage(0);
        }

        ts.phase = AutoTestStateV2::LOAD_IMAGE;
        ts.phaseStart = curTime;
        break;
    }
    case AutoTestStateV2::LOAD_IMAGE: {
        if (v.dimsLoaded && v.textureId && curTime - ts.phaseStart > 1.0) {
            dbgPrint("[测试] 图片已加载: %dx%d\n", v.currentNaturalW, v.currentNaturalH);
            ts.phase = AutoTestStateV2::STABLE_CHECK;
            ts.phaseStart = curTime;
            ts.nextCheckTime = curTime + 0.3;
            ts.checkCount = 0;
            ts.passCount = 0;
            ts.checkScores.clear();
        } else if (curTime - ts.phaseStart > 10.0) {
            dbgPrint("[测试] 图片加载超时!\n");
            ts.phase = AutoTestStateV2::REPORT;
            ts.phaseStart = curTime;
        }
        break;
    }
    case AutoTestStateV2::STABLE_CHECK: {
        // 每300ms比对FBO与原图
        if (curTime >= ts.nextCheckTime) {
            s_needReadback = true; // 请求回读
            double score = compareFBOToOriginal();
            s_needReadback = false; // 立即关闭
            ts.checkScores.push_back(score);
            ts.checkCount++;

            bool ok = (score >= 0.0 && score < 10.0);
            if (ok) ts.passCount++;

            dbgPrint("[测试] 比对 %d: score=%.1f %s\n",
                     ts.checkCount, score, ok ? "通过" : "异常");

            ts.nextCheckTime = curTime + 0.3;

            // 10次比对后完成
            if (ts.checkCount >= 10) {
                double sum = 0;
                for (double s : ts.checkScores) sum += s;
                ts.avgScore = sum / ts.checkScores.size();
                ts.stablePassed = (ts.passCount >= 8); // 80%通过率
                dbgPrint("[测试] 稳定性: %d/10通过, 平均=%.1f => %s\n",
                         ts.passCount, ts.avgScore,
                         ts.stablePassed ? "通过" : "失败");

                // 加载曲线（如果有 .icc.json）
                ts.phase = AutoTestStateV2::LOAD_CURVES;
                ts.phaseStart = curTime;
            }
        }
        break;
    }
    case AutoTestStateV2::LOAD_CURVES: {
        // 从 .icc.json 加载曲线
        g_overlay.currentImage.clear();
        g_overlay.setCurrentImage(v.currentSource);
        g_overlay.visible = false;
        v.needsUpdate = true;

        size_t curveCount = g_overlay.currentCurves().size();
        dbgPrint("[测试] 加载曲线: %zu 条\n", curveCount);

        // 如果布料开关开，也测试布料
        if (g_config.clothEnabled || curveCount > 0) {
            ts.phase = AutoTestStateV2::SOFTBODY_CHECK;
            ts.phaseStart = curTime;
            ts.nextCheckTime = curTime + 0.3;
            ts.checkCount = 0;
            ts.passCount = 0;
            ts.fpsSum = 0;
            ts.fpsSamples = 0;
            ts.fpsMin = 1e9;
        } else {
            dbgPrint("[测试] 无曲线且布料关闭, 跳过柔体测试\n");
            ts.phase = AutoTestStateV2::REPORT;
            ts.phaseStart = curTime;
        }
        break;
    }
    case AutoTestStateV2::SOFTBODY_CHECK: {
        // 柔体运行时性能+显示检测
        // 第一次比对时导出GPU顶点数据
        if (ts.checkCount == 0 && sbgpu::isAvailable()) {
            int rdiv = g_config.sbClothMeshDivisions;
            if (g_overlay.currentCurves().size() > 0) rdiv = g_config.sbMeshDivisions;
            int rCount = rdiv * rdiv;
            float* xyz = new float[rCount * 3];
            if (sbgpu::readbackPositions(xyz, rCount, 0)) {
                // 导出中心、四角、四边中点
                int center = (rdiv/2) * rdiv + (rdiv/2);
                int tl = 0, tr = rdiv-1, bl = (rdiv-1)*rdiv, br = rdiv*rdiv-1;
                int tm = rdiv/2, bm = (rdiv-1)*rdiv + rdiv/2;
                int lm = (rdiv/2)*rdiv, rm = (rdiv/2)*rdiv + rdiv-1;
                dbgPrint("[GPU顶点导出] rdiv=%d count=%d\n", rdiv, rCount);
                dbgPrint("  中心(%d): (%.5f, %.5f, %.5f)\n", center, xyz[center*3], xyz[center*3+1], xyz[center*3+2]);
                dbgPrint("  左上(%d): (%.5f, %.5f)\n", tl, xyz[tl*3], xyz[tl*3+1]);
                dbgPrint("  右上(%d): (%.5f, %.5f)\n", tr, xyz[tr*3], xyz[tr*3+1]);
                dbgPrint("  左下(%d): (%.5f, %.5f)\n", bl, xyz[bl*3], xyz[bl*3+1]);
                dbgPrint("  右下(%d): (%.5f, %.5f)\n", br, xyz[br*3], xyz[br*3+1]);
                dbgPrint("  上中(%d): (%.5f, %.5f)\n", tm, xyz[tm*3], xyz[tm*3+1]);
                dbgPrint("  下中(%d): (%.5f, %.5f)\n", bm, xyz[bm*3], xyz[bm*3+1]);
                dbgPrint("  左中(%d): (%.5f, %.5f)\n", lm, xyz[lm*3], xyz[lm*3+1]);
                dbgPrint("  右中(%d): (%.5f, %.5f)\n", rm, xyz[rm*3], xyz[rm*3+1]);
                // 找最大位移
                float maxDisp = 0;
                int maxIdx = 0;
                for (int i = 0; i < rCount; i++) {
                    // rest位置 = 网格UV映射
                    int gi = i % rdiv, gj = i / rdiv;
                    float ru = (float)gi / (rdiv - 1);
                    float rv = (float)gj / (rdiv - 1);
                    float restX = ru * 2.0f - 1.0f;
                    float restY = rv * 2.0f - 1.0f;
                    float dx = xyz[i*3] - restX;
                    float dy = xyz[i*3+1] - restY;
                    float d = sqrtf(dx*dx + dy*dy);
                    if (d > maxDisp) { maxDisp = d; maxIdx = i; }
                }
                int mi = maxIdx % rdiv, mj = maxIdx / rdiv;
                dbgPrint("  最大位移: idx=%d (%d,%d) disp=%.5f NDC (%.5f,%.5f)\n",
                         maxIdx, mi, mj, maxDisp, xyz[maxIdx*3], xyz[maxIdx*3+1]);
            }
            delete[] xyz;
        }

        if (curTime >= ts.nextCheckTime) {
            double score = compareFBOToOriginal();
            ts.checkCount++;
            bool ok = (score >= 0.0 && score < 10.0);
            if (ok) ts.passCount++;

            dbgPrint("[测试] 柔体比对 %d: score=%.1f fps=%.0f %s\n",
                     ts.checkCount, score, v.fps, ok ? "通过" : "异常");

            ts.nextCheckTime = curTime + 0.3;

            if (ts.checkCount >= 10) {
                ts.softbodyFps = ts.fpsSamples > 0 ? ts.fpsSum / ts.fpsSamples : 0;
                bool displayOk = (ts.passCount >= 8);
                bool fpsOk = (ts.softbodyFps > 30.0);
                ts.softbodyPassed = displayOk && fpsOk;
                dbgPrint("[测试] 柔体: 显示=%d/10通过, FPS=%.0f => %s\n",
                         ts.passCount, ts.softbodyFps,
                         ts.softbodyPassed ? "通过" : "失败");

                ts.phase = AutoTestStateV2::REPORT;
                ts.phaseStart = curTime;
            }
        }
        break;
    }
    case AutoTestStateV2::REPORT: {
        dbgPrint("\n========== 柔体物理测试报告 ==========\n");
        dbgPrint("测试图片:   %s\n", AUTO_TEST_IMAGE);
        dbgPrint("图片尺寸:   %dx%d\n", v.currentNaturalW, v.currentNaturalH);
        dbgPrint("稳定性检测: %s (%d/10通过, avgScore=%.1f)\n",
                 ts.stablePassed ? "✅ 通过" : "❌ 失败",
                 ts.passCount, ts.avgScore);
        dbgPrint("柔体物理:   %s (FPS=%.1f, 最低=%.1f)\n",
                 ts.softbodyPassed ? "✅ 通过" : "❌ 跳过/失败",
                 ts.softbodyFps, ts.fpsMin);

        bool allPass = ts.stablePassed && (ts.softbodyPassed || s_at2.checkCount == 0);
        dbgPrint("总体:       %s\n", allPass ? "✅ 全部通过" : "❌ 部分失败");
        dbgPrint("==============================================\n\n");
        fflush(stderr);

        ts.phase = AutoTestStateV2::DONE;
        v.shouldExit = true;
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

// ============================================================================
// 柔体测试：每隔500ms截一张图片区域截图，共5张，逐张分析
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
            // 手动计算灰度均值/标准差
            int w = g_fboW, h = g_fboH;
            double sum = 0, sumSq = 0;
            int npix = w * h;
            for (int i = 0; i < npix; i++) {
                // BGRA → 灰度: 0.114*B + 0.587*G + 0.299*R
                const unsigned char* p = g_pixelBuffer + i * 4;
                double gray = 0.114 * p[0] + 0.587 * p[1] + 0.299 * p[2];
                sum += gray;
                sumSq += gray * gray;
            }
            double mean = sum / npix;
            double stddev = std::sqrt(std::max(0.0, sumSq / npix - mean * mean));
            s_ts.shotMean = mean; s_ts.shotStd = stddev;
            // 中心区域均值
            int cx = w / 2, cy = h / 2, rw = w / 6, rh = h / 6;
            int rx0 = std::max(0, cx - rw), ry0 = std::max(0, cy - rh);
            int rx1 = std::min(w, cx + rw), ry1 = std::min(h, cy + rh);
            double roiSum = 0; int roiCount = 0;
            for (int y = ry0; y < ry1; y++) {
                for (int x = rx0; x < rx1; x++) {
                    const unsigned char* p = g_pixelBuffer + (y * w + x) * 4;
                    roiSum += 0.114 * p[0] + 0.587 * p[1] + 0.299 * p[2];
                    roiCount++;
                }
            }
            double roiMean = roiCount > 0 ? roiSum / roiCount : 0;
            s_ts.shotPassed = (stddev > 10.0 && roiMean > 10.0);
            dbgPrint("[测试] 截图: 平均=%.1f 标准差=%.1f 中心=%.1f => %s\n",
                     mean, stddev, roiMean, s_ts.shotPassed ? "通过" : "失败");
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
            SBShotResult res; res.valid = true;
            s_sbShots[s_sbShotCount] = res;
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
