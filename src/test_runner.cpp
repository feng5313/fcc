// ============================================================================
// test_runner.cpp — Auto-test v7: 全量146张贴图逐个静态正面单粒子验证
//
// 核心方法: 对图集中全部146个贴图槽位 (14种类型×10变体 + 6静态),
// 逐个注入为正面朝向(pitch=0, roll=0)的单粒子, 在独立FBO中渲染,
// 保存为PNG静态图片并做像素分析验证.
//
// 测试流程:
//   Phase 0: 等待图片加载 → 保存atlas参考图
//   Phase 1: 逐个渲染146张贴图的静态正面单粒子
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
    float cx, cy; // 非零像素的质心
};

static void analyzeFull(PixelStats& pa, const uint8_t* px, int w, int h) {
    pa.nonZero = pa.sampled = 0;
    pa.maxR = pa.maxG = pa.maxB = pa.maxA = 0;
    pa.distinctColors = 0;
    pa.cx = pa.cy = 0;
    bool hist[32*32*32] = {};
    double sx = 0, sy = 0;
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
                if (r+g+b > 20) {
                    int ri=r>>3, gi=g>>3, bi=b>>3;
                    int idx=ri*1024+gi*32+bi;
                    if(idx>=0&&idx<32768&&!hist[idx]){hist[idx]=true;pa.distinctColors++;}
                }
            }
        }
    }
    if (pa.nonZero > 0) { pa.cx = sx / pa.nonZero; pa.cy = sy / pa.nonZero; }
}

// ============================================================================
// 146个测试项定义 — 全量覆盖所有贴图槽位
// ============================================================================
struct TexTest {
    int slot;       // 图集槽位 (0-148)
    int type;       // 粒子类型 (0-13)
    const char* typeName;
    const char* variantName; // 真实名称或变体编号
    float hue, lightness, size;
};

// 树叶真实名称 (11种)
static const char* s_leafNames[11] = {
    "Willow","Maple","Camphor","Bamboo","Sycamore","Ivy",
    "Ginkgo","Mulberry","Cherry","Oak","Birch"
};
// 花瓣真实名称 (12种)
static const char* s_petalNames[12] = {
    "Rose","CherryBlossom","Peach","Magnolia","Jasmine","SpiderLily",
    "Chrysanthemum","Hyacinth","EveningPrimrose","Camellia","PlumBlossom","Wintersweet"
};
static const char* s_typeNames[14] = {
    "Leaf","Petal","Dandelion","Paper","Spark","Firefly","Snow",
    "Rain","Hail","Lightning","Fire","Steam","Smoke","Firework"
};

static TexTest s_tests[160];
static int s_testCount = 0;

// 每种粒子类型的slot范围定义
struct TypeRange { int type; const char* typeName; int baseSlot; int count; float hue, lightness, size; };
static const TypeRange s_ranges[] = {
    {0,"Leaf",      0, 11,  90, 0.35f, 300},
    {1,"Petal",    11, 12, 340, 0.65f, 280},
    {2,"Dandelion",23, 10,  60, 0.90f, 260},
    {3,"Paper",    33, 10,  40, 0.80f, 280},
    {4,"Spark",    43, 10,  30, 0.60f, 300},
    {5,"Firefly",  53, 10,  60, 0.80f, 300},
    {6,"Snow",     63, 10,   0, 0.95f, 300},
    {7,"Rain",     73, 10, 210, 0.70f, 300},
    {8,"Hail",     83, 10, 200, 0.75f, 300},
    {9,"Lightning",93, 10, 260, 0.90f, 300},
    {10,"Fire",   103, 10,  25, 0.55f, 300},
    {11,"Steam",  113, 10,   0, 0.90f, 300},
    {12,"Smoke",  123, 10,   0, 0.30f, 300},
    {13,"Firework",133, 10,  0, 0.70f, 300},
};

