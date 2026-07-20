// ============================================================================
// test_runner.cpp — Auto-test v10: 变体级3D mesh验证
//
// 每种粒子类型的代表性变体单独渲染到FBO:
//   - 分析颜色、非零像素、包围盒、深宽比
//   - 深度缓冲分析确认3D mesh非平面
//   - 检查形状是否为方形面片(FAIL条件)
//
// 测试范围: 14种类型 × 每种2-3个变体 = ~40个测试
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
// 独立FBO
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
    // 深度缓冲
    glGenTextures(1, &s_testDepth);
    glBindTexture(GL_TEXTURE_2D, s_testDepth);
    glTexImage2D(GL_TEXTURE_2D, 0, 0x81A6, w, h, 0, GL_DEPTH_COMPONENT, GL_UNSIGNED_SHORT, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);

    pBind(GL_FRAMEBUFFER, s_testFBO);
    pFBO(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s_testTex, 0);
    pFBO(GL_FRAMEBUFFER, 0x8D00, GL_TEXTURE_2D, s_testDepth, 0); // GL_DEPTH_ATTACHMENT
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
    float cx, cy;
    float boundingBox;
    float aspectRatio;
    bool isSquareShape;
    int depthValues;
    float depthRange;
};

static void analyzeFull(PixelStats& pa, const uint8_t* px, const uint16_t* depth, int w, int h) {
    pa.nonZero = pa.sampled = 0;
    pa.maxR = pa.maxG = pa.maxB = 0;
    pa.distinctColors = 0;
    pa.cx = pa.cy = 0;
    pa.boundingBox = 0;
    pa.aspectRatio = 1.0f;
    pa.isSquareShape = false;
    pa.depthValues = 0;
    pa.depthRange = 0;
    bool hist[32*32*32] = {};
    double sx = 0, sy = 0;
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
                sx += x; sy += y;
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
        pa.cx = sx / pa.nonZero;
        pa.cy = sy / pa.nonZero;
        int bw = maxX - minX + 1, bh = maxY - minY + 1;
        pa.boundingBox = (float)(bw * bh) / (w * h);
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
    int type;       // ParticleType enum value
    int texIdx;     // texture slot in atlas
    float hue, lit, size;
    const char* name;
};

// 14种类型 × 代表性变体
static const TestCase s_tests[] = {
    // Leaf (type=0): 3种代表叶子 — 柳叶(细长), 枫叶(宽), 银杏(圆形)
    {0, 0,  90, 0.35f, 300, "Leaf-Willow"},
    {0, 1,  28, 0.45f, 300, "Leaf-Maple"},
    {0, 6,  50, 0.52f, 300, "Leaf-Ginkgo"},
    // Petal (type=1): 3种代表花瓣 — 玫瑰, 樱花, 玉兰
    {1, 11, 0,   0.50f, 280, "Petal-Rose"},
    {1, 12, 340, 0.72f, 280, "Petal-Sakura"},
    {1, 14, 290, 0.65f, 280, "Petal-Magnolia"},
    // Dandelion (type=2): 4种代表形态
    {2, 23, 60, 0.90f, 260, "Dand-SphereMed"},  // variant 0: 球形中绒毛+柄
    {2, 25, 60, 0.90f, 260, "Dand-DiscSparse"},  // variant 2: 盘形稀疏+柄
    {2, 26, 60, 0.90f, 260, "Dand-FanSeed"},     // variant 3: 伞形+种子
    {2, 28, 60, 0.90f, 260, "Dand-FanWide"},     // variant 5: 宽伞无种子
    // Paper (type=3)
    {3, 33, 40, 0.80f, 280, "Paper-0"},
    // Spark (type=4)
    {4, 43, 30, 0.60f, 100, "Spark-0"},
    // Firefly (type=5)
    {5, 53, 60, 0.80f, 60,  "Firefly-0"},
    // Snow (type=6)
    {6, 63, 0,  0.95f, 200, "Snow-0"},
    // Rain (type=7)
    {7, 73, 210,0.70f, 120, "Rain-0"},
    // Hail (type=8)
    {8, 83, 200,0.75f, 150, "Hail-0"},
    // Lightning (type=9)
    {9, 93, 260,0.90f, 200, "Lightning-0"},
    // Fire (type=10)
    {10,103, 25, 0.55f, 150, "Fire-0"},
    // Steam (type=11)
    {11,113, 0,  0.90f, 200, "Steam-0"},
    // Smoke (type=12)
    {12,123, 0,  0.30f, 200, "Smoke-0"},
    // Firework (type=13)
    {13,133, 0,  0.70f, 60,  "Firework-0"},
};
static const int s_numTests = sizeof(s_tests)/sizeof(s_tests[0]);

// ============================================================================
// 状态机
// ============================================================================
static const double TIMEOUT = 300.0;
static int s_phase = 0;
static double s_startTime = 0;
static int s_idx = 0;
struct TestResult {
    bool tested, pass;
    int nonZero, distinctColors;
    float aspectRatio, boundingBox;
    bool isSquareShape;
    int depthValues;
    float depthRange;
    char detail[256];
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

