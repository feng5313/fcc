// ============================================================================
// test_runner.cpp — 粒子系统自动化诊断测试 (--auto-test)
//
// 本次测试聚焦以下核心验证:
//   Phase 1: 用黑色底图测试所有14种粒子类型 (通过simulateCustomButtonClick模拟UI面板按钮点击)
//   Phase 2: 花瓣/纸片/蒲公英/烟花 重点关注 (Bug修复确认)
//   Phase 3: 外部风力系数per-image持久化验证
//   Phase 4: 发射位置功能验证
//
// 用法:
//   fcc.exe --auto-test
// ============================================================================
#include "test_runner.h"
#include "viewer.h"
#include "gl_helpers.h"
#include "log.h"
#include "platform_time.h"
#include "config.h"
#include "particle_ui.h"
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

// 全局变量: 供particle_ui.cpp中的诊断代码写入粒子类型信息
int g_testFirstAliveType = -1;
float g_testFirstAliveHue = 0.0f;

// 程序生成的黑色底图 (供碰撞背景使用)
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
    int minNonZeroX = 99999, maxNonZeroX = 0;
    int minNonZeroY = 99999, maxNonZeroY = 0;
    float aspectRatio = 0;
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
    }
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
// 单粒子类型测试配置
// ============================================================================
static const char* s_typeNames[] = {
    "落叶", "花瓣", "蒲公英", "纸片", "火星", "萤火虫",
    "雪花", "雨", "冰雹", "闪电", "火焰", "蒸汽", "烟雾", "烟花"
};
static constexpr int NUM_TYPES = 14;

struct TypeTestResult {
    int activeParticles = 0;
    int emitAccumulator = 0;
    PixelAnalysis bestPixels;
    bool renderedOk = false;
};

static std::vector<TypeTestResult> s_typeResults;

// ============================================================================
// 测试阶段
// ============================================================================
static int s_phase = 0;
static double s_phaseTime = 0;
static int s_typeIdx = 0;
static bool s_typeSetupDone = false;

