// ============================================================================
// test_runner.cpp — Auto-test v6: 真正的单粒子静态正面渲染验证
//
// 核心方法: 绕过emit shader和physics, 直接向ParticleSSBO写入1个
// 正面朝向(pitch=0, roll=0, z=0)的静态粒子, 清屏后仅调用renderOnly().
//
// 每个测试项: 清屏 → inject粒子 → renderOnly → 保存PNG/BMP → 像素分析
//
// Phase 1: 14种粒子类型 — 单粒子正面
// Phase 2: 10种树叶变体 — 逐个正面静态 (强制texIdx)
// Phase 3: 10种花瓣变体 — 逐个正面静态
// Phase 4: 14种粒子动态效果验证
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
#include "particle/particle_textures.h"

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
// 静态渲染: 使用独立FBO在GL上下文中渲染单个粒子
// ============================================================================
#ifndef GL_FRAMEBUFFER
#define GL_FRAMEBUFFER 0x8D40
#endif
#ifndef GL_COLOR_ATTACHMENT0
#define GL_COLOR_ATTACHMENT0 0x8CE0
#endif
#ifndef GL_FRAMEBUFFER_COMPLETE
#define GL_FRAMEBUFFER_COMPLETE 0x8CD5
#endif

static unsigned int s_testFBO = 0, s_testTex = 0;
static int s_testW = 0, s_testH = 0;

