// ============================================================================
// fcc — GL 工具函数实现：FBO + PBO 管理
// ============================================================================
#include "gl_helpers.h"
#include "log.h"

#include <cstdlib>
#include <cstring>

#ifdef FCC_USE_DX11
// ============================================================================
// DX11 模式：空壳实现（DX11 用 swapchain，不需要 FBO/PBO）
// ============================================================================
int g_fboW = 0;
int g_fboH = 0;
unsigned char* g_pixelBuffer = nullptr;
int g_maxTextureSize = 16384;  // D3D11 通常支持 16384

void initFBOFuncs() {}
bool ensureFBO(int w, int h) {
    // DX11 模式：g_pixelBuffer 分配（测试截图用）
    if (!g_pixelBuffer || g_fboW != w || g_fboH != h) {
        delete[] g_pixelBuffer;
        g_pixelBuffer = new unsigned char[w * h * 4];
        g_fboW = w; g_fboH = h;
    }
    return true;
}

#else
// ============================================================================
// OpenGL 模式：完整 FBO + PBO 实现
// ============================================================================

// 封装 imgui 的 GL 加载器（提供 glGenTextures, glDeleteTextures 等）
#include "imgui_impl_opengl3_loader.h"

// ============================================================================
// FBO 的 GL 常量（imgui 加载器未提供）
// ============================================================================
#ifndef GL_FRAMEBUFFER
#define GL_FRAMEBUFFER          0x8D40
#endif
#ifndef GL_COLOR_ATTACHMENT0
#define GL_COLOR_ATTACHMENT0    0x8CE0
#endif
#ifndef GL_FRAMEBUFFER_COMPLETE
#define GL_FRAMEBUFFER_COMPLETE 0x8CD5
#endif
#ifndef GL_CLAMP_TO_EDGE
#define GL_CLAMP_TO_EDGE        0x812F
#endif

// ============================================================================
// FBO 函数指针
// ============================================================================
GLGenFramebuffersProc        myGlGenFramebuffers       = nullptr;
GLDeleteFramebuffersProc     myGlDeleteFramebuffers     = nullptr;
GLBindFramebufferProc        myGlBindFramebuffer        = nullptr;
GLFramebufferTexture2DProc   myGlFramebufferTexture2D  = nullptr;
GLCheckFramebufferStatusProc myGlCheckFramebufferStatus = nullptr;

// ============================================================================
// FBO 状态
// ============================================================================
unsigned int g_fbo = 0;
unsigned int g_fboTexture = 0;
unsigned int g_fboDepthRb = 0; // #1837 z-fighting根治: 深度附件(纯GL模式)
int g_fboW = 0;
int g_fboH = 0;
unsigned char* g_pixelBuffer = nullptr;

// GPU 最大纹理尺寸（默认 4096，运行时查询后更新）
int g_maxTextureSize = 4096;

// ============================================================================
// PBO 状态（仅 Windows）
// ============================================================================
#ifdef _WIN32
#ifndef GL_PIXEL_PACK_BUFFER
#define GL_PIXEL_PACK_BUFFER   0x88EB
#endif
#ifndef GL_STREAM_READ
#define GL_STREAM_READ         0x88E1
#endif

unsigned int g_pbo[3] = {0, 0, 0};
int g_pboIdx = 0;
bool g_pboInit = false;

typedef void* (*PFNGLMAPBUFFER)(GLenum, GLenum);
typedef GLboolean (*PFNGLUNMAPBUFFER)(GLenum);
static PFNGLMAPBUFFER    pglMapBuffer = nullptr;
static PFNGLUNMAPBUFFER  pglUnmapBuffer = nullptr;

void ensurePBOs() {
    if (g_pboInit) return;
    if (!pglMapBuffer) {
        pglMapBuffer = (PFNGLMAPBUFFER)glfwGetProcAddress("glMapBuffer");
        pglUnmapBuffer = (PFNGLUNMAPBUFFER)glfwGetProcAddress("glUnmapBuffer");
    }
    for (int i = 0; i < 3; i++) {
        if (g_pbo[i]) glDeleteBuffers(1, &g_pbo[i]);
        glGenBuffers(1, &g_pbo[i]);
        glBindBuffer(GL_PIXEL_PACK_BUFFER, g_pbo[i]);
        glBufferData(GL_PIXEL_PACK_BUFFER, g_fboW * g_fboH * 4, nullptr, GL_STREAM_READ);
    }
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    g_pboIdx = 0;
    g_pboInit = true;
}
#endif // _WIN32

