// ============================================================================
// test_runner.cpp — 粒子系统自动化诊断测试 (--auto-test)
//
// 测试流程:
//   Phase 0: 等待图片加载 + 粒子系统初始化
//   Phase 1: 清除所有粒子(含.fcc.json加载的), 逐个测试每种预设
//   Phase 2: 多slot测试
//   Phase 99: 输出报告并退出
//
// 用法:
//   fcc.exe --auto-test D:\downloads\xzz.jpg
// ============================================================================
#include "test_runner.h"
#include "viewer.h"
#include "gl_helpers.h"
#include "log.h"
#include "platform_time.h"
#include "config.h"
#include "particle_demo.h"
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
#include "dx11_context.h"
#include "platform_win32.h"
#include <windows.h>
#endif

// ============================================================================
// 全局状态
// ============================================================================
static bool s_autoTest = false;
static GLFWwindow* s_glCtx = nullptr;
static double s_programStartTime = 0;
static int s_pass = 0, s_fail = 0;
static FILE* s_logf = nullptr;

// 粒子FBO回读诊断buffer
static const uint8_t* s_particleBuf = nullptr;
static int s_particleBufW = 0, s_particleBufH = 0;

// 全局变量: 供particle_demo.cpp中的诊断代码写入粒子类型信息
int g_testFirstAliveType = -1;
float g_testFirstAliveHue = 0.0f;

// 程序生成的黑色底图 (供碰撞背景使用, 不依赖外部图片)
static std::vector<uint8_t> s_blackBg;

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
    CreateDirectoryA(d.c_str(), nullptr);
    return d;
}

// ============================================================================
// 粒子FBO像素分析
// ============================================================================
struct PixelAnalysis {
    int nonZeroPixels = 0;
    int totalSampled = 0;
    int maxR = 0, maxG = 0, maxB = 0, maxA = 0;
    float coverage = 0;
    bool hasContent = false;
    int greenSparkPixels = 0;
};

static PixelAnalysis analyzeParticleFBO(const uint8_t* pixels, int w, int h) {
    PixelAnalysis pa;
    if (!pixels || w <= 0 || h <= 0) return pa;
    int step = 4;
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
                if (g > 40 && g > r * 1.5f && g > b * 1.5f && r < 120 && b < 120)
                    pa.greenSparkPixels++;
            }
        }
    }
    pa.coverage = pa.totalSampled > 0 ? (float)pa.nonZeroPixels / pa.totalSampled : 0;
    pa.hasContent = pa.nonZeroPixels > 5;
    return pa;
}

// ============================================================================
// 接口实现
// ============================================================================
void initTestRunner(bool autoTest) {
    s_autoTest = autoTest;
    if (autoTest) {
        s_programStartTime = platformGetTime();
        logBoth("\n========== 粒子系统自动诊断启动 ==========\n");
        // 生成纯黑底图 (512x512 RGBA, 全黑不透明)
        s_blackBg.resize(512 * 512 * 4, 0);
        // 不设alpha=255, 保持全0(透明黑), 粒子在黑底上渲染更清晰
    }
}

void setTestRunnerGLContext(GLFWwindow* ctx) { s_glCtx = ctx; }

// ============================================================================
// shotMode — 截图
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
// 预设测试配置
// ============================================================================
struct PresetTest {
    const char* name;
    particles::PresetEffect preset;
};

static const PresetTest s_presetTests[] = {
    {"秋日落叶", particles::PresetEffect::AutumnLeaves},
    {"樱花飞舞", particles::PresetEffect::CherryBlossom},
    {"雪景",     particles::PresetEffect::Snowfall},
    {"暴雨",     particles::PresetEffect::Rainstorm},
    {"篝火",     particles::PresetEffect::Campfire},
    {"烟花",     particles::PresetEffect::Fireworks},
    {"萤火虫",   particles::PresetEffect::Fireflies},
    {"蒸汽",     particles::PresetEffect::SteamEffect},
    {"蒲公英",   particles::PresetEffect::DandelionField},
};
static constexpr int NUM_PRESET_TESTS = sizeof(s_presetTests) / sizeof(s_presetTests[0]);

// ============================================================================
// 测试阶段
// ============================================================================
static int s_phase = 0;
static double s_phaseTime = 0;
static int s_presetIdx = 0;

struct PresetResult {
    int activeParticles = 0;
    int emitAccumulator = 0;
    int firstAliveType = -1;  // 第一个存活粒子的类型
    float firstAliveHue = 0;
    PixelAnalysis bestPixels;
    bool renderedOk = false;
    bool isGreenSpark = false;
};
static std::vector<PresetResult> s_results;

