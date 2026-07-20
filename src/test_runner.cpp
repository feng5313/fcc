// ============================================================================
// test_runner.cpp — Auto-test v12: 极速单粒子验证
//
// 不依赖图片加载, 不等待主窗口渲染:
//   - 代码内创建黑色512x512 FBO
//   - 每个粒子: 注入→renderOnly→glReadPixels→分析→PNG保存
//   - 每个粒子耗时<20ms
//   - 测试范围: 14种类型 × 代表性变体 = 21个测试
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

void setTestRunnerGLContext(GLFWwindow* ctx) { s_glCtx = ctx; }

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
#ifndef GL_DEPTH_COMPONENT
#define GL_DEPTH_COMPONENT 0x1902
#endif
#ifndef GL_UNSIGNED_SHORT
#define GL_UNSIGNED_SHORT 0x1403
#endif
#ifndef GL_DEPTH_BUFFER_BIT
#define GL_DEPTH_BUFFER_BIT 0x00000100
#endif

static unsigned int s_fbo = 0, s_colorTex = 0, s_depthTex = 0;

static bool ensureFBO(int w, int h) {
    if (s_fbo && s_colorTex) return true;
    auto pGen = (void(*)(int,unsigned int*))glfwGetProcAddress("glGenFramebuffers");
    auto pBind = (void(*)(unsigned int,unsigned int))glfwGetProcAddress("glBindFramebuffer");
    auto pFBO = (void(*)(unsigned int,unsigned int,unsigned int,unsigned int,int))glfwGetProcAddress("glFramebufferTexture2D");
    if (!pGen || !pBind || !pFBO) return false;
    pGen(1, &s_fbo);
    glGenTextures(1, &s_colorTex);
    glBindTexture(GL_TEXTURE_2D, s_colorTex);
    glTexImage2D(GL_TEXTURE_2D, 0, 0x8058, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glGenTextures(1, &s_depthTex);
    glBindTexture(GL_TEXTURE_2D, s_depthTex);
    glTexImage2D(GL_TEXTURE_2D, 0, 0x81A6, w, h, 0, GL_DEPTH_COMPONENT, GL_UNSIGNED_SHORT, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    pBind(GL_FRAMEBUFFER, s_fbo);
    pFBO(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s_colorTex, 0);
    pFBO(GL_FRAMEBUFFER, 0x8D00, GL_TEXTURE_2D, s_depthTex, 0);
    pBind(GL_FRAMEBUFFER, 0);
    return true;
}

// ============================================================================
// 像素分析
// ============================================================================
struct Stats {
    int nonZero, maxR, maxG, maxB, colors;
    float aspect;
    bool square;
    int depthVals;
    float depthRange;
};

static void analyze(Stats& s, const uint8_t* px, const uint16_t* depth, int w, int h) {
    s.nonZero=s.maxR=s.maxG=s.maxB=s.colors=0;
    s.aspect=1.0f; s.square=false; s.depthVals=0; s.depthRange=0;
    bool hist[4096]={}; int minX=w,minY=h,maxX=0,maxY=0;
    bool dh[256]={}; int mind=65535,maxd=0;
    int corners[4]={0,0,0,0};
    for(int y=0;y<h;y++) for(int x=0;x<w;x++){
        int i=(y*w+x)*4;
        int r=px[i],g=px[i+1],b=px[i+2];
        if(r>3||g>3||b>3){
            s.nonZero++;
            if(r>s.maxR)s.maxR=r; if(g>s.maxG)s.maxG=g; if(b>s.maxB)s.maxB=b;
            if(x<minX)minX=x; if(x>maxX)maxX=x; if(y<minY)minY=y; if(y>maxY)maxY=y;
            if(r+g+b>20){int k=(r>>5)*64+(g>>5)*8+(b>>5); if(k<4096&&!hist[k]){hist[k]=true;s.colors++;}}
            if(x<16&&y<16)corners[0]++; if(x>=w-16&&y<16)corners[1]++;
            if(x<16&&y>=h-16)corners[2]++; if(x>=w-16&&y>=h-16)corners[3]++;
            if(depth){uint16_t d=depth[y*w+x]; if(d>0&&d<65535){int db=d>>8; if(!dh[db]){dh[db]=true;s.depthVals++;} if(d<mind)mind=d; if(d>maxd)maxd=d;}}
        }
    }
    if(s.nonZero>0){
        int bw=maxX-minX+1,bh=maxY-minY+1;
        s.aspect=bh>0?(float)bw/bh:1.0f;
        int fc=0; for(int c=0;c<4;c++) if(corners[c]>30) fc++;
        s.square=(fc>=2);
        if(s.depthVals>0) s.depthRange=(float)(maxd-mind)/65535.0f;
    }
}

// ============================================================================
// 测试用例
// ============================================================================
struct TC { int type; int texIdx; float hue,lit,size; const char* name; };
static const TC s_tests[]={
    {0,0,90,0.35f,300,"Leaf-Willow"}, {0,1,28,0.45f,300,"Leaf-Maple"}, {0,6,50,0.52f,300,"Leaf-Ginkgo"},
    {1,11,0,0.50f,280,"Petal-Rose"}, {1,12,340,0.72f,280,"Petal-Sakura"}, {1,14,290,0.65f,280,"Petal-Magnolia"},
    {2,23,60,0.90f,260,"Dand-Sphere"}, {2,25,60,0.90f,260,"Dand-Disc"}, {2,26,60,0.90f,260,"Dand-FanSeed"}, {2,28,60,0.90f,260,"Dand-FanWide"},
    {3,33,40,0.80f,280,"Paper"},
    {4,43,30,0.60f,100,"Spark"}, {5,53,60,0.80f,60,"Firefly"},
    {6,63,0,0.95f,200,"Snow"}, {7,73,210,0.70f,120,"Rain"}, {8,83,200,0.75f,150,"Hail"},
    {9,93,260,0.90f,200,"Lightning"}, {10,103,25,0.55f,150,"Fire"},
    {11,113,0,0.90f,200,"Steam"}, {12,123,0,0.30f,200,"Smoke"}, {13,133,0,0.70f,60,"Firework"},
};
static const int s_numTests=sizeof(s_tests)/sizeof(s_tests[0]);

// ============================================================================
// 状态机: 一帧完成所有测试
// ============================================================================
static int s_phase=0;
static double s_t0=0;

struct R { bool pass; int nz,colors; float aspect; bool sq; int dv; float dr; };
static R s_res[32];
static int s_pass=0, s_fail=0;

void runAutoTest(double curTime) {
    if(!s_autoTest) return;
    if(s_glCtx) glfwMakeContextCurrent(s_glCtx);
    auto& v=g_viewer;

    if(s_phase==0){
        // 等待GL资源就绪 (不等待图片!)
        if(!particles::g_particleSystem||!particles::g_particleTextures) return;
        if(!particles::g_particleSystem->isReady()) return;
        s_t0=curTime;
        dbgPrint("\n========== Auto-test v12: 极速单粒子验证 ==========\n");
        dbgPrint("[测试] %d个用例, 黑色512x512 FBO, 每例<20ms\n", s_numTests);
        s_phase=1;
    }

    if(s_phase!=1) return;

    int w=512,h=512;
    if(!ensureFBO(w,h)){
        dbgPrint("[测试] FBO创建失败!\n");
        v.shouldExit=true; return;
    }

    auto pBind=(void(*)(unsigned int,unsigned int))glfwGetProcAddress("glBindFramebuffer");

    // 逐个测试: 注入→渲染→分析→保存PNG
    for(int i=0;i<s_numTests;i++){
        const TC& tc=s_tests[i];

        // 注入粒子(posZ=50产生深度变化)
        particles::g_particleSystem->setScreenSize(w,h);
        particles::g_particleSystem->injectSingleParticle(tc.type,tc.texIdx,tc.hue,tc.lit,tc.size,50.0f);

        // 渲染到FBO
        pBind(GL_FRAMEBUFFER,s_fbo);
        glViewport(0,0,w,h);
        glClearColor(0,0,0,0);
        glClear(GL_COLOR_BUFFER_BIT|GL_DEPTH_BUFFER_BIT);
        particles::g_particleSystem->renderOnly(
            particles::g_particleTextures->getTextureHandle());

        // 读回像素
        std::vector<uint8_t> px((size_t)w*h*4);
        std::vector<uint16_t> dep((size_t)w*h);
        glPixelStorei(GL_PACK_ALIGNMENT,1);
        glReadPixels(0,0,w,h,GL_RGBA,GL_UNSIGNED_BYTE,px.data());
        glReadPixels(0,0,w,h,GL_DEPTH_COMPONENT,GL_UNSIGNED_SHORT,dep.data());
        pBind(GL_FRAMEBUFFER,0);

        // 分析
        Stats st;
        analyze(st,px.data(),dep.data(),w,h);

        bool vis=(st.nonZero>50)&&(st.maxR+st.maxG+st.maxB>15);
        bool pass=vis;
        bool mesh=(tc.type<=3||tc.type==6||tc.type==7||tc.type==8);
        if(mesh&&st.square) pass=false;

        s_res[i].pass=pass; s_res[i].nz=st.nonZero; s_res[i].colors=st.colors;
        s_res[i].aspect=st.aspect; s_res[i].sq=st.square;
        s_res[i].dv=st.depthVals; s_res[i].dr=st.depthRange;

        const char* md=st.depthVals>3?"3D":"flat";
        dbgPrint("[%02d/%d] %-16s %s  nz=%.1f%% colors=%d depth=%d(%.4f) %s\n",
                 i+1,s_numTests,tc.name,pass?"PASS":"FAIL",
                 100.0f*st.nonZero/(w*h),st.colors,st.depthVals,st.depthRange,md);

        // 保存PNG
        std::vector<uint8_t> flip((size_t)w*h*4);
        for(int y=0;y<h;y++) memcpy(&flip[(size_t)(h-1-y)*w*4],&px[(size_t)y*w*4],w*4);
        char path[256];
        snprintf(path,sizeof(path),"%s\\v12_%02d_%s.png",testOutDir().c_str(),i,tc.name);
        stbi_write_png(path,w,h,4,flip.data(),w*4);

        if(pass) s_pass++; else s_fail++;
    }

    double dt=curTime-s_t0;
    dbgPrint("\n========== 测试结果汇总 ==========\n");
    for(int i=0;i<s_numTests;i++){
        const TC&tc=s_tests[i];
        const R&r=s_res[i];
        dbgPrint("  [%02d] %-16s %s  nz=%d colors=%d aspect=%.2f %s depth=%d(%.4f)\n",
                 i,tc.name,r.pass?"PASS":"FAIL",r.nz,r.colors,r.aspect,
                 r.sq?"SQUARE!":"",r.dv,r.dr);
    }
    dbgPrint("\n总计: %d PASS, %d FAIL / %d (%.0fms)\n",s_pass,s_fail,s_numTests,dt*1000);
    fflush(stderr);
    v.shouldExit=true; s_phase=99;
}