static void buildTestTable() {
    s_testCount = 0;
    for (int r = 0; r < 14; r++) {
        const TypeRange& tr = s_ranges[r];
        for (int v = 0; v < tr.count; v++) {
            int slot = tr.baseSlot + v;
            s_tests[s_testCount].slot = slot;
            s_tests[s_testCount].type = tr.type;
            s_tests[s_testCount].typeName = tr.typeName;
            s_tests[s_testCount].hue = tr.hue;
            s_tests[s_testCount].lightness = tr.lightness;
            s_tests[s_testCount].size = tr.size;
            // 真实名称
            if (tr.type == 0 && v < 11) s_tests[s_testCount].variantName = s_leafNames[v];
            else if (tr.type == 1 && v < 12) s_tests[s_testCount].variantName = s_petalNames[v];
            else {
                static char vbuf[14][16][32];
                snprintf(vbuf[r][v], sizeof(vbuf[r][v]), "V%d", v);
                s_tests[s_testCount].variantName = vbuf[r][v];
            }
            s_testCount++;
        }
    }
    // 6个静态槽位 (TEX_LASER=143..)
    static const char* s_staticNames[6] = {"Laser","Ink","Water","Frost","Crack","Perlin"};
    static const int s_staticTypes[6] = {9, 4, 7, 6, 8, 6};
    static const int s_staticBase[6] = {143,144,145,146,147,148};
    for (int i = 0; i < 6; i++) {
        s_tests[s_testCount].slot = s_staticBase[i];
        s_tests[s_testCount].type = s_staticTypes[i];
        s_tests[s_testCount].typeName = "Static";
        s_tests[s_testCount].variantName = s_staticNames[i];
        const TypeRange& tr = s_ranges[s_staticTypes[i]];
        s_tests[s_testCount].hue = tr.hue;
        s_tests[s_testCount].lightness = tr.lightness;
        s_tests[s_testCount].size = tr.size;
        s_testCount++;
    }
}

// ============================================================================
// 状态机
// ============================================================================
static const double TIMEOUT = 600.0;
static int s_phase = 0;
static double s_startTime = 0;
static int s_idx = 0;
struct TestResult {
    bool tested, pass;
    int nonZero, sampled, distinctColors;
    int maxR, maxG, maxB;
    float cx, cy;
    char detail[128];
};
static TestResult s_results[146];
static int s_passCount = 0, s_failCount = 0;
static double s_lastProgressTime = 0; // 看门狗: 上次进度推进时间
static int s_lastIdx = -1;           // 看门狗: 上次处理索引
static int s_stallCount = 0;         // 看门狗: 停滞计数

