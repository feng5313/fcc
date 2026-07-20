// ============================================================================
// test_runner.cpp — Auto-test v4: 静态贴图验证 + 动态效果测试
//
// Phase 0: 等待加载 → 保存所有贴图PNG
// Phase 1: 14种粒子静态渲染验证 (单粒子居中, 黑色背景)
//          - 分析颜色特征, 确保非白色面片
//          - 检查: 中心alpha>0, 颜色方差>0(不是纯白)
// Phase 2: 14种粒子动态效果验证 (正常物理)
// Phase 3: 9种预设效果验证
// Phase 4: 3种碰撞+风力验证
// Phase 5: 汇总报告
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

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"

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
// 测试项: (phase, typeIdx)
// phase: 1=static, 2=dynamic, 3=preset, 4=collision
// ============================================================================
struct TestItem {
    const char* name;
    int phase;
    int value;
};

static const TestItem s_items[] = {
    // Phase 1: 14种粒子静态贴图验证
    {"S:Leaf",       1, 0},  {"S:Petal",       1, 1},
    {"S:Dandelion",  1, 2},  {"S:Paper",       1, 3},
    {"S:Spark",      1, 4},  {"S:Firefly",     1, 5},
    {"S:Snow",       1, 6},  {"S:Rain",        1, 7},
    {"S:Hail",       1, 8},  {"S:Lightning",   1, 9},
    {"S:Fire",       1,10},  {"S:Steam",       1,11},
    {"S:Smoke",      1,12},  {"S:Firework",    1,13},
    // Phase 2: 14种粒子动态效果
    {"D:Leaf",       2, 0},  {"D:Petal",       2, 1},
    {"D:Dandelion",  2, 2},  {"D:Paper",       2, 3},
    {"D:Spark",      2, 4},  {"D:Firefly",     2, 5},
    {"D:Snow",       2, 6},  {"D:Rain",        2, 7},
    {"D:Hail",       2, 8},  {"D:Lightning",   2, 9},
    {"D:Fire",       2,10},  {"D:Steam",       2,11},
    {"D:Smoke",      2,12},  {"D:Firework",    2,13},
    // Phase 3: 9种预设
    {"P:AutumnLeaves",  3, 0},  {"P:CherryBlossom", 3, 1},
    {"P:Snowfall",      3, 2},  {"P:Rainstorm",     3, 3},
    {"P:Campfire",      3, 4},  {"P:Fireworks",     3, 5},
    {"P:Fireflies",     3, 6},  {"P:SteamEffect",   3, 7},
    {"P:DandelionField",3, 8},
    // Phase 4: 碰撞+风力
    {"C:LeafWind",   4, 0},  {"C:SnowWind",   4, 1},  {"C:PetalWind",  4, 2},
};
static const int s_numItems = sizeof(s_items)/sizeof(s_items[0]);

struct TestResult {
    int nonZeroPct, coloredPct, colorVariance;
    int maxR, maxG, maxB, maxA;
    int activeParticles;
    bool pass, tested;
    char detail[128];
};

// ============================================================================
// 像素分析 — 返回图片区域的颜色统计
// ============================================================================
struct PixelStats {
    int nonZero, sampled, colored;
    int maxR, maxG, maxB, maxA;
    int minR, minG, minB;
    long long sumR, sumG, sumB;
    int distinctColors; // 不同颜色数量(量化到32级)
};