// ============================================================================
// GL 扩展初始化
// ============================================================================
void initFBOFuncs() {
    myGlGenFramebuffers = (GLGenFramebuffersProc)glfwGetProcAddress("glGenFramebuffers");
    myGlDeleteFramebuffers = (GLDeleteFramebuffersProc)glfwGetProcAddress("glDeleteFramebuffers");
    myGlBindFramebuffer = (GLBindFramebufferProc)glfwGetProcAddress("glBindFramebuffer");
    myGlFramebufferTexture2D = (GLFramebufferTexture2DProc)glfwGetProcAddress("glFramebufferTexture2D");
    myGlCheckFramebufferStatus = (GLCheckFramebufferStatusProc)glfwGetProcAddress("glCheckFramebufferStatus");
}

// ============================================================================
// FBO 管理
// ============================================================================
bool ensureFBO(int w, int h) {
    // 仅在尺寸差异超过 32px 时重新创建，防止动画抖动
    if (g_fbo != 0 && g_fboTexture != 0 && abs(g_fboW - w) < 32 && abs(g_fboH - h) < 32) return true;

    if (g_fboTexture) { glDeleteTextures(1, &g_fboTexture); g_fboTexture = 0; }
    if (g_fboDepthRb) { // #1837: 旧深度附件
        typedef void (*PFNDelRb)(int, const unsigned int*);
        static PFNDelRb pDelRb = (PFNDelRb)glfwGetProcAddress("glDeleteRenderbuffers");
        if (pDelRb) { pDelRb(1, &g_fboDepthRb); g_fboDepthRb = 0; }
    }
    if (g_fbo) { myGlDeleteFramebuffers(1, &g_fbo); g_fbo = 0; }

    myGlGenFramebuffers(1, &g_fbo);
    glGenTextures(1, &g_fboTexture);
    glBindTexture(GL_TEXTURE_2D, g_fboTexture);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);

    myGlBindFramebuffer(GL_FRAMEBUFFER, g_fbo);
    myGlFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g_fboTexture, 0);
    // #1837 z-fighting全局根治: 挂24bit深度附件 — 纯GL模式下renderToPixels的
    // g_fbo旧无深度 → 鱼群/纸片真深度通道(LEQUAL+写深度硬遮挡)在纯GL回读路径
    // 同样是no-op。挂上后深度语义全路径一致生效。
    {
        typedef void (*PFNGenRb)(int, unsigned int*);
        typedef void (*PFNBindRb)(unsigned int, unsigned int);
        typedef void (*PFNStorage)(unsigned int, unsigned int, int, int);
        typedef void (*PFNFboRb)(unsigned int, unsigned int, unsigned int, unsigned int);
        static PFNGenRb pGenRb = (PFNGenRb)glfwGetProcAddress("glGenRenderbuffers");
        static PFNBindRb pBindRb = (PFNBindRb)glfwGetProcAddress("glBindRenderbuffer");
        static PFNStorage pStorage = (PFNStorage)glfwGetProcAddress("glRenderbufferStorage");
        static PFNFboRb pFboRb = (PFNFboRb)glfwGetProcAddress("glFramebufferRenderbuffer");
        if (pGenRb && pBindRb && pStorage && pFboRb) {
            pGenRb(1, &g_fboDepthRb);
            pBindRb(0x8D41 /*GL_RENDERBUFFER*/, g_fboDepthRb);
            pStorage(0x8D41 /*GL_RENDERBUFFER*/, 0x81A6 /*GL_DEPTH_COMPONENT24*/, w, h);
            pBindRb(0x8D41 /*GL_RENDERBUFFER*/, 0);
            pFboRb(GL_FRAMEBUFFER, 0x8D00 /*GL_DEPTH_ATTACHMENT*/, 0x8D41 /*GL_RENDERBUFFER*/, g_fboDepthRb);
        }
    }
    bool ok = myGlCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    myGlBindFramebuffer(GL_FRAMEBUFFER, 0);

    if (!ok) return false;

    g_fboW = w;
    g_fboH = h;
    delete[] g_pixelBuffer;
    g_pixelBuffer = new unsigned char[w * h * 4];
    return true;
}

#endif // FCC_USE_DX11
