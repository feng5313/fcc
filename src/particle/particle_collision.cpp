// particle_collision.cpp — GPU碰撞检测系统实现
//
// 碰撞检测机制: 亮度梯度边缘检测 (类似像素分析识别线框)
//   - 捕获FBO RGBA内容到碰撞纹理
//   - Compute Shader采样RGBA,计算亮度 L=0.299R+0.587G+0.114B
//   - 通过亮度梯度(Sobel)检测图像边界和法线方向
//   - 非简单alpha检测: 即使半透明区域也能通过亮度检测到边界
#include "particle_collision.h"
#ifndef GLFW_INCLUDE_NONE
#define GLFW_INCLUDE_NONE
#endif
#include "imgui_impl_opengl3_loader.h"
#include <GLFW/glfw3.h>
#include <cstdio>
#include <cstring>
#include <vector>

namespace particles {

CollisionSystem* g_collisionSystem = nullptr;

#ifndef GL_RGBA8
#define GL_RGBA8 0x8058
#endif
#ifndef GL_READ_FRAMEBUFFER
#define GL_READ_FRAMEBUFFER 0x8CA8
#endif
#ifndef GL_FRAMEBUFFER
#define GL_FRAMEBUFFER 0x8D40
#endif

typedef void (*PFN_CTS2D)(GLenum, GLint, GLint, GLint, GLint, GLint, GLsizei, GLsizei);
typedef void (*PFN_BFB)(GLenum, GLuint);
static PFN_CTS2D pCopyTex2D = nullptr;
static PFN_BFB pBindFB = nullptr;

CollisionSystem::~CollisionSystem() { shutdown(); }

bool CollisionSystem::init(int fboW, int fboH) {
    if (collisionTex_) return true;
    texW_ = fboW; texH_ = fboH;
    glGenTextures(1, &collisionTex_);
    glBindTexture(GL_TEXTURE_2D, collisionTex_);
    // RGBA8: 捕获完整颜色信息供亮度分析 (非仅alpha)
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, texW_, texH_, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glBindTexture(GL_TEXTURE_2D, 0);
    return collisionTex_ != 0;
}

void CollisionSystem::shutdown() {
    if (collisionTex_) { glDeleteTextures(1, &collisionTex_); collisionTex_ = 0; }
}

void CollisionSystem::captureFromFBO(uint32_t fbo, int fboW, int fboH) {
    if (!collisionTex_ || !fbo) return;
    if (!pCopyTex2D) pCopyTex2D = (PFN_CTS2D)glfwGetProcAddress("glCopyTexSubImage2D");
    if (!pBindFB) pBindFB = (PFN_BFB)glfwGetProcAddress("glBindFramebuffer");
    if (!pCopyTex2D || !pBindFB) return;

    if (fboW != texW_ || fboH != texH_) {
        texW_ = fboW; texH_ = fboH;
        glBindTexture(GL_TEXTURE_2D, collisionTex_);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, texW_, texH_, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    }
    // 绑定源FBO为读取目标
    pBindFB(GL_READ_FRAMEBUFFER, fbo);
    // 拷贝颜色缓冲(完整RGBA)到碰撞纹理
    glActiveTexture(GL_TEXTURE0 + getCollisionTextureUnit());
    glBindTexture(GL_TEXTURE_2D, collisionTex_);
    pCopyTex2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0, texW_, texH_);
    glBindTexture(GL_TEXTURE_2D, 0);
    // 恢复: 解绑读取帧缓冲
    pBindFB(GL_READ_FRAMEBUFFER, 0);
}

void CollisionSystem::uploadBackground(const uint8_t* rgba, int w, int h) {
    if (!rgba || w <= 0 || h <= 0) return;

    // 输入数据是top-down (row 0 = screen top)
    // GL纹理存储是bottom-up (row 0 = texture bottom = v=0)
    // 翻转Y使 GL v=1.0 ↔ screen top, GL v=0 ↔ screen bottom
    // 这样shader中 screenUV.y = 1.0 - (pos.y/screenH + 0.5) 正确映射
    std::vector<uint8_t> flipped((size_t)w * h * 4);
    int rowBytes = w * 4;
    for (int y = 0; y < h; y++) {
        memcpy(flipped.data() + (size_t)(h - 1 - y) * rowBytes,
               rgba + (size_t)y * rowBytes, rowBytes);
    }
    const uint8_t* data = flipped.data();

    if (!collisionTex_) {
        texW_ = w; texH_ = h;
        glGenTextures(1, &collisionTex_);
        glBindTexture(GL_TEXTURE_2D, collisionTex_);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, data);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glBindTexture(GL_TEXTURE_2D, 0);
    } else {
        if (w != texW_ || h != texH_) {
            texW_ = w; texH_ = h;
            glBindTexture(GL_TEXTURE_2D, collisionTex_);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, data);
        } else {
            glBindTexture(GL_TEXTURE_2D, collisionTex_);
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, data);
        }
        glBindTexture(GL_TEXTURE_2D, 0);
    }
}

bool initCollisionSystem(int fboW, int fboH) {
    if (g_collisionSystem) return true;
    g_collisionSystem = new CollisionSystem();
    if (!g_collisionSystem->init(fboW, fboH)) {
        delete g_collisionSystem; g_collisionSystem = nullptr; return false;
    }
    return true;
}

void shutdownCollisionSystem() {
    if (g_collisionSystem) {
        g_collisionSystem->shutdown();
        delete g_collisionSystem; g_collisionSystem = nullptr;
    }
}

} // namespace particles
