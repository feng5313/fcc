// ============================================================================
// test_runner.cpp — Auto-test v11: 可视化粒子验证
//
// 每个测试用例在主窗口渲染30帧 (~0.5s):
//   - 激活particle demo, 注入单粒子到SSBO
//   - 主渲染管线将粒子显示在窗口中 (用户可见!)
//   - 同时渲染到test FBO进行像素分析
//   - 30帧后分析最后一帧的结果
// ============================================================================
#include "test_runner.h"
#include "viewer.h"
#include "gl_helpers.h"
#include "log.h"

#ifndef GLFW_INCLUDE_NONE
#define GLFW_INCLUDE_NONE
#endif
#include "imgui_impl_opengl3_loader.h"
#include <GLFW/glfw3.h>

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
static GLFWwindow* s_glCtx = nullptr;

void initTestRunner(bool, bool autoTest, bool shotMode) {
    s_autoTest = autoTest;
    s_shotMode = shotMode;
}

void setTestRunnerGLContext(GLFWwindow* ctx) {
    s_glCtx = ctx;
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
// 独立FBO (用于像素分析)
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
#ifndef GL_DEPTH_BUFFER_BIT
#define GL_DEPTH_BUFFER_BIT 0x00000100
#endif
#ifndef GL_DEPTH_COMPONENT
#define GL_DEPTH_COMPONENT 0x1902
#endif
#ifndef GL_UNSIGNED_SHORT
#define GL_UNSIGNED_SHORT 0x1403
#endif

static unsigned int s_testFBO = 0, s_testTex = 0, s_testDepth = 0;
static int s_testW = 0, s_testH = 0;

static bool ensureTestFBO(int w, int h) {
    if (s_testW == w && s_testH == h && s_testFBO) return true;
    if (s_testTex) { glDeleteTextures(1, &s_testTex); s_testTex = 0; }
    if (s_testDepth) { glDeleteTextures(1, &s_testDepth); s_testDepth = 0; }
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
    glGenTextures(1, &s_testDepth);
    glBindTexture(GL_TEXTURE_2D, s_testDepth);
    glTexImage2D(GL_TEXTURE_2D, 0, 0x81A6, w, h, 0, GL_DEPTH_COMPONENT, GL_UNSIGNED_SHORT, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    pBind(GL_FRAMEBUFFER, s_testFBO);
    pFBO(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s_testTex, 0);
    pFBO(GL_FRAMEBUFFER, 0x8D00, GL_TEXTURE_2D, s_testDepth, 0);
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
// 像素分析
// ============================================================================
struct PixelStats {
    int nonZero, sampled;
    int maxR, maxG, maxB;
    int distinctColors;
    float aspectRatio;
    bool isSquareShape;
    int depthValues;
    float depthRange;
};

static void analyzeFull(PixelStats& pa, const uint8_t* px, const uint16_t* depth, int w, int h) {
    pa.nonZero = pa.sampled = 0;
    pa.maxR = pa.maxG = pa.maxB = 0;
    pa.distinctColors = 0;
    pa.aspectRatio = 1.0f;
    pa.isSquareShape = false;
    pa.depthValues = 0;
    pa.depthRange = 0;
    bool hist[32*32*32] = {};
    int minX=w, minY=h, maxX=0, maxY=0;
    int corners[4][2] = {{0,0},{w-16,0},{0,h-16},{w-16,h-16}};
    int cornerHits[4] = {0,0,0,0};
    bool depthHist[256] = {};
    int minDepth = 65535, maxDepth = 0;
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            int i = (y * w + x) * 4;
            pa.sampled++;
            int r=px[i], g=px[i+1], b=px[i+2];
            if (r > 3 || g > 3 || b > 3) {
                pa.nonZero++;
                if(r>pa.maxR)pa.maxR=r; if(g>pa.maxG)pa.maxG=g;
                if(b>pa.maxB)pa.maxB=b;
                if(x<minX)minX=x; if(x>maxX)maxX=x;
                if(y<minY)minY=y; if(y>maxY)maxY=y;
                if (r+g+b > 20) {
                    int ri=r>>3, gi=g>>3, bi=b>>3;
                    int idx=ri*1024+gi*32+bi;
                    if(idx>=0&&idx<32768&&!hist[idx]){hist[idx]=true;pa.distinctColors++;}
                }
                for(int c=0;c<4;c++){
                    if(x>=corners[c][0] && x<corners[c][0]+16 &&
                       y>=corners[c][1] && y<corners[c][1]+16)
                        cornerHits[c]++;
                }
                if (depth) {
                    uint16_t d = depth[y*w+x];
                    if (d > 0 && d < 65535) {
                        int db = d >> 8;
                        if (!depthHist[db]) { depthHist[db] = true; pa.depthValues++; }
                        if (d < minDepth) minDepth = d;
                        if (d > maxDepth) maxDepth = d;
                    }
                }
            }
        }
    }
    if (pa.nonZero > 0) {
        int bw = maxX - minX + 1, bh = maxY - minY + 1;
        pa.aspectRatio = (bh > 0) ? (float)bw / bh : 1.0f;
        int filledCorners = 0;
        for(int c=0;c<4;c++) if(cornerHits[c]>30) filledCorners++;
        pa.isSquareShape = (filledCorners >= 2);
        if (pa.depthValues > 0) {
            pa.depthRange = (float)(maxDepth - minDepth) / 65535.0f;
        }
    }
}

// ============================================================================
// 测试用例定义
// ============================================================================
struct TestCase {
    int type;
    int texIdx;
    float hue, lit, size;
    const char* name;
};

static const TestCase s_tests[] = {
    {0, 0,  90, 0.35f, 300, "Leaf-Willow"},
    {0, 1,  28, 0.45f, 300, "Leaf-Maple"},
    {0, 6,  50, 0.52f, 300, "Leaf-Ginkgo"},
    {1, 11, 0,   0.50f, 280, "Petal-Rose"},
    {1, 12, 340, 0.72f, 280, "Petal-Sakura"},
    {1, 14, 290, 0.65f, 280, "Petal-Magnolia"},
    {2, 23, 60, 0.90f, 260, "Dand-SphereMed"},
    {2, 25, 60, 0.90f, 260, "Dand-DiscSparse"},
    {2, 26, 60, 0.90f, 260, "Dand-FanSeed"},
    {2, 28, 60, 0.90f, 260, "Dand-FanWide"},
    {3, 33, 40, 0.80f, 280, "Paper-0"},
    {4, 43, 30, 0.60f, 100, "Spark-0"},
    {5, 53, 60, 0.80f, 60,  "Firefly-0"},
    {6, 63, 0,  0.95f, 200, "Snow-0"},
    {7, 73, 210,0.70f, 120, "Rain-0"},
    {8, 83, 200,0.75f, 150, "Hail-0"},
    {9, 93, 260,0.90f, 200, "Lightning-0"},
    {10,103, 25, 0.55f, 150, "Fire-0"},
    {11,113, 0,  0.90f, 200, "Steam-0"},
    {12,123, 0,  0.30f, 200, "Smoke-0"},
    {13,133, 0,  0.70f, 60,  "Firework-0"},
};
static const int s_numTests = sizeof(s_tests)/sizeof(s_tests[0]);

// ============================================================================
// 状态机
// ============================================================================
static const double TIMEOUT = 600.0; // 10分钟超时 (每个测试30帧)
static const int FRAMES_PER_TEST = 30; // 每个测试30帧 (~0.5s)
static int s_phase = 0;
static double s_startTime = 0;
static int s_idx = 0;
static int s_frameInTest = 0;
struct TestResult {
    bool tested, pass;
    int nonZero, distinctColors;
    float aspectRatio;
    bool isSquareShape;
    int depthValues;
    float depthRange;
};
static TestResult s_results[64];
static int s_passCount = 0, s_failCount = 0;
static double s_lastProgressTime = 0;
static int s_lastIdx = -1;

void runAutoTest(double curTime) {
    if (!s_autoTest) return;
    if (s_glCtx) glfwMakeContextCurrent(s_glCtx);
    auto& v = g_viewer;
    if (s_startTime == 0) { s_startTime = curTime; s_lastProgressTime = curTime; }
    double elapsed = curTime - s_startTime;

    // 看门狗
    if (s_idx != s_lastIdx || s_frameInTest != s_lastIdx * 100) {
        s_lastIdx = s_idx;
        s_lastProgressTime = curTime;
    } else {
        if (curTime - s_lastProgressTime > 120.0) {
            dbgPrint("\n[测试] !!! 看门狗: 停滞120秒 !!!\n");
            v.shouldExit = true; s_phase = 99; return;
        }
    }
    if (elapsed > TIMEOUT) {
        dbgPrint("\n[测试] === 超时 ===\n");
        v.shouldExit = true; return;
    }

    // Phase 0: 等待图片加载
    if (s_phase == 0) {
        if (!v.dimsLoaded || v.currentTexW == 0) return;
        dbgPrint("\n========== Auto-test v11: 可视化粒子验证 ==========\n");
        dbgPrint("[测试] %d个用例, 每例%d帧 (~%.1fs), 用户可在窗口看到每种粒子\n",
                 s_numTests, FRAMES_PER_TEST, FRAMES_PER_TEST/60.0f*s_numTests);
        // 激活粒子系统! 清除emitters, 让注入的单粒子可见
        if (particles::g_particleDemo) {
            particles::g_particleDemo->setActive(true);
            particles::g_particleDemo->clearAllEmitters();
            particles::g_particleDemo->setScope(particles::ParticleDemo::Scope::FullScreen);
        }
        if (particles::g_particleTextures) {
            dbgPrint("[测试] atlas: handle=%u count=%d\n",
                     particles::g_particleTextures->getTextureHandle(),
                     particles::g_particleTextures->getAtlasCount());
        }
        s_phase = 1; s_idx = 0; s_frameInTest = 0; return;
    }

    // Phase 2: 汇总报告
    if (s_phase == 2) {
        dbgPrint("\n========== 测试结果汇总 ==========\n");
        for (int i = 0; i < s_numTests; i++) {
            auto& r = s_results[i];
            if (!r.tested) continue;
            const char* status = r.pass ? "PASS" : "FAIL";
            const char* shape = r.isSquareShape ? "SQUARE!" : "organic";
            const char* mesh3d = (r.depthValues > 3) ? "3D" : "flat";
            dbgPrint("  [%02d] %-18s %s  nonZero=%d colors=%d aspect=%.2f %s depth=%dvals(%.4f) %s\n",
                     i, s_tests[i].name, status, r.nonZero, r.distinctColors,
                     r.aspectRatio, shape, r.depthValues, r.depthRange, mesh3d);
            if (r.pass) s_passCount++; else s_failCount++;
        }
        dbgPrint("\n总计: %d PASS, %d FAIL / %d (%.0fs)\n",
                 s_passCount, s_failCount, s_numTests, elapsed);
        fflush(stderr);
        // 关闭粒子系统再退出
        if (particles::g_particleDemo) particles::g_particleDemo->setActive(false);
        v.shouldExit = true; s_phase = 99; return;
    }

    // Phase 1: 逐个测试
    if (s_phase != 1) return;
    if (!particles::g_particleSystem || !particles::g_particleTextures) return;
    if (!particles::g_particleDemo) return;
    if (s_idx >= s_numTests) { s_phase = 2; return; }

    int testIdx = s_idx;
    const TestCase& tc = s_tests[testIdx];
    int w = 512, h = 512;

    // 每帧重新注入粒子 (保持静止, 不受physics影响)
    // 同时设置主渲染用的屏幕尺寸
    int mainW = v.screenW, mainH = v.screenH;
    particles::g_particleSystem->setScreenSize(mainW, mainH);
    particles::g_particleSystem->injectSingleParticle(
        tc.type, tc.texIdx, tc.hue, tc.lit, tc.size, 0.0f);

    // 在测试FBO中也渲染一份用于精确分析
    if (s_frameInTest == FRAMES_PER_TEST - 1) {
        // 最后一帧: 渲染到test FBO进行分析
        particles::g_particleSystem->setScreenSize(w, h);
        particles::g_particleSystem->injectSingleParticle(
            tc.type, tc.texIdx, tc.hue, tc.lit, tc.size, 50.0f);

        if (ensureTestFBO(w, h)) {
            bindTestFBO();
            glViewport(0, 0, w, h);
            glClearColor(0, 0, 0, 0);
            glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
            particles::g_particleSystem->renderOnly(
                particles::g_particleTextures->getTextureHandle());
            std::vector<uint8_t> px((size_t)w * h * 4);
            std::vector<uint16_t> depth((size_t)w * h);
            glPixelStorei(GL_PACK_ALIGNMENT, 1);
            glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
            glReadPixels(0, 0, w, h, GL_DEPTH_COMPONENT, GL_UNSIGNED_SHORT, depth.data());
            unbindTestFBO();

            PixelStats ps;
            analyzeFull(ps, px.data(), depth.data(), w, h);

            bool visible = (ps.nonZero > 50) && (ps.maxR + ps.maxG + ps.maxB > 15);
            bool pass = visible;
            bool isMeshType = (tc.type <= 3 || tc.type == 6 || tc.type == 7 || tc.type == 8);
            if (isMeshType && ps.isSquareShape) pass = false;

            auto& r = s_results[testIdx];
            r.tested = true;
            r.pass = pass;
            r.nonZero = ps.nonZero;
            r.distinctColors = ps.distinctColors;
            r.aspectRatio = ps.aspectRatio;
            r.isSquareShape = ps.isSquareShape;
            r.depthValues = ps.depthValues;
            r.depthRange = ps.depthRange;
            const char* verdict = pass ? "PASS" : "FAIL";
            dbgPrint("[%02d/%d] %-18s %s  nonZero=%.1f%% colors=%d depth=%dvals(%.4f)\n",
                     testIdx+1, s_numTests, tc.name, verdict,
                     ps.sampled>0 ? 100.0f*ps.nonZero/ps.sampled : 0,
                     ps.distinctColors, ps.depthValues, ps.depthRange);

            // 保存PNG
            std::vector<uint8_t> flipped((size_t)w * h * 4);
            for (int y = 0; y < h; y++)
                memcpy(&flipped[(size_t)(h-1-y)*w*4], &px[(size_t)y*w*4], w*4);
            char pngPath[256];
            snprintf(pngPath, sizeof(pngPath), "%s\\v11_%02d_%s.png",
                     testOutDir().c_str(), testIdx, tc.name);
            stbi_write_png(pngPath, w, h, 4, flipped.data(), w * 4);
        }
    }

    // 主窗口的粒子: 每帧注入到主屏幕尺寸
    // (主渲染循环会在renderToPixels中调用update+render, 我们已经注入了粒子)
    particles::g_particleSystem->setScreenSize(mainW, mainH);
    particles::g_particleSystem->injectSingleParticle(
        tc.type, tc.texIdx, tc.hue, tc.lit, tc.size, 0.0f);

    s_frameInTest++;
    if (s_frameInTest >= FRAMES_PER_TEST) {
        s_frameInTest = 0;
        s_idx++;
    }
}