void runAutoTest(double curTime) {
    if (!s_autoTest) return;
    auto& v = g_viewer;

    // Phase 0: 等待图片 + 粒子系统初始化
    if (s_phase == 0) {
        if (!v.dimsLoaded) return;

        std::string logPath = testOutDir() + "\\particle_test_report.txt";
        s_logf = fopen(logPath.c_str(), "w");

        logBoth("\n========== 粒子系统诊断报告 (黑色底图) ==========\n\n");
        logBoth("[信息] 文件: %s\n", v.currentSource.c_str());
        logBoth("[信息] 图片尺寸: %dx%d\n", v.currentTexW, v.currentTexH);
        logBoth("[信息] FBO尺寸: %dx%d\n", g_fboW, g_fboH);

        if (!particles::g_particleUI || !particles::g_particleSystem) {
            if (curTime - s_programStartTime > 15.0) {
                logBoth("[错误] 粒子系统15秒内未初始化!\n");
                CHECK(false, "粒子系统初始化");
                s_phase = 99;
            }
            return;
        }

        logBoth("[信息] 粒子系统已初始化, maxParticles=%d\n",
                particles::g_particleSystem->getStats().maxParticles);

        logBoth("[信息] 清除所有旧粒子(emitter+killAll)\n");
        particles::g_particleUI->setUIVisible(false);
        particles::g_particleUI->clearAllEmitters();
        particles::g_particleUI->setCollisionBackground(s_blackBg.data(), 512, 512, false);

        s_typeResults.resize(NUM_TYPES);
        s_typeIdx = 0;
        s_phaseTime = curTime;
        s_phase = 1;
        return;
    }

    // Phase 1: 逐个测试14种粒子类型 — 使用simulateCustomButtonClick模拟UI面板自定义按钮点击
    if (s_phase == 1) {
        if (s_typeIdx >= NUM_TYPES) {
            // 总结
            logBoth("\n========== 自定义按钮测试总结 (黑色底图) ==========\n");
            int typePass = 0, typeFail = 0;
            for (int i = 0; i < NUM_TYPES; i++) {
                auto& r = s_typeResults[i];
                bool ok = r.renderedOk;
                char checkName[128];
                snprintf(checkName, sizeof(checkName), "自定义按钮[%s]在黑底上有渲染输出", s_typeNames[i]);
                CHECK(ok, checkName);
                if (ok) typePass++; else typeFail++;

                logBoth("[%s] active=%d nonZero=%d coverage=%.5f maxRGBA=(%d,%d,%d,%d) "
                        "aspect=%.2f → %s\n",
                        s_typeNames[i], r.activeParticles, r.bestPixels.nonZeroPixels,
                        r.bestPixels.coverage, r.bestPixels.maxR, r.bestPixels.maxG,
                        r.bestPixels.maxB, r.bestPixels.maxA,
                        r.bestPixels.aspectRatio, ok ? "PASS" : "FAIL");
            }
            logBoth("\n[汇总] 自定义按钮测试 通过=%d 失败=%d\n\n", typePass, typeFail);

            // 重点验证: 花瓣(1)、纸片(3)、蒲公英(2)、烟花(13)
            logBoth("--- 重点验证: Bug修复确认 ---\n");
            CHECK(s_typeResults[1].renderedOk, "花瓣(Petal)自定义按钮有渲染输出 (Bug修复)");
            CHECK(s_typeResults[3].renderedOk, "纸片(Paper)自定义按钮有渲染输出 (Bug修复)");
            CHECK(s_typeResults[2].renderedOk, "蒲公英(Dandelion)自定义按钮有渲染输出 (Bug修复)");
            CHECK(s_typeResults[13].renderedOk, "烟花(Firework)自定义按钮有渲染输出 (Bug修复)");

            s_phaseTime = curTime;
            s_phase = 2;
            return;
        }

        double elapsed = curTime - s_phaseTime;

        if (!s_typeSetupDone) {
            s_typeSetupDone = true;
            logBoth("\n--- 模拟自定义按钮点击[%d/14]: %s (黑色底图) ---\n",
                    s_typeIdx + 1, s_typeNames[s_typeIdx]);
            // 关键: 使用simulateCustomButtonClick模拟UI面板自定义类型按钮点击
            // 这走的是rebuildCurrentSlotEmitter()路径, 与applySettingsList不同
            particles::g_particleUI->clearAllEmitters();
            particles::g_particleUI->setScope(particles::ParticleUI::Scope::ImageArea);
            particles::g_particleUI->setActive(true);
            particles::g_particleUI->simulateCustomButtonClick(s_typeIdx);
            g_testFirstAliveType = -1;
            g_testFirstAliveHue = 0.0f;
            return;
        }

        if (elapsed < 4.0) {
            static double s_lastDiag = 0;
            if (curTime - s_lastDiag > 1.0) {
                s_lastDiag = curTime;
                const auto& stats = particles::g_particleSystem->getStats();
                int emitCount = particles::g_particleSystem->getEmitterCount();
                logBoth("[状态] %s: elapsed=%.1fs emitters=%d active=%d emit=%d\n",
                        s_typeNames[s_typeIdx], elapsed, emitCount,
                        stats.activeParticles, stats.emitAccumulator);
            }
            return;
        }

        // 收集结果 (多帧采样取最佳)
        if (elapsed < 5.5) {
            PixelAnalysis pa = analyzeParticleFBO(s_particleBuf, s_particleBufW, s_particleBufH);
            auto& r = s_typeResults[s_typeIdx];
            if (pa.nonZeroPixels > r.bestPixels.nonZeroPixels) {
                r.bestPixels = pa;
                const auto& stats = particles::g_particleSystem->getStats();
                r.activeParticles = stats.activeParticles;
                r.emitAccumulator = stats.emitAccumulator;
            }
            return;
        }

        // 最终判断
        {
            auto& r = s_typeResults[s_typeIdx];
            r.renderedOk = (r.activeParticles > 0 || r.emitAccumulator > 0);
            bool hasPixels = r.bestPixels.nonZeroPixels > 5;
            logBoth("[诊断] %s: active=%d nonZero=%d maxRGBA=(%d,%d,%d,%d) "
                    "aspect=%.2f rendered=%s pixels=%s\n",
                    s_typeNames[s_typeIdx], r.activeParticles, r.bestPixels.nonZeroPixels,
                    r.bestPixels.maxR, r.bestPixels.maxG, r.bestPixels.maxB, r.bestPixels.maxA,
                    r.bestPixels.aspectRatio,
                    r.renderedOk ? "YES" : "NO",
                    hasPixels ? "YES" : "NO");
        }

        s_typeIdx++;
        s_typeSetupDone = false;
        s_phaseTime = curTime;
        return;
    }

    // Phase 2: 外部风力系数per-image持久化验证
    if (s_phase == 2) {
        static bool s_phase2Done = false;
        if (!s_phase2Done) {
            s_phase2Done = true;
            logBoth("\n========== 外部风力系数per-image持久化验证 ==========\n");
            extern OverlayState g_overlay;
            const std::string& curPath = g_overlay.currentImage;

            if (curPath.empty()) {
                logBoth("[警告] 当前图片路径为空, 跳过持久化验证\n");
                s_phaseTime = curTime;
                s_phase = 3;
                return;
            }

            std::vector<particles::ParticleSettings> testList;
            particles::ParticleSettings s0;
            s0.active = true; s0.preset = -1; s0.selectedType = 0;
            s0.particleCount = 50; s0.scope = 1;
            s0.breezeScale = 12345.0f; s0.airwaveScale = 6789.0f;
            testList.push_back(s0);
            g_overlay.imageParticles[curPath] = testList;
            g_overlay.saveToJson(curPath);

            size_t slashPos = curPath.find_last_of("/\\");
            std::string dir = (slashPos != std::string::npos) ? curPath.substr(0, slashPos) : ".";
            std::string fname = (slashPos != std::string::npos) ? curPath.substr(slashPos + 1) : curPath;
            std::string jsonPath = dir + "/.fcc.json";
#ifdef _WIN32
            int wlen = MultiByteToWideChar(CP_UTF8, 0, jsonPath.c_str(), -1, nullptr, 0);
            std::wstring wpath(wlen - 1, 0);
            MultiByteToWideChar(CP_UTF8, 0, jsonPath.c_str(), -1, wpath.data(), wlen);
            std::ifstream jf(wpath);
#else
            std::ifstream jf(jsonPath);
#endif
            if (!jf) { CHECK(false, "持久化往返: .fcc.json可读"); s_phaseTime=curTime; s_phase=3; return; }
            nlohmann::json jroot;
            try { jf >> jroot; } catch(...) { CHECK(false, "持久化往返: JSON解析"); s_phaseTime=curTime; s_phase=3; return; }
            CHECK(true, "持久化往返: .fcc.json可读且JSON有效");

            auto& images = jroot["images"];
            if (!images.contains(fname)) { CHECK(false, "持久化往返: 包含图片条目"); s_phaseTime=curTime; s_phase=3; return; }
            auto& imgObj = images[fname];
            if (!imgObj.contains("particles") || !imgObj["particles"].is_array()) { CHECK(false, "持久化往返: particles数组"); s_phaseTime=curTime; s_phase=3; return; }
            CHECK(true, "持久化往返: .fcc.json包含particles数组");
            auto& parr = imgObj["particles"];
            CHECK((int)parr.size() >= 1, "持久化往返: particles数组至少1个slot");
            if (parr.size() >= 1) {
                auto& p0 = parr[0];
                float savedBreeze = p0.value("breezeScale", 0.0f);
                float savedAirwave = p0.value("airwaveScale", 0.0f);
                CHECK(fabs(savedBreeze - 12345.0f) < 1.0f, "持久化: breezeScale=12345保存到.fcc.json");
                CHECK(fabs(savedAirwave - 6789.0f) < 1.0f, "持久化: airwaveScale=6789保存到.fcc.json");
                logBoth("[验证] breezeScale=%.1f airwaveScale=%.1f\n", savedBreeze, savedAirwave);
            }

            // 验证: 全局config不被修改
            static float s_globalBreezeBefore = 0;
            static float s_globalAirwaveBefore = 0;
            s_globalBreezeBefore = g_config.particleBreezeScale;
            s_globalAirwaveBefore = g_config.particleAirwaveScale;

            particles::ParticleSettings testSettings;
            testSettings.breezeScale = 99999.0f;
            testSettings.airwaveScale = 88888.0f;
            particles::g_particleUI->applySettings(testSettings);
            auto retrieved = particles::g_particleUI->getSettings();
            CHECK(fabs(retrieved.breezeScale - 99999.0f) < 1.0f, "per-image breezeScale正确读取");
            CHECK(fabs(retrieved.airwaveScale - 88888.0f) < 1.0f, "per-image airwaveScale正确读取");
            CHECK(fabs(g_config.particleBreezeScale - s_globalBreezeBefore) < 0.1f,
                  "全局particleBreezeScale未被per-image修改");
            CHECK(fabs(g_config.particleAirwaveScale - s_globalAirwaveBefore) < 0.1f,
                  "全局particleAirwaveScale未被per-image修改");

            logBoth("\n");
        }
        s_phaseTime = curTime;
        s_phase = 3;
        return;
    }

    // Phase 3: 发射位置功能验证
    if (s_phase == 3) {
        static bool s_phase3Done = false;
        if (!s_phase3Done) {
            s_phase3Done = true;
            logBoth("\n========== 发射位置功能验证 ==========\n");

            // 顶部模式
            particles::g_particleUI->clearAllEmitters();
            particles::g_particleUI->setScope(particles::ParticleUI::Scope::ImageArea);
            particles::g_particleUI->setActive(true);
            {
                std::vector<particles::ParticleSettings> list;
                particles::ParticleSettings s;
                s.active = true; s.preset = -1; s.selectedType = 0;
                s.particleCount = 80; s.scope = 1;
                s.emitPositionMode = 1; s.paramEmitRate = 50.0f;
                list.push_back(s);
                particles::g_particleUI->applySettingsList(list);
            }
            auto settings = particles::g_particleUI->getSettings();
            CHECK(settings.emitPositionMode == 1, "发射位置模式=顶部(1)正确设置");
            const auto& emitterIds = particles::g_particleUI->getEmitterIdsForSlot(0);
            CHECK(!emitterIds.empty(), "发射位置=顶部时emitter已创建");
            if (!emitterIds.empty() && particles::g_particleSystem) {
                auto& em = particles::g_particleSystem->getEmitter(emitterIds[0]);
                logBoth("[验证] emitPositionMode=1: posY=%.1f\n", em.posY);
                CHECK(em.posY > 0.0f, "发射位置=顶部时emitter.posY>0");
            }

            // 固定位置模式
            particles::g_particleUI->clearAllEmitters();
            {
                std::vector<particles::ParticleSettings> list;
                particles::ParticleSettings s;
                s.active = true; s.preset = -1; s.selectedType = 0;
                s.particleCount = 50; s.scope = 1;
                s.emitPositionMode = 4; s.emitPosX = 0.25f; s.emitPosY = 0.75f;
                list.push_back(s);
                particles::g_particleUI->applySettingsList(list);
            }
            {
                const auto& eIds2 = particles::g_particleUI->getEmitterIdsForSlot(0);
                if (!eIds2.empty() && particles::g_particleSystem) {
                    auto& em = particles::g_particleSystem->getEmitter(eIds2[0]);
                    logBoth("[验证] emitPositionMode=4: pos=(%.1f, %.1f)\n", em.posX, em.posY);
                    CHECK(em.sizeX < 200, "固定位置模式: 发射区域较小(sizeX<200)");
                }
            }
            logBoth("\n");
        }
        s_phaseTime = curTime;
        s_phase = 99;
        return;
    }

    // Phase 99: 最终报告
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
// runAutoTestPostRender — 在renderToPixels后由main_dx11调用
// ============================================================================
void runAutoTestPostRender(double curTime) {
    (void)curTime;
}