static void analyzePixels(PixelStats& pa, bool centerOnly = false) {
    auto& v = g_viewer;
    int w = g_dx11.width, h = g_dx11.height;
    pa.nonZero = pa.sampled = pa.colored = 0;
    pa.maxR = pa.maxG = pa.maxB = pa.maxA = 0;
    pa.minR = pa.minG = pa.minB = 255;
    pa.sumR = pa.sumG = pa.sumB = 0;
    pa.distinctColors = 0;
    if (!g_pixelBuffer || w <= 0 || h <= 0) return;

    int iaL, iaT, iaR, iaB;
    if (centerOnly) {
        // 仅分析图片中心1/4区域 (静态测试: 粒子在此处)
        float imgCx = v.screenW * 0.5f + v.offsetX;
        float imgCy = v.screenH * 0.5f + v.offsetY;
        float halfW = v.baseW * v.scale * 0.25f;
        float halfH = v.baseH * v.scale * 0.25f;
        iaL = (int)std::max(0.0f, imgCx - halfW);
        iaT = (int)std::max(0.0f, imgCy - halfH);
        iaR = (int)std::min((float)w, imgCx + halfW);
        iaB = (int)std::min((float)h, imgCy + halfH);
    } else {
        float imgCx = v.screenW * 0.5f + v.offsetX;
        float imgCy = v.screenH * 0.5f + v.offsetY;
        float halfW = v.baseW * v.scale * 0.5f;
        float halfH = v.baseH * v.scale * 0.5f;
        iaL = (int)std::max(0.0f, imgCx - halfW);
        iaT = (int)std::max(0.0f, imgCy - halfH);
        iaR = (int)std::min((float)w, imgCx + halfW);
        iaB = (int)std::min((float)h, imgCy + halfH);
    }
    if (iaR <= iaL || iaB <= iaT) return;

    // 颜色直方图 (量化5位=32级)
    bool hist[32*32*32] = {};

    for (int y = iaT; y < iaB; y += 2) {
        for (int x = iaL; x < iaR; x += 2) {
            int i = (y * w + x) * 4;
            pa.sampled++;
            // BGRA → RGB
            int b = g_pixelBuffer[i], g = g_pixelBuffer[i+1];
            int r = g_pixelBuffer[i+2], a = g_pixelBuffer[i+3];
            if (r > 5 || g > 5 || b > 5 || a > 5) {
                pa.nonZero++;
                if (r > pa.maxR) pa.maxR = r; if (g > pa.maxG) pa.maxG = g;
                if (b > pa.maxB) pa.maxB = b; if (a > pa.maxA) pa.maxA = a;
                if (r < pa.minR) pa.minR = r; if (g < pa.minG) pa.minG = g;
                if (b < pa.minB) pa.minB = b;
                pa.sumR += r; pa.sumG += g; pa.sumB += b;
                if (r + g + b > 30) pa.colored++;
                // 颜色量化到32级
                int ri = r >> 3, gi = g >> 3, bi = b >> 3;
                int idx = ri * 1024 + gi * 32 + bi;
                if (idx >= 0 && idx < 32*32*32 && !hist[idx]) {
                    hist[idx] = true;
                    pa.distinctColors++;
                }
            }
        }
    }
}

// ============================================================================
// 静态粒子配置: gravity=0, speed=0, 居中
// ============================================================================
struct StaticTestCfg {
    float hue, lightness;
    float sizeOverride;
    const char* expectedColor; // 预期颜色描述
};
static const StaticTestCfg s_staticCfg[14] = {
    { 90.0f, 0.40f, 200, "green/autumn leaf"},   // Leaf
    {340.0f, 0.65f, 150, "pink/red petal"},       // Petal
    { 60.0f, 0.90f, 120, "white dandelion"},      // Dandelion
    { 40.0f, 0.80f, 150, "beige paper"},          // Paper
    { 30.0f, 0.60f,  80, "orange spark"},         // Spark
    { 60.0f, 0.80f,  80, "yellow-green firefly"}, // Firefly
    {  0.0f, 0.95f, 100, "white snowflake"},      // Snow
    {210.0f, 0.70f,  80, "blue rain"},            // Rain
    {200.0f, 0.75f,  80, "light blue hail"},      // Hail
    {260.0f, 0.90f, 120, "purple-white lightning"},// Lightning
    { 25.0f, 0.55f, 150, "orange-red fire"},      // Fire
    {  0.0f, 0.90f, 150, "white steam"},          // Steam
    {  0.0f, 0.30f, 150, "gray smoke"},           // Smoke
    {  0.0f, 0.70f,  80, "colorful firework"},    // Firework
};

// ============================================================================
// 动态粒子配置
// ============================================================================
struct DynTestCfg {
    float hue, lightness, posY, dirY, emitRate;
};
static const DynTestCfg s_dynCfg[14] = {
    { 30.0f, 0.50f,  300, -1.0f, 100},   // Leaf
    {340.0f, 0.65f,  300, -1.0f, 100},   // Petal
    { 60.0f, 0.90f,    0,  0.0f,  60},   // Dandelion
    { 40.0f, 0.75f,  300, -1.0f,  80},   // Paper
    { 30.0f, 0.55f, -200,  1.0f, 400},   // Spark
    { 60.0f, 0.80f,    0,  0.0f, 120},   // Firefly
    {  0.0f, 0.95f,  300, -1.0f, 200},   // Snow
    {210.0f, 0.65f,  300, -1.0f, 400},   // Rain
    {200.0f, 0.75f,  300, -1.0f, 200},   // Hail
    {260.0f, 0.90f,  200, -1.0f,  60},   // Lightning
    { 25.0f, 0.55f, -200,  1.0f, 400},   // Fire
    {  0.0f, 0.85f, -200,  1.0f, 200},   // Steam
    {  0.0f, 0.30f, -200,  1.0f, 150},   // Smoke
    {  0.0f, 0.65f,    0,  0.0f,  80},   // Firework
};

