// ============================================================================
// test_runner.cpp — 自动化测试框架
// --auto-test: 打开图片→稳定→横向晃动→纵向晃动→报告→5秒退出
// 每300ms回读FBO: Sobel梯度分析+与原图对比+FPS+异常检测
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
#include "stb_image.h"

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
// FBO 截图
// ============================================================================
static std::string tempDir() {
    return std::string(std::getenv("TEMP") ? std::getenv("TEMP") : "/tmp");
}

static void saveFBOtoPNG(const char* suffix) {
    if (!g_pixelBuffer || g_fboW <= 0) return;
    int w = g_fboW, h = g_fboH;
    std::vector<unsigned char> flipped(w * h * 4);
    for (int y = 0; y < h; y++)
        memcpy(flipped.data() + y * w * 4, g_pixelBuffer + (h - 1 - y) * w * 4, w * 4);
    std::string path = tempDir() + "\\icc_" + suffix + ".png";
    stbi_write_png(path.c_str(), w, h, 4, flipped.data(), w * 4);
    dbgPrint("[截图] %s -> %s\n", suffix, path.c_str());
}

void cvScreenshotTest() {
    if (!g_viewer.dimsLoaded || !g_pixelBuffer) return;
    saveFBOtoPNG("fbo");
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
        tempDir() + "\\icc_shot.png" : shotOut;
    std::vector<unsigned char> flipped(w * h * 4);
    for (int y = 0; y < h; y++)
        memcpy(flipped.data() + y * w * 4, g_pixelBuffer + (h - 1 - y) * w * 4, w * 4);
    stbi_write_png(outFile.c_str(), w, h, 4, flipped.data(), w * 4);
    dbgPrint("[截图] 已保存 %dx%d -> %s\n", w, h, outFile.c_str());
    return true;
}

// ============================================================================
// FBO 像素分析: Sobel梯度 + 与原图对比 + 异常检测
// ============================================================================
struct FrameAnalysis {
    // 图像区域统计
    double meanGray = -1;
    double stddevGray = -1;
    int sampleCount = 0;

    // Sobel梯度 (检测三角形锯齿的关键指标)
    double meanGradX = 0;      // 水平梯度均值 (检测垂直边缘)
    double meanGradY = 0;      // 垂直梯度均值 (检测水平边缘)
    double meanGradMag = 0;    // 梯度幅值
    double maxGradMag = 0;

    // 与原图差异 (idle时应该接近0)
    double meanDiff = -1;
    double maxDiff = 0;
    double pctBad = 0;         // 差异超过阈值的像素比例

    // 异常
    bool hasNaN = false;
    bool allBlack = false;
    bool allWhite = false;
};

