// ============================================================================
// test_runner.cpp — Auto-test: particle rendering verification
//
// 测试流程:
//   Phase 1: 等待黑色测试图片加载
//   Phase 2: 逐一测试9种预设效果, 每种等3秒后分析像素
//   Phase 3: 逐一测试14种粒子类型
//   Phase 4: 汇总报告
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
// --auto-test: Comprehensive particle rendering test
// ============================================================================
struct TestItem {
    const char* name;
    int kind;   // 0=preset, 1=type, 2=collision+wind
    int value;
};

static const TestItem s_testItems[] = {
    // 9 presets
    {"P:AutumnLeaves",  0, 0},  {"P:CherryBlossom", 0, 1},
    {"P:Snowfall",      0, 2},  {"P:Rainstorm",     0, 3},
    {"P:Campfire",      0, 4},  {"P:Fireworks",     0, 5},
    {"P:Fireflies",     0, 6},  {"P:SteamEffect",   0, 7},
    {"P:DandelionField",0, 8},
    // 14 single types
    {"T:Leaf",   1, 0},  {"T:Petal",   1, 1},  {"T:Dandelion",1, 2},
    {"T:Paper",  1, 3},  {"T:Spark",   1, 4},  {"T:Firefly",  1, 5},
    {"T:Snow",   1, 6},  {"T:Rain",    1, 7},  {"T:Hail",     1, 8},
    {"T:Lightning",1, 9},{"T:Fire",    1,10},  {"T:Steam",    1,11},
    {"T:Smoke",  1,12},  {"T:Firework",1,13},
    // collision+wind tests (3 items)
    {"C:LeafWind",   2, 0},  // 落叶+横向风+碰撞: 树叶被风推动, 撞到障碍物阻顿
    {"C:SnowWind",   2, 1},  // 雪花+横向风+碰撞: 雪花被风斜吹, 遇障碍物绕过
    {"C:PetalWind",  2, 2},  // 花瓣+横向风+碰撞: 花瓣被风卷起, 碰撞翻转
};
static const int s_numTestItems = sizeof(s_testItems)/sizeof(s_testItems[0]);

struct TestResult {
    int nonZeroPct;
    int coloredPct;
    int maxR, maxG, maxB;
    int activeParticles;
    bool pass;
    bool tested;
};

// 像素分析结果
struct PixelAnalysis {
    int nonZeroImg, sampledImg, coloredImg;
    int maxR, maxG, maxB, maxA;
    long long sumR, sumG, sumB;
};

static const double TIMEOUT = 300.0; // 5 min max
static int    s_phase = 0;       // 0=wait image, 1=activate, 2=monitor, 4=done
static double s_startTime = 0;
static double s_phaseTime = 0;
static int    s_testItemIdx = 0;
static int    s_testFrame = 0;
static TestResult s_results[32];
static int    s_passCount = 0, s_failCount = 0;
static int    s_totalTests = 0;

// Phase 2最佳帧追踪
static PixelAnalysis s_bestPa;
static int s_bestSum = -1;
static int s_bestActive = 0;
static int s_bestFrame = 0;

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

    // 图片区域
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
            // BGRA → RGB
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

// 每种粒子类型的测试参数: 合理的hue/lightness/位置/方向
struct TypeTestCfg {
    float hue; float lightness; float posY; float dirY; float emitRate;
};
// 14种类型: Leaf,Petal,Dandelion,Paper,Spark,Firefly,Snow,Rain,Hail,Lightning,Fire,Steam,Smoke,Firework
static const TypeTestCfg s_typeCfg[14] = {
    {30.0f,  0.55f,  300, -1.0f, 80},   // Leaf: 橙色秋叶, 顶部下落
    {340.0f, 0.70f,  300, -1.0f, 80},   // Petal: 粉色花瓣
    {60.0f,  0.90f,    0, -1.0f, 50},   // Dandelion: 白黄色
    {40.0f,  0.80f,  300, -1.0f, 80},   // Paper: 米黄色
    {30.0f,  0.60f, -200,  1.0f, 300},  // Spark: 橙色, 底部上升, 高发射率
    {60.0f,  0.80f,    0,  0.0f, 100},  // Firefly: 黄绿色发光
    {0.0f,   1.00f,  300, -1.0f, 150},  // Snow: 纯白, 高发射率
    {210.0f, 0.70f,  300, -1.0f, 300},  // Rain: 蓝色, 高发射率
    {200.0f, 0.80f,  300, -1.0f, 150},  // Hail: 浅蓝
    {260.0f, 0.90f,  300, -1.0f, 50},   // Lightning: 紫白
    {25.0f,  0.60f, -200,  1.0f, 300},  // Fire: 橙红, 底部上升, 高发射率
    {0.0f,   0.90f, -200,  1.0f, 150},  // Steam: 白色, 提高发射率
    {0.0f,   0.30f, -200,  1.0f, 120},  // Smoke: 深灰
    {0.0f,   0.70f,    0,  0.0f, 60},   // Firework: 多彩, 中位置, 高发射率
};