void runAutoTest(double curTime) {
    if (!s_autoTest) return;
    // DX11后端: 粒子GPU资源在隐藏OpenGL上下文中创建, 必须切换到该上下文
    if (s_glCtx) glfwMakeContextCurrent(s_glCtx);
    auto& v = g_viewer;
    if (s_startTime == 0) { s_startTime = curTime; s_lastProgressTime = curTime; }
    double elapsed = curTime - s_startTime;

    // === 看门狗: 如果同一索引停滞超过60秒, 强制退出 ===
    if (s_idx != s_lastIdx) {
        s_lastIdx = s_idx;
        s_lastProgressTime = curTime;
        s_stallCount = 0;
    } else {
        s_stallCount++;
        if (curTime - s_lastProgressTime > 60.0) {
            dbgPrint("\n[测试] !!! 看门狗触发: 测试停滞60秒, 强制退出 !!!\n");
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
        dbgPrint("\n========== Auto-test v7: 全量贴图静态正面验证 ==========\n");
        buildTestTable();
        dbgPrint("[测试] 共 %d 个贴图槽位 (14类型×10变体 + 6静态)\n", s_testCount);
        if (particles::g_particleTextures) {
            dbgPrint("[测试] atlas: handle=%u count=%d\n",
                     particles::g_particleTextures->getTextureHandle(),
                     particles::g_particleTextures->getAtlasCount());
            // 保存atlas参考图
            particles::g_particleTextures->saveAtlasPNGs(testOutDir().c_str());
        }
        s_phase = 1; s_idx = 0; return;
    }

    // Phase 2: 汇总
    if (s_phase == 2) {
        dbgPrint("\n========== 测试结果汇总 ==========\n");
        int typePass[14] = {}, typeTotal[14] = {};
        int staticPass = 0, staticTotal = 0;
        for (int i = 0; i < s_testCount; i++) {
            auto& r = s_results[i];
            if (!r.tested) continue;
            if (i < 140) {
                int t = s_tests[i].type;
                typeTotal[t]++;
                if (r.pass) { typePass[t]++; s_passCount++; }
                else s_failCount++;
            } else {
                staticTotal++;
                if (r.pass) { staticPass++; s_passCount++; }
                else s_failCount++;
            }
        }
        for (int t = 0; t < 14; t++) {
            dbgPrint("  %-12s: %d/%d %s\n", s_typeNames[t], typePass[t], typeTotal[t],
                     typePass[t]==typeTotal[t]?"OK":"**FAIL**");
        }
        dbgPrint("  %-12s: %d/%d %s\n", "Static", staticPass, staticTotal,
                 staticPass==staticTotal?"OK":"**FAIL**");
        // 列出所有FAIL项
        int failShown = 0;
        for (int i = 0; i < s_testCount && failShown < 20; i++) {
            if (s_results[i].tested && !s_results[i].pass) {
                dbgPrint("  FAIL [%03d] %s_%s: %s\n", s_tests[i].slot,
                         s_tests[i].typeName, s_tests[i].variantName, s_results[i].detail);
                failShown++;
            }
        }
        dbgPrint("\n总计: %d PASS, %d FAIL / %d (%.0fs)\n",
                 s_passCount, s_failCount, s_testCount, elapsed);
        fflush(stderr);
        v.shouldExit = true; s_phase = 99; return;
    }

    // Phase 1: 逐个渲染
    if (s_phase != 1) return;
    if (!particles::g_particleSystem || !particles::g_particleTextures) return;
    if (s_idx >= s_testCount) { s_phase = 2; return; }

    const TexTest& tt = s_tests[s_idx];
    int w = 512, h = 512;
    if (!ensureTestFBO(w, h)) {
        s_results[s_idx].tested = true;
        s_results[s_idx].pass = false;
        snprintf(s_results[s_idx].detail, sizeof(s_results[s_idx].detail), "FBO fail");
        s_idx++; return;
    }

    // 注入单粒子
    particles::g_particleSystem->setScreenSize(w, h);
    particles::g_particleSystem->injectSingleParticle(
        tt.type, tt.slot, tt.hue, tt.lightness, tt.size);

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

    // 分析
    PixelStats ps;
    analyzeFull(ps, px.data(), w, h);
    float nonZeroPct = ps.sampled > 0 ? (100.0f * ps.nonZero / ps.sampled) : 0;
    bool pass = (ps.nonZero > 50) && (ps.maxR + ps.maxG + ps.maxB > 20);
    // 质心偏移检测 (粒子应大致居中)
    float offCx = ps.nonZero > 0 ? fabsf(ps.cx - w * 0.5f) / w : 0;
    float offCy = ps.nonZero > 0 ? fabsf(ps.cy - h * 0.5f) / h : 0;
    bool centered = (offCx < 0.2f && offCy < 0.2f);

    auto& r = s_results[s_idx];
    r.tested = true;
    r.pass = pass;
    r.nonZero = ps.nonZero;
    r.sampled = ps.sampled;
    r.distinctColors = ps.distinctColors;
    r.maxR = ps.maxR; r.maxG = ps.maxG; r.maxB = ps.maxB;
    r.cx = ps.cx; r.cy = ps.cy;
    snprintf(r.detail, sizeof(r.detail),
             "nonZero=%.1f%% colors=%d max=(%d,%d,%d) center=(%.0f,%.0f)%s",
             nonZeroPct, ps.distinctColors, ps.maxR, ps.maxG, ps.maxB,
             ps.cx, ps.cy, centered?"":" OFF-CENTER");

    dbgPrint("[%03d/%03d] %s_%s  %s  %s\n",
             s_idx + 1, s_testCount, tt.typeName, tt.variantName,
             pass ? "PASS" : "FAIL", r.detail);

    // 保存PNG (Y翻转: GL bottom-to-top → top-to-bottom)
    std::vector<uint8_t> flipped((size_t)w * h * 4);
    for (int y = 0; y < h; y++) {
        memcpy(&flipped[(size_t)(h-1-y)*w*4], &px[(size_t)y*w*4], w*4);
    }
    char pngPath[256];
    snprintf(pngPath, sizeof(pngPath), "%s\\tex_%03d_%s_%s.png",
             testOutDir().c_str(), tt.slot, tt.typeName, tt.variantName);
    stbi_write_png(pngPath, w, h, 4, flipped.data(), w * 4);

    s_idx++;
}