void runAutoTest(double curTime) {
    if (!s_autoTest) return;
    auto& v = g_viewer;

    // Phase 0: 等待图片 + 粒子系统初始化
    if (s_phase == 0) {
        if (!v.dimsLoaded) return;

        std::string logPath = testOutDir() + "\\particle_test_report.txt";
        s_logf = fopen(logPath.c_str(), "w");

        logBoth("\n========== 粒子系统诊断报告 ==========\n\n");
        logBoth("[信息] 文件: %s\n", v.currentSource.c_str());
        logBoth("[信息] 图片尺寸: %dx%d\n", v.currentTexW, v.currentTexH);
        logBoth("[信息] FBO尺寸: %dx%d\n", g_fboW, g_fboH);

        if (!particles::g_particleDemo || !particles::g_particleSystem) {
            if (curTime - s_programStartTime > 15.0) {
                logBoth("[错误] 粒子系统15秒内未初始化!\n");
                CHECK(false, "粒子系统初始化");
                s_phase = 99;
            }
            return;
        }

        logBoth("[信息] 粒子系统已初始化, maxParticles=%d\n",
                particles::g_particleSystem->getStats().maxParticles);

        // 关键: 清除所有从.fcc.json加载的旧粒子和emitter
        logBoth("[信息] 清除所有旧粒子(emitter+killAll)\n");
        particles::g_particleDemo->setUIVisible(false);
        particles::g_particleDemo->clearAllEmitters();
        // 设置黑色碰撞背景
        particles::g_particleDemo->setCollisionBackground(s_blackBg.data(), 512, 512, false);

        s_results.resize(NUM_PRESET_TESTS);
        s_presetIdx = 0;
        s_phaseTime = curTime;
        s_phase = 1;
        return;
    }

    // Phase 1: 逐个测试预设
    if (s_phase == 1) {
        if (s_presetIdx >= NUM_PRESET_TESTS) {
            // 总结
            logBoth("\n========== 预设测试总结 ==========\n");
            for (int i = 0; i < NUM_PRESET_TESTS; i++) {
                auto& r = s_results[i];
                logBoth("[%s] active=%d emit=%d type=%d hue=%.1f "
                        "nonZero=%d coverage=%.5f maxRGBA=(%d,%d,%d,%d) greenSpark=%d → %s%s\n",
                        s_presetTests[i].name,
                        r.activeParticles, r.emitAccumulator,
                        r.firstAliveType, r.firstAliveHue,
                        r.bestPixels.nonZeroPixels, r.bestPixels.coverage,
                        r.bestPixels.maxR, r.bestPixels.maxG,
                        r.bestPixels.maxB, r.bestPixels.maxA,
                        r.bestPixels.greenSparkPixels,
                        r.renderedOk ? "PASS" : "FAIL",
                        r.isGreenSpark ? " [WARNING: 显示成绿色小火花!]" : "");

                char checkName[128];
                snprintf(checkName, sizeof(checkName),
                         "预设[%s]有粒子渲染输出(nonZero>5)", s_presetTests[i].name);
                CHECK(r.renderedOk, checkName);
                if (r.isGreenSpark) {
                    snprintf(checkName, sizeof(checkName),
                             "预设[%s]未显示成绿色小火花", s_presetTests[i].name);
                    CHECK(!r.isGreenSpark, checkName);
                }
            }
            logBoth("\n");
            s_phaseTime = curTime;
            s_phase = 2;
            return;
        }

        double elapsed = curTime - s_phaseTime;
        const auto& pt = s_presetTests[s_presetIdx];

        if (elapsed < 0.05) {
            if (elapsed < 0.01) {
                logBoth("\n--- 测试预设[%d/%d]: %s ---\n",
                        s_presetIdx + 1, NUM_PRESET_TESTS, pt.name);
                // 清除所有旧粒子 (killAll确保GPU SSBO中无残留)
                particles::g_particleDemo->clearAllEmitters();
                particles::g_particleDemo->setScope(
                    particles::ParticleDemo::Scope::ImageArea);
                particles::g_particleDemo->setPreset(pt.preset);
                particles::g_particleDemo->setActive(true);
                // 重置诊断变量
                extern int g_testFirstAliveType;
                extern float g_testFirstAliveHue;
                g_testFirstAliveType = -1;
                g_testFirstAliveHue = 0.0f;
            }
            return;
        }

        // 等待5秒让旧粒子全部死亡 + 新粒子发射稳定
        if (elapsed < 5.0) {
            // 每秒打印一次粒子系统状态
            static double s_lastDiagTime = 0;
            if (curTime - s_lastDiagTime > 1.0) {
                s_lastDiagTime = curTime;
                const auto& stats = particles::g_particleSystem->getStats();
                int emitCount = particles::g_particleSystem->getEmitterCount();
                logBoth("[状态] %s: elapsed=%.1fs emitters=%d active=%d emit=%d\n",
                        pt.name, elapsed, emitCount, stats.activeParticles, stats.emitAccumulator);
            }
            return;
        }

        // 收集结果 (多帧采样取最佳)
        if (elapsed < 6.0) {
            PixelAnalysis pa = analyzeParticleFBO(s_particleBuf, s_particleBufW, s_particleBufH);
            auto& r = s_results[s_presetIdx];
            if (pa.nonZeroPixels > r.bestPixels.nonZeroPixels)
                r.bestPixels = pa;
            const auto& stats = particles::g_particleSystem->getStats();
            r.activeParticles = stats.activeParticles;
            r.emitAccumulator = stats.emitAccumulator;
            // 从全局变量读取粒子类型诊断(由renderToPixels中的诊断代码设置)
            extern int g_testFirstAliveType;
            extern float g_testFirstAliveHue;
            if (g_testFirstAliveType >= 0) {
                r.firstAliveType = g_testFirstAliveType;
                r.firstAliveHue = g_testFirstAliveHue;
            }
            return;
        }

        // 最终判断
        {
            auto& r = s_results[s_presetIdx];
            r.renderedOk = r.bestPixels.hasContent &&
                           (r.activeParticles > 0 || r.emitAccumulator > 0);
            if (r.bestPixels.nonZeroPixels > 0) {
                float greenRatio = (float)r.bestPixels.greenSparkPixels / r.bestPixels.nonZeroPixels;
                r.isGreenSpark = (greenRatio > 0.5f);
            }
            logBoth("[诊断] %s: active=%d nonZero=%d type=%d hue=%.1f maxRGBA=(%d,%d,%d,%d) "
                    "greenSpark=%d rendered=%s spark=%s\n",
                    pt.name, r.activeParticles, r.bestPixels.nonZeroPixels,
                    r.firstAliveType, r.firstAliveHue,
                    r.bestPixels.maxR, r.bestPixels.maxG, r.bestPixels.maxB, r.bestPixels.maxA,
                    r.bestPixels.greenSparkPixels,
                    r.renderedOk ? "YES" : "NO",
                    r.isGreenSpark ? "YES" : "NO");
        }

        s_presetIdx++;
        s_phaseTime = curTime;
        return;
    }

    // Phase 2: 多slot同时渲染测试
    if (s_phase == 2) {
        double elapsed = curTime - s_phaseTime;

        if (elapsed < 0.05 && elapsed > 0.01) {
            logBoth("\n========== 多Slot同时渲染测试 ==========\n");
            std::vector<particles::ParticleSettings> list;
            particles::ParticleSettings s0;
            s0.active = true;
            s0.preset = (int)particles::PresetEffect::AutumnLeaves;
            s0.particleCount = 100;
            list.push_back(s0);
            particles::ParticleSettings s1;
            s1.active = true;
            s1.preset = (int)particles::PresetEffect::Snowfall;
            s1.particleCount = 100;
            list.push_back(s1);
            particles::ParticleSettings s2;
            s2.active = true;
            s2.preset = (int)particles::PresetEffect::Fireflies;
            s2.particleCount = 100;
            list.push_back(s2);
            particles::g_particleDemo->applySettingsList(list);
            logBoth("[信息] 已应用3个slot: 秋日落叶+雪景+萤火虫\n");
            return;
        }

        if (elapsed < 5.0) return;

        if (elapsed < 6.0) {
            const auto& stats = particles::g_particleSystem->getStats();
            PixelAnalysis pa = analyzeParticleFBO(s_particleBuf, s_particleBufW, s_particleBufH);
            logBoth("[数据] 多slot: active=%d emit=%d nonZero=%d coverage=%.5f maxRGBA=(%d,%d,%d,%d)\n",
                    stats.activeParticles, stats.emitAccumulator,
                    pa.nonZeroPixels, pa.coverage,
                    pa.maxR, pa.maxG, pa.maxB, pa.maxA);
            bool multiOk = stats.activeParticles > 0 && pa.hasContent;
            CHECK(multiOk, "多slot同时渲染有粒子+像素输出");
            logBoth("\n");
            return;
        }

        s_phaseTime = curTime;
        s_phase = 99;
        return;
    }

    // Phase 99: 完成
    if (s_phase == 99) {
        logBoth("\n========== 诊断完成 ==========\n");
        logBoth("[结果] 通过: %d  失败: %d  %s\n\n",
                s_pass, s_fail,
                s_fail == 0 ? "*** ALL PASS ***" : "!!! FAILURES !!!");
        if (s_logf) { fclose(s_logf); s_logf = nullptr; }
        fflush(stderr);
        v.shouldExit = true;
        s_phase = 100;
        return;
    }
}

// ============================================================================
// runAutoTestPostRender — 在renderToPixels后由main_dx11调用
// 此时在GL上下文中, 可读取粒子SSBO数据
// ============================================================================
static int s_postRenderFrame = 0;

void runAutoTestPostRender(double curTime) {
    if (!s_autoTest || s_phase != 1) return;
    s_postRenderFrame++;

    // 注意: 此函数在GL context外调用(glfwMakeContextCurrent(nullptr)之后)
    // 不能在此处调用readFirstAliveParticle(需要GL context)
    // 粒子诊断已移到renderToPixels内部(有GL context)
}