// 碰撞+风力测试配置
struct CollisionTestCfg {
    int particleType;   // ParticleType
    float hue, lightness;
    float posX, posY;   // 发射器位置
    float emitRate;
    float windDir;      // 风方向(度, 0=右, 90=上)
    float windStrength; // 风力强度
};
static const CollisionTestCfg s_colCfg[3] = {
    // LeafWind: 橙色秋叶从顶部下落, 右→左横向风(180度), 被障碍物阻顿
    { 0, 30.0f, 0.55f,   0, 280, 120, 180.0f, 3.0f },
    // SnowWind: 白色雪花从顶部下落, 左→右斜风(45度), 遇障碍物绕过
    { 6, 0.0f,  1.00f,   0, 280, 150,  45.0f, 2.0f },
    // PetalWind: 粉色花瓣从顶部下落, 右→左横向风(180度), 碰撞翻转
    { 1, 340.0f, 0.70f,  0, 280, 100, 200.0f, 4.0f },
};

// 生成碰撞背景RGBA数据, 按降采样分辨率避免大内存开销
// 图片800x600中的障碍物按比例映射到碰撞纹理
static std::vector<uint8_t> genCollisionBgScreen(int screenW, int screenH, int& outW, int& outH) {
    // 降采样: 碰撞纹理使用1/8分辨率, 足够检测障碍物边界
    int colW = screenW / 8, colH = screenH / 8;
    if (colW < 200) colW = 200;
    if (colH < 150) colH = 150;
    outW = colW; outH = colH;

    int imgW = 800, imgH = 600;
    float scaleX = (float)colW / imgW;
    float scaleY = (float)colH / imgH;
    // 图片在屏幕中等比缩放(contain), 碰撞纹理也用同样的比例
    float screenScale = std::min((float)screenW / imgW, (float)screenH / imgH);
    float dispW = imgW * screenScale, dispH = imgH * screenScale;
    float offX = (screenW - dispW) * 0.5f;
    float offY = (screenH - dispH) * 0.5f;
    // 转换到碰撞纹理坐标 (1/4分辨率)
    float colScaleX = (float)colW / screenW;
    float colScaleY = (float)colH / screenH;

    struct Rect { int x0, y0, x1, y1; };
    Rect obstacles[] = {
        {200, 250, 600, 270},  // 水平白条 (中间)
        {100, 150, 120, 450},  // 垂直白条 (左侧)
        {300, 400, 700, 420},  // 水平白条 (下方)
    };
    std::vector<uint8_t> rgba((size_t)colW * colH * 4, 0); // 全黑 alpha=0
    auto fillRect = [&](float sx0, float sy0, float sx1, float sy1) {
        int ix0 = std::max(0, (int)(sx0 * colScaleX));
        int iy0 = std::max(0, (int)(sy0 * colScaleY));
        int ix1 = std::min(colW, (int)(sx1 * colScaleX));
        int iy1 = std::min(colH, (int)(sy1 * colScaleY));
        for (int y = iy0; y < iy1; y++)
            for (int x = ix0; x < ix1; x++) {
                int idx = (y * colW + x) * 4; // top-down
                rgba[idx+0] = 255; rgba[idx+1] = 255;
                rgba[idx+2] = 255; rgba[idx+3] = 255;
            }
    };
    for (auto& obs : obstacles) {
        fillRect(offX + obs.x0 * screenScale, offY + obs.y0 * screenScale,
                 offX + obs.x1 * screenScale, offY + obs.y1 * screenScale);
    }
    dbgPrint("[测试] 碰撞背景: 碰撞纹理=%dx%d (屏幕=%dx%d的1/4)\n",
             colW, colH, screenW, screenH);
    return rgba;
}


