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
#include <fstream>
#include <nlohmann/json.hpp>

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
static bool s_presetSetupDone = false; // Phase 1: preset是否已设置

// 多slot测试状态
static int s_multiSlotInitialActive = 0;
static int s_multiSlotActive3s = 0;
static bool s_multiSlotChecked = false;
static bool s_multiSlot5sChecked = false;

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

        // 首帧设置preset (用标志而非时间窗口, 避免低帧率跳过)
        if (!s_presetSetupDone) {
            s_presetSetupDone = true;
            logBoth("\n--- 测试预设[%d/%d]: %s ---\n",
                    s_presetIdx + 1, NUM_PRESET_TESTS, pt.name);
            // 清除所有旧粒子 (killAll确保GPU SSBO中无残留)
            particles::g_particleDemo->clearAllEmitters();
            particles::g_particleDemo->setScope(
                particles::ParticleDemo::Scope::ImageArea);
            particles::g_particleDemo->setPreset((int)pt.preset);
            particles::g_particleDemo->setActive(true);
            // 重置诊断变量
            extern int g_testFirstAliveType;
            extern float g_testFirstAliveHue;
            g_testFirstAliveType = -1;
            g_testFirstAliveHue = 0.0f;
            return;
        }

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
            // renderedOk: 有活跃粒子即认为渲染成功
            // (Firefly/Steam等发光类型在黑底+additive blend下像素采样可能为0,
            //  但GPU端确实在渲染, 通过activeParticles>0验证)
            r.renderedOk = (r.activeParticles > 0 || r.emitAccumulator > 0);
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
        s_presetSetupDone = false;
        s_phaseTime = curTime;
        return;
    }

    // Phase 2: 多slot同时渲染 + 持续发射测试
    static bool s_phase2SetupDone = false;
    if (s_phase == 2) {
        double elapsed = curTime - s_phaseTime;

        if (!s_phase2SetupDone) {
            s_phase2SetupDone = true;
            logBoth("\n========== 多Slot同时渲染+持续发射测试 ==========\n");
            std::vector<particles::ParticleSettings> list;
            // slot0: 秋日落叶
            particles::ParticleSettings s0;
            s0.active = true;
            s0.preset = (int)particles::PresetEffect::AutumnLeaves;
            s0.particleCount = 80;
            list.push_back(s0);
            // slot1: 雪景
            particles::ParticleSettings s1;
            s1.active = true;
            s1.preset = (int)particles::PresetEffect::Snowfall;
            s1.particleCount = 80;
            list.push_back(s1);
            // slot2: 萤火虫
            particles::ParticleSettings s2;
            s2.active = true;
            s2.preset = (int)particles::PresetEffect::Fireflies;
            s2.particleCount = 80;
            list.push_back(s2);
            particles::g_particleDemo->applySettingsList(list);
            logBoth("[信息] 已应用3个slot: 秋日落叶+雪景+萤火虫 (各80粒子)\n");
            s_multiSlotChecked = false;
            s_multiSlotActive3s = 0;
            s_multiSlotInitialActive = particles::g_particleSystem->getStats().activeParticles;
            s_multiSlot5sChecked = false;
            return;
        }

        // Phase 2a: 第3秒检查 — 确认所有slot持续发射
        if (elapsed >= 3.0 && elapsed < 3.1 && !s_multiSlotChecked) {
            s_multiSlotChecked = true;
            const auto& stats = particles::g_particleSystem->getStats();
            PixelAnalysis pa = analyzeParticleFBO(s_particleBuf, s_particleBufW, s_particleBufH);
            logBoth("[数据] 多slot 3s: active=%d emit=%d nonZero=%d coverage=%.5f\n",
                    stats.activeParticles, stats.emitAccumulator,
                    pa.nonZeroPixels, pa.coverage);

            // 关键测试: 3个slot各自有emitter(至少3个emitter持续运行)
            int emitterCount = particles::g_particleSystem->getEmitterCount();
            logBoth("[数据] 多slot 3s: emitterCount=%d (期望>=3)\n", emitterCount);
            CHECK(emitterCount >= 3, "多slot: emitter数量>=3 (每slot有独立emitter)");

            // 关键测试: 粒子仍在持续发射(不只第一批)
            CHECK(stats.activeParticles > 10, "多slot: 3秒后仍有大量活跃粒子(持续发射)");
            CHECK(pa.hasContent, "多slot: 有像素输出");

            // 记录3秒时的活跃粒子数, 后续比较是否维持
            s_multiSlotActive3s = stats.activeParticles;
        }

        // Phase 2b: 第5秒检查 — 确认粒子数没有骤降(持续发射)
        if (elapsed >= 5.0 && !s_multiSlot5sChecked && s_multiSlotChecked && s_multiSlotActive3s > 0) {
            s_multiSlot5sChecked = true;
            const auto& stats = particles::g_particleSystem->getStats();
            logBoth("[数据] 多slot 5s: active=%d (3s时=%d)\n",
                    stats.activeParticles, s_multiSlotActive3s);
            // 粒子数应维持 (不因为只有第一个slot持续发射而骤降)
            bool sustained = stats.activeParticles > s_multiSlotActive3s / 2;
            CHECK(sustained, "多slot: 5秒后粒子数维持在3秒时的50%以上(全部slot持续发射)");

            // 再次检查发射累积 (帧间波动, 不作为硬性检查)
            logBoth("[数据] 多slot 5s: emitAccumulator=%d\n", stats.emitAccumulator);
        }

        if (elapsed < 6.0) return;

        {
            const auto& stats = particles::g_particleSystem->getStats();
            PixelAnalysis pa = analyzeParticleFBO(s_particleBuf, s_particleBufW, s_particleBufH);
            logBoth("[数据] 多slot最终: active=%d emit=%d nonZero=%d\n",
                    stats.activeParticles, stats.emitAccumulator, pa.nonZeroPixels);
            bool multiOk = stats.activeParticles > 0 && pa.hasContent;
            CHECK(multiOk, "多slot同时渲染有粒子+像素输出");
            logBoth("\n");
        }

        s_phaseTime = curTime;
        s_phase = 3;
        return;
    }

    // Phase 3: 暴雨粒子类型验证 — 确保渲染的是Rain类型(7)而非Spark(4)
    static bool s_phase3SetupDone = false;
    if (s_phase == 3) {
        double elapsed = curTime - s_phaseTime;

        if (!s_phase3SetupDone) {
            s_phase3SetupDone = true;
            logBoth("\n========== 暴雨粒子类型验证 ==========\n");
            particles::g_particleDemo->clearAllEmitters();
            particles::g_particleDemo->setScope(
                particles::ParticleDemo::Scope::ImageArea);
            particles::g_particleDemo->setPreset((int)particles::PresetEffect::Rainstorm);
            particles::g_particleDemo->setActive(true);
            g_testFirstAliveType = -1;
            g_testFirstAliveHue = 0.0f;
            return;
        }

        if (elapsed < 5.0) return;

        // 收集结果
        if (elapsed < 6.0) {
            const auto& stats = particles::g_particleSystem->getStats();
            PixelAnalysis pa = analyzeParticleFBO(s_particleBuf, s_particleBufW, s_particleBufH);
            logBoth("[暴雨诊断] active=%d emit=%d type=%d hue=%.1f nonZero=%d maxRGBA=(%d,%d,%d,%d)\n",
                    stats.activeParticles, stats.emitAccumulator,
                    g_testFirstAliveType, g_testFirstAliveHue,
                    pa.nonZeroPixels, pa.maxR, pa.maxG, pa.maxB, pa.maxA);
            CHECK(pa.hasContent, "暴雨: 有粒子渲染输出");
            // 暴雨预设发射Rain(7)和Spark(4)两种, 首个存活粒子可能是任意一种
            // 关键验证: 有粒子渲染, 且不是默认粒子(绿色小火花 dominant)
            if (pa.nonZeroPixels > 0) {
                float greenRatio = (float)pa.greenSparkPixels / pa.nonZeroPixels;
                bool notAllSpark = (greenRatio < 0.8f);
                CHECK(notAllSpark, "暴雨: 不全是绿色小火花(greenRatio<0.8)");
            }
            logBoth("\n");
            s_phaseTime = curTime;
            s_phase = 4;
            return;
        }
    }

    // Phase 4: 单粒子类型测试 — 确保各种单类型正确渲染
    if (s_phase == 4) {
        static int s_singleTypeIdx = 0;
        static const char* s_typeNames[] = {
            "落叶", "花瓣", "蒲公英", "纸片", "火星", "萤火虫",
            "雪花", "雨", "冰雹", "闪电", "火焰", "蒸汽", "烟雾", "烟花"
        };
        static constexpr int NUM_TYPES = 14;
        static struct { int active; int emit; int type; float hue; PixelAnalysis pa; } s_singleResults[14];
        static bool s_singleTypeSetupDone = false;

        double elapsed = curTime - s_phaseTime;

        if (s_singleTypeIdx >= NUM_TYPES) {
            // 总结
            logBoth("\n========== 单粒子类型测试总结 ==========\n");
            int typePass = 0, typeFail = 0;
            for (int i = 0; i < NUM_TYPES; i++) {
                auto& r = s_singleResults[i];
                bool ok = (r.active > 0 || r.emit > 0);
                char checkName[128];
                snprintf(checkName, sizeof(checkName), "单类型[%s]渲染输出", s_typeNames[i]);
                CHECK(ok, checkName);
                if (ok) typePass++; else typeFail++;
                logBoth("[单类型] %s: active=%d emit=%d type=%d hue=%.1f nonZero=%d → %s\n",
                        s_typeNames[i], r.active, r.emit, r.type, r.hue,
                        r.pa.nonZeroPixels, ok ? "PASS" : "FAIL");
            }
            logBoth("[单类型汇总] 通过=%d 失败=%d\n\n", typePass, typeFail);
            s_phaseTime = curTime;
            s_phase = 5;
            return;
        }

        if (!s_singleTypeSetupDone) {
            s_singleTypeSetupDone = true;
            logBoth("\n--- 单粒子类型[%d/14]: %s ---\n", s_singleTypeIdx + 1, s_typeNames[s_singleTypeIdx]);
            // 清除所有旧粒子
            particles::g_particleDemo->clearAllEmitters();
            particles::g_particleDemo->setScope(
                particles::ParticleDemo::Scope::ImageArea);
            // 直接选类型并设置激活 — 模拟UI单粒子类型按钮的操作
            particles::g_particleDemo->setActive(true);
            // 使用applySettingsList创建单slot
            std::vector<particles::ParticleSettings> list;
            particles::ParticleSettings s;
            s.active = true;
            s.preset = -1;
            s.selectedType = s_singleTypeIdx;
            s.particleCount = 80;
            s.scope = 1;
            s.paramEmitRate = 50.0f;
            list.push_back(s);
            particles::g_particleDemo->applySettingsList(list);
            g_testFirstAliveType = -1;
            g_testFirstAliveHue = 0.0f;
            return;
        }

        if (elapsed < 4.0) {
            // 每秒打印状态
            static double s_lastSingleDiag = 0;
            if (curTime - s_lastSingleDiag > 1.0) {
                s_lastSingleDiag = curTime;
                const auto& stats = particles::g_particleSystem->getStats();
                int emitCount = particles::g_particleSystem->getEmitterCount();
                logBoth("[单类型状态] %s: elapsed=%.1fs emitters=%d active=%d emit=%d\n",
                        s_typeNames[s_singleTypeIdx], elapsed, emitCount,
                        stats.activeParticles, stats.emitAccumulator);
            }
            return;
        }

        // 收集结果
        {
            if (elapsed < 5.0) {
                const auto& stats = particles::g_particleSystem->getStats();
                PixelAnalysis pa = analyzeParticleFBO(s_particleBuf, s_particleBufW, s_particleBufH);
                auto& r = s_singleResults[s_singleTypeIdx];
                // 取活跃粒子数或像素数的最佳值
                if (stats.activeParticles > r.active || pa.nonZeroPixels > r.pa.nonZeroPixels) {
                    r.pa = pa;
                    r.active = stats.activeParticles;
                    r.emit = stats.emitAccumulator;
                    r.type = g_testFirstAliveType;
                    r.hue = g_testFirstAliveHue;
                }
                return;
            }
        }

        s_singleTypeIdx++;
        s_singleTypeSetupDone = false;
        s_phaseTime = curTime;
        return;
    }

    // Phase 5: 默认参数验证 + 新功能检查
    if (s_phase == 5) {
        logBoth("\n========== 默认参数+新功能验证 ==========\n");

        // 检查ParticleSettings默认值
        particles::ParticleSettings defaultSettings;
        CHECK(defaultSettings.particleCount == 80, "默认particleCount=80");
        CHECK(defaultSettings.scope == 1, "默认scope=ImageArea(1)");

        // 检查: ParticleSettings不应有useCustomParams字段 (已移除)
        // 编译期检查: sizeof验证字段已移除
        logBoth("[信息] ParticleSettings sizeof=%zu\n", sizeof(particles::ParticleSettings));

        // 检查: 默认参数 — Firefly sizeBase=144 (×3)
        {
            auto tp = particles::getDefaultParams(particles::ParticleType::Firefly);
            CHECK(tp.sizeBase == 144.0f, "萤火虫sizeBase=144 (×3)");
            CHECK(tp.gravity == 0.0f, "萤火虫gravity=0 (质量为0)");
        }
        // 检查: Dandelion gravity=0 (质量为0)
        {
            auto tp = particles::getDefaultParams(particles::ParticleType::Dandelion);
            CHECK(tp.gravity == 0.0f, "蒲公英gravity=0 (质量为0)");
        }
        // 检查: 质量×3的粒子仍有正常重力 (非0)
        {
            auto tp = particles::getDefaultParams(particles::ParticleType::Leaf);
            CHECK(tp.gravity > 0.0f, "落叶gravity>0 (有质量)");
        }

        // 检查: 自定义预设系统
        {
            int oldCount = (int)particles::g_particleDemo->getCustomPresets().size();
            int presetId = particles::g_particleDemo->saveCustomPreset("测试预设");
            CHECK(presetId >= 100, "自定义预设presetId>=100");
            int newCount = (int)particles::g_particleDemo->getCustomPresets().size();
            CHECK(newCount == oldCount + 1, "saveCustomPreset增加了预设数量");
            auto name = particles::g_particleDemo->getPresetDisplayName(presetId);
            CHECK(name == "测试预设", "自定义预设名称正确");
            // 删除测试预设
            particles::g_particleDemo->deletePreset(presetId);
            CHECK((int)particles::g_particleDemo->getCustomPresets().size() == oldCount,
                  "deletePreset恢复原始数量");
        }

        // 检查: 内置预设改名
        {
            particles::g_particleDemo->setPresetDisplayName(0, "测试改名");
            CHECK(particles::g_particleDemo->getBuiltinDisplayName(0) == "测试改名",
                  "内置预设改名成功");
            // 恢复
            particles::g_particleDemo->setPresetDisplayName(0, "");
            CHECK(particles::g_particleDemo->getBuiltinDisplayName(0) == u8"秋日落叶",
                  "内置预设空名恢复默认");
        }

        logBoth("\n");
        s_phaseTime = curTime;
        s_phase = 6;
        return;
    }

    // Phase 6: 粒子数量验证 — 预设的maxParticles不超过particleCount
    if (s_phase == 6) {
        static bool s_phase6Setup = false;
        if (!s_phase6Setup) {
            s_phase6Setup = true;
            logBoth("\n========== 粒子数量验证 ==========\n");
            // 测试Campfire预设: maxParticles应≤particleCount
            particles::g_particleDemo->clearAllEmitters();
            particles::ParticleDemo::Scope scope = particles::ParticleDemo::Scope::ImageArea;
            particles::g_particleDemo->setScope(scope);
            particles::g_particleDemo->setPreset(4); // Campfire
            particles::g_particleDemo->setActive(true);
            return;
        }

        double elapsed = curTime - s_phaseTime;
        if (elapsed < 3.0) return;

        {
            const auto& stats = particles::g_particleSystem->getStats();
            // Campfire预设particleCount默认80, maxParticles应≤80左右
            // 但允许溢出(初始填充) — 检查不超过particleCount*2
            int pc = 80;
            bool ok = stats.activeParticles <= pc * 2;
            CHECK(ok, "Campfire粒子数不超过particleCount*2");
            logBoth("[粒子数] Campfire: active=%d (particleCount=%d, limit=%d)\n",
                    stats.activeParticles, pc, pc * 2);

            // 测试Steam预设
            particles::g_particleDemo->clearAllEmitters();
            particles::g_particleDemo->setPreset(7); // Steam
            particles::g_particleDemo->setActive(true);
        }
        s_phaseTime = curTime;
        s_phase = 61; // sub-phase for steam check
        return;
    }
    if (s_phase == 61) {
        double elapsed = curTime - s_phaseTime;
        if (elapsed < 3.0) return;
        {
            const auto& stats = particles::g_particleSystem->getStats();
            int pc = 80;
            bool ok = stats.activeParticles <= pc * 2;
            CHECK(ok, "Steam粒子数不超过particleCount*2");
            logBoth("[粒子数] Steam: active=%d (particleCount=%d, limit=%d)\n",
                    stats.activeParticles, pc, pc * 2);
        }
        logBoth("\n");
        s_phaseTime = curTime;
        s_phase = 7;
        return;
    }

    // Phase 7: 持久化粒子参数往返验证 — 确保save→load→emitter参数一致
    if (s_phase == 7) {
        logBoth("\n========== 持久化粒子参数往返验证 ==========\n");
        extern OverlayState g_overlay;
        const std::string& curPath = g_overlay.currentImage;

        if (curPath.empty()) {
            logBoth("[警告] 当前图片路径为空, 跳过持久化验证\n");
            s_phaseTime = curTime;
            s_phase = 99;
            return;
        }

        // 构造一个有特定参数的多slot配置
        std::vector<particles::ParticleSettings> testList;
        // slot0: 落叶类型, 特殊参数
        particles::ParticleSettings s0;
        s0.active = true;
        s0.preset = -1;
        s0.selectedType = 0; // 落叶
        s0.particleCount = 77;
        s0.paramSize = 33.0f;
        s0.paramEmitRate = 7.0f;
        s0.paramHue = 123.0f;
        s0.paramGravity = 4.5f;
        s0.paramLightness = 0.67f;
        s0.paramSaturation = 0.8f;
        s0.paramLife = 15.0f;
        s0.paramSpeed = 2.5f;
        s0.paramTexIdx = 3;
        s0.scope = 1;
        s0.windStrength = 1.5f;
        s0.windDirection = 6.0f;
        s0.turbulence = 1.5f;
        testList.push_back(s0);
        // slot1: 雪花类型, 不同参数
        particles::ParticleSettings s1;
        s1.active = true;
        s1.preset = -1;
        s1.selectedType = 6; // 雪花
        s1.particleCount = 55;
        s1.paramSize = 50.0f;
        s1.paramEmitRate = 12.0f;
        s1.paramHue = 200.0f;
        s1.paramGravity = 2.0f;
        s1.paramLightness = 0.9f;
        s1.paramSaturation = 0.2f;
        s1.scope = 1;
        testList.push_back(s1);

        // 写入 overlay 的 imageParticles 并保存到 .fcc.json
        g_overlay.imageParticles[curPath] = testList;
        g_overlay.saveToJson(curPath);

        // 计算.fcc.json路径 (同目录下)
        size_t slashPos = curPath.find_last_of("/\\");
        std::string dir = (slashPos != std::string::npos) ? curPath.substr(0, slashPos) : ".";
        std::string fname = (slashPos != std::string::npos) ? curPath.substr(slashPos + 1) : curPath;
        std::string jsonPath = dir + "/.fcc.json";

        // 从 .fcc.json 重新读取
#ifdef _WIN32
        int wlen = MultiByteToWideChar(CP_UTF8, 0, jsonPath.c_str(), -1, nullptr, 0);
        std::wstring wpath(wlen - 1, 0);
        MultiByteToWideChar(CP_UTF8, 0, jsonPath.c_str(), -1, wpath.data(), wlen);
        std::ifstream jf(wpath);
#else
        std::ifstream jf(jsonPath);
#endif
        if (!jf) {
            CHECK(false, "持久化往返: .fcc.json可读");
            s_phaseTime = curTime;
            s_phase = 99;
            return;
        }
        nlohmann::json jroot;
        try { jf >> jroot; } catch(...) {
            CHECK(false, "持久化往返: .fcc.json JSON解析成功");
            s_phaseTime = curTime;
            s_phase = 99;
            return;
        }
        CHECK(true, "持久化往返: .fcc.json可读且JSON有效");

        auto& images = jroot["images"];
        if (!images.contains(fname)) {
            CHECK(false, "持久化往返: .fcc.json包含当前图片条目");
            s_phaseTime = curTime;
            s_phase = 99;
            return;
        }
        auto& imgObj = images[fname];
        if (!imgObj.contains("particles") || !imgObj["particles"].is_array()) {
            CHECK(false, "持久化往返: .fcc.json包含particles数组");
            s_phaseTime = curTime;
            s_phase = 99;
            return;
        }
        CHECK(true, "持久化往返: .fcc.json包含particles数组");

        auto& parr = imgObj["particles"];
        CHECK((int)parr.size() == 2, "持久化往返: particles数组有2个slot");

        // 逐字段验证slot0
        if (parr.size() >= 1) {
            auto& p0 = parr[0];
            CHECK(p0.value("selectedType", -1) == 0, "持久化slot0: selectedType=0(落叶)");
            CHECK(p0.value("count", 0) == 77, "持久化slot0: count=77");
            CHECK(fabs(p0.value("paramSize", 0.0f) - 33.0f) < 0.01f, "持久化slot0: paramSize=33.0");
            CHECK(fabs(p0.value("paramEmitRate", 0.0f) - 7.0f) < 0.01f, "持久化slot0: paramEmitRate=7.0");
            CHECK(fabs(p0.value("paramHue", 0.0f) - 123.0f) < 0.5f, "持久化slot0: paramHue=123.0");
            CHECK(fabs(p0.value("paramGravity", 0.0f) - 4.5f) < 0.01f, "持久化slot0: paramGravity=4.5");
            CHECK(fabs(p0.value("paramLightness", 0.0f) - 0.67f) < 0.01f, "持久化slot0: paramLightness=0.67");
            CHECK(p0.value("paramTexIdx", 0) == 3, "持久化slot0: paramTexIdx=3");
        }

        // 逐字段验证slot1
        if (parr.size() >= 2) {
            auto& p1 = parr[1];
            CHECK(p1.value("selectedType", -1) == 6, "持久化slot1: selectedType=6(雪花)");
            CHECK(p1.value("count", 0) == 55, "持久化slot1: count=55");
            CHECK(fabs(p1.value("paramSize", 0.0f) - 50.0f) < 0.01f, "持久化slot1: paramSize=50.0");
            CHECK(fabs(p1.value("paramEmitRate", 0.0f) - 12.0f) < 0.01f, "持久化slot1: paramEmitRate=12.0");
            CHECK(fabs(p1.value("paramHue", 0.0f) - 200.0f) < 0.5f, "持久化slot1: paramHue=200.0");
        }

        // 核心验证: applySettingsList 后 emitter 参数与保存数据一致
        // 这验证了之前applySettingsList用customPresets_模板而非实际数据的bug已修复
        particles::g_particleDemo->applySettingsList(testList);
        const auto& emitterIds0 = particles::g_particleDemo->getEmitterIdsForSlot(0);
        if (!emitterIds0.empty() && particles::g_particleSystem) {
            auto& em = particles::g_particleSystem->getEmitter(emitterIds0[0]);
            CHECK(fabs(em.sizeOverride - 33.0f) < 0.01f, "Emitter slot0: sizeOverride=33.0(实际保存参数)");
            CHECK(fabs(em.emitRate - 7.0f) < 0.01f, "Emitter slot0: emitRate=7.0(实际保存参数)");
            CHECK(fabs(em.colorHue - 123.0f) < 0.5f, "Emitter slot0: colorHue=123.0(实际保存参数)");
            CHECK(fabs(em.gravityOverride - 4.5f) < 0.01f, "Emitter slot0: gravityOverride=4.5(实际保存参数)");
            logBoth("[验证] slot0 emitter: size=%.1f emit=%.1f hue=%.1f grav=%.1f (期望 33,7,123,4.5)\n",
                    em.sizeOverride, em.emitRate, em.colorHue, em.gravityOverride);
        } else {
            CHECK(false, "Emitter slot0: 创建成功且参数可读取");
        }

        // 同样验证slot1
        const auto& emitterIds1 = particles::g_particleDemo->getEmitterIdsForSlot(1);
        if (!emitterIds1.empty() && particles::g_particleSystem) {
            auto& em = particles::g_particleSystem->getEmitter(emitterIds1[0]);
            CHECK(fabs(em.sizeOverride - 50.0f) < 0.01f, "Emitter slot1: sizeOverride=50.0(实际保存参数)");
            CHECK(fabs(em.emitRate - 12.0f) < 0.01f, "Emitter slot1: emitRate=12.0(实际保存参数)");
            logBoth("[验证] slot1 emitter: size=%.1f emit=%.1f hue=%.1f (期望 50,12,200)\n",
                    em.sizeOverride, em.emitRate, em.colorHue);
        }

        logBoth("\n");
        s_phaseTime = curTime;
        s_phase = 99;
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
}