struct CollisionTestCfg {
    int type; float hue, lightness, posY, emitRate, windDir, windStrength;
};
static const CollisionTestCfg s_colCfg[3] = {
    { 0, 30.0f, 0.55f, 280, 150, 180.0f, 3.0f},
    { 6,  0.0f, 1.00f, 280, 200,  45.0f, 2.5f},
    { 1, 340.0f, 0.70f, 280, 120, 200.0f, 4.0f},
};

static std::vector<uint8_t> genCollisionBg(int sw, int sh, int& outW, int& outH) {
    int colW = sw / 8, colH = sh / 8;
    if (colW < 200) colW = 200; if (colH < 150) colH = 150;
    outW = colW; outH = colH;
    int imgW = 800, imgH = 600;
    float screenScale = std::min((float)sw / imgW, (float)sh / imgH);
    float offX = (sw - imgW * screenScale) * 0.5f;
    float offY = (sh - imgH * screenScale) * 0.5f;
    float csx = (float)colW / sw, csy = (float)colH / sh;
    struct Rect { int x0,y0,x1,y1; };
    Rect obs[] = {{200,250,600,270},{100,150,120,450},{300,400,700,420}};
    std::vector<uint8_t> rgba((size_t)colW*colH*4, 0);
    auto fill = [&](float sx0,float sy0,float sx1,float sy1) {
        for (int y = std::max(0,(int)(sy0*csy)); y < std::min(colH,(int)(sy1*csy)); y++)
            for (int x = std::max(0,(int)(sx0*csx)); x < std::min(colW,(int)(sx1*csx)); x++) {
                int idx=(y*colW+x)*4; rgba[idx]=rgba[idx+1]=rgba[idx+2]=rgba[idx+3]=255;
            }
    };
    for (auto& o : obs)
        fill(offX+o.x0*screenScale, offY+o.y0*screenScale,
             offX+o.x1*screenScale, offY+o.y1*screenScale);
    return rgba;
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
        // 静态贴图验证: 多个粒子居中, 无重力无速度, 高发射率确保渲染
        demo->setPreset(particles::PresetEffect::None);
        const StaticTestCfg& sc = s_staticCfg[item.value];
        particles::EmitterConfig e;
        e.type = (particles::ParticleType)item.value;
        e.shape = particles::EmitterShape::Box;
        e.posX = 0; e.posY = 0; e.posZ = 0;
        e.sizeX = 100; e.sizeY = 100; e.sizeZ = 10;
        e.emitRate = 50; e.maxParticles = 50;
        e.dirX = 0; e.dirY = 0; e.dirZ = 0;
        e.colorHue = sc.hue; e.colorLightness = sc.lightness;
        e.sizeOverride = sc.sizeOverride;
        e.gravityOverride = 0;  // 无重力
        e.lifeOverride = 100;   // 长寿命
        e.windFactorOverride = 0; // 无风
        particles::g_particleSystem->addEmitter(e);
        dbgPrint("[测试]   静态验证: type=%d size=%.0f hue=%.0f 期望=%s\n",
                 item.value, sc.sizeOverride, sc.hue, sc.expectedColor);
    } else if (item.phase == 2) {
        demo->setPreset(particles::PresetEffect::None);
        const DynTestCfg& dc = s_dynCfg[item.value];
        particles::EmitterConfig e;
        e.type = (particles::ParticleType)item.value;
        e.shape = particles::EmitterShape::Box;
        e.posX = 0; e.posY = dc.posY; e.posZ = 0;
        e.sizeX = 600; e.sizeY = 80; e.sizeZ = 200;
        e.emitRate = dc.emitRate; e.maxParticles = 5000;
        e.dirY = dc.dirY;
        e.colorHue = dc.hue; e.colorLightness = dc.lightness;
        if (dc.dirY > 0) { e.shape = particles::EmitterShape::Cone; e.coneAngle = 30; }
        if (item.value == 13) { e.shape = particles::EmitterShape::Cone; e.coneAngle = 60;
            e.dirY = 0; e.sizeOverride = 12; e.lifeOverride = 5; }
        particles::g_particleSystem->addEmitter(e);
    } else if (item.phase == 3) {
        demo->setPreset((particles::PresetEffect)item.value);
    } else if (item.phase == 4) {
        demo->setPreset(particles::PresetEffect::None);
        const CollisionTestCfg& cc = s_colCfg[item.value];
        particles::EmitterConfig e;
        e.type = (particles::ParticleType)cc.type;
        e.shape = particles::EmitterShape::Box;
        e.posX = 0; e.posY = cc.posY; e.posZ = 0;
        e.sizeX = 500; e.sizeY = 60; e.sizeZ = 200;
        e.emitRate = cc.emitRate; e.maxParticles = 5000;
        e.dirY = -1; e.colorHue = cc.hue; e.colorLightness = cc.lightness;
        particles::g_particleSystem->addEmitter(e);
        demo->setPixelCollisionEnabled(true);
        demo->setWind(cc.windDir, cc.windStrength);
        auto& v = g_viewer;
        int sw = (int)v.screenW, sh = (int)v.screenH;
        if (sw > 0 && sh > 0) {
            int bw=0,bh=0;
            auto bg = genCollisionBg(sw,sh,bw,bh);
            demo->setCollisionBackground(bg.data(),bw,bh);
        }
    }
    demo->setActive(true);
}

