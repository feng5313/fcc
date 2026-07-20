// ============================================================================
// test_runner.cpp — Auto-test: particle rendering verification (v3)
//
// 测试流程:
//   Phase 0: 等待测试图片加载 → 保存所有程序化贴图PNG
//   Phase 1: 逐个测试14种粒子类型 (单发射器, 统一参数)
//   Phase 2: 测试9种预设效果 (多发射器组合)
//   Phase 3: 测试碰撞+风力 (3种)
//   Phase 4: 汇总报告 + 保存BMP
//
// 每项测试:
//   - 等待3秒收集最佳帧 (peak visibility)
//   - 分析像素: 非零率/彩色率/maxRGBA/活跃粒子数
//   - 保存BMP截图到 D:\work\fcc\temp\
//   - 判定PASS/FAIL
//
// 用法: fcc --auto-test
// ============================================================================
#include "test_runner.h"
#include "viewer.h"
#include "gl_helpers.h"
#include "log.h"

#ifdef _WIN32
#include "dx11_context.h"
#include "platform_win32.h"
#include <windows.h>
#endif

#include "particle/particle_demo.h"
#include "particle/particle_system.h"

#include <cstdio>
#include <cstring>
#include <cmath>
#include <string>
#include <vector>

// stb_image_write implementation
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"

// ============================================================================
// Globals
// ============================================================================
static bool s_autoTest = false;
static bool s_shotMode = false;
static int  s_shotWaitFrames = 0;

void initTestRunner(bool, bool autoTest, bool shotMode) {
    s_autoTest = autoTest;
    s_shotMode = shotMode;
}

static std::string testOutDir() {
    std::string d = "D:\\work\\fcc\\temp";
    CreateDirectoryA(d.c_str(), nullptr);
    return d;
}

