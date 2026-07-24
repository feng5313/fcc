// ============================================================================
// test_runner.cpp — 粒子系统自动化诊断测试 (--auto-test)
//
// 测试方案: 逐类型×变体 渲染单个粒子到黑色底图, 分析像素输出
//   Phase 0: 等待粒子系统初始化
//   Phase 1: 逐类型(14)×变体渲染单个粒子, 像素分析
//   Phase 2: 汇总报告
//   Phase 99: 结束
//
// 用法:
//   fcc.exe --auto-test
// ============================================================================
#include "test_runner.h"
#include "viewer.h"
#include "gl_helpers.h"
#include "log.h"
#include "platform_time.h"
#include "particle_ui.h"
#include "particle_system.h"
#include "particle_textures.h"

#include <cstdio>
#include <cstring>
#include <cmath>
#include <string>
#include <vector>
#include <algorithm>

#ifndef GLFW_INCLUDE_NONE
#define GLFW_INCLUDE_NONE
#endif
#include "imgui_impl_opengl3_loader.h"

#ifdef _WIN32
#include <windows.h>
#endif

// ============================================================================
// 全局状态
// ============================================================================
static bool s_autoTest = false;
static double s_programStartTime = 0;
static int s_pass = 0, s_fail = 0;
static FILE* s_logf = nullptr;

// 粒子FBO回读诊断buffer (由main_dx11的setParticleDiagBuffer设置)
static const uint8_t* s_particleBuf = nullptr;
static int s_particleBufW = 0, s_particleBufH = 0;

void setParticleDiagBuffer(const uint8_t* buf, int w, int h) {
    s_particleBuf = buf;
    s_particleBufW = w;
    s_particleBufH = h;
}

// ---- helpers ----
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
#ifdef _WIN32
    CreateDirectoryA(d.c_str(), nullptr);
#endif
    return d;
}

// ============================================================================
// saveBMP — 保存BGRA像素到BMP文件
// ============================================================================
static void saveBMP(const char* path, const uint8_t* bgra, int w, int h) {
    FILE* fp = fopen(path, "wb"); if (!fp) return;
    int rowSize = ((w * 3 + 3) / 4) * 4;
    uint8_t hdr[54] = {};
    hdr[0]='B'; hdr[1]='M';
    *(int*)(hdr+2)=54+rowSize*h; *(int*)(hdr+10)=54;
    *(int*)(hdr+14)=40; *(int*)(hdr+18)=w; *(int*)(hdr+22)=h;
    *(short*)(hdr+26)=1; *(short*)(hdr+28)=24;
    fwrite(hdr,1,54,fp);
    std::vector<uint8_t> row(rowSize,0);
    for (int y=h-1;y>=0;y--) {
        for (int x=0;x<w;x++) {
            const uint8_t* px = bgra+(y*w+x)*4;
            row[x*3]=px[0]; row[x*3+1]=px[1]; row[x*3+2]=px[2];
        }
        fwrite(row.data(),1,rowSize,fp);
    }
    fclose(fp);
}

// ============================================================================
// shotMode — 截图 (保留原有功能)
// ============================================================================
static int s_shotWaitFrames = 0;
bool runShotMode(const std::string& shotOut) {
    if (!g_viewer.dimsLoaded || !g_pixelBuffer) return false;
    int maxWait = (g_viewer.isVideo || g_viewer.isAnimatedGif) ? 30 : 0;
    if (s_shotWaitFrames < maxWait) { s_shotWaitFrames++; return false; }
    int w = g_fboW, h = g_fboH;
    std::string outFile = shotOut.empty() ? testOutDir() + "\\fcc_shot.bmp" : shotOut;
    saveBMP(outFile.c_str(), g_pixelBuffer, w, h);
    dbgPrint("[截图] %dx%d -> %s\n",w,h,outFile.c_str());
    return true;
}

// ============================================================================
// 像素分析
// ============================================================================
struct PixelAnalysis {
    int nonZeroPixels = 0;
    int totalSampled = 0;
    int maxR = 0, maxG = 0, maxB = 0, maxA = 0;
    float coverage = 0;
    bool hasContent = false;
    int minNonZeroX = 99999, maxNonZeroX = 0;
    int minNonZeroY = 99999, maxNonZeroY = 0;
    float aspectRatio = 0;
    int cx = 0, cy = 0; // 包围盒中心
};