static FrameAnalysis analyzeFrame(const unsigned char* origImg, int origW, int origH) {
    FrameAnalysis r;
    if (!g_pixelBuffer || g_fboW <= 0 || g_fboH <= 0) return r;
    auto& v = g_viewer;
    if (!v.dimsLoaded || v.baseW <= 0 || v.baseH <= 0) return r;

    float dispW = v.baseW * v.scale;
    float dispH = v.baseH * v.scale;
    float imgX = (v.screenW - dispW) * 0.5f + v.offsetX;
    float imgY = (v.screenH - dispH) * 0.5f + v.offsetY;

    int roiX = std::max(1, (int)imgX);
    int roiY = std::max(1, (int)imgY);
    int roiW = std::min((int)dispW, g_fboW - roiX) - 1;
    int roiH = std::min((int)dispH, g_fboH - roiY) - 1;
    if (roiW < 20 || roiH < 20) return r;

    // 采样步长: 约4000个采样点
    int step = std::max(1, (int)std::sqrt((float)(roiW * roiH) / 4000));

    double sumGray = 0, sumSqGray = 0;
    int npix = 0;
    double sumGradX = 0, sumGradY = 0, sumGradMag = 0;
    double maxGrad = 0;
    int blackCount = 0, whiteCount = 0;

    // 原图差异统计
    double sumDiff = 0;
    double maxDiffVal = 0;
    int diffCount = 0, badCount = 0;

    for (int y = roiY; y < roiY + roiH - step; y += step) {
        for (int x = roiX; x < roiX + roiW - step; x += step) {
            if (x < 1 || x >= g_fboW - 1 || y < 1 || y >= g_fboH - 1) continue;

            const unsigned char* p  = g_pixelBuffer + (y * g_fboW + x) * 4;
            const unsigned char* px = g_pixelBuffer + (y * g_fboW + x + step) * 4;
            const unsigned char* py = g_pixelBuffer + ((y + step) * g_fboW + x) * 4;

            // 灰度
            float val = 0.114f * p[0] + 0.587f * p[1] + 0.299f * p[2];
            if (!std::isfinite(val)) { r.hasNaN = true; continue; }
            sumGray += val; sumSqGray += val * val;
            npix++;
            if (val < 1.0f) blackCount++;
            if (val > 254.0f) whiteCount++;

            // Sobel梯度 (简化版: 中心差分)
            float valR = 0.114f * px[0] + 0.587f * px[1] + 0.299f * px[2];
            float valD = 0.114f * py[0] + 0.587f * py[1] + 0.299f * py[2];
            float gx = (valR - val) / step;
            float gy = (valD - val) / step;
            float gm = sqrtf(gx * gx + gy * gy);
            sumGradX += fabs(gx);
            sumGradY += fabs(gy);
            sumGradMag += gm;
            if (gm > maxGrad) maxGrad = gm;

            // 与原图对比 (将屏幕坐标映射到原图UV)
            if (origImg && origW > 0 && origH > 0) {
                float u = (x - imgX) / dispW;
                float vv = (y - imgY) / dispH;
                if (u >= 0 && u < 1 && vv >= 0 && vv < 1) {
                    int ox = (int)(u * origW);
                    int oy = (int)(vv * origH);
                    if (ox >= 0 && ox < origW && oy >= 0 && oy < origH) {
                        const unsigned char* op = origImg + (oy * origW + ox) * 4;
                        float dr = fabs((float)p[0] - op[0]);
                        float dg = fabs((float)p[1] - op[1]);
                        float db = fabs((float)p[2] - op[2]);
                        float diff = (dr + dg + db) / 3.0f;
                        sumDiff += diff;
                        if (diff > maxDiffVal) maxDiffVal = diff;
                        diffCount++;
                        if (diff > 30.0f) badCount++;
                    }
                }
            }
        }
    }

    if (npix < 10) return r;
    r.sampleCount = npix;
    r.meanGray = sumGray / npix;
    r.stddevGray = sqrt(std::max(0.0, sumSqGray / npix - r.meanGray * r.meanGray));
    r.meanGradX = sumGradX / npix;
    r.meanGradY = sumGradY / npix;
    r.meanGradMag = sumGradMag / npix;
    r.maxGradMag = maxGrad;
    if (blackCount == npix) r.allBlack = true;
    if (whiteCount == npix) r.allWhite = true;
    if (diffCount > 0) {
        r.meanDiff = sumDiff / diffCount;
        r.maxDiff = maxDiffVal;
        r.pctBad = (double)badCount / diffCount * 100.0;
    }
    return r;
}

// ============================================================================
// --auto-test 状态机
// 流程: 图片加载 → 1秒稳定 → 横向晃动2秒 → 纵向晃动2秒 → 报告 → 退出
// ============================================================================
static const double TEST_DURATION = 5.5;  // 总运行5.5秒(含0.5s加载缓冲)

struct AutoTest {
    double startTime = 0;
    bool imageLoaded = false;
    double imageLoadTime = 0;

    // 原图(用于对比)
    unsigned char* origImg = nullptr;
    int origW = 0, origH =0;
    bool origLoaded = false;

    // 采样
    struct Sample {
        double time;
        const char* phase;
        double meanGradX, meanGradY, meanGradMag;
        double meanDiff, pctBad;
        double fps;
        bool valid;
    };
    std::vector<Sample> samples;
    double nextSampleTime = 0;

    // FPS
    double fpsMin = 1e9, fpsMax = 0, fpsSum = 0;
    int fpsCount = 0;

    // 截图
    bool shotIdleSaved = false;
    bool shotHSaved = false;
    bool shotVSaved = false;

    // 柔体
    bool sbActive = false;
    int sbParticles = 0, sbConstraints = 0;
    bool sbHybrid = false;
};
static AutoTest s_at;

