#pragma once
// ============================================================================
// icc — GL 工具函数：FBO 管理、PBO 异步回读、GL 扩展加载
// ============================================================================

#include <cstdint>

#ifndef GLFW_INCLUDE_NONE
#define GLFW_INCLUDE_NONE
#endif
#include <GLFW/glfw3.h>

// ---- FBO 函数指针（运行时通过 GLFW 加载）----
typedef void (*GLGenFramebuffersProc)(int, unsigned int*);
typedef void (*GLDeleteFramebuffersProc)(int, const unsigned int*);
typedef void (*GLBindFramebufferProc)(unsigned int, unsigned int);
typedef void (*GLFramebufferTexture2DProc)(unsigned int, unsigned int, unsigned int, unsigned int, int);
typedef unsigned int (*GLCheckFramebufferStatusProc)(unsigned int);

extern GLGenFramebuffersProc        myGlGenFramebuffers;
extern GLDeleteFramebuffersProc     myGlDeleteFramebuffers;
extern GLBindFramebufferProc        myGlBindFramebuffer;
extern GLFramebufferTexture2DProc   myGlFramebufferTexture2D;
extern GLCheckFramebufferStatusProc myGlCheckFramebufferStatus;

// ---- FBO 状态（共享）----
extern unsigned int g_fbo;
extern unsigned int g_fboTexture;
extern int g_fboW;
extern int g_fboH;
extern unsigned char* g_pixelBuffer;

// ---- PBO 状态（仅 Windows，三重缓冲异步回读）----
#ifdef _WIN32
extern unsigned int g_pbo[3];
extern int g_pboIdx;
extern bool g_pboInit;
#endif

// ---- GL 扩展初始化 ----
void initFBOFuncs();

// ---- GPU 最大纹理尺寸 ----
extern int g_maxTextureSize;

// ---- FBO 管理 ----
/// 确保 FBO 存在且匹配请求的尺寸（32px 容差内，保证动画稳定性）
bool ensureFBO(int w, int h);

// ---- PBO 管理（仅 Windows）----
#ifdef _WIN32
void ensurePBOs();
#endif