static void activateTestItem(const TestItem& item) {
    auto* demo = particles::g_particleDemo;
    if (!demo) return;

    // 彻底清除: 停用 → 清空发射器 → 杀死所有粒子
    demo->setActive(false);
    if (particles::g_particleSystem) {
        particles::g_particleSystem->clearEmitters();
        particles::g_particleSystem->killAllParticles();
    }
    demo->setScope(particles::ParticleDemo::Scope::ImageArea);

    // 默认: 关闭碰撞, 重置风
    demo->setPixelCollisionEnabled(false);
    demo->setWind(0.0f, 0.5f);

    if (item.kind == 0) {
        // Preset
        demo->setPreset((particles::PresetEffect)item.value);
    } else if (item.kind == 1) {
        // Single type
        demo->setPreset(particles::PresetEffect::None);
        if (particles::g_particleSystem) {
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
            // Fire/Spark/Smoke/Steam 向上扩散用Cone
            if (tc.dirY > 0.0f) {
                e.shape = particles::EmitterShape::Cone;
                e.coneAngle = 30.0f;
            }
            // Firework: 慢速爆炸, 大粒子, 长寿命
            if (item.value == 13) {
                e.shape = particles::EmitterShape::Cone;
                e.coneAngle = 60.0f;
                e.dirY = 0.0f; // 全向扩散
                e.sizeOverride = 12.0f;
                e.lifeOverride = 5.0f;
            }
            // Lightning: 大粒子确保可见
            if (item.value == 9) {
                e.sizeOverride = 40.0f;
                e.lifeOverride = 1.0f;
            }
            particles::g_particleSystem->addEmitter(e);

            // 打印该类型使用的纹理索引
            particles::TypeParams tp = particles::getDefaultParams((particles::ParticleType)item.value);
            dbgPrint("[测试]   类型%d 纹理索引=%d 大小=%.0f 寿命=%.1f 重力=%.1f\n",
                     item.value, tp.textureIndex, tp.sizeBase, tp.lifeBase, tp.gravity);
        }
    } else if (item.kind == 2) {
        // 碰撞+风力测试
        demo->setPreset(particles::PresetEffect::None);
        const CollisionTestCfg& cc = s_colCfg[item.value];
        if (particles::g_particleSystem) {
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
        }
        // 启用碰撞 + 设置风力
        // 碰撞背景按屏幕分辨率生成 (避免昂贵的DX11 readback)
        demo->setPixelCollisionEnabled(true);
        demo->setWind(cc.windDir, cc.windStrength);
        {
            auto& v = g_viewer;
            int sw = (int)v.screenW, sh = (int)v.screenH;
            if (sw > 0 && sh > 0) {
                int bgW = 0, bgH = 0;
                std::vector<uint8_t> bg = genCollisionBgScreen(sw, sh, bgW, bgH);
                demo->setCollisionBackground(bg.data(), bgW, bgH);
            }
        }
        dbgPrint("[测试] 碰撞测试: type=%d 风向=%.0f 风力=%.1f 碰撞=ON\n",
                 cc.particleType, cc.windDir, cc.windStrength);
    }
    demo->setActive(true);
}