    // 看门狗: 停滞60秒自动退出
    if (s_idx != s_lastIdx) {
        s_lastIdx = s_idx;
        s_lastProgressTime = curTime;
    } else {
        if (curTime - s_lastProgressTime > 60.0) {
            dbgPrint("\n[测试] !!! 看门狗: 停滞60秒 !!!\n");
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
        dbgPrint("\n========== Auto-test v10: 变体级3D mesh验证 ==========\n");
        dbgPrint("[测试] %d个测试用例: 每种类型代表性变体, FBO颜色+深度分析\n", s_numTests);
        if (particles::g_particleTextures) {
            dbgPrint("[测试] atlas: handle=%u count=%d\n",
                     particles::g_particleTextures->getTextureHandle(),
                     particles::g_particleTextures->getAtlasCount());
        }
        s_phase = 1; s_idx = 0; return;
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
        v.shouldExit = true; s_phase = 99; return;
    }

    // Phase 1: 逐个渲染测试
    if (s_phase != 1) return;
    if (!particles::g_particleSystem || !particles::g_particleTextures) return;
    if (s_idx >= s_numTests) { s_phase = 2; return; }

    int testIdx = s_idx;
    const TestCase& tc = s_tests[testIdx];
    int w = 512, h = 512;
    if (!ensureTestFBO(w, h)) {
        s_results[testIdx].tested = true;
        s_results[testIdx].pass = false;
        snprintf(s_results[testIdx].detail, sizeof(s_results[testIdx].detail), "FBO fail");
        s_idx++; return;
    }

    particles::g_particleSystem->setScreenSize(w, h);

    // === 渲染1: 正面(pitch=0, posZ=0) ===
    particles::g_particleSystem->injectSingleParticle(tc.type, tc.texIdx, tc.hue, tc.lit, tc.size, 0.0f);
    bindTestFBO();
    glViewport(0, 0, w, h);
    glClearColor(0, 0, 0, 0);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    particles::g_particleSystem->renderOnly(
        particles::g_particleTextures->getTextureHandle());
    std::vector<uint8_t> px1((size_t)w * h * 4);
    std::vector<uint16_t> depth1((size_t)w * h);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, px1.data());
    glReadPixels(0, 0, w, h, GL_DEPTH_COMPONENT, GL_UNSIGNED_SHORT, depth1.data());
    unbindTestFBO();

    PixelStats ps1;
    analyzeFull(ps1, px1.data(), depth1.data(), w, h);

    // === 渲染2: posZ=50 (产生深度变化) ===
    particles::g_particleSystem->injectSingleParticle(tc.type, tc.texIdx, tc.hue, tc.lit, tc.size, 50.0f);
    bindTestFBO();
    glViewport(0, 0, w, h);
    glClearColor(0, 0, 0, 0);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    particles::g_particleSystem->renderOnly(
        particles::g_particleTextures->getTextureHandle());
    std::vector<uint8_t> px2((size_t)w * h * 4);
    std::vector<uint16_t> depth2((size_t)w * h);
    glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, px2.data());
    glReadPixels(0, 0, w, h, GL_DEPTH_COMPONENT, GL_UNSIGNED_SHORT, depth2.data());
    unbindTestFBO();

    PixelStats ps2;
    analyzeFull(ps2, px2.data(), depth2.data(), w, h);

    // 判定
    bool visible = (ps1.nonZero > 100) && (ps1.maxR + ps1.maxG + ps1.maxB > 20);
    bool pass = visible;
    bool isMeshType = (tc.type <= 3 || tc.type == 6 || tc.type == 7 || tc.type == 8);
    if (isMeshType && ps1.isSquareShape) pass = false;

    auto& r = s_results[testIdx];
    r.tested = true;
    r.pass = pass;
    r.nonZero = ps1.nonZero;
    r.distinctColors = ps1.distinctColors;
    r.aspectRatio = ps1.aspectRatio;
    r.boundingBox = ps1.boundingBox;
    r.isSquareShape = ps1.isSquareShape;
    r.depthValues = ps2.depthValues;
    r.depthRange = ps2.depthRange;
    const char* verdict = pass ? "PASS" : "FAIL";
    const char* shapeWarn = ps1.isSquareShape ? " [SQUARE!]" : "";
    snprintf(r.detail, sizeof(r.detail),
             "nonZero=%.1f%% colors=%d max=(%d,%d,%d) bbox=%.1f%% aspect=%.2f%s depth=%dvals(%.4f)",
             ps1.sampled>0 ? 100.0f*ps1.nonZero/ps1.sampled : 0,
             ps1.distinctColors, ps1.maxR, ps1.maxG, ps1.maxB,
             ps1.boundingBox*100, ps1.aspectRatio, shapeWarn, ps2.depthValues, ps2.depthRange);
    dbgPrint("[%02d/%d] %-18s %s  %s\n",
             testIdx+1, s_numTests, tc.name, verdict, r.detail);

    // 保存正面渲染PNG
    std::vector<uint8_t> flipped((size_t)w * h * 4);
    for (int y = 0; y < h; y++)
        memcpy(&flipped[(size_t)(h-1-y)*w*4], &px1[(size_t)y*w*4], w*4);
    char pngPath[256];
    snprintf(pngPath, sizeof(pngPath), "%s\\v10_%02d_%s.png",
             testOutDir().c_str(), testIdx, tc.name);
    stbi_write_png(pngPath, w, h, 4, flipped.data(), w * 4);

    s_idx++;
}
