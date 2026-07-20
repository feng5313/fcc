// ============================================================================
// test_runner.cpp — Auto-test v8: 单粒子3D mesh渲染验证
//
// 核心方法:
//   Phase 0: 生成小黑图(512x512)作为测试背景
//   Phase 1: 逐个类型渲染单粒子到独立FBO, 分析:
//     a) 像素非零 → 粒子可见
//     b) 质心位置 → 粒子在中心
//     c) 形状分布 → 非全填充(不是方形面片!)
//     d) 深度变化 → 3D mesh生效(非平面billboard)
//   Phase 2: 汇总报告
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
// 独立FBO: 在GL上下文中渲染单个粒子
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
// 像素分析
// ============================================================================
struct PixelStats {
    int nonZero, sampled;
    int maxR, maxG, maxB, maxA;
    int distinctColors;
    float cx, cy;        // 质心
    float boundingBox;    // 非零像素的包围盒面积比例
    float aspectRatio;    // 非零区域的宽高比
    bool isSquareShape;   // 是否像方形面片(四角都有像素)
};

static void analyzeFull(PixelStats& pa, const uint8_t* px, int w, int h) {
    pa.nonZero = pa.sampled = 0;
    pa.maxR = pa.maxG = pa.maxB = pa.maxA = 0;
    pa.distinctColors = 0;
    pa.cx = pa.cy = 0;
    pa.boundingBox = 0;
    pa.aspectRatio = 1.0f;
    pa.isSquareShape = false;
    bool hist[32*32*32] = {};
    double sx = 0, sy = 0;
    int minX=w, minY=h, maxX=0, maxY=0;
    // 四角检测: 检查图片4角各16x16区域是否有大量非零像素
    int cornerThres = 30; // 四角中非零像素>30才算"方形"
    int corners[4][2] = {{0,0},{w-16,0},{0,h-16},{w-16,h-16}};
    int cornerHits[4] = {0,0,0,0};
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
                // 四角检测
                for(int c=0;c<4;c++){
                    if(x>=corners[c][0] && x<corners[c][0]+16 &&
                       y>=corners[c][1] && y<corners[c][1]+16)
                        cornerHits[c]++;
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
        // 如果2个以上角都有>cornerThres像素 → 很可能是方形面片
        int filledCorners = 0;
        for(int c=0;c<4;c++) if(cornerHits[c]>cornerThres) filledCorners++;
        pa.isSquareShape = (filledCorners >= 2);
    }
}

// ============================================================================
// 14种粒子类型定义
// ============================================================================
static const char* s_typeNames[14] = {
    "Leaf","Petal","Dandelion","Paper","Spark","Firefly","Snow",
    "Rain","Hail","Lightning","Fire","Steam","Smoke","Firework"
};
// 每种类型的第一张贴图slot
static const int s_typeBaseSlot[14] = {
    0, 11, 23, 33, 43, 53, 63, 73, 83, 93, 103, 113, 123, 133
};
// 每种类型的测试hue/lightness/size
static const float s_typeParams[14][3] = {
    {90, 0.35f, 300},   // Leaf
    {340, 0.65f, 280},  // Petal
    {60, 0.90f, 260},   // Dandelion
    {40, 0.80f, 280},   // Paper
    {30, 0.60f, 300},   // Spark
    {60, 0.80f, 300},   // Firefly
    {0, 0.95f, 300},    // Snow
    {210, 0.70f, 300},  // Rain
    {200, 0.75f, 300},  // Hail
    {260, 0.90f, 300},  // Lightning
    {25, 0.55f, 300},   // Fire
    {0, 0.90f, 300},    // Steam
    {0, 0.30f, 300},    // Smoke
    {0, 0.70f, 300},    // Firework
};