void runAutoTest(double curTime) {
    if (!s_autoTest) return;
    auto& v = g_viewer;

    if (s_startTime == 0) s_startTime = curTime;
    double elapsed = curTime - s_startTime;

    if (elapsed > TIMEOUT) {
        dbgPrint("\n[测试] === 超时退出 idx=%d phase=%d pass:%d fail:%d (%.0fs)\n",
                 s_testItemIdx, s_phase, s_passCount, s_failCount, elapsed);
        fflush(stderr);
        v.shouldExit = true;
        return;
    }

    // Phase 0: 等待图片加载
    if (s_phase == 0) {
        if (!v.dimsLoaded || v.currentTexW == 0) return;
        dbgPrint("\n========== 粒子渲染综合测试 ==========\n");
        dbgPrint("[测试] 图片: %s  尺寸: %dx%d  屏幕: %dx%d\n",
                 v.currentSource.c_str(), v.currentNaturalW, v.currentNaturalH,
                 (int)v.screenW, (int)v.screenH);
        dbgPrint("[测试] 共 %d 个测试项 (9种预设 + 14种粒子类型 + 3种碰撞风测)\n", s_numTestItems);
        if (particles::g_particleTextures) {
            dbgPrint("[测试] 纹理atlas: handle=%u count=%d\n",
                     particles::g_particleTextures->getTextureHandle(),
                     particles::g_particleTextures->getAtlasCount());
            // 保存所有贴图为PNG供视觉验证
            particles::g_particleTextures->saveAtlasPNGs(testOutDir().c_str());
        }
        s_phaseTime = curTime;
        s_phase = 1;
        return;
    }

    if (s_testItemIdx >= s_numTestItems) {
        // All done — print summary
        dbgPrint("\n========== 综合测试结果 ==========\n");
        for (int i = 0; i < s_numTestItems; i++) {
            auto& r = s_results[i];
            if (!r.tested) continue;
            s_totalTests++;
            const char* status = r.pass ? "PASS" : "FAIL";
            if (r.pass) s_passCount++; else s_failCount++;
            dbgPrint("[%-20s] %s  nonZero=%2d%% colored=%2d%% maxRGBA=(%d,%d,%d) active=%d\n",
                     s_testItems[i].name, status,
                     r.nonZeroPct, r.coloredPct,
                     r.maxR, r.maxG, r.maxB, r.activeParticles);
        }
        dbgPrint("\n总计: %d/%d PASS, %d FAIL  (%.0fs)\n",
                 s_passCount, s_totalTests, s_failCount, elapsed);
        dbgPrint("=====================================\n\n");

        // 保存最终BMP
        if (g_pixelBuffer) {
            std::string bmpPath = testOutDir() + "\\particle_test_final.bmp";
            saveBMP(bmpPath.c_str(), g_pixelBuffer, g_dx11.width, g_dx11.height);
            dbgPrint("[测试] 最终BMP: %s\n", bmpPath.c_str());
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

    const TestItem& item = s_testItems[s_testItemIdx];

    // Phase 1: 激活当前测试项
    if (s_phase == 1) {
        if (!particles::g_particleDemo || !particles::g_particleSystem) {
            return;
        }
        dbgPrint("\n[测试] --- [%d/%d] %s ---\n", s_testItemIdx+1, s_numTestItems, item.name);
        activateTestItem(item);

        if (particles::g_particleSystem) {
            const auto& stats = particles::g_particleSystem->getStats();
            dbgPrint("[测试] 初始: maxP=%d active=%d emit=%d\n",
                     stats.maxParticles, stats.activeParticles, stats.emitAccumulator);
        }
        s_testFrame = 0;
        s_phaseTime = curTime;
        s_phase = 2;
        return;
    }

    // Phase 2: 持续监控3秒, 捕获最佳像素帧(peak visibility)
    if (s_phase == 2) {
        double waitTime = curTime - s_phaseTime;
        s_testFrame++;

        // 每5帧分析backbuffer(快速扫描), 保留最佳结果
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

        // 使用捕获到的最佳帧
        PixelAnalysis& pa = s_bestPa;
        int pct = pa.sampledImg > 0 ? (100 * pa.nonZeroImg / pa.sampledImg) : 0;
        int cpct = pa.sampledImg > 0 ? (100 * pa.coloredImg / pa.sampledImg) : 0;
        int active = s_bestActive;

        double avgR = pa.sampledImg > 0 ? (double)pa.sumR / pa.sampledImg : 0;
        double avgG = pa.sampledImg > 0 ? (double)pa.sumG / pa.sampledImg : 0;
        double avgB = pa.sampledImg > 0 ? (double)pa.sumB / pa.sampledImg : 0;

        dbgPrint("[测试]   最佳帧#%d: 非零=%d%% 彩色=%d%% active=%d maxRGBA=(%d,%d,%d,%d) avgRGB=(%.1f,%.1f,%.1f)\n",
                 s_bestFrame, pct, cpct, active, pa.maxR, pa.maxG, pa.maxB, pa.maxA, avgR, avgG, avgB);

        // 判定: active>0 AND 有可见像素(maxR+maxG+maxB>30)
        bool pass = (active > 0) && (pa.maxR + pa.maxG + pa.maxB > 30);

        auto& r = s_results[s_testItemIdx];
        r.nonZeroPct = pct;
        r.coloredPct = cpct;
        r.maxR = pa.maxR; r.maxG = pa.maxG; r.maxB = pa.maxB;
        r.activeParticles = active;
        r.pass = pass;
        r.tested = true;

        dbgPrint("[测试]   结果: %s\n", pass ? "PASS" : "FAIL");

        // 每个测试都保存BMP以便分析
        if (g_pixelBuffer) {
            char bmpPath[256];
            snprintf(bmpPath, sizeof(bmpPath), "%s\\particle_test_%02d.bmp",
                     testOutDir().c_str(), s_testItemIdx);
            saveBMP(bmpPath, g_pixelBuffer, g_dx11.width, g_dx11.height);
        }

        // 重置最佳帧追踪
        s_bestSum = -1;
        s_bestActive = 0;
        s_bestFrame = 0;
        memset(&s_bestPa, 0, sizeof(s_bestPa));

        // 下一个测试项
        s_testItemIdx++;
        s_phase = 1;
        return;
}
}