// 保存BMP — 输入为BGRA字节序 (DXGI_FORMAT_B8G8R8A8_UNORM)
static void saveBMP(const char* path, const uint8_t* bgra, int w, int h) {
    FILE* fp = fopen(path, "wb");
    if (!fp) return;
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

bool runShotMode(const std::string& shotOut) {
    if (!s_shotMode || !g_viewer.dimsLoaded || !g_pixelBuffer) return false;
    int maxWait = (g_viewer.isVideo || g_viewer.isAnimatedGif) ? 30 : 0;
    if (s_shotWaitFrames < maxWait) { s_shotWaitFrames++; return false; }
    int w = g_fboW, h = g_fboH;
    std::string outFile = shotOut.empty() ? testOutDir() + "\\fcc_shot.bmp" : shotOut;
    saveBMP(outFile.c_str(), g_pixelBuffer, w, h);
    dbgPrint("[截图] %dx%d -> %s\n",w,h,outFile.c_str());
    return true;
}

// ============================================================================
// 测试项定义
// ============================================================================
// 测试阶段: 1=single-type, 2=preset, 3=collision+wind
struct TestItem {
    const char* name;
    int phase;      // 1/2/3
    int value;      // type index / preset index / collision cfg index
};

static const TestItem s_items[] = {
    // Phase 1: 14种粒子类型单独测试
    {"T:Leaf",       1, 0},  {"T:Petal",       1, 1},
    {"T:Dandelion",  1, 2},  {"T:Paper",       1, 3},
    {"T:Spark",      1, 4},  {"T:Firefly",     1, 5},
    {"T:Snow",       1, 6},  {"T:Rain",        1, 7},
    {"T:Hail",       1, 8},  {"T:Lightning",   1, 9},
    {"T:Fire",       1,10},  {"T:Steam",       1,11},
    {"T:Smoke",      1,12},  {"T:Firework",    1,13},
    // Phase 2: 9种预设
    {"P:AutumnLeaves",  2, 0},  {"P:CherryBlossom", 2, 1},
    {"P:Snowfall",      2, 2},  {"P:Rainstorm",     2, 3},
    {"P:Campfire",      2, 4},  {"P:Fireworks",     2, 5},
    {"P:Fireflies",     2, 6},  {"P:SteamEffect",   2, 7},
    {"P:DandelionField",2, 8},
    // Phase 3: 碰撞+风力
    {"C:LeafWind",   3, 0},
    {"C:SnowWind",   3, 1},
    {"C:PetalWind",  3, 2},
};
static const int s_numItems = sizeof(s_items)/sizeof(s_items[0]);

struct TestResult {
    int nonZeroPct, coloredPct;
    int maxR, maxG, maxB;
    int activeParticles;
    bool pass, tested;
    char detail[128];
};

struct PixelAnalysis {
    int nonZeroImg, sampledImg, coloredImg;
    int maxR, maxG, maxB, maxA;
    long long sumR, sumG, sumB;
};

// ============================================================================
// 单粒子类型测试配置
// ============================================================================
struct TypeTestCfg {
    float hue, lightness, posY, dirY, emitRate;
    float sizeOverride;  // 0=使用默认
};
static const TypeTestCfg s_typeCfg[14] = {
    {30.0f,  0.50f,  300, -1.0f, 100, 0},   // Leaf
    {340.0f, 0.65f,  300, -1.0f, 100, 0},   // Petal
    {60.0f,  0.90f,    0,  0.0f,  60, 0},   // Dandelion
    {40.0f,  0.75f,  300, -1.0f,  80, 0},   // Paper
    {30.0f,  0.55f, -200,  1.0f, 400, 0},   // Spark
    {60.0f,  0.80f,    0,  0.0f, 120, 0},   // Firefly
    {0.0f,   0.95f,  300, -1.0f, 200, 0},   // Snow
    {210.0f, 0.65f,  300, -1.0f, 400, 0},   // Rain
    {200.0f, 0.75f,  300, -1.0f, 200, 0},   // Hail
    {260.0f, 0.90f,  200, -1.0f,  60, 50},  // Lightning
    {25.0f,  0.55f, -200,  1.0f, 400, 0},   // Fire
    {0.0f,   0.85f, -200,  1.0f, 200, 0},   // Steam
    {0.0f,   0.30f, -200,  1.0f, 150, 0},   // Smoke
    {0.0f,   0.65f,    0,  0.0f,  80, 0},   // Firework
};

// ============================================================================
// 碰撞+风力测试
// ============================================================================
struct CollisionTestCfg {
    int particleType;
    float hue, lightness;
    float posX, posY, emitRate;
    float windDir, windStrength;
};
static const CollisionTestCfg s_colCfg[3] = {
    { 0, 30.0f, 0.55f,   0, 280, 150, 180.0f, 3.0f },  // LeafWind
    { 6, 0.0f,  1.00f,   0, 280, 200,  45.0f, 2.5f },  // SnowWind
    { 1, 340.0f, 0.70f,  0, 280, 120, 200.0f, 4.0f },  // PetalWind
};

static std::vector<uint8_t> genCollisionBg(int sw, int sh, int& outW, int& outH) {
    int colW = sw / 8, colH = sh / 8;
    if (colW < 200) colW = 200;
    if (colH < 150) colH = 150;
    outW = colW; outH = colH;

    int imgW = 800, imgH = 600;
    float screenScale = std::min((float)sw / imgW, (float)sh / imgH);
    float dispW = imgW * screenScale, dispH = imgH * screenScale;
    float offX = (sw - dispW) * 0.5f;
    float offY = (sh - dispH) * 0.5f;
    float colScaleX = (float)colW / sw;
    float colScaleY = (float)colH / sh;

    struct Rect { int x0, y0, x1, y1; };
    Rect obstacles[] = {
        {200, 250, 600, 270},
        {100, 150, 120, 450},
        {300, 400, 700, 420},
    };
    std::vector<uint8_t> rgba((size_t)colW * colH * 4, 0);
    auto fillRect = [&](float sx0, float sy0, float sx1, float sy1) {
        int ix0 = std::max(0, (int)(sx0 * colScaleX));
        int iy0 = std::max(0, (int)(sy0 * colScaleY));
        int ix1 = std::min(colW, (int)(sx1 * colScaleX));
        int iy1 = std::min(colH, (int)(sy1 * colScaleY));
        for (int y = iy0; y < iy1; y++)
            for (int x = ix0; x < ix1; x++) {
                int idx = (y * colW + x) * 4;
                rgba[idx+0] = 255; rgba[idx+1] = 255;
                rgba[idx+2] = 255; rgba[idx+3] = 255;
            }
    };
    for (auto& obs : obstacles) {
        fillRect(offX + obs.x0 * screenScale, offY + obs.y0 * screenScale,
                 offX + obs.x1 * screenScale, offY + obs.y1 * screenScale);
    }
    return rgba;
}

// ============================================================================
// 像素分析
// ============================================================================
static void analyzePixels(PixelAnalysis& pa) {
    auto& v = g_viewer;
    int w = g_dx11.width, h = g_dx11.height;
    if (!g_pixelBuffer || w <= 0 || h <= 0) {
        memset(&pa, 0, sizeof(pa));
        return;
    }
    pa.nonZeroImg = pa.sampledImg = pa.coloredImg = 0;
    pa.maxR = pa.maxG = pa.maxB = pa.maxA = 0;
    pa.sumR = pa.sumG = pa.sumB = 0;

    float imgCx = v.screenW * 0.5f + v.offsetX;
    float imgCy = v.screenH * 0.5f + v.offsetY;
    float halfW = v.baseW * v.scale * 0.5f;
    float halfH = v.baseH * v.scale * 0.5f;
    int iaL = (int)std::max(0.0f, imgCx - halfW);
    int iaT = (int)std::max(0.0f, imgCy - halfH);
    int iaR = (int)std::min((float)w, imgCx + halfW);
    int iaB = (int)std::min((float)h, imgCy + halfH);
    if (iaR <= iaL || iaB <= iaT) return;

    for (int y = iaT; y < iaB; y += 4) {
        for (int x = iaL; x < iaR; x += 4) {
            int i = (y * w + x) * 4;
            pa.sampledImg++;
            int b = g_pixelBuffer[i], g = g_pixelBuffer[i+1];
            int r = g_pixelBuffer[i+2], a = g_pixelBuffer[i+3];
            if (r > 0 || g > 0 || b > 0 || a > 0) {
                pa.nonZeroImg++;
                if (r > pa.maxR) pa.maxR = r;
                if (g > pa.maxG) pa.maxG = g;
                if (b > pa.maxB) pa.maxB = b;
                if (a > pa.maxA) pa.maxA = a;
                pa.sumR += r; pa.sumG += g; pa.sumB += b;
                if (r + g + b > 30) pa.coloredImg++;
            }
        }
    }
}

// ============================================================================
// 激活测试项
// ============================================================================
static void activateItem(const TestItem& item) {
    auto* demo = particles::g_particleDemo;
    if (!demo) return;

    demo->setActive(false);
    if (particles::g_particleSystem) {
        particles::g_particleSystem->clearEmitters();
        particles::g_particleSystem->killAllParticles();
    }
    demo->setScope(particles::ParticleDemo::Scope::ImageArea);
    demo->setPixelCollisionEnabled(false);
    demo->setWind(0.0f, 0.5f);

    if (item.phase == 1) {
        // Single type test
        demo->setPreset(particles::PresetEffect::None);
        const TypeTestCfg& tc = s_typeCfg[item.value];
        particles::EmitterConfig e;
        e.type = (particles::ParticleType)item.value;
        e.shape = particles::EmitterShape::Box;
        e.posX = 0; e.posY = tc.posY; e.posZ = 0;
        e.sizeX = 600; e.sizeY = 80; e.sizeZ = 200;
        e.emitRate = tc.emitRate;
        e.maxParticles = 5000;
        e.dirY = tc.dirY;
        e.colorHue = tc.hue;
        e.colorLightness = tc.lightness;
        if (tc.sizeOverride > 0) e.sizeOverride = tc.sizeOverride;
        if (tc.dirY > 0.0f) {
            e.shape = particles::EmitterShape::Cone;
            e.coneAngle = 30.0f;
        }
        if (item.value == 13) { // Firework
            e.shape = particles::EmitterShape::Cone;
            e.coneAngle = 60.0f;
            e.dirY = 0.0f;
            e.sizeOverride = 12.0f;
            e.lifeOverride = 5.0f;
        }
        particles::g_particleSystem->addEmitter(e);

        particles::TypeParams tp = particles::getDefaultParams((particles::ParticleType)item.value);
        dbgPrint("[测试]   类型=%d texIdx=%d size=%.0f life=%.1f\n",
                 item.value, tp.textureIndex, tp.sizeBase, tp.lifeBase);
    } else if (item.phase == 2) {
        // Preset
        demo->setPreset((particles::PresetEffect)item.value);
    } else if (item.phase == 3) {
        // Collision+wind
        demo->setPreset(particles::PresetEffect::None);
        const CollisionTestCfg& cc = s_colCfg[item.value];
        particles::EmitterConfig e;
        e.type = (particles::ParticleType)cc.particleType;
        e.shape = particles::EmitterShape::Box;
        e.posX = cc.posX; e.posY = cc.posY; e.posZ = 0;
        e.sizeX = 500; e.sizeY = 60; e.sizeZ = 200;
        e.emitRate = cc.emitRate;
        e.maxParticles = 5000;
        e.dirY = -1.0f;
        e.colorHue = cc.hue;
        e.colorLightness = cc.lightness;
        particles::g_particleSystem->addEmitter(e);

        demo->setPixelCollisionEnabled(true);
        demo->setWind(cc.windDir, cc.windStrength);
        {
            auto& v = g_viewer;
            int sw = (int)v.screenW, sh = (int)v.screenH;
            if (sw > 0 && sh > 0) {
                int bgW = 0, bgH = 0;
                std::vector<uint8_t> bg = genCollisionBg(sw, sh, bgW, bgH);
                demo->setCollisionBackground(bg.data(), bgW, bgH);
            }
        }
    }
    demo->setActive(true);
}

// ============================================================================
// Auto-test状态机
// ============================================================================
static const double TIMEOUT = 300.0;
static int    s_phase = 0;
static double s_startTime = 0;
static double s_phaseTime = 0;
static int    s_itemIdx = 0;
static int    s_testFrame = 0;
static TestResult s_results[32];
static int    s_passCount = 0, s_failCount = 0, s_totalTests = 0;

static PixelAnalysis s_bestPa;
static int s_bestSum = -1, s_bestActive = 0, s_bestFrame = 0;

void runAutoTest(double curTime) {
    if (!s_autoTest) return;
    auto& v = g_viewer;

    if (s_startTime == 0) s_startTime = curTime;
    double elapsed = curTime - s_startTime;

    if (elapsed > TIMEOUT) {
        dbgPrint("\n[测试] === 超时退出 idx=%d phase=%d pass:%d fail:%d (%.0fs)\n",
                 s_itemIdx, s_phase, s_passCount, s_failCount, elapsed);
        fflush(stderr);
        v.shouldExit = true;
        return;
    }

    // Phase 0: 等待图片加载
    if (s_phase == 0) {
        if (!v.dimsLoaded || v.currentTexW == 0) return;
        dbgPrint("\n========== 粒子渲染综合测试 v3 ==========\n");
        dbgPrint("[测试] 图片: %s  尺寸: %dx%d  屏幕: %dx%d\n",
                 v.currentSource.c_str(), v.currentNaturalW, v.currentNaturalH,
                 (int)v.screenW, (int)v.screenH);
        dbgPrint("[测试] 共 %d 个测试项 (14种类型 + 9种预设 + 3种碰撞风测)\n", s_numItems);
        if (particles::g_particleTextures) {
            dbgPrint("[测试] 纹理atlas: handle=%u count=%d\n",
                     particles::g_particleTextures->getTextureHandle(),
                     particles::g_particleTextures->getAtlasCount());
            // 保存所有贴图PNG供视觉验证
            particles::g_particleTextures->saveAtlasPNGs(testOutDir().c_str());
        }
        s_phaseTime = curTime;
        s_phase = 1;
        return;
    }

    if (s_itemIdx >= s_numItems) {
        // All done
        dbgPrint("\n========== 测试结果汇总 ==========\n");
        for (int i = 0; i < s_numItems; i++) {
            auto& r = s_results[i];
            if (!r.tested) continue;
            s_totalTests++;
            const char* status = r.pass ? "PASS" : "FAIL";
            if (r.pass) s_passCount++; else s_failCount++;
            dbgPrint("[%-20s] %s  nonZero=%2d%% colored=%2d%% maxRGB=(%d,%d,%d) active=%d %s\n",
                     s_items[i].name, status,
                     r.nonZeroPct, r.coloredPct,
                     r.maxR, r.maxG, r.maxB, r.activeParticles, r.detail);
        }
        dbgPrint("\n总计: %d/%d PASS, %d FAIL  (%.0fs)\n",
                 s_passCount, s_totalTests, s_failCount, elapsed);

        if (g_pixelBuffer) {
            std::string bmpPath = testOutDir() + "\\particle_test_final.bmp";
            saveBMP(bmpPath.c_str(), g_pixelBuffer, g_dx11.width, g_dx11.height);
        }
        std::string logPath = testOutDir() + "\\particle_test_log.txt";
        FILE* logf = fopen(logPath.c_str(), "w");
        if (logf) {
            fprintf(logf, "pass=%d fail=%d total=%d elapsed=%.0f\n",
                    s_passCount, s_failCount, s_totalTests, elapsed);
            fclose(logf);
        }
        fflush(stderr);
        v.shouldExit = true;
        s_phase = 99;
        return;
    }

    const TestItem& item = s_items[s_itemIdx];

    // Phase 1: 激活
    if (s_phase == 1) {
        if (!particles::g_particleDemo || !particles::g_particleSystem) return;
        dbgPrint("\n[测试] --- [%d/%d] %s ---\n", s_itemIdx+1, s_numItems, item.name);
        activateItem(item);
        const auto& stats = particles::g_particleSystem->getStats();
        dbgPrint("[测试] 初始: maxP=%d active=%d emit=%d\n",
                 stats.maxParticles, stats.activeParticles, stats.emitAccumulator);
        s_testFrame = 0;
        s_phaseTime = curTime;
        s_phase = 2;
        return;
    }

    // Phase 2: 监控3秒, 捕获最佳帧
    if (s_phase == 2) {
        double waitTime = curTime - s_phaseTime;
        s_testFrame++;

        if (s_testFrame > 10 && (s_testFrame % 5 == 0) && g_pixelBuffer) {
            PixelAnalysis pa;
            analyzePixels(pa);
            int sum = pa.maxR + pa.maxG + pa.maxB;
            if (sum > s_bestSum) {
                s_bestSum = sum;
                s_bestPa = pa;
                s_bestActive = particles::g_particleSystem ?
                    particles::g_particleSystem->getStats().activeParticles : 0;
                s_bestFrame = s_testFrame;
            }
        }

        if (s_testFrame % 60 == 0 && particles::g_particleSystem) {
            const auto& stats = particles::g_particleSystem->getStats();
            dbgPrint("[测试]   frame=%d t=%.1fs active=%d/%d bestSum=%d\n",
                     s_testFrame, waitTime, stats.activeParticles, stats.maxParticles, s_bestSum);
        }

        if (waitTime < 3.0) return;

        // 评估最佳帧
        PixelAnalysis& pa = s_bestPa;
        int pct = pa.sampledImg > 0 ? (100 * pa.nonZeroImg / pa.sampledImg) : 0;
        int cpct = pa.sampledImg > 0 ? (100 * pa.coloredImg / pa.sampledImg) : 0;
        int active = s_bestActive;
        bool pass = (active > 0) && (pa.maxR + pa.maxG + pa.maxB > 30);

        auto& r = s_results[s_itemIdx];
        r.nonZeroPct = pct; r.coloredPct = cpct;
        r.maxR = pa.maxR; r.maxG = pa.maxG; r.maxB = pa.maxB;
        r.activeParticles = active;
        r.pass = pass; r.tested = true;
        snprintf(r.detail, sizeof(r.detail), "bestF#%d maxA=%d", s_bestFrame, pa.maxA);

        dbgPrint("[测试]   结果: %s  (非零=%d%% 彩色=%d%% maxA=%d active=%d)\n",
                 pass ? "PASS" : "FAIL", pct, cpct, pa.maxA, active);

        // 保存BMP截图
        if (g_pixelBuffer) {
            char bmpPath[256];
            snprintf(bmpPath, sizeof(bmpPath), "%s\\ptest_%02d_%s.bmp",
                     testOutDir().c_str(), s_itemIdx, item.name);
            saveBMP(bmpPath, g_pixelBuffer, g_dx11.width, g_dx11.height);
        }

        // Reset
        s_bestSum = -1; s_bestActive = 0; s_bestFrame = 0;
        memset(&s_bestPa, 0, sizeof(s_bestPa));

        s_itemIdx++;
        s_phase = 1;
        return;
    }
}