// ============================================================================
// 状态机
// ============================================================================
static const double TIMEOUT = 600.0;
static int s_phase = 0;
static double s_startTime = 0, s_phaseTime = 0;
static int s_itemIdx = 0, s_testFrame = 0;
static TestResult s_results[64];
static int s_passCount = 0, s_failCount = 0, s_totalTests = 0;
static PixelStats s_bestPs;
static int s_bestSum = -1, s_bestActive = 0, s_bestFrame = 0;

void runAutoTest(double curTime) {
    if (!s_autoTest) return;
    auto& v = g_viewer;
    if (s_startTime == 0) s_startTime = curTime;
    double elapsed = curTime - s_startTime;

    if (elapsed > TIMEOUT) {
        dbgPrint("\n[测试] === 超时 (%.0fs) ===\n", elapsed);
        v.shouldExit = true; return;
    }

    // Phase 0: 等待加载
    if (s_phase == 0) {
        if (!v.dimsLoaded || v.currentTexW == 0) return;
        dbgPrint("\n========== 粒子渲染综合测试 v4 ==========\n");
        dbgPrint("[测试] 图片: %s  尺寸: %dx%d  屏幕: %dx%d\n",
                 v.currentSource.c_str(), v.currentNaturalW, v.currentNaturalH,
                 (int)v.screenW, (int)v.screenH);
        dbgPrint("[测试] 共 %d 项 (14静态 + 14动态 + 9预设 + 3碰撞)\n", s_numItems);
        if (particles::g_particleTextures) {
            dbgPrint("[测试] atlas: handle=%u count=%d\n",
                     particles::g_particleTextures->getTextureHandle(),
                     particles::g_particleTextures->getAtlasCount());
            particles::g_particleTextures->saveAtlasPNGs(testOutDir().c_str());
        }
        s_phaseTime = curTime; s_phase = 1; return;
    }

    if (s_itemIdx >= s_numItems) {
        // Done
        dbgPrint("\n========== 测试结果汇总 ==========\n");
        for (int i = 0; i < s_numItems; i++) {
            auto& r = s_results[i];
            if (!r.tested) continue;
            s_totalTests++;
            if (r.pass) s_passCount++; else s_failCount++;
            dbgPrint("[%-20s] %s  nonZero=%2d%% colored=%2d%% colors=%d maxRGB=(%d,%d,%d) active=%d %s\n",
                     s_items[i].name, r.pass?"PASS":"FAIL",
                     r.nonZeroPct, r.coloredPct, r.colorVariance,
                     r.maxR, r.maxG, r.maxB, r.activeParticles, r.detail);
        }
        dbgPrint("\n总计: %d/%d PASS, %d FAIL  (%.0fs)\n",
                 s_passCount, s_totalTests, s_failCount, elapsed);
        if (g_pixelBuffer) {
            saveBMP((testOutDir()+"\\particle_test_final.bmp").c_str(),
                    g_pixelBuffer, g_dx11.width, g_dx11.height);
        }
        fflush(stderr);
        v.shouldExit = true; s_phase = 99; return;
    }

    const TestItem& item = s_items[s_itemIdx];

    // Phase 1: 激活
    if (s_phase == 1) {
        if (!particles::g_particleDemo || !particles::g_particleSystem) return;
        dbgPrint("\n[测试] --- [%d/%d] %s ---\n", s_itemIdx+1, s_numItems, item.name);
        activateItem(item);
        s_testFrame = 0; s_phaseTime = curTime; s_phase = 2; return;
    }

    // Phase 2: 监控
    if (s_phase == 2) {
        s_testFrame++;
        double waitTime = curTime - s_phaseTime;

        // 静态测试: 1秒后采样(等粒子发射完成)
        // 动态/预设/碰撞: 3秒收集最佳帧
        double waitDuration = (item.phase == 1) ? 2.0 : 3.0;

        if (s_testFrame > 10 && (s_testFrame % 3 == 0) && g_pixelBuffer) {
            bool centerOnly = (item.phase == 1);
            PixelStats ps;
            analyzePixels(ps, centerOnly);
            int sum = ps.maxR + ps.maxG + ps.maxB;
            if (sum > s_bestSum) {
                s_bestSum = sum; s_bestPs = ps;
                s_bestActive = particles::g_particleSystem ?
                    particles::g_particleSystem->getStats().activeParticles : 0;
                s_bestFrame = s_testFrame;
            }
        }

        if (waitTime < waitDuration) return;

        // 评估 — 不依赖active回读(有15帧延迟不可靠), 只看像素
        PixelStats& ps = s_bestPs;
        int pct = ps.sampled > 0 ? (100 * ps.nonZero / ps.sampled) : 0;
        int cpct = ps.sampled > 0 ? (100 * ps.colored / ps.sampled) : 0;
        int active = s_bestActive;
        bool pass;

        if (item.phase == 1) {
            // 静态验证: 有可见像素 + 颜色丰富度
            // distinctColors > 3 = 有纹理细节(非纯色面片)
            // 对于Snow/Steam/Smoke等白色系, colors可能低但贴图应该有渐变
            bool hasPixels = (ps.maxR + ps.maxG + ps.maxB > 30);
            bool hasDetail = (ps.distinctColors > 3);
            pass = hasPixels && hasDetail;
            snprintf(s_results[s_itemIdx].detail, sizeof(s_results[s_itemIdx].detail),
                     "colors=%d minRGB=(%d,%d,%d)", ps.distinctColors, ps.minR, ps.minG, ps.minB);
        } else {
            // 动态/预设/碰撞: 有可见粒子即可
            pass = (ps.maxR + ps.maxG + ps.maxB > 30);
            snprintf(s_results[s_itemIdx].detail, sizeof(s_results[s_itemIdx].detail),
                     "bestF#%d maxA=%d", s_bestFrame, ps.maxA);
        }

        auto& r = s_results[s_itemIdx];
        r.nonZeroPct = pct; r.coloredPct = cpct;
        r.colorVariance = ps.distinctColors;
        r.maxR = ps.maxR; r.maxG = ps.maxG; r.maxB = ps.maxB; r.maxA = ps.maxA;
        r.activeParticles = active;
        r.pass = pass; r.tested = true;

        dbgPrint("[测试]   结果: %s  (非零=%d%% 彩色=%d%% colors=%d active=%d)\n",
                 pass?"PASS":"FAIL", pct, cpct, ps.distinctColors, active);

        // 保存BMP
        if (g_pixelBuffer) {
            char path[256];
            snprintf(path, sizeof(path), "%s\\ptest_%02d_%s.bmp",
                     testOutDir().c_str(), s_itemIdx, item.name);
            saveBMP(path, g_pixelBuffer, g_dx11.width, g_dx11.height);
        }

        // Reset
        s_bestSum = -1; s_bestActive = 0; s_bestFrame = 0;
        memset(&s_bestPs, 0, sizeof(s_bestPs));
        s_itemIdx++; s_phase = 1; return;
    }
}