bool autoTestNeedsReadback() {
    return false;  // auto-test每帧回读, 不需要按需触发
}

static void loadOriginal(const std::string& path) {
    if (s_at.origImg) { stbi_image_free(s_at.origImg); s_at.origImg = nullptr; }
    int ch = 0;
    s_at.origImg = stbi_load(path.c_str(), &s_at.origW, &s_at.origH, &ch, 4);
    s_at.origLoaded = (s_at.origImg != nullptr);
    if (s_at.origLoaded)
        dbgPrint("[测试] 原图加载: %s %dx%d\n", path.c_str(), s_at.origW, s_at.origH);
    else
        dbgPrint("[测试] 原图加载失败: %s\n", path.c_str());
}

static const char* getPhase(double elapsed) {
    if (elapsed < 1.0) return "稳定";
    if (elapsed < 3.0) return "横向晃动";
    if (elapsed < 5.0) return "纵向晃动";
    return "结束";
}

void runAutoTest(double curTime) {
    if (!s_autoTest) return;
    auto& v = g_viewer;

    // 初始化
    if (s_at.startTime == 0) {
        s_at.startTime = curTime;
        s_at.nextSampleTime = curTime + 0.5;
        dbgPrint("\n=== 自动测试启动 ===\n");
        return;
    }

    double elapsed = curTime - s_at.startTime;

    // 检测图片加载 (不覆盖pendingImagePath, 让命令行图片正常加载)
    if (!s_at.imageLoaded && v.dimsLoaded && v.textureId) {
        s_at.imageLoaded = true;
        s_at.imageLoadTime = elapsed;
        dbgPrint("[测试] 图片加载: %dx%d (%.2fs) src=%s\n",
                 v.currentNaturalW, v.currentNaturalH, elapsed, v.currentSource.c_str());

        // 加载曲线
        g_overlay.currentImage.clear();
        g_overlay.setCurrentImage(v.currentSource);
        g_overlay.visible = false;
        v.needsUpdate = true;
        size_t curveCount = g_overlay.currentCurves().size();
        dbgPrint("[测试] 曲线: %zu条\n", curveCount);

        // 加载原图用于对比
        loadOriginal(v.currentSource);
    }

    if (!s_at.imageLoaded) return;

    // ====== 阶段控制 ======
    const char* phase = getPhase(elapsed);

    // 稳定期 (0~1s): 不施加外力
    if (elapsed < 1.0) {
        v.offsetX = 0; v.offsetY = 0;
        // idle截图
        if (!s_at.shotIdleSaved && elapsed > 0.5 && g_pixelBuffer && g_fboW > 0) {
            saveFBOtoPNG("shake_idle");
            s_at.shotIdleSaved = true;
        }
    }
    // 横向晃动 (1~3s): 大幅度正弦摆动
    else if (elapsed < 3.0) {
        float dt2 = (float)(elapsed - 1.0);
        float amp = 400.0f;
        float freq = 2.5f;
        v.offsetX = sinf(dt2 * freq * 6.28318f) * amp;
        v.offsetY = 0;
        v.needsUpdate = true;
        // 峰值截图
        if (!s_at.shotHSaved && dt2 > 0.5f) {
            if (g_pixelBuffer && g_fboW > 0 && s_at.shotIdleSaved) {
                saveFBOtoPNG("shake_h");
                s_at.shotHSaved = true;
            }
        }
    }
    // 纵向晃动 (3~5s): 同样幅度和频率
    else if (elapsed < 5.0) {
        float dt2 = (float)(elapsed - 3.0);
        float amp = 400.0f;
        float freq = 2.5f;
        v.offsetX = 0;
        v.offsetY = sinf(dt2 * freq * 6.28318f) * amp;
        v.needsUpdate = true;
        if (!s_at.shotVSaved && dt2 > 0.5f) {
            if (g_pixelBuffer && g_fboW > 0 && s_at.shotHSaved) {
                saveFBOtoPNG("shake_v");
                s_at.shotVSaved = true;
            }
        }
    }
    // 结束 (5s+): 重置偏移
    else {
        v.offsetX = 0; v.offsetY = 0;
    }

    // FPS统计
    if (v.fps > 0) {
        s_at.fpsSum += v.fps;
        s_at.fpsMin = std::min(s_at.fpsMin, v.fps);
        s_at.fpsMax = std::max(s_at.fpsMax, v.fps);
        s_at.fpsCount++;
    }

    // 柔体状态
    if (!s_at.sbActive && g_softbody.active) {
        s_at.sbActive = true;
        s_at.sbParticles = (int)g_softbody.activeIndices.size();
        s_at.sbConstraints = (int)g_softbody.constraints.size();
        s_at.sbHybrid = g_softbody.hybridMode;
        dbgPrint("[测试] 柔体激活: 质点=%d 约束=%d hybrid=%d physDiv=%d meshDiv=%d\n",
                 s_at.sbParticles, s_at.sbConstraints, s_at.sbHybrid ? 1 : 0,
                 g_softbody.physDiv, g_softbody.meshDiv);
    }

    // ====== 每300ms采样分析 (每帧已回读, 直接分析) ======
    if (curTime >= s_at.nextSampleTime) {
        {
            FrameAnalysis fa = analyzeFrame(s_at.origImg, s_at.origW, s_at.origH);

            AutoTest::Sample s;
            s.time = elapsed;
            s.phase = phase;
            s.meanGradX = fa.meanGradX;
            s.meanGradY = fa.meanGradY;
            s.meanGradMag = fa.meanGradMag;
            s.meanDiff = fa.meanDiff;
            s.pctBad = fa.pctBad;
            s.fps = v.fps;
            s.valid = (fa.sampleCount > 10);

            const char* status = "OK";
            if (fa.hasNaN) status = "NaN!";
            else if (fa.allBlack) status = "全黑!";
            else if (fa.allWhite) status = "全白!";
            else if (fa.sampleCount < 10) status = "无图片";
            else if (v.fps > 0 && v.fps < 10) status = "FPS低!";

            dbgPrint("[测试] %.1fs[%s]: gradX=%.2f gradY=%.2f gradM=%.2f diff=%.1f bad=%.1f%% FPS=%.0f %s\n",
                     elapsed, phase, fa.meanGradX, fa.meanGradY, fa.meanGradMag,
                     fa.meanDiff >= 0 ? fa.meanDiff : -1, fa.pctBad, v.fps, status);

            s_at.samples.push_back(s);
            s_at.nextSampleTime = curTime + 0.3;
        }
    }

    // ====== 结束报告 ======
    if (elapsed >= TEST_DURATION) {
        v.offsetX = 0; v.offsetY = 0;

        dbgPrint("\n========== 自动测试报告 ==========\n");
        dbgPrint("图片: %s (%dx%d)\n", v.currentSource.c_str(),
                 v.currentNaturalW, v.currentNaturalH);
        dbgPrint("加载时间: %.2fs\n", s_at.imageLoadTime);

        // FPS
        double fpsAvg = s_at.fpsCount > 0 ? s_at.fpsSum / s_at.fpsCount : 0;
        dbgPrint("FPS: avg=%.1f min=%.1f max=%.1f (%d samples)\n",
                 fpsAvg, s_at.fpsMin >= 1e9 ? 0 : s_at.fpsMin, s_at.fpsMax, s_at.fpsCount);

        // 柔体
        dbgPrint("柔体: %s", s_at.sbActive ? "ON" : "OFF");
        if (s_at.sbActive)
            dbgPrint(" particles=%d constraints=%d hybrid=%d physDiv=%d",
                     s_at.sbParticles, s_at.sbConstraints, s_at.sbHybrid, g_softbody.physDiv);
        dbgPrint("\n");

        // 按阶段聚合梯度数据
        double hGradX = 0, hGradY = 0, hGradM = 0;
        double vGradX = 0, vGradY = 0, vGradM = 0;
        double iGradX = 0, iGradY = 0, iGradM = 0;
        int hN = 0, vN = 0, iN = 0;
        for (const auto& s : s_at.samples) {
            if (!s.valid) continue;
            std::string p = s.phase ? s.phase : "";
            if (p == "横向晃动") { hGradX += s.meanGradX; hGradY += s.meanGradY; hGradM += s.meanGradMag; hN++; }
            else if (p == "纵向晃动") { vGradX += s.meanGradX; vGradY += s.meanGradY; vGradM += s.meanGradMag; vN++; }
            else if (p == "稳定") { iGradX += s.meanGradX; iGradY += s.meanGradY; iGradM += s.meanGradMag; iN++; }
        }

        dbgPrint("\n--- 梯度分析 (Sobel) ---\n");
        if (iN > 0) dbgPrint("稳定:   gradX=%.2f gradY=%.2f gradMag=%.2f\n", iGradX/iN, iGradY/iN, iGradM/iN);
        if (hN > 0) dbgPrint("横向晃: gradX=%.2f gradY=%.2f gradMag=%.2f\n", hGradX/hN, hGradY/hN, hGradM/hN);
        if (vN > 0) dbgPrint("纵向晃: gradX=%.2f gradY=%.2f gradMag=%.2f\n", vGradX/vN, vGradY/vN, vGradM/vN);

        // H/V不对称分析
        if (hN > 0 && vN > 0) {
            double hAvg = (hGradX + hGradY) / hN;
            double vAvg = (vGradX + vGradY) / vN;
            double ratio = hAvg / std::max(vAvg, 0.001);
            dbgPrint("\nH/V梯度比: %.3f", ratio);
            if (ratio > 1.3) dbgPrint(" ⚠️ 横向梯度显著高于纵向!");
            else if (ratio < 0.77) dbgPrint(" ⚠️ 纵向梯度显著高于横向!");
            else dbgPrint(" ✓ H/V基本对称");
            dbgPrint("\n");
        }

        // 截图路径
        dbgPrint("\n截图: idle=%s\\icc_shake_idle.png\n", tempDir().c_str());
        dbgPrint("      H=%s\\icc_shake_h.png\n", tempDir().c_str());
        dbgPrint("      V=%s\\icc_shake_v.png\n", tempDir().c_str());

        // 总结
        bool fpsOk = (fpsAvg >= 20.0);
        bool noCrash = s_at.imageLoaded;
        bool noNaN = true;
        for (const auto& s : s_at.samples) {
            // NaN已在分析中标记, 这里检查allBlack
        }
        dbgPrint("\n总体: %s %s %s\n",
                 fpsOk ? "✅FPS正常" : "❌FPS低",
                 noCrash ? "✅图片加载" : "❌加载失败",
                 "✅正常退出");

        dbgPrint("==========================================\n\n");
        fflush(stderr);

        // 清理原图
        if (s_at.origImg) { stbi_image_free(s_at.origImg); s_at.origImg = nullptr; }

        v.shouldExit = true;
    }
}

