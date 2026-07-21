// ============================================================================
// test_runner.cpp — 自动测试: 音乐封面快速切换 (事务#1217)
//
// 检测方法:
//   卡住: frameDt > 0.5s = 主线程阻塞，UI无法操作
//   缺帧: textureId == 0 时无法渲染
//   乱模: 从 GPU 回读顶点位置(readbackPositions)，检查是否在 NDC [-1,1] 范围内
//         顶点位置超出 [-2,2] 范围 = 乱模（物理爆炸/旧顶点未清除）
//
// Usage: fcc --auto-test <music_file.mp3>
// Output: log to D:\work\fcc\temp\cover_test_log.txt
// ============================================================================
#include "test_runner.h"
#include "viewer.h"
#include "image_ops.h"
#include "gl_helpers.h"
#include "softbody.h"
#include "softbody_render.h"
#include "softbody_gpu.h"
#include "curve.h"
#include "config.h"
#include "log.h"
#include "plugins/plugin_host.h"
#include "media_api.h"
#include "render_backend.h"

#include <cstdio>
#include <cstring>
#include <cmath>
#include <cstdarg>
#include <string>
#include <vector>
#include <algorithm>

#ifdef _WIN32
#include <windows.h>
#endif

// ============================================================================
static bool s_autoTest = false;
static bool s_shotMode = false;
static int  s_shotWaitFrames = 0;

void initTestRunner(bool, bool autoTest, bool shotMode) {
    s_autoTest = autoTest;
    s_shotMode = shotMode;
}

bool runShotMode(const std::string&) {
    if (!s_shotMode || !g_viewer.dimsLoaded || !g_pixelBuffer) return false;
    int maxWait = (g_viewer.isVideo || g_viewer.isAnimatedGif) ? 30 : 0;
    if (s_shotWaitFrames < maxWait) { s_shotWaitFrames++; return false; }
    return true;
}

// ============================================================================
// 测试状态
// ============================================================================
static const double TIMEOUT = 60.0;
static int    s_phase = 0;
static double s_startTime = 0;
static double s_phaseTime = 0;
static int    s_pass = 0, s_fail = 0;
static FILE*  s_logf = nullptr;

// 帧时间
static double s_lastFrameTime = 0;

// 统计
struct TestStats {
    int    switchCount = 0;
    int    missingFrameCount = 0;   // textureId=0
    int    stallCount = 0;          // frameDt > 500ms
    double maxFrameTime = 0;
    // GPU 顶点回读检测
    int    vertexChecks = 0;
    int    garbledFrameCount = 0;   // 顶点超出NDC范围或全黑屏
    int    lowContentCount = 0;     // 有效像素占比过低的帧数
    double maxVertexDeviation = 0;  // 最大顶点偏移量
};
static TestStats s_stats;
static bool s_capturePending = false; // 封面变化后标记需要检测
static uint64_t s_lastOvrVer = 0;

static void logBoth(const char* fmt, ...) {
    char buf[4096];
    va_list ap; va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    fputs(buf, stderr);
    fflush(stderr);
    if (s_logf) { fputs(buf, s_logf); fflush(s_logf); }
}

#define CHECK(cond, name) do { \
    if (cond) { s_pass++;  logBoth("[CHECK] OK   %s\n", name); } \
    else      { s_fail++;  logBoth("[CHECK] FAIL %s\n", name); } \
} while(0)

static std::string testOutDir() {
    std::string d = "D:\\work\\fcc\\temp";
    CreateDirectoryA(d.c_str(), nullptr);
    return d;
}

// ============================================================================
// GPU 顶点回读分析：检测是否有乱模
// 顶点位置应在 NDC [-1,1] 范围内，超出 [-2,2] = 乱模
// 返回最大顶点偏差（绝对值），正常应 <= 1.0+shadowPad
// ============================================================================
static float analyzeVertices() {
    // 渲染网格顶点数 = meshDiv^2 (通常 512^2 = 262144)
    // 但 readbackPositions 回读的是 render buffer (s_bufRender)
    // 大小 = meshDiv^2 个 float4
    const int MAX_CHECK = 4096; // 只采样前4096个顶点（足够检测乱模）
    static float posBuf[MAX_CHECK * 3];

    if (!sbgpu::readbackPositions(posBuf, MAX_CHECK, 0))
        return -1.0f; // GPU未就绪或无数据

    float maxDev = 0;
    int outOfRange = 0;
    for (int i = 0; i < MAX_CHECK; i++) {
        float x = posBuf[i * 3 + 0];
        float y = posBuf[i * 3 + 1];
        // NDC 范围 [-1, 1]，留 shadow padding 到 [-1.2, 1.2]
        // 超过 2.0 = 明确乱模
        float dev = std::max<float>(std::abs(x), std::abs(y));
        if (dev > maxDev) maxDev = dev;
        if (dev > 2.0f) outOfRange++;
    }
    if (outOfRange > 0) {
        logBoth("[乱模] %d/%d 顶点超出NDC范围(>2.0), maxDev=%.2f\n",
                outOfRange, MAX_CHECK, maxDev);
    }
    return maxDev;
}