static bool ensureTestFBO(int w, int h) {
    if (s_testW == w && s_testH == h && s_testFBO) return true;
    if (s_testTex) { glDeleteTextures(1, &s_testTex); s_testTex = 0; }
    if (s_testFBO) {
        auto pDel = (void(*)(int,const unsigned int*))glfwGetProcAddress("glDeleteFramebuffers");
        if (pDel) pDel(1, &s_testFBO);
        s_testFBO = 0;
    }
    auto pGen = (void(*)(int,unsigned int*))glfwGetProcAddress("glGenFramebuffers");
    auto pBind = (void(*)(unsigned int,unsigned int))glfwGetProcAddress("glBindFramebuffer");
    auto pFBO = (void(*)(unsigned int,unsigned int,unsigned int,unsigned int,int))glfwGetProcAddress("glFramebufferTexture2D");
    if (!pGen || !pBind || !pFBO) return false;
    pGen(1, &s_testFBO);
    glGenTextures(1, &s_testTex);
    glBindTexture(GL_TEXTURE_2D, s_testTex);
    glTexImage2D(GL_TEXTURE_2D, 0, 0x8058, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    pBind(GL_FRAMEBUFFER, s_testFBO);
    pFBO(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s_testTex, 0);
    s_testW = w; s_testH = h;
    return true;
}

static void bindTestFBO() {
    auto pBind = (void(*)(unsigned int,unsigned int))glfwGetProcAddress("glBindFramebuffer");
    if (pBind && s_testFBO) pBind(GL_FRAMEBUFFER, s_testFBO);
}
static void unbindTestFBO() {
    auto pBind = (void(*)(unsigned int,unsigned int))glfwGetProcAddress("glBindFramebuffer");
    if (pBind) pBind(GL_FRAMEBUFFER, 0);
}

// ============================================================================
// 渲染单个静态粒子并返回像素数据
// ============================================================================
struct StaticPixelStats {
    int nonZero, sampled, colored;
    int maxR, maxG, maxB, maxA;
    int minR, minG, minB;
    int distinctColors;
};

static void analyzeRegion(StaticPixelStats& pa, const uint8_t* px, int w, int h,
                          int x0, int y0, int x1, int y1) {
    pa.nonZero = pa.sampled = pa.colored = 0;
    pa.maxR = pa.maxG = pa.maxB = pa.maxA = 0;
    pa.minR = pa.minG = pa.minB = 255;
    pa.distinctColors = 0;
    bool hist[32*32*32] = {};
    for (int y = y0; y < y1; y++) {
        for (int x = x0; x < x1; x++) {
            int i = (y * w + x) * 4;
            pa.sampled++;
            int r=px[i], g=px[i+1], b=px[i+2];
            if (r > 3 || g > 3 || b > 3) {
                pa.nonZero++;
                if (r>pa.maxR)pa.maxR=r; if(g>pa.maxG)pa.maxG=g;
                if(b>pa.maxB)pa.maxB=b;
                if(r<pa.minR)pa.minR=r; if(g<pa.minG)pa.minG=g;
                if(b<pa.minB)pa.minB=b;
                if (r+g+b > 20) pa.colored++;
                int ri=r>>3, gi=g>>3, bi=b>>3;
                int idx=ri*1024+gi*32+bi;
                if(idx>=0&&idx<32768&&!hist[idx]){hist[idx]=true;pa.distinctColors++;}
            }
        }
    }
}

// ============================================================================
// 测试项定义
// ============================================================================
struct TestItem {
    const char* name;
    int phase;     // 1=type, 2=leaf, 3=petal, 4=dynamic
    int type;      // ParticleType
    int texIdx;    // textureIndex (-1=auto)
    float hue, lightness, size;
};

// 14种粒子类型 + 10种树叶 + 10种花瓣 + 14种动态
static const TestItem s_items[] = {
    // Phase 1: 14种粒子类型 — 单粒子正面静态
    {"T01_Leaf",      1, 0,-1,  90, 0.40f, 200},
    {"T02_Petal",     1, 1,-1, 340, 0.65f, 150},
    {"T03_Dandelion", 1, 2,-1,  60, 0.90f, 120},
    {"T04_Paper",     1, 3,-1,  40, 0.80f, 150},
    {"T05_Spark",     1, 4,-1,  30, 0.60f,  80},
    {"T06_Firefly",   1, 5,-1,  60, 0.80f,  80},
    {"T07_Snow",      1, 6,-1,   0, 0.95f, 100},
    {"T08_Rain",      1, 7,-1, 210, 0.70f,  80},
    {"T09_Hail",      1, 8,-1, 200, 0.75f,  80},
    {"T10_Lightning", 1, 9,-1, 260, 0.90f, 120},
    {"T11_Fire",      1,10,-1,  25, 0.55f, 150},
    {"T12_Steam",     1,11,-1,   0, 0.90f, 150},
    {"T13_Smoke",     1,12,-1,   0, 0.30f, 150},
    {"T14_Firework",  1,13,-1,   0, 0.70f,  80},
    // Phase 2: 10种树叶变体 — 逐个正面静态
    {"L01_Oak",        2, 0, 0,  95, 0.35f, 200},
    {"L02_Ginkgo",     2, 0, 1,  50, 0.52f, 200},
    {"L03_Maple",      2, 0, 2,  28, 0.45f, 200},
    {"L04_RedMaple",   2, 0, 3,   5, 0.40f, 200},
    {"L05_Willow",     2, 0, 4,  75, 0.30f, 200},
    {"L06_PurplePlum", 2, 0, 5, 315, 0.32f, 200},
    {"L07_Bamboo",     2, 0, 6, 110, 0.38f, 200},
    {"L08_Clover",     2, 0, 7, 100, 0.42f, 200},
    {"L09_Arrowhead",  2, 0, 8,  85, 0.33f, 200},
    {"L10_Osmanthus",  2, 0, 9, 105, 0.36f, 200},
    // Phase 3: 10种花瓣变体 — 逐个正面静态
    {"P01_Cherry",      3, 1,10, 340, 0.72f, 150},
    {"P02_Rose",        3, 1,11, 355, 0.50f, 150},
    {"P03_Jasmine",     3, 1,12,  50, 0.90f, 150},
    {"P04_Sunflower",   3, 1,13,  50, 0.60f, 150},
    {"P05_Phal",        3, 1,14, 280, 0.55f, 150},
    {"P06_Forgetme",    3, 1,15, 210, 0.60f, 150},
    {"P07_Carnation",   3, 1,16, 345, 0.65f, 150},
    {"P08_Gladiolus",   3, 1,17,  20, 0.55f, 150},
    {"P09_Camellia",    3, 1,18,   0, 0.88f, 150},
    {"P10_MorningGlory",3, 1,19, 270, 0.55f, 150},
    // Phase 4: 14种动态效果
    {"D01_Leaf",      4, 0,-1,  30, 0.50f,   0},
    {"D02_Petal",     4, 1,-1, 340, 0.65f,   0},
    {"D03_Dandelion", 4, 2,-1,  60, 0.90f,   0},
    {"D04_Paper",     4, 3,-1,  40, 0.75f,   0},
    {"D05_Spark",     4, 4,-1,  30, 0.55f,   0},
    {"D06_Firefly",   4, 5,-1,  60, 0.80f,   0},
    {"D07_Snow",      4, 6,-1,   0, 0.95f,   0},
    {"D08_Rain",      4, 7,-1, 210, 0.65f,   0},
    {"D09_Hail",      4, 8,-1, 200, 0.75f,   0},
    {"D10_Lightning", 4, 9,-1, 260, 0.90f,   0},
    {"D11_Fire",      4,10,-1,  25, 0.55f,   0},
    {"D12_Steam",     4,11,-1,   0, 0.85f,   0},
    {"D13_Smoke",     4,12,-1,   0, 0.30f,   0},
    {"D14_Firework",  4,13,-1,   0, 0.65f,   0},
};
static const int s_numItems = sizeof(s_items)/sizeof(s_items[0]);

struct TestResult {
    int nonZeroPct, colorVariance;
    int maxR, maxG, maxB, maxA;
    int minR, minG, minB;
    bool pass, tested;
    char detail[128];
};

// 动态测试配置
struct DynCfg { float posY, dirY; float emitRate; };
static const DynCfg s_dynCfg[14] = {
    { 300,-1.0f, 100}, { 300,-1.0f, 100}, {   0, 0.0f,  60}, { 300,-1.0f,  80},
    {-200, 1.0f, 400}, {   0, 0.0f, 120}, { 300,-1.0f, 200}, { 300,-1.0f, 400},
    { 300,-1.0f, 200}, { 200,-1.0f,  60}, {-200, 1.0f, 400}, {-200, 1.0f, 200},
    {-200, 1.0f, 150}, {   0, 0.0f,  80},
};

// ============================================================================
// 状态机
// ============================================================================
static const double TIMEOUT = 900.0;
static int s_phase = 0;          // 0=init, 1=activate, 2=monitor
static double s_startTime = 0, s_phaseTime = 0;
static int s_itemIdx = 0, s_testFrame = 0;
static TestResult s_results[64];
static int s_passCount = 0, s_failCount = 0, s_totalTests = 0;
static StaticPixelStats s_bestPs;
static int s_bestSum = -1, s_bestFrame = 0;

static void activateDynamic(const TestItem& item) {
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
    demo->setPreset(particles::PresetEffect::None);
    const DynCfg& dc = s_dynCfg[item.type];
    particles::EmitterConfig e;
    e.type = (particles::ParticleType)item.type;
    e.shape = particles::EmitterShape::Box;
    e.posX = 0; e.posY = dc.posY; e.posZ = 0;
    e.sizeX = 600; e.sizeY = 80; e.sizeZ = 200;
    e.emitRate = dc.emitRate; e.maxParticles = 5000;
    e.dirY = dc.dirY;
    e.colorHue = item.hue; e.colorLightness = item.lightness;
    if (dc.dirY > 0) { e.shape = particles::EmitterShape::Cone; e.coneAngle = 30; }
    if (item.type == 13) { e.shape = particles::EmitterShape::Cone; e.coneAngle = 60;
        e.dirY = 0; e.sizeOverride = 12; e.lifeOverride = 5; }
    particles::g_particleSystem->addEmitter(e);
    demo->setActive(true);
}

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
        dbgPrint("\n========== 粒子单粒子静态验证 v6 ==========\n");
        dbgPrint("[测试] 共 %d 项 (14类型 + 10叶 + 10瓣 + 14动态)\n", s_numItems);
        if (particles::g_particleTextures) {
            dbgPrint("[测试] atlas: handle=%u count=%d\n",
                     particles::g_particleTextures->getTextureHandle(),
                     particles::g_particleTextures->getAtlasCount());
            particles::g_particleTextures->saveAtlasPNGs(testOutDir().c_str());
        }
        s_phaseTime = curTime; s_phase = 1; return;
    }

    if (s_itemIdx >= s_numItems) {
        // 汇总
        dbgPrint("\n========== 测试结果汇总 ==========\n");
        int phasePass[5] = {}, phaseTotal[5] = {};
        for (int i = 0; i < s_numItems; i++) {
            auto& r = s_results[i];
            if (!r.tested) continue;
            int ph = s_items[i].phase;
            s_totalTests++; phaseTotal[ph]++;
            if (r.pass) { s_passCount++; phasePass[ph]++; }
            else s_failCount++;
            dbgPrint("[%-20s] %s  nonZero=%d%% colors=%d max=(%d,%d,%d) min=(%d,%d,%d) %s\n",
                     s_items[i].name, r.pass?"PASS":"FAIL",
                     r.nonZeroPct, r.colorVariance,
                     r.maxR, r.maxG, r.maxB, r.minR, r.minG, r.minB, r.detail);
        }
        dbgPrint("\nPhase1 类型静态: %d/%d\n", phasePass[1], phaseTotal[1]);
        dbgPrint("Phase2 树叶变体: %d/%d\n", phasePass[2], phaseTotal[2]);
        dbgPrint("Phase3 花瓣变体: %d/%d\n", phasePass[3], phaseTotal[3]);
        dbgPrint("Phase4 动态效果: %d/%d\n", phasePass[4], phaseTotal[4]);
        dbgPrint("\n总计: %d/%d PASS, %d FAIL  (%.0fs)\n",
                 s_passCount, s_totalTests, s_failCount, elapsed);
        fflush(stderr);
        v.shouldExit = true; s_phase = 99; return;
    }

    const TestItem& item = s_items[s_itemIdx];

    // === Phase 1-3: 静态单粒子渲染 ===
    if (item.phase <= 3 && s_phase == 1) {
        if (!particles::g_particleSystem || !particles::g_particleTextures) return;
        dbgPrint("\n[测试] [%d/%d] %s (type=%d tex=%d hue=%.0f size=%.0f)\n",
                 s_itemIdx+1, s_numItems, item.name, item.type, item.texIdx,
                 item.hue, item.size);

        int w = 512, h = 512;
        if (!ensureTestFBO(w, h)) {
            dbgPrint("[测试]   FBO创建失败!\n");
            s_results[s_itemIdx].tested = true;
            s_results[s_itemIdx].pass = false;
            snprintf(s_results[s_itemIdx].detail, sizeof(s_results[s_itemIdx].detail),
                     "FBO fail");
            s_itemIdx++; return;
        }

        // 确定textureIndex
        int texIdx = item.texIdx;
        if (texIdx < 0) {
            // 使用默认
            auto tp = particles::getDefaultParams((particles::ParticleType)item.type);
            texIdx = tp.textureIndex;
        }

        // 注入单粒子到SSBO
        particles::g_particleSystem->setScreenSize(w, h);
        particles::g_particleSystem->injectSingleParticle(
            item.type, texIdx, item.hue, item.lightness, item.size);

        // 清屏渲染
        bindTestFBO();
        glViewport(0, 0, w, h);
        glClearColor(0, 0, 0, 0);
        glClear(GL_COLOR_BUFFER_BIT);

        particles::g_particleSystem->renderOnly(
            particles::g_particleTextures->getTextureHandle());

        // 读取像素
        std::vector<uint8_t> px((size_t)w * h * 4);
        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
        unbindTestFBO();

        // 分析中心区域
        StaticPixelStats ps;
        analyzeRegion(ps, px.data(), w, h, w/4, h/4, 3*w/4, 3*h/4);

        bool pass = (ps.maxR + ps.maxG + ps.maxB > 20) && (ps.distinctColors > 2);

        auto& r = s_results[s_itemIdx];
        r.nonZeroPct = ps.sampled > 0 ? (100*ps.nonZero/ps.sampled) : 0;
        r.colorVariance = ps.distinctColors;
        r.maxR=ps.maxR; r.maxG=ps.maxG; r.maxB=ps.maxB; r.maxA=ps.maxA;
        r.minR=ps.minR; r.minG=ps.minG; r.minB=ps.minB;
        r.pass = pass; r.tested = true;
        snprintf(r.detail, sizeof(r.detail), "nonZero=%d/%d", ps.nonZero, ps.sampled);

        dbgPrint("[测试]   %s  nonZero=%d/%d colors=%d max=(%d,%d,%d)\n",
                 pass?"PASS":"FAIL", ps.nonZero, ps.sampled, ps.distinctColors,
                 ps.maxR, ps.maxG, ps.maxB);

        // 保存PNG (Y翻转: GL bottom-to-top → top-to-bottom)
        std::vector<uint8_t> flipped((size_t)w * h * 4);
        for (int y = 0; y < h; y++) {
            memcpy(&flipped[(size_t)(h-1-y)*w*4], &px[(size_t)y*w*4], w*4);
        }
        char pngPath[256];
        snprintf(pngPath, sizeof(pngPath), "%s\\static_%02d_%s.png",
                 testOutDir().c_str(), s_itemIdx, item.name);
        stbi_write_png(pngPath, w, h, 4, flipped.data(), w * 4);

        // 也保存BMP
        char bmpPath[256];
        snprintf(bmpPath, sizeof(bmpPath), "%s\\static_%02d_%s.bmp",
                 testOutDir().c_str(), s_itemIdx, item.name);
        saveBMP(bmpPath, px.data(), w, h);

        s_itemIdx++; return;
    }

    // === Phase 4: 动态测试 ===
    if (item.phase == 4) {
        if (s_phase == 1) {
            if (!particles::g_particleDemo || !particles::g_particleSystem) return;
            dbgPrint("\n[测试] [%d/%d] %s (动态)\n", s_itemIdx+1, s_numItems, item.name);
            activateDynamic(item);
            s_testFrame = 0; s_phaseTime = curTime; s_phase = 2; return;
        }
        if (s_phase == 2) {
            s_testFrame++;
            double waitTime = curTime - s_phaseTime;
            if (s_testFrame > 10 && (s_testFrame % 3 == 0) && g_pixelBuffer) {
                auto& vv = g_viewer;
                int sw = g_dx11.width, sh = g_dx11.height;
                float imgCx = vv.screenW*0.5f + vv.offsetX;
                float imgCy = vv.screenH*0.5f + vv.offsetY;
                float hw = vv.baseW*vv.scale*0.5f, hh = vv.baseH*vv.scale*0.5f;
                int x0 = (int)std::max(0.0f, imgCx-hw), x1 = (int)std::min((float)sw, imgCx+hw);
                int y0 = (int)std::max(0.0f, imgCy-hh), y1 = (int)std::min((float)sh, imgCy+hh);
                if (x1 > x0 && y1 > y0) {
                    StaticPixelStats ps;
                    analyzeRegion(ps, g_pixelBuffer, sw, sh, x0, y0, x1, y1);
                    int sum = ps.maxR + ps.maxG + ps.maxB;
                    if (sum > s_bestSum) {
                        s_bestSum = sum; s_bestPs = ps; s_bestFrame = s_testFrame;
                    }
                }
            }
            if (waitTime < 3.0) return;

            bool pass = (s_bestPs.maxR + s_bestPs.maxG + s_bestPs.maxB > 20);
            auto& r = s_results[s_itemIdx];
            r.nonZeroPct = s_bestPs.sampled > 0 ? (100*s_bestPs.nonZero/s_bestPs.sampled) : 0;
            r.colorVariance = s_bestPs.distinctColors;
            r.maxR=s_bestPs.maxR; r.maxG=s_bestPs.maxG; r.maxB=s_bestPs.maxB; r.maxA=s_bestPs.maxA;
            r.pass = pass; r.tested = true;
            snprintf(r.detail, sizeof(r.detail), "bestF#%d", s_bestFrame);
            dbgPrint("[测试]   %s  nonZero=%d%% colors=%d\n",
                     pass?"PASS":"FAIL", r.nonZeroPct, r.colorVariance);

            if (g_pixelBuffer) {
                char path[256];
                snprintf(path, sizeof(path), "%s\\ptest_%02d_%s.bmp",
                         testOutDir().c_str(), s_itemIdx, item.name);
                saveBMP(path, g_pixelBuffer, g_dx11.width, g_dx11.height);
            }
            s_bestSum = -1; s_bestFrame = 0;
            memset(&s_bestPs, 0, sizeof(s_bestPs));
            s_itemIdx++; s_phase = 1; return;
        }
    }

    // 静态项完成后直接继续下一项
    if (item.phase <= 3) {
        // 已经在上面处理完, 这里是fallback
    }
}