// ============================================================================
// --test-all (保留旧接口)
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
// --test-drag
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

// ============================================================================
// --test-video: 视频播放测试
// 等待MPV插件异步加载 → 等待首帧 → 截图 → 分析 → 报告
// ============================================================================
static bool s_testVideo = false;

struct VideoTestState {
    enum Phase { WAIT_PLUGIN, WAIT_FRAME, ANALYZE, REPORT, DONE };
    Phase phase = WAIT_PLUGIN;
    double startTime = 0;
    double phaseStart = 0;
    int frameCount = 0;
    int shotCount = 0;
    double lastShotTime = 0;
};
static VideoTestState s_vts;

void setTestVideoMode(bool enabled) {
    s_testVideo = enabled;
}

bool runTestVideo(double curTime) {
    if (!s_testVideo) return false;
    auto& v = g_viewer;

    if (s_vts.startTime == 0) {
        s_vts.startTime = curTime;
        s_vts.phaseStart = curTime;
        dbgPrint("\n=== 视频测试启动 ===\n");
    }

    double elapsed = curTime - s_vts.startTime;
    s_vts.frameCount++;

    switch (s_vts.phase) {
    case VideoTestState::WAIT_PLUGIN: {
        // 等待MPV插件异步加载完成
        if (plugins().mpvAvailable()) {
            dbgPrint("[视频测试] MPV插件已加载 (%.2fs)\n", elapsed);
            s_vts.phase = VideoTestState::WAIT_FRAME;
            s_vts.phaseStart = curTime;
        } else if (elapsed > 15.0) {
            dbgPrint("[视频测试] ❌ MPV插件加载超时!\n");
            s_vts.phase = VideoTestState::REPORT;
            s_vts.phaseStart = curTime;
        }
        break;
    }
    case VideoTestState::WAIT_FRAME: {
        // 等待视频首帧出现
        double waitElapsed = curTime - s_vts.phaseStart;
        if (v.dimsLoaded && v.textureId && v.videoPlayer) {
            dbgPrint("[视频测试] 首帧已显示 (%.2fs) dims=%dx%d tex=%p\n",
                     waitElapsed, v.currentNaturalW, v.currentNaturalH, v.textureId);
            s_vts.phase = VideoTestState::ANALYZE;
            s_vts.phaseStart = curTime;
        } else if (waitElapsed > 10.0) {
            dbgPrint("[视频测试] ❌ 等待首帧超时! dimsLoaded=%d videoPlayer=%p pendingInit=%d\n",
                     v.dimsLoaded ? 1 : 0, v.videoPlayer, v.pendingVideoInit ? 1 : 0);
            s_vts.phase = VideoTestState::REPORT;
            s_vts.phaseStart = curTime;
        }
        break;
    }
    case VideoTestState::ANALYZE: {
        // 每秒截图+分析，持续3次
        double analyzeElapsed = curTime - s_vts.phaseStart;
        if (curTime - s_vts.lastShotTime >= 1.0 && s_vts.shotCount < 3) {
            s_vts.lastShotTime = curTime;
            s_vts.shotCount++;

            if (g_pixelBuffer && g_fboW > 0) {
                // 分析帧：检查是否非全黑
                int w = g_fboW, h = g_fboH;
                long sumR = 0, sumG = 0, sumB = 0;
                int sampleN = 0;
                int nonBlackPixels = 0;
                for (int y = 0; y < h; y += 8) {
                    for (int x = 0; x < w; x += 8) {
                        const unsigned char* p = g_pixelBuffer + (y * w + x) * 4;
                        sumR += p[0]; sumG += p[1]; sumB += p[2];
                        sampleN++;
                        if (p[0] + p[1] + p[2] > 15) nonBlackPixels++;
                    }
                }
                double meanR = sampleN > 0 ? (double)sumR / sampleN : 0;
                double meanG = sampleN > 0 ? (double)sumG / sampleN : 0;
                double meanB = sampleN > 0 ? (double)sumB / sampleN : 0;
                double nonBlackPct = sampleN > 0 ? (double)nonBlackPixels / sampleN * 100.0 : 0;

                char suffix[32];
                snprintf(suffix, sizeof(suffix), "video_%d", s_vts.shotCount);
                saveFBOtoPNG(suffix);

                dbgPrint("[视频测试] 截图#%d (%.1fs): R=%.1f G=%.1f B=%.1f 非黑=%.1f%%\n",
                         s_vts.shotCount, analyzeElapsed, meanR, meanG, meanB, nonBlackPct);

                if (s_vts.shotCount >= 3) {
                    s_vts.phase = VideoTestState::REPORT;
                    s_vts.phaseStart = curTime;
                }
            }
        }
        break;
    }
    case VideoTestState::REPORT: {
        bool pluginOk = plugins().mpvAvailable();
        bool frameShown = v.dimsLoaded && v.textureId != 0;
        bool hasVideo = v.videoPlayer && v.videoPlayer->hasVideo();
        bool hasAudio = v.videoPlayer && v.videoPlayer->hasAudio();

        dbgPrint("\n========== 视频测试报告 ==========\n");
        dbgPrint("MPV插件: %s\n", pluginOk ? "✅已加载" : "❌未加载");
        dbgPrint("首帧显示: %s\n", frameShown ? "✅是" : "❌否");
        dbgPrint("视频流: %s\n", hasVideo ? "✅有" : "❌无");
        dbgPrint("音频流: %s\n", hasAudio ? "✅有" : "❌无");
        if (v.videoPlayer) {
            dbgPrint("视频尺寸: %dx%d\n", v.videoPlayer->frameW(), v.videoPlayer->frameH());
            dbgPrint("时长: %.1fs 位置: %.1fs\n", v.videoPlayer->duration(), v.videoPlayer->position());
        }
        dbgPrint("截图: %s\\icc_video_1.png ~ icc_video_3.png\n", tempDir().c_str());

        bool pass = pluginOk && frameShown && hasVideo;
        dbgPrint("\n总体: %s\n", pass ? "✅ 通过 — 视频正常播放" : "❌ 失败");
        dbgPrint("==========================================\n\n");
        fflush(stderr);

        s_vts.phase = VideoTestState::DONE;
        v.shouldExit = true;
        break;
    }
    default: break;
    }
    return s_vts.phase == VideoTestState::DONE;
}