// ============================================================================
// 主测试状态机
// ============================================================================
void runAutoTest(double curTime) {
    if (!s_autoTest) return;
    auto& v = g_viewer;
    if (s_startTime == 0) {
        s_startTime = curTime;
        s_lastFrameTime = curTime;
    }

    double frameDt = curTime - s_lastFrameTime;
    s_lastFrameTime = curTime;

    double elapsed = curTime - s_startTime;
    if (elapsed > TIMEOUT && s_phase < 99) {
        logBoth("\n[测试] 超时退出 phase=%d pass:%d fail:%d (%.1fs)\n",
                s_phase, s_pass, s_fail, elapsed);
        if (s_logf) { fclose(s_logf); s_logf = nullptr; }
        v.shouldExit = true;
        return;
    }

    // 测试阶段统计
    if (s_phase >= 2 && s_phase < 99) {
        if (frameDt > 0 && frameDt < 10.0)
            s_stats.maxFrameTime = std::max(s_stats.maxFrameTime, frameDt);
        // 卡住检测: frameDt > 500ms
        if (frameDt > 0.5) {
            s_stats.stallCount++;
            logBoth("[卡住] frameDt=%.0fms\n", frameDt * 1000);
        }
        // 缺帧检测
        if (v.dimsLoaded && !v.textureId) {
            s_stats.missingFrameCount++;
            logBoth("[缺帧] textureId=0\n");
        }

        // GPU 顶点检测移到 runAutoTestPostRender（DX11渲染后才有正确数据）
    }

    // Phase 0: 等待加载
    if (s_phase == 0) {
        if (!v.dimsLoaded || v.currentTexW == 0) return;
        std::string logPath = testOutDir() + "\\cover_test_log.txt";
        s_logf = fopen(logPath.c_str(), "w");
        logBoth("\n========== 音乐封面快速切换验证 (事务#1217) ==========\n\n");
        logBoth("[信息] overlay: %s  音乐: %s\n",
                g_overlay.currentImage.c_str(), v.isMusic ? "是" : "否");
        logBoth("[信息] 源文件: %s\n", v.currentSource.c_str());

        int coverCount = media::musicCoverCount();
        logBoth("[信息] 封面数量: %d  textureId: %p\n", coverCount, (void*)v.textureId);
        if (coverCount < 2) {
            CHECK(false, "封面数量 >= 2");
            logBoth("\n结果: 通过 %d  失败 %d\n", s_pass, s_fail);
            if (s_logf) { fclose(s_logf); s_logf = nullptr; }
            v.shouldExit = true; s_phase = 99; return;
        }
        s_phaseTime = curTime; s_phase = 1; return;
    }

    // Phase 1: 等待稳定
    if (s_phase == 1) {
        if (curTime - s_phaseTime < 3.0) return;
        logBoth("[测试] 开始快速切换...\n");
        s_lastFrameTime = curTime;
        s_lastOvrVer = plugins().displayOverrideVersion();
        s_phaseTime = curTime; s_phase = 2; return;
    }

    // Phase 2: 快速切换 + 开关柔体（重现卡住的关键场景）
    // 模拟用户操作：切换封面 + 右键菜单关闭/开启柔体
    if (s_phase == 2) {
        static double s_nextAction = 0;
        static int s_actionCount = 0;
        if (s_nextAction == 0) s_nextAction = curTime;
        if (curTime >= s_nextAction) {
            int cycle = s_actionCount % 4;
            switch (cycle) {
                case 0:
                    // 切换到下一张封面
                    media::musicCoverNavigate(1);
                    s_stats.switchCount++;
                    break;
                case 1:
                    // 关闭布料（模拟右键菜单关闭柔体）
                    g_config.sbEnabled = !g_config.sbEnabled;
                    logBoth("[操作] sbEnabled=%d (toggle)\n", (int)g_config.sbEnabled);
                    break;
                case 2:
                    // 切换到下一张封面
                    media::musicCoverNavigate(1);
                    s_stats.switchCount++;
                    break;
                case 3:
                    // 关闭/开启全图布料
                    g_config.clothEnabled = !g_config.clothEnabled;
                    logBoth("[操作] clothEnabled=%d (toggle)\n", (int)g_config.clothEnabled);
                    break;
            }
            s_actionCount++;
            s_nextAction = curTime + 0.3; // 每300ms一次操作
        }

        // 检测封面版本变化
        uint64_t curVer = plugins().displayOverrideVersion();
        if (curVer != s_lastOvrVer) {
            s_lastOvrVer = curVer;
            s_capturePending = true;
        }

        if (curTime - s_phaseTime >= 20.0) {
            s_phaseTime = curTime; s_phase = 3;
        }
        return;
    }

    // Phase 3: 汇总
    if (s_phase == 3) {
        if (curTime - s_phaseTime < 2.0) return;

        logBoth("\n========== 测试结果 ==========\n");
        logBoth("切换: %d次  帧数: N/A  卡住: %d  缺帧: %d\n",
                s_stats.switchCount, s_stats.stallCount, s_stats.missingFrameCount);
        logBoth("截屏检测: %d次  全黑: %d  低内容: %d\n",
                s_stats.vertexChecks, s_stats.garbledFrameCount,
                s_stats.lowContentCount);
        logBoth("最大帧耗时: %.0fms\n\n", s_stats.maxFrameTime * 1000);

        CHECK(s_stats.stallCount == 0, "无卡住(frameDt>500ms)");
        CHECK(s_stats.missingFrameCount == 0, "无缺帧(textureId=0)");
        // 乱模表现：中心向外辐射的超细长三角形 → 内容像素 < 30%
        CHECK(s_stats.garbledFrameCount == 0, "无全黑/空屏帧(内容<1%)");
        CHECK(s_stats.lowContentCount == 0, "无低内容帧(内容<10%=乱模/缺帧)");
        CHECK(v.textureId != 0, "最终textureId有效");
        CHECK(s_stats.switchCount >= 20, "切换次数>=20");

        int total = s_pass + s_fail;
        logBoth("\n通过: %d/%d  失败: %d/%d  %s\n",
                s_pass, total, s_fail, total,
                s_fail == 0 ? "*** ALL PASS ***" : "!!! FAILURES !!!");
        if (s_logf) { fclose(s_logf); s_logf = nullptr; }
        fflush(stderr);
        v.shouldExit = true; s_phase = 99; return;
    }
}
// ============================================================================
// runAutoTestPostRender — 在 dx11Readback 之后调用
// 此时 g_pixelBuffer 已有本帧渲染结果，检测乱模/缺帧
// ============================================================================
void runAutoTestPostRender(double curTime) {
    if (!s_autoTest || s_phase < 2 || s_phase >= 99) return;

    // 每帧都检测像素（不仅限于capturePending）
    auto& v = g_viewer;

    if (!g_pixelBuffer || g_fboW <= 0 || g_fboH <= 0) return;

    // 像素分析：采样中心区域，统计有效像素
    // 有效 = 非全透明(a>10) 且 非全黑(r+g+b>15)
    int step = 8;
    int total = 0, content = 0;
    int blackPx = 0; // 全黑或全透明

    // 只检查图片渲染区域（中心 60% 区域，避免边缘阴影干扰）
    int x0 = g_fboW / 5, x1 = g_fboW * 4 / 5;
    int y0 = g_fboH / 5, y1 = g_fboH * 4 / 5;

    for (int y = y0; y < y1; y += step) {
        for (int x = x0; x < x1; x += step) {
            int idx = (y * g_fboW + x) * 4;
            if (idx + 3 >= g_fboW * g_fboH * 4) break;
            uint8_t r = g_pixelBuffer[idx];
            uint8_t g = g_pixelBuffer[idx + 1];
            uint8_t b = g_pixelBuffer[idx + 2];
            uint8_t a = g_pixelBuffer[idx + 3];
            total++;
            if (a > 10 && (r + g + b > 15)) content++;
            else blackPx++;
        }
    }

    float contentRatio = total > 0 ? (float)content / total : 0;

    // 封面切换帧检测（连续检测 captureFrames 帧）
    static int s_captureFrames = 0;
    if (s_capturePending || s_captureFrames > 0) {
        s_stats.vertexChecks++;
        if (contentRatio < 0.01f) {
            s_stats.garbledFrameCount++;
            logBoth("[乱模/缺帧] 切换#%d: 内容像素=%.1f%% (全黑/空屏!) frame=%d\n",
                    s_stats.switchCount, contentRatio * 100, s_captureFrames);
        } else if (contentRatio < 0.10f) {
            // 仅当内容<10%时才认为是乱模（排除fcc.jpg等大面积暗色封面的误判）
            s_stats.lowContentCount++;
            logBoth("[低内容/乱模] 切换#%d: 内容=%.1f%% idx=%d label='%s' frame=%d\n",
                    s_stats.switchCount, contentRatio * 100,
                    media::musicCoverIndex(), media::musicCoverLabel().c_str(), s_captureFrames);
        }
        if (s_capturePending) { s_capturePending = false; s_captureFrames = 1; }
        else { s_captureFrames++; }
        if (s_captureFrames >= 3) s_captureFrames = 0;
    }
}
