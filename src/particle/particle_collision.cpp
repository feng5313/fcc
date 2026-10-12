// particle_collision.cpp — GPU碰撞检测系统实现
//
// 碰撞检测机制: 亮度梯度边缘检测 (类似像素分析识别线框)
//   - 捕获FBO RGBA内容到碰撞纹理
//   - Compute Shader采样RGBA,计算亮度 L=0.299R+0.587G+0.114B
//   - 通过亮度梯度(Sobel)检测图像边界和法线方向
//   - 非简单alpha检测: 即使半透明区域也能通过亮度检测到边界
#include "particle_collision.h"
#ifdef FCC_USE_DX11
// F#2173 DX域: 碰撞纹理=D3D11 Texture2D+SRV(挂粒子系统t36/t33桥位);
// 数据top-down行主序直传(与GL版同约定, UpdateSubresource同构)。
#include "../dx11_context.h"
#else
#ifndef GLFW_INCLUDE_NONE
#define GLFW_INCLUDE_NONE
#endif
#include "imgui_impl_opengl3_loader.h"
#include <GLFW/glfw3.h>
#endif
#include <cstdio>
#include <vector>
#include <utility>      // std::swap (DX bgra交换)

namespace particles {

CollisionSystem* g_collisionSystem = nullptr;

#ifndef FCC_USE_DX11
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
#endif  // !FCC_USE_DX11

CollisionSystem::~CollisionSystem() { shutdown(); }

#ifdef FCC_USE_DX11
void CollisionSystem::ensureTexDX(int w, int h) {
    if (texD_ && w == texW_ && h == texH_) return;
    if (srvD_) { srvD_->Release(); srvD_ = nullptr; }
    if (texD_) { texD_->Release(); texD_ = nullptr; }
    collisionTex_ = 0;
    if (!g_dx11.device || w <= 0 || h <= 0) return;
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = (UINT)w;
    td.Height = (UINT)h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(g_dx11.device->CreateTexture2D(&td, nullptr, &texD_))) {
        texD_ = nullptr;
        return;
    }
    D3D11_SHADER_RESOURCE_VIEW_DESC svd = {};
    svd.Format = td.Format;
    svd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    svd.Texture2D.MipLevels = 1;
    if (FAILED(g_dx11.device->CreateShaderResourceView(texD_, &svd, &srvD_))) {
        srvD_ = nullptr;
        texD_->Release();
        texD_ = nullptr;
        return;
    }
    texW_ = w;
    texH_ = h;
    collisionTex_ = 1;   // 非0=已创建标志(mask纹理同款约定)
}

ID3D11ShaderResourceView* CollisionSystem::collisionSrvDX() const {
    return srvD_;
}
#endif

bool CollisionSystem::init(int fboW, int fboH) {
#ifdef FCC_USE_DX11
    // DX域: 纹理懒建(uploadBackground知尺寸后); init只记尺寸
    if (fboW > 0 && fboH > 0) ensureTexDX(fboW, fboH);
    return true;
#else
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
#endif
}

void CollisionSystem::shutdown() {
#ifdef FCC_USE_DX11
    if (srvD_) { srvD_->Release(); srvD_ = nullptr; }
    if (texD_) { texD_->Release(); texD_ = nullptr; }
    collisionTex_ = 0;
#else
    if (collisionTex_) { glDeleteTextures(1, &collisionTex_); collisionTex_ = 0; }
#endif
}

void CollisionSystem::captureFromFBO(uint32_t fbo, int fboW, int fboH) {
#ifdef FCC_USE_DX11
    // DX域: FBO捕获路径不存在(隐藏GL上下文已移除) — 背景一律经
    // uploadBackground直传(调用方0个, 保留接口空实现防误用崩溃)。
    (void)fbo; (void)fboW; (void)fboH;
#else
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
#endif
}

void CollisionSystem::uploadBackground(const uint8_t* data, int w, int h, bool bgra) {
    if (!data || w <= 0 || h <= 0) return;

#ifdef FCC_USE_DX11
    // DX域: UpdateSubresource直传(top-down行主序, 无格式转换)。
    // bgra=true(验收/显式setCollisionBackground路径, 低频): D3D无GL_BGRA
    // 零成本通道 → CPU侧交换RB落成物理RGBA(亮度公式权重正确)。
    ensureTexDX(w, h);
    if (!texD_ || !g_dx11.context) return;
    if (bgra) {
        std::vector<uint8_t> rgba((size_t)w * h * 4);
        memcpy(rgba.data(), data, rgba.size());
        for (size_t i = 0; i < rgba.size(); i += 4)
            std::swap(rgba[i], rgba[i + 2]);
        g_dx11.context->UpdateSubresource(texD_, 0, nullptr, rgba.data(),
                                          w * 4, 0);
    } else {
        g_dx11.context->UpdateSubresource(texD_, 0, nullptr, data, w * 4, 0);
    }
#else
    // 数据约定: top-down (row 0 = screen top), 直接上传不翻转
    // shader中 screenUV.y = 1.0 - uv 处理Y方向匹配
    // bgra=true时使用GL_BGRA_EXT直接上传, 避免CPU端33MB逐像素转换
    GLenum srcFormat = bgra ? 0x80E1 : GL_RGBA; // 0x80E1 = GL_BGRA_EXT
    if (!collisionTex_) {
        texW_ = w; texH_ = h;
        glGenTextures(1, &collisionTex_);
        glBindTexture(GL_TEXTURE_2D, collisionTex_);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, srcFormat, GL_UNSIGNED_BYTE, data);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glBindTexture(GL_TEXTURE_2D, 0);
    } else {
        if (w != texW_ || h != texH_) {
            texW_ = w; texH_ = h;
            glBindTexture(GL_TEXTURE_2D, collisionTex_);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, srcFormat, GL_UNSIGNED_BYTE, data);
        } else {
            glBindTexture(GL_TEXTURE_2D, collisionTex_);
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, srcFormat, GL_UNSIGNED_BYTE, data);
        }
        glBindTexture(GL_TEXTURE_2D, 0);
    }
#endif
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