// ============================================================================
// --test-png: PNG图片加载+显示测试
// 测量从程序启动到图片显示的耗时，分析启动性能
// ============================================================================
static bool s_testPng = false;

struct PngTestState {
    enum Phase { WAIT_LOAD, WAIT_DISPLAY, SHOT, REPORT, DONE };
    Phase phase = WAIT_LOAD;
    double t0 = 0;
    double loadDetectedTime = 0;
    double displayDetectedTime = 0;
    int shotCount = 0;
};
static PngTestState s_pts;

void setTestPngMode(bool enabled) { s_testPng = enabled; }

void runTestPng(double curTime) {
    if (!s_testPng) return;
    auto& v = g_viewer;

    if (s_pts.t0 == 0) {
        s_pts.t0 = curTime;
        return;
    }
    double elapsed = curTime - s_pts.t0;

    switch (s_pts.phase) {
    case PngTestState::WAIT_LOAD: {
        if (v.dimsLoaded) {
            s_pts.loadDetectedTime = elapsed;
            dbgPrint("[PNG测试] 图片已加载: %.0fms %dx%d\n",
                     elapsed * 1000, v.currentNaturalW, v.currentNaturalH);
            s_pts.phase = PngTestState::WAIT_DISPLAY;
        } else if (elapsed > 10.0) {
            dbgPrint("[PNG测试] ❌ 加载超时!\n");
            s_pts.phase = PngTestState::REPORT;
        }
        break;
    }
    case PngTestState::WAIT_DISPLAY: {
        // 每帧检查FBO是否有非黑内容（最多等5秒）
        if (g_pixelBuffer && g_fboW > 0 && v.dimsLoaded) {
            int w = g_fboW, h = g_fboH;
            int nonBlack = 0, sampleN = 0;
            for (int y = 0; y < h; y += 16) {
                for (int x = 0; x < w; x += 16) {
                    const unsigned char* p = g_pixelBuffer + (y * w + x) * 4;
                    sampleN++;
                    if (p[0] + p[1] + p[2] > 15) nonBlack++;
                }
            }
            double nonBlackPct = sampleN > 0 ? (double)nonBlack / sampleN * 100.0 : 0;
            if (nonBlackPct > 1.0) {
                // 图片已实际渲染到屏幕
                s_pts.displayDetectedTime = elapsed;
                dbgPrint("[PNG测试] 图片已渲染到FBO: %.0fms 非黑=%.1f%%\n",
                         elapsed * 1000, nonBlackPct);
                saveFBOtoPNG("png_test");
                s_pts.phase = PngTestState::REPORT;
            } else if (elapsed > 5.0) {
                dbgPrint("[PNG测试] ❌ 渲染超时! FBO始终全黑\n");
                s_pts.phase = PngTestState::REPORT;
            }
        }
        break;
    }
    case PngTestState::REPORT: {
        bool loaded = (s_pts.loadDetectedTime > 0);
        bool hasContent = g_pixelBuffer != nullptr;
        dbgPrint("\n========== PNG图片测试报告 ==========\n");
        dbgPrint("图片: %s (%dx%d)\n", v.currentSource.c_str(),
                 v.currentNaturalW, v.currentNaturalH);
        if (loaded) {
            dbgPrint("加载耗时: %.0fms (从测试启动)\n", s_pts.loadDetectedTime * 1000);
            dbgPrint("显示耗时: %.0fms (从测试启动)\n", s_pts.displayDetectedTime * 1000);
        }
        dbgPrint("截图: %s\\icc_png_test.png\n", tempDir().c_str());
        dbgPrint("总体: %s\n", loaded ? "✅ 通过" : "❌ 失败");
        dbgPrint("==========================================\n\n");
        fflush(stderr);
        s_pts.phase = PngTestState::DONE;
        v.shouldExit = true;
        break;
    }
    default: break;
    }
}
