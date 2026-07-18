// particle_collision.cpp — GPU碰撞检测系统实现
#include "particle_collision.h"
#ifndef GLFW_INCLUDE_NONE
#define GLFW_INCLUDE_NONE
#endif
#include "imgui_impl_opengl3_loader.h"
#include <GLFW/glfw3.h>
#include <cstdio>

namespace particles {

CollisionSystem* g_collisionSystem = nullptr;
#ifndef GL_RED
#define GL_RED 0x1903
#endif
#ifndef GL_R8
#define GL_R8 0x8229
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
    glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, texW_, texH_, 0, GL_RED, GL_UNSIGNED_BYTE, nullptr);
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
        glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, texW_, texH_, 0, GL_RED, GL_UNSIGNED_BYTE, nullptr);
    }
    // 绑定源FBO为读取目标
    pBindFB(GL_READ_FRAMEBUFFER, fbo);
    // 拷贝颜色缓冲到碰撞纹理
    glActiveTexture(GL_TEXTURE0 + getCollisionTextureUnit());
    glBindTexture(GL_TEXTURE_2D, collisionTex_);
    pCopyTex2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0, texW_, texH_);
    glBindTexture(GL_TEXTURE_2D, 0);
    // 恢复: 解绑读取帧缓冲 (不绑定回fbo, 避免干扰后续渲染状态)
    pBindFB(GL_READ_FRAMEBUFFER, 0);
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