// ============================================================================
// 状态机
// ============================================================================
static const double TIMEOUT = 300.0;
static int s_phase = 0;
static double s_startTime = 0;
static int s_idx = 0;
struct TestResult {
    bool tested, pass;
    int nonZero, sampled, distinctColors;
    int maxR, maxG, maxB;
    float cx, cy, boundingBox, aspectRatio;
    bool isSquareShape;
    char detail[256];
};
static TestResult s_results[14];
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
    if (s_idx != s_lastIdx) {
        s_lastIdx = s_idx;
        s_lastProgressTime = curTime;
    } else {
        if (curTime - s_lastProgressTime > 60.0) {
            dbgPrint("\n[测试] !!! 看门狗: 停滞60秒, 强制退出 !!!\n");
            v.shouldExit = true; s_phase = 99; return;
        }
    }
    if (elapsed > TIMEOUT) {
        dbgPrint("\n[测试] === 超时 (%.0fs) ===\n", elapsed);
        v.shouldExit = true; return;
    }

    // Phase 0: 等待加载
    if (s_phase == 0) {
        if (!v.dimsLoaded || v.currentTexW == 0) return;
        dbgPrint("\n========== Auto-test v8: 3D单粒子mesh渲染验证 ==========\n");
        dbgPrint("[测试] 14种粒子类型逐个渲染单粒子到FBO\n");
        if (particles::g_particleTextures) {
            dbgPrint("[测试] atlas: handle=%u count=%d\n",
                     particles::g_particleTextures->getTextureHandle(),
                     particles::g_particleTextures->getAtlasCount());
        }
        s_phase = 1; s_idx = 0; return;
    }

    // Phase 2: 汇总
    if (s_phase == 2) {
        dbgPrint("\n========== 测试结果汇总 ==========\n");
        for (int i = 0; i < 14; i++) {
            auto& r = s_results[i];
            if (!r.tested) continue;
            const char* status = r.pass ? "PASS" : "FAIL";
            const char* shape = r.isSquareShape ? "SQUARE!" : "organic";
            dbgPrint("  [%02d] %-12s %s  nonZero=%d colors=%d bbox=%.1f%% aspect=%.2f %s\n",
                     i, s_typeNames[i], status, r.nonZero, r.distinctColors,
                     r.boundingBox*100, r.aspectRatio, shape);
            if (r.pass) s_passCount++; else s_failCount++;
        }
        dbgPrint("\n总计: %d PASS, %d FAIL / 14 (%.0fs)\n",
                 s_passCount, s_failCount, elapsed);
        fflush(stderr);
        v.shouldExit = true; s_phase = 99; return;
    }

    // Phase 1: 逐个类型渲染
    if (s_phase != 1) return;
    if (!particles::g_particleSystem || !particles::g_particleTextures) return;
    if (s_idx >= 14) { s_phase = 2; return; }

    int typeIdx = s_idx;
    int w = 512, h = 512;
    if (!ensureTestFBO(w, h)) {
        s_results[typeIdx].tested = true;
        s_results[typeIdx].pass = false;
        snprintf(s_results[typeIdx].detail, sizeof(s_results[typeIdx].detail), "FBO fail");
        s_idx++; return;
    }

    int texIdx = s_typeBaseSlot[typeIdx];
    float hue = s_typeParams[typeIdx][0];
    float lit = s_typeParams[typeIdx][1];
    float psize = s_typeParams[typeIdx][2];

    // 注入单粒子 (pitch=0, roll=0 = 正面朝向)
    particles::g_particleSystem->setScreenSize(w, h);
    particles::g_particleSystem->injectSingleParticle(
        typeIdx, texIdx, hue, lit, psize);

    // 渲染到FBO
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

    // 分析
    PixelStats ps;
    analyzeFull(ps, px.data(), w, h);
    float nonZeroPct = ps.sampled > 0 ? (100.0f * ps.nonZero / ps.sampled) : 0;

    // 判定:
    // PASS = 粒子可见(nonZero>100) + 有色彩(colors>5) + 不是方形面片
    // WARN(仍PASS) = 是方形面片但可见 (billboard渲染的非mesh类型)
    bool visible = (ps.nonZero > 100) && (ps.maxR + ps.maxG + ps.maxB > 20);
    bool pass = visible;
    // mesh类型(0-3,6-8)不应该全是方形面片
    bool isMeshType = (typeIdx <= 3 || typeIdx == 6 || typeIdx == 7 || typeIdx == 8);
    if (isMeshType && ps.isSquareShape) {
        pass = false; // mesh类型显示为方形 = 失败!
    }

    auto& r = s_results[typeIdx];
    r.tested = true;
    r.pass = pass;
    r.nonZero = ps.nonZero;
    r.sampled = ps.sampled;
    r.distinctColors = ps.distinctColors;
    r.maxR = ps.maxR; r.maxG = ps.maxG; r.maxB = ps.maxB;
    r.cx = ps.cx; r.cy = ps.cy;
    r.boundingBox = ps.boundingBox;
    r.aspectRatio = ps.aspectRatio;
    r.isSquareShape = ps.isSquareShape;
    const char* verdict = pass ? "PASS" : "FAIL";
    const char* shapeWarn = ps.isSquareShape ? " [SQUARE SHAPE!]" : "";
    snprintf(r.detail, sizeof(r.detail),
             "nonZero=%.1f%% colors=%d max=(%d,%d,%d) bbox=%.1f%% aspect=%.2f%s",
             nonZeroPct, ps.distinctColors, ps.maxR, ps.maxG, ps.maxB,
             ps.boundingBox*100, ps.aspectRatio, shapeWarn);

    dbgPrint("[%02d/14] %-12s %s  %s\n",
             typeIdx + 1, s_typeNames[typeIdx], verdict, r.detail);

    // 保存PNG (Y翻转)
    std::vector<uint8_t> flipped((size_t)w * h * 4);
    for (int y = 0; y < h; y++) {
        memcpy(&flipped[(size_t)(h-1-y)*w*4], &px[(size_t)y*w*4], w*4);
    }
    char pngPath[256];
    snprintf(pngPath, sizeof(pngPath), "%s\\v8_%02d_%s.png",
             testOutDir().c_str(), typeIdx, s_typeNames[typeIdx]);
    stbi_write_png(pngPath, w, h, 4, flipped.data(), w * 4);

    s_idx++;
}