static PixelAnalysis analyzeParticleFBO(const uint8_t* pixels, int w, int h) {
    PixelAnalysis pa;
    if (!pixels || w <= 0 || h <= 0) return pa;
    int step = 2;
    for (int y = 0; y < h; y += step) {
        for (int x = 0; x < w; x += step) {
            int i = (y * w + x) * 4;
            if (i + 3 >= w * h * 4) break;
            pa.totalSampled++;
            uint8_t r = pixels[i], g = pixels[i+1], b = pixels[i+2], a = pixels[i+3];
            if (a > 10 || r + g + b > 15) {
                pa.nonZeroPixels++;
                if (r > pa.maxR) pa.maxR = r;
                if (g > pa.maxG) pa.maxG = g;
                if (b > pa.maxB) pa.maxB = b;
                if (a > pa.maxA) pa.maxA = a;
                if (x < pa.minNonZeroX) pa.minNonZeroX = x;
                if (x > pa.maxNonZeroX) pa.maxNonZeroX = x;
                if (y < pa.minNonZeroY) pa.minNonZeroY = y;
                if (y > pa.maxNonZeroY) pa.maxNonZeroY = y;
            }
        }
    }
    pa.coverage = pa.totalSampled > 0 ? (float)pa.nonZeroPixels / pa.totalSampled : 0;
    pa.hasContent = pa.nonZeroPixels > 5;
    if (pa.nonZeroPixels > 10) {
        int bbW = pa.maxNonZeroX - pa.minNonZeroX;
        int bbH = pa.maxNonZeroY - pa.minNonZeroY;
        if (bbH > 0) pa.aspectRatio = (float)bbW / bbH;
        pa.cx = (pa.minNonZeroX + pa.maxNonZeroX) / 2;
        pa.cy = (pa.minNonZeroY + pa.maxNonZeroY) / 2;
    }
    return pa;
}

// ============================================================================
// 单粒子测试配置
// ============================================================================
static const char* s_typeNames[] = {
    "落叶", "花瓣", "蒲公英", "纸片", "火星", "萤火虫",
    "雪花", "雨", "冰雹", "闪电", "火焰", "蒸汽", "烟雾", "烟花"
};
static constexpr int NUM_TYPES = 14;

struct TypeDefault {
    int variants;   // 该类型的变体数量
    int texBase;    // 纹理基础索引 (TEX_xxx_BASE)
    float hue;      // 默认色相
    float lit;      // 默认亮度
    float size;     // 默认尺寸 (像素)
};

static const TypeDefault s_typeDefaults[] = {
    {10, particles::TEX_LEAF_BASE,   90.0f, 0.35f, 100.0f},  // Leaf
    {12, particles::TEX_PETAL_BASE, 340.0f, 0.60f,  80.0f},  // Petal
    {10, particles::TEX_DAND_BASE,   60.0f, 0.70f,  60.0f},  // Dandelion
    {10, particles::TEX_PAPER_BASE,  40.0f, 0.85f,  80.0f},  // Paper
    {10, particles::TEX_SPARK_BASE,  30.0f, 0.70f,  30.0f},  // Spark
    {10, particles::TEX_FLY_BASE,    60.0f, 0.80f,  50.0f},  // Firefly
    {10, particles::TEX_SNOW_BASE,  200.0f, 0.90f,  40.0f},  // Snow
    {10, particles::TEX_RAIN_BASE,  210.0f, 0.60f,  30.0f},  // Rain
    {10, particles::TEX_HAIL_BASE,  200.0f, 0.70f,  20.0f},  // Hail
    {10, particles::TEX_LIGHT_BASE,  60.0f, 0.90f,  60.0f},  // Lightning
    {10, particles::TEX_FIRE_BASE,   20.0f, 0.60f,  60.0f},  // Fire
    {10, particles::TEX_STEAM_BASE,   0.0f, 0.80f,  60.0f},  // Steam
    {10, particles::TEX_SMOKE_BASE,   0.0f, 0.30f,  60.0f},  // Smoke
    {10, particles::TEX_FW_BASE,     30.0f, 0.70f,  60.0f},  // Firework
};

// ============================================================================
// auto-test渲染请求/响应机制
// ============================================================================
static AutoTestRenderRequest s_renderReq;   // test_runner设置, main_dx11读取
static bool s_renderDone = false;            // main_dx11设置, test_runner读取

AutoTestRenderRequest autoTestGetRenderRequest() {
    return s_renderReq;
}

void autoTestNotifyRendered() {
    s_renderDone = true;
}

// ============================================================================
// 测试状态机
// ============================================================================
static int s_phase = 0;
static int s_curType = 0;        // 当前测试类型 (0-13)
static int s_curVariant = 0;     // 当前变体 (0..variants-1)
static int s_totalTested = 0;
static int s_totalPass = 0;
static int s_totalFail = 0;

struct SingleResult {
    int type;
    int variant;
    int texIdx;
    bool rendered;
    PixelAnalysis pixels;
};
static std::vector<SingleResult> s_results;

// ============================================================================
// initTestRunner
// ============================================================================
void initTestRunner(bool autoTest) {
    s_autoTest = autoTest;
    if (autoTest) {
        s_programStartTime = platformGetTime();
        logBoth("\n========== 粒子系统自动诊断启动 (单粒子模式) ==========\n");
    }
}

void setTestRunnerGLContext(GLFWwindow* /*ctx*/) {
    // 保留接口兼容性, GL context由main_dx11管理
}

// ============================================================================
// runAutoTest — 每帧调用, 在DX11渲染之前
// ============================================================================
void runAutoTest(double curTime) {
    if (!s_autoTest) return;

    // ========================================================================
    // Phase 0: 等待粒子系统初始化
    // ========================================================================
    if (s_phase == 0) {
        if (!particles::g_particleUI || !particles::g_particleSystem) {
            if (curTime - s_programStartTime > 15.0) {
                std::string logPath = testOutDir() + "\\particle_test_report.txt";
                s_logf = fopen(logPath.c_str(), "w");
                logBoth("[错误] 粒子系统15秒内未初始化!\n");
                CHECK(false, "粒子系统初始化");
                s_phase = 99;
            }
            return;
        }

        std::string logPath = testOutDir() + "\\particle_test_report.txt";
        s_logf = fopen(logPath.c_str(), "w");

        logBoth("\n========== 粒子系统单粒子渲染诊断报告 ==========\n\n");
        logBoth("[信息] 粒子系统已初始化\n");
        logBoth("[信息] 测试范围: 14类型 × 变体数\n");

        // 计算总粒子数
        int total = 0;
        for (int t = 0; t < NUM_TYPES; t++) total += s_typeDefaults[t].variants;
        logBoth("[信息] 总测试粒子数: %d\n\n", total);

        s_phase = 1;
        s_curType = 0;
        s_curVariant = 0;
        s_renderReq.valid = false;
        s_renderDone = false;
        return;
    }

    // ========================================================================
    // Phase 1: 逐类型×变体渲染单个粒子
    // ========================================================================
    if (s_phase == 1) {
        // 等待上一帧渲染完成
        if (s_renderReq.valid && !s_renderDone) return;

        // 处理上一帧的渲染结果
        if (s_renderReq.valid && s_renderDone) {
            // 分析像素
            PixelAnalysis pa = analyzeParticleFBO(s_particleBuf, s_particleBufW, s_particleBufH);

            bool ok = pa.nonZeroPixels > 5;
            SingleResult r;
            r.type = s_curType;
            r.variant = s_curVariant - 1; // 已经递增过了
            r.texIdx = s_renderReq.texIdx;
            r.rendered = ok;
            r.pixels = pa;
            s_results.push_back(r);
            s_totalTested++;

            const auto& td = s_typeDefaults[r.type];
            int actualVariant = r.variant;
            const char* typeName = s_typeNames[r.type];
            int texIdx = td.texBase + actualVariant;

            // 获取变体名称
            const char* variantName = "";
            if (r.type == 0 && actualVariant < 10) variantName = particles::g_leafNames[actualVariant].cn;
            else if (r.type == 1 && actualVariant < 12) variantName = particles::g_petalNames[actualVariant].cn;

            if (ok) s_totalPass++; else s_totalFail++;

            logBoth("[%3d/%3d] %s-%d(%s) tex=%d %s nonZero=%d coverage=%.5f maxRGBA=(%d,%d,%d,%d) "
                    "bbox=[%d,%d]-[%d,%d] aspect=%.2f\n",
                    s_totalTested,
                    0, // total filled later
                    typeName, actualVariant, variantName, texIdx,
                    ok ? "PASS" : "FAIL",
                    pa.nonZeroPixels, pa.coverage,
                    pa.maxR, pa.maxG, pa.maxB, pa.maxA,
                    pa.minNonZeroX, pa.minNonZeroY, pa.maxNonZeroX, pa.maxNonZeroY,
                    pa.aspectRatio);

            // 保存前几种叶子的BMP供肉眼检查
            if (r.type == 0 && s_results.size() <= 12) {
                char bmpPath[256];
                snprintf(bmpPath, sizeof(bmpPath), "%s\\particle_leaf_%d_%s.bmp",
                         testOutDir().c_str(), actualVariant, variantName);
                saveBMP(bmpPath, s_particleBuf, s_particleBufW, s_particleBufH);
            }

            // 重置请求
            s_renderReq.valid = false;
            s_renderDone = false;
        }

        // 检查是否所有粒子都测完了
        if (s_curType >= NUM_TYPES) {
            s_phase = 2;
            return;
        }

        // 准备下一个粒子的渲染请求
        const auto& td = s_typeDefaults[s_curType];
        if (s_curVariant >= td.variants) {
            s_curType++;
            s_curVariant = 0;
            if (s_curType >= NUM_TYPES) {
                s_phase = 2;
                return;
            }
        }

        // 设置渲染请求
        const auto& td2 = s_typeDefaults[s_curType];
        s_renderReq.valid = true;
        s_renderReq.type = s_curType;
        s_renderReq.texIdx = td2.texBase + s_curVariant;
        s_renderReq.hue = td2.hue;
        s_renderReq.lit = td2.lit;
        s_renderReq.size = td2.size;
        s_curVariant++;

        return;
    }

    // ========================================================================
    // Phase 2: 汇总报告
    // ========================================================================
    if (s_phase == 2) {
        logBoth("\n========== 单粒子渲染测试汇总 ==========\n");

        // 按类型统计
        for (int t = 0; t < NUM_TYPES; t++) {
            int passCount = 0, failCount = 0;
            const auto& td = s_typeDefaults[t];
            for (const auto& r : s_results) {
                if (r.type == t) {
                    if (r.rendered) passCount++; else failCount++;
                }
            }
            char checkName[128];
            snprintf(checkName, sizeof(checkName), "%s: 全部%d个变体都有渲染输出",
                     s_typeNames[t], td.variants);
            CHECK(failCount == 0, checkName);

            logBoth("[类型] %s: %d PASS / %d FAIL (共%d变体)\n",
                    s_typeNames[t], passCount, failCount, td.variants);
        }

        logBoth("\n[汇总] 总计: %d PASS / %d FAIL / %d 总数\n",
                s_totalPass, s_totalFail, s_totalTested);
        logBoth("[汇总] 通过率: %.1f%%\n",
                s_totalTested > 0 ? 100.0f * s_totalPass / s_totalTested : 0.0f);

        if (s_totalFail == 0) {
            logBoth("[结果] ✅ 所有粒子渲染正常!\n");
        } else {
            logBoth("[结果] ❌ %d 个粒子渲染异常!\n", s_totalFail);
            // 列出失败的粒子
            logBoth("\n--- 失败粒子列表 ---\n");
            for (const auto& r : s_results) {
                if (!r.rendered) {
                    const char* variantName = "";
                    if (r.type == 0 && r.variant < 10) variantName = particles::g_leafNames[r.variant].cn;
                    else if (r.type == 1 && r.variant < 12) variantName = particles::g_petalNames[r.variant].cn;
                    logBoth("  FAIL: %s-%d(%s) tex=%d nonZero=%d\n",
                            s_typeNames[r.type], r.variant, variantName, r.texIdx, r.pixels.nonZeroPixels);
                }
            }
        }

        logBoth("\n========================================\n");
        s_phase = 99;
        return;
    }

    // ========================================================================
    // Phase 99: 最终报告
    // ========================================================================
    if (s_phase == 99) {
        logBoth("\n========== 最终测试报告 ==========\n");
        logBoth("[汇总] PASS=%d FAIL=%d\n", s_pass, s_fail);
        if (s_fail == 0) {
            logBoth("[结果] ✅ 所有测试通过!\n");
        } else {
            logBoth("[结果] ❌ 有 %d 项测试失败, 需检查!\n", s_fail);
        }
        logBoth("\n========================================\n");
        if (s_logf) { fclose(s_logf); s_logf = nullptr; }
        s_autoTest = false;
        return;
    }
}

// ============================================================================
// runAutoTestPostRender — 在DX11渲染+回读后调用
// ============================================================================
void runAutoTestPostRender(double curTime) {
    (void)curTime;
    // 像素分析在runAutoTest的下一帧处理 (s_renderDone由autoTestNotifyRendered设置)
}
